/*
 * Copyright (c) 2026 Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Index and ordering helpers for rings of DMA descriptors
 * @ingroup dma_ring_apis
 */

#ifndef ZEPHYR_INCLUDE_SYS_DMA_RING_H_
#define ZEPHYR_INCLUDE_SYS_DMA_RING_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/toolchain.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/util_macro.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup dma_ring_apis DMA descriptor ring
 * @since 4.5
 * @version 0.1.0
 * @ingroup datastructure_apis
 * @brief Index arithmetic and hand-over order for rings of DMA descriptors
 *
 * @warning This API is experimental and may change without notice.
 *
 * A DMA engine that walks a ring of descriptors sees a descriptor as soon as
 * its owner word says "hardware". These helpers cover the parts every such
 * driver needs: the ring indexes (one slot always stays empty), and the order
 * in which stores become visible when a slot changes owner.
 *
 * Not covered, and left to the caller because they differ for every device:
 * the bit layout of the descriptor and of its owner word, the doorbell or
 * poll-demand register, locking between contexts, and cache maintenance.
 * The functions neither lock nor touch any cache. A ring is used by one
 * producer context and one consumer context at a time, the same as the
 * hardware's single consumer, but that alone is not enough: the engine may
 * finish slot N and run the consumer between the owner store of dma_ring_give()
 * and the update of the head index. The consumer would then see an empty ring,
 * stop, and leave slot N unreaped until a later descriptor completes. Moving
 * the head update ahead of the give does not help, because the consumer would
 * then reap a slot that software still owns. The give and the head update
 * therefore form one section that the consumer cannot enter. Both halves take
 * the same lock, a k_spinlock as in the example; masking interrupts on one
 * CPU is enough only without SMP, because with SMP a completion interrupt on
 * another CPU still falls between the give and the head update. Anything
 * beyond one producer and one consumer is serialized by the caller.
 *
 * Usage pattern, with the owner bit in the first 32-bit word of a slot:
 * @code
 * #define OWN_MASK        BIT(31)   // the owner field of the word
 * #define OWN_BY_HARDWARE BIT(31)   // its value while the DMA owns the slot
 *
 * // producer: fill every field except the owner bit, then hand over
 * if (!dma_ring_is_full(&ring)) {
 *     struct desc *d = &slot[ring.head];
 *
 *     fill(d);
 *     cache_flush(buffer);              // CPU with a data cache and a DMA
 *                                       // that does not snoop it: data first
 *
 *     key = k_spin_lock(&ring_lock);
 *     dma_ring_give(&d->ctrl, ctrl | OWN_BY_HARDWARE);
 *     cache_flush(d);                   // the line with the owner word last
 *     ring.head = dma_ring_next(ring.head, ring.size);
 *     k_spin_unlock(&ring_lock, key);
 *
 *     dma_ring_fence();                 // the fence inside the give came
 *                                       // before cache_flush(d), so order
 *                                       // that flush before the doorbell
 *     ring_doorbell();
 * }
 * // consumer: take back what the hardware finished, under the same lock
 * key = k_spin_lock(&ring_lock);
 * while (!dma_ring_is_empty(&ring)) {
 *     cache_invalidate(&slot[ring.tail]);  // the DMA wrote the slot behind
 *                                          // the cache, else it stays stale
 *     if ((dma_ring_take(&slot[ring.tail].ctrl) & OWN_MASK) == OWN_BY_HARDWARE) {
 *         break;
 *     }
 *     use(&slot[ring.tail]);
 *     ring.tail = dma_ring_next(ring.tail, ring.size);
 * }
 * k_spin_unlock(&ring_lock, key);
 * @endcode
 *
 * @par Choice of barrier
 * The ordering needed is between ordinary writes to normal memory (the
 * descriptor fields, then the owner word) as a DMA master observes them.
 * That is what dma_ring_fence() provides: a data memory barrier (DMB on Arm,
 * a full fence on RISC-V, MEMW on Xtensa) plus a compiler barrier. A data
 * synchronization barrier is stronger than needed here, because nothing has
 * to complete before the next instruction, only to be ordered. On RISC-V the
 * fence also covers device register stores, so the doorbell write that
 * follows a hand-over cannot overtake the owner word.
 *
 * @par CPU with a data cache
 * A barrier orders stores in the CPU's view of memory, not in the memory the
 * device reads. When the DMA does not snoop the data cache, the caller must
 * proceed in this order, because an engine that is already walking the list
 * does not wait for the doorbell:
 * -# clean the data buffers, and every descriptor line that does not hold
 *    the owner word;
 * -# hand over with dma_ring_give() or dma_ring_give_batch();
 * -# clean the line with the owner word;
 * -# call dma_ring_fence();
 * -# write the doorbell.
 *
 * For a receive ring, a CPU with a data cache that the DMA does not snoop
 * has to invalidate the data buffer after dma_ring_take() and before reading
 * it.
 *
 * After dma_ring_give_batch() all owner words are set in the cache at once.
 * Clean the later descriptors first, then call dma_ring_fence(), then clean
 * the first one, so that the engine never finds the first descriptor owned
 * while a later one of the batch still shows the host as owner in memory.
 * Call dma_ring_fence() again between cleaning the first descriptor and the
 * doorbell.
 * A line evicted early can still write an owner bit back ahead of that
 * order; a device that suspends on a host-owned descriptor then needs its
 * poll demand written to resume.
 *
 * A descriptor should fit in one cache line, because a line may be evicted
 * at any time, and the owner word must not reach memory before the rest of
 * the descriptor. For dma_ring_take() the caller must invalidate the slot
 * before the call, and the descriptor must not share a cache line with data
 * the CPU writes meanwhile.
 *
 * @{
 */

/**
 * @brief Order earlier stores before later ones, device registers included
 *
 * Compiler barrier plus the strongest store ordering the architecture
 * offers cheaply. dma_ring_give() and dma_ring_give_batch() use it around
 * their stores; a driver calls it between the cache maintenance of the
 * later descriptors of a batch and that of the first one, and before the
 * doorbell write, after the last store or cache clean.
 *
 * On RISC-V with the fence instruction (CONFIG_RISCV_ISA_BASE_FENCE) this
 * is "fence iorw, iorw", because the fence of the generic
 * barrier API orders only memory, and a store to a device register would
 * be allowed to overtake the owner word. On Xtensa without a barrier
 * implementation it is MEMW. Elsewhere it is barrier_dmem_fence_full()
 * behind a compiler barrier.
 */
static ALWAYS_INLINE void dma_ring_fence(void)
{
#if defined(__riscv) && defined(CONFIG_RISCV_ISA_BASE_FENCE)
	__asm__ volatile("fence iorw, iorw" ::: "memory");
#elif defined(__XTENSA__) && !defined(CONFIG_BARRIER_OPERATIONS_ARCH) && \
	!defined(CONFIG_BARRIER_OPERATIONS_BUILTIN)
	__asm__ volatile("memw" ::: "memory");
#else
	__asm__ volatile("" ::: "memory");
	barrier_dmem_fence_full();
#endif
}

/**
 * @brief Indexes of a ring of DMA descriptors
 *
 * One slot always stays empty, so a ring of @c size slots holds at most
 * @c size - 1 descriptors and head == tail means empty. This is a rule of
 * the head and tail indexes only: dma_ring_give_batch() accepts a batch of
 * @c size slots.
 */
struct dma_ring {
	/** Next slot software fills */
	uint16_t head;
	/** Oldest slot not yet taken back */
	uint16_t tail;
	/** Number of slots, at least 2 */
	uint16_t size;
};

/**
 * @brief Initialize an empty ring
 *
 * @param ring Ring to initialize.
 * @param size Number of slots, at least 2.
 */
static inline void dma_ring_init(struct dma_ring *ring, uint16_t size)
{
	ring->head = 0;
	ring->tail = 0;
	ring->size = size;
}

/**
 * @brief Index after @p idx, wrapping at @p size
 *
 * @param idx Current index, less than @p size.
 * @param size Number of slots.
 *
 * @return @p idx + 1, or 0 after the last slot.
 *
 * With a @p size that is a constant power of two after inlining this is one add and one mask,
 * otherwise an add, a compare and a select; the result is the same.
 */
static ALWAYS_INLINE uint16_t dma_ring_next(uint16_t idx, uint16_t size)
{
	if (__builtin_constant_p(size) && IS_POWER_OF_TWO(size)) {
		return (uint16_t)((idx + 1U) & (size - 1U));
	}

	return ((uint16_t)(idx + 1U) >= size) ? 0U : (uint16_t)(idx + 1U);
}

/**
 * @brief Check whether no slot is in use
 *
 * @param ring Ring to check.
 *
 * @return true if head equals tail.
 */
static inline bool dma_ring_is_empty(const struct dma_ring *ring)
{
	return ring->head == ring->tail;
}

/**
 * @brief Check whether only the one reserved slot is left
 *
 * @param ring Ring to check.
 *
 * @return true if the next head would equal tail.
 */
static inline bool dma_ring_is_full(const struct dma_ring *ring)
{
	return dma_ring_next(ring->head, ring->size) == ring->tail;
}

/**
 * @brief Hand one descriptor to the hardware
 *
 * Stores @p value, which holds the new owner field and the other bits of the
 * owner word, as one volatile 32-bit access. A fence before the store orders
 * all earlier writes of the descriptor ahead of it; a fence after it orders
 * the store ahead of whatever follows in memory or in a device register,
 * usually the doorbell write. The caller must have written every other field
 * of the descriptor before, and cleaned the cache lines as described above.
 *
 * @param owner_word Word of the descriptor that holds the owner bit.
 * @param value Complete new content of that word.
 */
static ALWAYS_INLINE void dma_ring_give(volatile uint32_t *owner_word, uint32_t value)
{
	dma_ring_fence();
	*owner_word = value;
	dma_ring_fence();
}

/**
 * @brief Hand @p count consecutive descriptors to the hardware
 *
 * The owner word is the first 32-bit word of each slot. In each slot the
 * word becomes (word & ~@p clear_mask) | @p set_mask, so owner fields where
 * 0 means hardware work as well as those where a set bit does. The owner
 * words of slots first + 1 ... first + count - 1 are changed before that of
 * slot @p first, so that the hardware, which starts at the first slot it
 * finds owned and then follows the ring, never reaches a slot of the batch
 * that software still owns and stops there. A fence between the later slots
 * and the first one makes that order visible, a fence before all of them
 * orders the earlier writes of the descriptors, and a fence after the last
 * store orders it ahead of the doorbell. The indexes of the ring are not
 * changed: the give of the batch and the advance of the head by the whole
 * batch are one section under the lock of the ring, as for dma_ring_give().
 * With a data cache the fence also goes between cleaning the first descriptor
 * and the doorbell.
 *
 * This is safe only if the hardware can reach the batch through its first
 * slot alone. Slot @p first - 1 may still be owned by the hardware, as long
 * as it leads to slot @p first. The caller must have written every other
 * field of all slots before.
 *
 * @param ring Ring, for its size.
 * @param slots Address of slot 0.
 * @param stride_bytes Distance between two slots in bytes, a multiple of 4.
 * @param first Index of the first slot of the batch.
 * @param count Number of slots, 1 to ring->size. 0 does nothing.
 * @param clear_mask Bits to clear in the owner word of each slot.
 * @param set_mask Bits to set in the owner word of each slot afterwards.
 */
static inline void dma_ring_give_batch(const struct dma_ring *ring, void *slots,
				       size_t stride_bytes, uint16_t first, uint16_t count,
				       uint32_t clear_mask, uint32_t set_mask)
{
	uint8_t *base = (uint8_t *)slots;
	uint16_t idx = dma_ring_next(first, ring->size);

	dma_ring_fence();
	for (uint16_t i = 1; i < count; i++) {
		volatile uint32_t *word =
			(volatile uint32_t *)(base + (size_t)idx * stride_bytes);

		*word = (*word & ~clear_mask) | set_mask;
		idx = dma_ring_next(idx, ring->size);
	}
	dma_ring_fence();
	if (count > 0) {
		volatile uint32_t *word =
			(volatile uint32_t *)(base + (size_t)first * stride_bytes);

		*word = (*word & ~clear_mask) | set_mask;
	}
	dma_ring_fence();
}

/**
 * @brief Read the owner word of a descriptor the hardware may have finished
 *
 * Loads the word as one volatile 32-bit access, then a fence keeps later
 * loads of the descriptor (status, length) from moving ahead of it. On a CPU
 * with a data cache the caller invalidates the descriptor before the call.
 * The caller compares the owner field of the result with the value its
 * device uses for "hardware still owns the slot"; this can be a set bit or
 * a field value of 0.
 *
 * @param owner_word Word of the descriptor that holds the owner bit.
 *
 * @return The content of the word.
 */
static ALWAYS_INLINE uint32_t dma_ring_take(const volatile uint32_t *owner_word)
{
	uint32_t value = *owner_word;

	dma_ring_fence();
	return value;
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_DMA_RING_H_ */
