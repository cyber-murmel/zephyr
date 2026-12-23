.. _dma_ring:

DMA Descriptor Ring
###################

.. warning::
   This API is experimental.

A DMA descriptor ring is a circular list of descriptors that a DMA engine
walks while software fills and reclaims them. :file:`zephyr/sys/dma_ring.h`
provides the parts that every driver of such an engine needs:

* the ring indexes, with one slot always empty, so that ``head == tail`` means
  empty (:c:struct:`dma_ring`, :c:func:`dma_ring_next`,
  :c:func:`dma_ring_is_empty`, :c:func:`dma_ring_is_full`);
* the order in which stores become visible when a descriptor changes owner
  (:c:func:`dma_ring_give`, :c:func:`dma_ring_give_batch`,
  :c:func:`dma_ring_take`, :c:func:`dma_ring_fence`).

The descriptor layout, the owner bit, the doorbell register, locking and cache
maintenance stay with the driver. Software writes every field of a descriptor
except the owner word, then hands the descriptor over with
:c:func:`dma_ring_give`; a batch of descriptors is handed over with
:c:func:`dma_ring_give_batch`, which sets the owner bit of the first
descriptor last. Its clear and set masks allow owner fields where a value of
0 means that the hardware works.

API Reference
*************

.. doxygengroup:: dma_ring_apis
