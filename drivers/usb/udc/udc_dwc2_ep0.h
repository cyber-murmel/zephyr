/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Endpoint 0 OUT in descriptor DMA mode: which list the core may fill and what the
 * driver does next. No register, no cache operation, no lock here. The driver calls
 * dwc2_ep0_step() with priv->lock held, applies the returned DWC2_EP0_ACT_* bits in
 * ascending bit order, and runs FINISH_OUT and FINISH_ERR after the unlock.
 * ARG_STALE is priv->ep0_setup_new at the time of the call.
 */

#ifndef ZEPHYR_DRIVERS_USB_UDC_DWC2_EP0_H
#define ZEPHYR_DRIVERS_USB_UDC_DWC2_EP0_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/sys/util.h>

enum dwc2_ep0_armed {
	DWC2_EP0_ARMED_NONE,
	DWC2_EP0_ARMED_SETUP,
	DWC2_EP0_ARMED_DATA,
};

enum dwc2_ep0_event {
	DWC2_EP0_EV_RESET,		/* bus reset */
	DWC2_EP0_EV_SETUP_DONE,		/* a completed list carries a SETUP packet (SR set) */
	DWC2_EP0_EV_STATUS_DONE,	/* SETUP list completed without SR: status stage OUT */
	DWC2_EP0_EV_DATA_DONE,		/* data list completed without SR */
	/* Completed list with bad status, or BNA with EPENA clear. Only sent while armed. */
	DWC2_EP0_EV_LIST_ERROR,
	DWC2_EP0_EV_SPD,		/* SETUP phase done or status phase received */
	DWC2_EP0_EV_STACK_DATA_BUF,	/* the stack queued the data stage buffer */
	DWC2_EP0_EV_STACK_STATUS_BUF,	/* the stack queued the status stage buffer */
	/* the stack gave up the OUT buffers, or queued a SETUP buffer */
	DWC2_EP0_EV_ABORT,
	DWC2_EP0_EV_IN_START,		/* the stack queued an IN buffer */
	DWC2_EP0_EV_COUNT,
};

/* Event arguments */
#define DWC2_EP0_ARG_WRITE_DATA	BIT(0)	/* SETUP_DONE: host to device with wLength != 0 */
#define DWC2_EP0_ARG_BUF_WAITS	BIT(1)	/* a stack buffer of the matching stage heads the queue */
#define DWC2_EP0_ARG_FULL	BIT(2)	/* DATA_DONE: a full packet arrived */
#define DWC2_EP0_ARG_ROOM	BIT(3)	/* DATA_DONE: the stack buffer has tailroom left */
/* a newer SETUP was received that the thread did not take yet */
#define DWC2_EP0_ARG_STALE	BIT(4)

/* Actions, in the order the driver applies them */
/* copy 8 bytes of bounce line done_idx to priv->setup, post EVT_SETUP */
#define DWC2_EP0_ACT_COPY_SETUP	BIT(0)
/* copy MIN(got, tailroom) of bounce line done_idx into the net_buf */
#define DWC2_EP0_ACT_COPY_DATA	BIT(1)
#define DWC2_EP0_ACT_ARM_SETUP	BIT(2)	/* write setup[armed_idx], DOEPDMA0, EPENA */
/* write ctl_out, DOEPDMA0, EPENA, target bounce line armed_idx */
#define DWC2_EP0_ACT_ARM_DATA	BIT(3)
#define DWC2_EP0_ACT_CNAK_TRY	BIT(4)	/* dwc2_ep0_cnak_take(), write CNAK as it says */
#define DWC2_EP0_ACT_FINISH_OUT	BIT(5)	/* complete the head OUT buffer, after unlock */
#define DWC2_EP0_ACT_FINISH_ERR	BIT(6)	/* complete the head OUT buffer with -EIO, after unlock */

#define DWC2_EP0_CNAK_OUT	BIT(0)
#define DWC2_EP0_CNAK_IN	BIT(1)

struct dwc2_ep0_state {
	uint8_t armed;		/* enum dwc2_ep0_armed: the list the core may fill */
	uint8_t armed_idx;	/* line of the armed list and its bounce line */
	uint8_t done_idx;	/* line of the list that completed last */
	uint8_t setup_next;	/* line the next armed list uses */
	uint8_t cnak_want;	/* DWC2_EP0_CNAK_*: control NAK still to clear */
	bool spd;		/* SETUP phase done seen since the last SETUP */
	/* control write: waiting for the stack's data buffer, no list armed */
	bool data_wait;
	bool orphan;		/* data list armed, the stack gave up its buffer */
	bool status_early;	/* status stage OUT arrived before the stack's buffer */
};

static inline bool dwc2_ep0_event_is_stack(enum dwc2_ep0_event ev)
{
	return ev == DWC2_EP0_EV_STACK_DATA_BUF || ev == DWC2_EP0_EV_STACK_STATUS_BUF ||
	       ev == DWC2_EP0_EV_ABORT || ev == DWC2_EP0_EV_IN_START;
}

static inline void dwc2_ep0_arm(struct dwc2_ep0_state *s, uint32_t *act, enum dwc2_ep0_armed kind)
{
	s->armed = (uint8_t)kind;
	s->armed_idx = s->setup_next;
	s->cnak_want |= DWC2_EP0_CNAK_OUT;
	*act |= ((kind == DWC2_EP0_ARMED_DATA) ? DWC2_EP0_ACT_ARM_DATA : DWC2_EP0_ACT_ARM_SETUP) |
		DWC2_EP0_ACT_CNAK_TRY;
}

static inline void dwc2_ep0_list_done(struct dwc2_ep0_state *s)
{
	s->done_idx = s->armed_idx;
	s->setup_next = (uint8_t)(s->armed_idx ^ 1U);
	s->armed = DWC2_EP0_ARMED_NONE;
}

static inline uint32_t dwc2_ep0_step(struct dwc2_ep0_state *s, enum dwc2_ep0_event ev, uint32_t arg)
{
	const bool buf_waits = (arg & DWC2_EP0_ARG_BUF_WAITS) != 0U;
	bool was_orphan;
	bool was_data;
	uint32_t act = 0U;

	/* A stack event of a transfer that a newer SETUP replaced changes nothing */
	if (dwc2_ep0_event_is_stack(ev) && (arg & DWC2_EP0_ARG_STALE) != 0U) {
		return 0U;
	}

	switch (ev) {
	case DWC2_EP0_EV_RESET:
		/*
		 * A bus reset does not clear EPENA of OUT endpoint 0: the core keeps the list
		 * it was given, so the line stays the one of the armed list.
		 */
		*s = (struct dwc2_ep0_state){ .spd = true, .setup_next = s->setup_next };
		dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
		break;
	case DWC2_EP0_EV_SETUP_DONE:
		dwc2_ep0_list_done(s);
		act |= DWC2_EP0_ACT_COPY_SETUP;
		s->cnak_want = 0U;
		s->spd = false;
		s->status_early = false;
		s->orphan = false;
		s->data_wait = (arg & DWC2_EP0_ARG_WRITE_DATA) != 0U;
		if (!s->data_wait) {
			dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
		}
		break;
	case DWC2_EP0_EV_STATUS_DONE:
		dwc2_ep0_list_done(s);
		dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
		s->status_early = !buf_waits;
		if (buf_waits) {
			act |= DWC2_EP0_ACT_FINISH_OUT;
		}
		break;
	case DWC2_EP0_EV_DATA_DONE:
		was_orphan = s->orphan;
		dwc2_ep0_list_done(s);
		s->orphan = false;
		if (was_orphan || !buf_waits) {
			/* Nobody waits for these bytes */
			dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
			break;
		}
		act |= DWC2_EP0_ACT_COPY_DATA;
		if ((arg & DWC2_EP0_ARG_FULL) != 0U && (arg & DWC2_EP0_ARG_ROOM) != 0U) {
			dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_DATA);
		} else {
			dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
			act |= DWC2_EP0_ACT_FINISH_OUT;
		}
		break;
	case DWC2_EP0_EV_LIST_ERROR:
		/* The failed list is armed again on the same line: nothing was received */
		was_data = s->armed == DWC2_EP0_ARMED_DATA;
		s->armed = DWC2_EP0_ARMED_NONE;
		s->orphan = false;
		dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
		if (was_data && buf_waits) {
			act |= DWC2_EP0_ACT_FINISH_ERR;
		}
		break;
	case DWC2_EP0_EV_SPD:
		s->spd = true;
		act |= DWC2_EP0_ACT_CNAK_TRY;
		break;
	case DWC2_EP0_EV_STACK_DATA_BUF:
		if (!s->data_wait || s->armed != DWC2_EP0_ARMED_NONE) {
			/* A buffer of a transfer that is gone: never re-point an enabled list */
			break;
		}
		s->data_wait = false;
		dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_DATA);
		break;
	case DWC2_EP0_EV_STACK_STATUS_BUF:
		if (s->status_early) {
			s->status_early = false;
			act |= DWC2_EP0_ACT_FINISH_OUT;
		}
		if (s->armed == DWC2_EP0_ARMED_NONE && !s->data_wait) {
			dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
		}
		break;
	case DWC2_EP0_EV_ABORT:
		s->data_wait = false;
		if (s->armed == DWC2_EP0_ARMED_DATA) {
			s->orphan = true;
		} else if (s->armed == DWC2_EP0_ARMED_NONE) {
			dwc2_ep0_arm(s, &act, DWC2_EP0_ARMED_SETUP);
		}
		break;
	case DWC2_EP0_EV_IN_START:
		s->cnak_want |= DWC2_EP0_CNAK_IN;
		act |= DWC2_EP0_ACT_CNAK_TRY;
		break;
	default:
		break;
	}

	return act;
}

/*
 * Control NAK bits to clear now. Zero until the SETUP phase is done, and while an OUT
 * list completion is pending, because that completion may carry a newer SETUP whose NAK must stay.
 */
static inline uint8_t dwc2_ep0_cnak_take(struct dwc2_ep0_state *s, bool xfercompl_pending)
{
	uint8_t due = s->cnak_want;

	if (!s->spd || xfercompl_pending) {
		return 0U;
	}

	s->cnak_want = 0U;

	return due;
}

/*
 * Has a SETUP arrived whose request must not be refused by a STALL? The core clears STALL when
 * a SETUP arrives, so a STALL written for the request before it would refuse the newer one.
 * The armed list is published without the SR bit, so a list status that has it is a SETUP the
 * core wrote back, whether or not its completion interrupt is raised yet. A completed data
 * list or status stage OUT has no SR bit and is not a new request. The setup phase done
 * interrupt adds nothing: it follows the first token after a SETUP, so it may belong to the
 * request that is refused, and the list of a newer SETUP is written back before it.
 */
static inline bool dwc2_ep0_stall_stale(bool setup_new, bool setup_pending, bool list_has_setup)
{
	return setup_new || setup_pending || list_has_setup;
}

#endif /* ZEPHYR_DRIVERS_USB_UDC_DWC2_EP0_H */
