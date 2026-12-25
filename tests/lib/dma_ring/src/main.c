/*
 * Copyright (c) 2026 Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/dma_ring.h>

#define SLOTS 8
#define OWN   BIT(31)

struct slot {
	uint32_t ctrl; /* owner word */
	uint32_t buf;
	uint32_t pad[2];
};

static struct dma_ring ring;
static struct slot slots[SLOTS];

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	memset(slots, 0, sizeof(slots));
	dma_ring_init(&ring, SLOTS);
}

ZTEST_SUITE(dma_ring, NULL, NULL, before, NULL, NULL);

/* Software side: fill one slot and hand it over. */
static void put(uint32_t buf)
{
	slots[ring.head].buf = buf;
	dma_ring_give(&slots[ring.head].ctrl, OWN | buf);
	ring.head = dma_ring_next(ring.head, ring.size);
}

/* Hardware side: finish the slot at idx. */
static void hw_finish(uint16_t idx)
{
	slots[idx].ctrl &= ~OWN;
}

/* Software side: take back finished slots, return how many. */
static int reap(void)
{
	int n = 0;

	while (!dma_ring_is_empty(&ring) && !(dma_ring_take(&slots[ring.tail].ctrl) & OWN)) {
		ring.tail = dma_ring_next(ring.tail, ring.size);
		n++;
	}
	return n;
}

ZTEST(dma_ring, test_init_empty)
{
	zassert_true(dma_ring_is_empty(&ring));
	zassert_false(dma_ring_is_full(&ring));
	zassert_equal(ring.size, SLOTS);
}

ZTEST(dma_ring, test_next_wraps)
{
	zassert_equal(dma_ring_next(0, SLOTS), 1);
	zassert_equal(dma_ring_next(SLOTS - 2, SLOTS), SLOTS - 1);
	zassert_equal(dma_ring_next(SLOTS - 1, SLOTS), 0);
	zassert_equal(dma_ring_next(0, 2), 1);
	zassert_equal(dma_ring_next(1, 2), 0);
}

/* A size the compiler cannot see through takes the compare path. */
static volatile uint16_t runtime_size;

ZTEST(dma_ring, test_next_constant_power_of_two)
{
	for (uint16_t idx = 0; idx < 64; idx++) {
		zassert_equal(dma_ring_next(idx, 64), (idx + 1) % 64);
	}
	for (uint16_t idx = 0; idx < 4; idx++) {
		zassert_equal(dma_ring_next(idx, 4), (idx + 1) % 4);
	}
	zassert_equal(dma_ring_next(0, 1), 0);
	zassert_equal(dma_ring_next(0x7fff, 0x8000), 0);
}

ZTEST(dma_ring, test_next_constant_other_size)
{
	for (uint16_t idx = 0; idx < 6; idx++) {
		zassert_equal(dma_ring_next(idx, 6), (idx + 1) % 6);
	}
	for (uint16_t idx = 0; idx < 100; idx++) {
		zassert_equal(dma_ring_next(idx, 100), (idx + 1) % 100);
	}
}

ZTEST(dma_ring, test_next_runtime_size)
{
	for (uint16_t size = 1; size <= 70; size++) {
		runtime_size = size;
		for (uint16_t idx = 0; idx < size; idx++) {
			zassert_equal(dma_ring_next(idx, runtime_size), (idx + 1) % size,
				      "idx %u size %u", idx, size);
		}
	}
}

ZTEST(dma_ring, test_one_slot_stays_empty)
{
	for (int i = 0; i < SLOTS - 1; i++) {
		zassert_false(dma_ring_is_full(&ring), "full after %d", i);
		put(i + 1);
		zassert_false(dma_ring_is_empty(&ring));
	}
	zassert_true(dma_ring_is_full(&ring));
	zassert_equal(ring.head, SLOTS - 1);
	zassert_equal(slots[SLOTS - 1].ctrl, 0, "reserved slot was written");
}

ZTEST(dma_ring, test_wrap_around)
{
	/* Move head and tail past the end several times. */
	for (int round = 0; round < 3 * SLOTS; round++) {
		uint16_t idx = ring.head;

		put(round + 1);
		zassert_equal(slots[idx].ctrl, OWN | (round + 1));
		zassert_equal(reap(), 0, "taken while owned by hardware");
		hw_finish(idx);
		zassert_equal(reap(), 1);
		zassert_true(dma_ring_is_empty(&ring));
		zassert_equal(ring.head, ring.tail);
		zassert_true(ring.head < SLOTS);
	}
}

ZTEST(dma_ring, test_give_keeps_other_bits)
{
	dma_ring_give(&slots[0].ctrl, OWN | 0x1234);
	zassert_equal(slots[0].ctrl, OWN | 0x1234);
}

ZTEST(dma_ring, test_take_stops_at_hardware_slot)
{
	for (int i = 0; i < 5; i++) {
		put(i + 1);
	}
	hw_finish(0);
	hw_finish(1);
	/* Slot 2 stays with the hardware, slot 3 is done but behind it. */
	hw_finish(3);
	zassert_equal(reap(), 2);
	zassert_equal(ring.tail, 2);
	hw_finish(2);
	zassert_equal(reap(), 2, "slots 2 and 3");
	zassert_equal(ring.tail, 4);
	zassert_false(dma_ring_is_empty(&ring), "slot 4 still owned");
	hw_finish(4);
	zassert_equal(reap(), 1);
	zassert_true(dma_ring_is_empty(&ring));
}

ZTEST(dma_ring, test_give_batch)
{
	/* Fields are written first, owner bits come from the batch call. */
	for (int i = 0; i < 4; i++) {
		slots[i].buf = 100 + i;
		slots[i].ctrl = 0x10 + i;
	}
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 0, 4, 0, OWN);
	for (int i = 0; i < 4; i++) {
		zassert_equal(slots[i].ctrl, (0x10 + i) | OWN, "slot %d", i);
		zassert_equal(slots[i].buf, 100 + i);
	}
	zassert_equal(slots[4].ctrl, 0, "slot behind the batch changed");
	zassert_equal(ring.head, 0, "indexes are the caller's");
}

ZTEST(dma_ring, test_give_batch_across_wrap)
{
	for (int i = 0; i < SLOTS; i++) {
		slots[i].buf = 100 + i;
	}
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), SLOTS - 2, 4, 0, OWN);
	zassert_equal(slots[SLOTS - 2].ctrl, OWN);
	zassert_equal(slots[SLOTS - 1].ctrl, OWN);
	zassert_equal(slots[0].ctrl, OWN);
	zassert_equal(slots[1].ctrl, OWN);
	for (int i = 2; i < SLOTS - 2; i++) {
		zassert_equal(slots[i].ctrl, 0, "slot %d changed", i);
	}
	for (int i = 0; i < SLOTS; i++) {
		zassert_equal(slots[i].buf, 100 + i, "buffer word of %d changed", i);
	}
}

ZTEST(dma_ring, test_give_batch_one_and_none)
{
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 3, 1, 0, OWN);
	zassert_equal(slots[3].ctrl, OWN);
	zassert_equal(slots[4].ctrl, 0);
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 5, 0, 0, OWN);
	zassert_equal(slots[5].ctrl, 0);
}

/*
 * The order of the stores inside a batch (later slots first, first slot
 * last) cannot be observed from a single context; it holds by construction
 * and is documented in the header. What the test can show is that a
 * hardware walker which starts at the first slot finds the whole batch owned
 * as soon as the first slot is owned.
 */
ZTEST(dma_ring, test_batch_walk_from_first)
{
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), SLOTS - 1, 3, 0, OWN);
	uint16_t idx = SLOTS - 1;

	for (int i = 0; i < 3; i++) {
		zassert_true(slots[idx].ctrl & OWN, "walk stopped at %d", i);
		idx = dma_ring_next(idx, SLOTS);
	}
	zassert_false(slots[idx].ctrl & OWN);
}

/* A batch of ring->size slots is allowed: the empty slot is a rule of the
 * head and tail indexes only.
 */
ZTEST(dma_ring, test_give_batch_whole_ring)
{
	for (int i = 0; i < SLOTS; i++) {
		slots[i].buf = 100 + i;
		slots[i].ctrl = 0x10 + i;
	}
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 3, SLOTS, 0, OWN);
	for (int i = 0; i < SLOTS; i++) {
		zassert_equal(slots[i].ctrl, (0x10 + i) | OWN, "slot %d", i);
		zassert_equal(slots[i].buf, 100 + i, "buffer word of %d changed", i);
	}
}

/* The slot before the batch is still owned by the hardware and leads to the
 * first slot of the batch: the batch is handed over without touching it.
 */
ZTEST(dma_ring, test_give_batch_behind_owned_slot)
{
	put(1);
	zassert_equal(slots[0].ctrl, OWN | 1);
	for (int i = 1; i < 4; i++) {
		slots[i].buf = 100 + i;
	}
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 1, 3, 0, OWN);
	zassert_equal(slots[0].ctrl, OWN | 1, "slot before the batch changed");
	for (int i = 1; i < 4; i++) {
		zassert_equal(slots[i].ctrl, OWN, "slot %d", i);
	}
	zassert_equal(slots[4].ctrl, 0);
}

/* Owner field of 2 bits where 0 means "hardware ready" and 3 "software". */
#define OWNER_FIELD    (BIT(31) | BIT(30))
#define OWNER_HW_READY 0U
#define OWNER_SOFTWARE OWNER_FIELD

ZTEST(dma_ring, test_give_batch_clear_and_set)
{
	for (int i = 0; i < 4; i++) {
		slots[i].buf = 100 + i;
		slots[i].ctrl = OWNER_SOFTWARE | (0x10 + i);
	}
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 0, 4, OWNER_FIELD, OWNER_HW_READY);
	for (int i = 0; i < 4; i++) {
		zassert_equal(slots[i].ctrl, 0x10 + i, "slot %d", i);
		zassert_true((dma_ring_take(&slots[i].ctrl) & OWNER_FIELD) == OWNER_HW_READY);
	}
	/* Clear and set together on several slots: field 3 becomes 1, the
	 * other bits stay. Set before clear would give 0.
	 */
	for (int i = 4; i < 7; i++) {
		slots[i].ctrl = OWNER_SOFTWARE | (0x50 + i);
	}
	dma_ring_give_batch(&ring, slots, sizeof(slots[0]), 4, 3, OWNER_FIELD, BIT(30));
	for (int i = 4; i < 7; i++) {
		zassert_equal(slots[i].ctrl, BIT(30) | (0x50 + i), "slot %d", i);
	}
}
