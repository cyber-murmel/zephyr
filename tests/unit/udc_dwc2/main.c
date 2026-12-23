/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/ztest.h>

#include "udc_dwc2_desc.h"
#include "udc_dwc2_ep0.h"

ZTEST_SUITE(udc_dwc2_desc, NULL, NULL, NULL, NULL, NULL);
ZTEST_SUITE(udc_dwc2_ep0, NULL, NULL, NULL, NULL, NULL);

ZTEST(udc_dwc2_desc, test_max_nbytes_is_whole_packets)
{
	zassert_equal(dwc2_desc_max_nbytes(512U), 65024U);
	zassert_equal(dwc2_desc_max_nbytes(64U), 65472U);
	zassert_equal(dwc2_desc_max_nbytes(8U), 65528U);
	zassert_equal(dwc2_desc_max_nbytes(10U), 65530U);
	zassert_equal(dwc2_desc_max_nbytes(0U), 0U);
}

ZTEST(udc_dwc2_desc, test_in_lengths_at_512)
{
	static const struct {
		size_t len;
		uint32_t nbytes;
		bool sp;
	} t[] = {
		{ 0, 0, true }, { 511, 511, true }, { 512, 512, false }, { 513, 513, true },
		{ 16384, 16384, false }, { 65024, 65024, false }, { 65025, 65024, false },
		{ 70000, 65024, false },
	};

	for (size_t i = 0; i < ARRAY_SIZE(t); i++) {
		uint32_t n = dwc2_desc_in_nbytes(t[i].len, 512U);
		uint32_t st = dwc2_desc_in_status(n, 512U);

		zassert_equal(n, t[i].nbytes, "len %zu", t[i].len);
		zassert_equal((st & USB_DWC2_DMA_DESC_NBYTES_MASK), t[i].nbytes);
		zassert_equal((st & USB_DWC2_DMA_DESC_SP) != 0U, t[i].sp, "len %zu", t[i].len);
		zassert_true((st & USB_DWC2_DMA_DESC_L) != 0U);
		zassert_true((st & USB_DWC2_DMA_DESC_IOC) != 0U);
		zassert_equal((st & USB_DWC2_DMA_DESC_BS_MASK), 0U, "host ready");
	}
}

ZTEST(udc_dwc2_desc, test_status_words_are_literal)
{
	/* L (bit 27), IOC (bit 25), SP (bit 26), NBYTES in bits 15:0, BS host ready */
	zassert_equal(dwc2_desc_in_status(64U, 512U), 0x0E000040U);
	zassert_equal(dwc2_desc_in_status(512U, 512U), 0x0A000200U);
	zassert_equal(dwc2_desc_in_status(0U, 512U), 0x0E000000U);
	zassert_equal(dwc2_desc_in_status(65024U, 512U), 0x0A00FE00U);
	zassert_equal(dwc2_desc_out_status(512U), 0x0A000200U);
	zassert_equal(dwc2_desc_out_status(64U), 0x0A000040U);
	/* BS host busy is the idle word, DMA done is the state the core leaves behind */
	zassert_equal(DWC2_DESC_IDLE_STATUS, 0xC0000000U);
	zassert_true(dwc2_desc_done_ok(0x80000040U));
	zassert_false(dwc2_desc_done_ok(0x90000040U), "STS bit 28 set");
	zassert_false(dwc2_desc_done_ok(0x40000040U), "DMA busy");
	zassert_true(dwc2_desc_has_setup(0x81000008U));
	zassert_false(dwc2_desc_has_setup(0x80000008U));
}

ZTEST(udc_dwc2_desc, test_out_nbytes_rounds_down)
{
	zassert_equal(dwc2_desc_out_nbytes(0U, 512U), 0U);
	zassert_equal(dwc2_desc_out_nbytes(63U, 64U), 0U);
	zassert_equal(dwc2_desc_out_nbytes(64U, 64U), 64U);
	zassert_equal(dwc2_desc_out_nbytes(100U, 64U), 64U);
	zassert_equal(dwc2_desc_out_nbytes(1023U, 512U), 512U);
	zassert_equal(dwc2_desc_out_nbytes(16384U, 512U), 16384U);
	zassert_equal(dwc2_desc_out_nbytes(70000U, 512U), 65024U);
}

ZTEST(udc_dwc2_desc, test_done_status_decode)
{
	const uint32_t done = USB_DWC2_DMA_DESC_BS_DMA_DONE << USB_DWC2_DMA_DESC_BS_POS;

	zassert_true(dwc2_desc_done_ok(done | 100U));
	zassert_false(dwc2_desc_done_ok(done | (2UL << USB_DWC2_DMA_DESC_STS_POS)));
	zassert_false(dwc2_desc_done_ok(USB_DWC2_DMA_DESC_BS_DMA_BUSY << USB_DWC2_DMA_DESC_BS_POS));
	zassert_false(dwc2_desc_done_ok(USB_DWC2_DMA_DESC_BS_HOST_BUSY
					<< USB_DWC2_DMA_DESC_BS_POS));
	zassert_false(dwc2_desc_done_ok(0U));
	zassert_equal(DWC2_DESC_IDLE_STATUS >> USB_DWC2_DMA_DESC_BS_POS, 3U);
	zassert_true(dwc2_desc_has_setup(done | USB_DWC2_DMA_DESC_SR));
}

ZTEST(udc_dwc2_desc, test_out_got_and_continuation)
{
	const uint32_t done = USB_DWC2_DMA_DESC_BS_DMA_DONE << USB_DWC2_DMA_DESC_BS_POS;

	/* equal to the request, shorter, zero length, more left than asked */
	zassert_true(dwc2_desc_out_ok(512U, done | 0U));
	zassert_equal(dwc2_desc_out_got(512U, done | 0U), 512U);
	zassert_equal(dwc2_desc_out_got(512U, done | 100U), 412U);
	zassert_equal(dwc2_desc_out_got(512U, done | 512U), 0U);
	zassert_false(dwc2_desc_out_ok(512U, done | 600U));

	zassert_true(dwc2_desc_out_continues(512U, 512U, 512U));
	zassert_false(dwc2_desc_out_continues(512U, 511U, 512U));
	zassert_false(dwc2_desc_out_continues(0U, 4096U, 512U));
	zassert_false(dwc2_desc_out_continues(100U, 4096U, 512U));
}

/* ---- EP0 scenarios ---- */

/* The core keeps the list it was given over a bus reset: the same line is armed again */
ZTEST(udc_dwc2_ep0, test_bus_reset_keeps_the_line_of_the_armed_list)
{
	for (uint8_t idx = 0U; idx < 2U; idx++) {
		struct dwc2_ep0_state s = {
			.armed = DWC2_EP0_ARMED_SETUP, .armed_idx = idx, .setup_next = idx,
		};
		uint32_t act = dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);

		zassert_equal(s.armed, DWC2_EP0_ARMED_SETUP);
		zassert_equal(s.armed_idx, idx, "line %u", idx);
		zassert_equal(s.setup_next, idx);
		zassert_not_equal(act & DWC2_EP0_ACT_ARM_SETUP, 0U);
	}
}

ZTEST(udc_dwc2_ep0, test_control_read_with_early_status)
{
	struct dwc2_ep0_state s = {0};
	uint32_t act;

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);
	zassert_equal(s.armed, DWC2_EP0_ARMED_SETUP);

	act = dwc2_ep0_step(&s, DWC2_EP0_EV_SETUP_DONE, 0U);
	zassert_equal(act,
		      DWC2_EP0_ACT_COPY_SETUP | DWC2_EP0_ACT_ARM_SETUP | DWC2_EP0_ACT_CNAK_TRY);
	zassert_not_equal(s.armed_idx, s.done_idx, "the other list is armed");
	zassert_equal(dwc2_ep0_cnak_take(&s, false), 0U, "no CNAK before the SETUP phase is done");

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_SPD, 0U);
	zassert_equal(dwc2_ep0_cnak_take(&s, true), 0U, "pending XferCompl defers");
	zassert_equal(dwc2_ep0_cnak_take(&s, false), DWC2_EP0_CNAK_OUT);

	act = dwc2_ep0_step(&s, DWC2_EP0_EV_IN_START, 0U);
	zassert_equal(act, DWC2_EP0_ACT_CNAK_TRY);
	zassert_equal(dwc2_ep0_cnak_take(&s, false), DWC2_EP0_CNAK_IN);

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_STATUS_DONE, 0U);
	zassert_true(s.status_early);
	act = dwc2_ep0_step(&s, DWC2_EP0_EV_STACK_STATUS_BUF, 0U);
	zassert_true((act & DWC2_EP0_ACT_FINISH_OUT) != 0U);
	zassert_false(s.status_early);
}

ZTEST(udc_dwc2_ep0, test_control_write_to_the_end)
{
	struct dwc2_ep0_state s = {0};
	uint32_t act;

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);
	act = dwc2_ep0_step(&s, DWC2_EP0_EV_SETUP_DONE, DWC2_EP0_ARG_WRITE_DATA);
	zassert_equal(act, DWC2_EP0_ACT_COPY_SETUP);
	zassert_true(s.data_wait);
	zassert_equal(s.armed, DWC2_EP0_ARMED_NONE);

	/* a buffer of the old transfer while the new SETUP waits for the thread */
	zassert_equal(dwc2_ep0_step(&s, DWC2_EP0_EV_STACK_DATA_BUF, DWC2_EP0_ARG_STALE), 0U);

	act = dwc2_ep0_step(&s, DWC2_EP0_EV_STACK_DATA_BUF, 0U);
	zassert_equal(act, DWC2_EP0_ACT_ARM_DATA | DWC2_EP0_ACT_CNAK_TRY);

	act = dwc2_ep0_step(&s, DWC2_EP0_EV_DATA_DONE,
			    DWC2_EP0_ARG_BUF_WAITS | DWC2_EP0_ARG_FULL | DWC2_EP0_ARG_ROOM);
	zassert_equal(act, DWC2_EP0_ACT_COPY_DATA | DWC2_EP0_ACT_ARM_DATA | DWC2_EP0_ACT_CNAK_TRY);

	act = dwc2_ep0_step(&s, DWC2_EP0_EV_DATA_DONE, DWC2_EP0_ARG_BUF_WAITS);
	zassert_equal(act, DWC2_EP0_ACT_COPY_DATA | DWC2_EP0_ACT_ARM_SETUP | DWC2_EP0_ACT_CNAK_TRY |
			   DWC2_EP0_ACT_FINISH_OUT);
}

ZTEST(udc_dwc2_ep0, test_refused_write_listens_again)
{
	struct dwc2_ep0_state s = {0};
	uint32_t act;

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);
	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_SETUP_DONE, DWC2_EP0_ARG_WRITE_DATA);
	act = dwc2_ep0_step(&s, DWC2_EP0_EV_ABORT, 0U);
	zassert_equal(act, DWC2_EP0_ACT_ARM_SETUP | DWC2_EP0_ACT_CNAK_TRY);
	zassert_false(s.data_wait);
}

ZTEST(udc_dwc2_ep0, test_setup_cuts_the_data_stage)
{
	struct dwc2_ep0_state s = {0};
	uint8_t idx;
	uint32_t act;

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);
	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_SETUP_DONE, DWC2_EP0_ARG_WRITE_DATA);
	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_STACK_DATA_BUF, 0U);
	idx = s.armed_idx;

	/* SR on the data list: the SETUP is in the bounce line of that list */
	act = dwc2_ep0_step(&s, DWC2_EP0_EV_SETUP_DONE, 0U);
	zassert_equal(s.done_idx, idx);
	zassert_true((act & DWC2_EP0_ACT_COPY_SETUP) != 0U);
	zassert_true((act & DWC2_EP0_ACT_ARM_SETUP) != 0U);
	zassert_false(s.orphan);
}

ZTEST(udc_dwc2_ep0, test_orphan_data_is_dropped)
{
	struct dwc2_ep0_state s = {0};
	uint32_t act;

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);
	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_SETUP_DONE, DWC2_EP0_ARG_WRITE_DATA);
	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_STACK_DATA_BUF, 0U);

	zassert_equal(dwc2_ep0_step(&s, DWC2_EP0_EV_ABORT, 0U), 0U,
		      "the enabled list is left alone");
	zassert_true(s.orphan);

	act = dwc2_ep0_step(&s, DWC2_EP0_EV_DATA_DONE, DWC2_EP0_ARG_BUF_WAITS | DWC2_EP0_ARG_FULL);
	zassert_equal(act, DWC2_EP0_ACT_ARM_SETUP | DWC2_EP0_ACT_CNAK_TRY);
}

ZTEST(udc_dwc2_ep0, test_stale_stack_events_change_nothing)
{
	struct dwc2_ep0_state s = {0};
	struct dwc2_ep0_state before;
	static const enum dwc2_ep0_event ev[] = {
		DWC2_EP0_EV_STACK_DATA_BUF, DWC2_EP0_EV_STACK_STATUS_BUF, DWC2_EP0_EV_ABORT,
		DWC2_EP0_EV_IN_START,
	};

	(void)dwc2_ep0_step(&s, DWC2_EP0_EV_RESET, 0U);
	before = s;
	for (size_t i = 0; i < ARRAY_SIZE(ev); i++) {
		zassert_equal(dwc2_ep0_step(&s, ev[i], DWC2_EP0_ARG_STALE), 0U);
		zassert_equal(memcmp(&s, &before, sizeof(s)), 0);
	}
}

/* ---- exhaustive exploration of the EP0 machine ---- */

/* WRITE_DATA, BUF_WAITS, FULL, ROOM; STALE follows setup_new */
#define ARG_COMBOS	16U

struct node {
	struct dwc2_ep0_state s;
	bool setup_new;
};

static struct node queue[4096];
static bool seen[4096];
static unsigned int queue_tail;

static unsigned int encode(const struct node *n)
{
	return (unsigned int)n->s.armed | ((unsigned int)n->s.armed_idx << 2) |
	       ((unsigned int)n->s.done_idx << 3) | ((unsigned int)n->s.setup_next << 4) |
	       ((unsigned int)n->s.cnak_want << 5) | ((unsigned int)n->s.spd << 7) |
	       ((unsigned int)n->s.data_wait << 8) | ((unsigned int)n->s.orphan << 9) |
	       ((unsigned int)n->s.status_early << 10) | ((unsigned int)n->setup_new << 11);
}

static void push(const struct node *n)
{
	unsigned int code = encode(n);

	if (!seen[code]) {
		seen[code] = true;
		queue[queue_tail++] = *n;
	}
}

/* State invariants. Returns the bits that are violated. */
static uint32_t check_state(const struct dwc2_ep0_state *s)
{
	uint32_t bad = 0U;

	if (s->armed != DWC2_EP0_ARMED_NONE && s->data_wait) {
		bad |= BIT(0);	/* a list is armed while waiting for the data buffer */
	}
	if (s->armed == DWC2_EP0_ARMED_NONE && !s->data_wait) {
		bad |= BIT(1);	/* nothing listens for SETUP and nothing is waited for */
	}
	if (s->orphan && s->armed != DWC2_EP0_ARMED_DATA) {
		bad |= BIT(2);
	}
	if (s->armed != DWC2_EP0_ARMED_NONE && s->armed_idx != s->setup_next) {
		bad |= BIT(3);
	}
	if ((s->cnak_want & DWC2_EP0_CNAK_OUT) != 0U && s->armed == DWC2_EP0_ARMED_NONE) {
		bad |= BIT(4);	/* an OUT CNAK is owed for a list that is not armed */
	}
	if (s->armed > DWC2_EP0_ARMED_DATA || s->armed_idx > 1U || s->setup_next > 1U ||
	    s->done_idx > 1U) {
		bad |= BIT(5);
	}

	return bad;
}

static bool is_completion(enum dwc2_ep0_event ev)
{
	return ev == DWC2_EP0_EV_SETUP_DONE || ev == DWC2_EP0_EV_STATUS_DONE ||
	       ev == DWC2_EP0_EV_DATA_DONE || ev == DWC2_EP0_EV_LIST_ERROR ||
	       ev == DWC2_EP0_EV_RESET;
}

/* Transition invariants. Returns the bits that are violated. */
static uint32_t check_step(const struct dwc2_ep0_state *pre, enum dwc2_ep0_event ev, uint32_t arg,
			   const struct dwc2_ep0_state *post, uint32_t act)
{
	const uint32_t arm = DWC2_EP0_ACT_ARM_SETUP | DWC2_EP0_ACT_ARM_DATA;
	const uint32_t fin = DWC2_EP0_ACT_FINISH_OUT | DWC2_EP0_ACT_FINISH_ERR;
	const bool buf_waits = (arg & DWC2_EP0_ARG_BUF_WAITS) != 0U;
	uint32_t bad = 0U;

	if ((act & arm) == arm) {
		bad |= BIT(0);	/* two lists armed in one step */
	}
	if ((act & arm) != 0U && !is_completion(ev) && pre->armed != DWC2_EP0_ARMED_NONE) {
		bad |= BIT(1);	/* an enabled list would be re-pointed */
	}
	if ((act & DWC2_EP0_ACT_ARM_DATA) != 0U && ev != DWC2_EP0_EV_DATA_DONE &&
	    !(ev == DWC2_EP0_EV_STACK_DATA_BUF && pre->data_wait)) {
		bad |= BIT(2);	/* data list without a data buffer that is waited for */
	}
	if ((act & DWC2_EP0_ACT_COPY_SETUP) != 0U && ev != DWC2_EP0_EV_SETUP_DONE) {
		bad |= BIT(3);
	}
	if ((arg & DWC2_EP0_ARG_STALE) != 0U && dwc2_ep0_event_is_stack(ev) &&
	    (act != 0U || memcmp(pre, post, sizeof(*pre)) != 0)) {
		bad |= BIT(4);	/* a stale stack event changed something */
	}
	if ((act & fin) != 0U &&
	    !(buf_waits && (ev == DWC2_EP0_EV_DATA_DONE || ev == DWC2_EP0_EV_STATUS_DONE ||
			    ev == DWC2_EP0_EV_LIST_ERROR)) &&
	    !(ev == DWC2_EP0_EV_STACK_STATUS_BUF && pre->status_early)) {
		bad |= BIT(5);	/* a buffer is finished that nobody queued */
	}
	if (ev == DWC2_EP0_EV_RESET && post->setup_next != pre->setup_next) {
		bad |= BIT(8);	/* the core still owns the line of the armed list */
	}
	if (((act & DWC2_EP0_ACT_ARM_SETUP) != 0U && post->armed != DWC2_EP0_ARMED_SETUP) ||
	    ((act & DWC2_EP0_ACT_ARM_DATA) != 0U && post->armed != DWC2_EP0_ARMED_DATA) ||
	    ((act & arm) == 0U && post->armed != DWC2_EP0_ARMED_NONE &&
	     (post->armed != pre->armed || post->armed_idx != pre->armed_idx))) {
		bad |= BIT(7);	/* a list is armed without its ARM action, or the other way round */
	}
	if (ev == DWC2_EP0_EV_SETUP_DONE &&
	    ((post->cnak_want & DWC2_EP0_CNAK_IN) != 0U || post->spd || post->status_early ||
	     post->orphan)) {
		bad |= BIT(6);	/* the old transfer leaks into the new one */
	}
	if (pre->orphan && ev == DWC2_EP0_EV_DATA_DONE && (act & DWC2_EP0_ACT_COPY_DATA) != 0U) {
		bad |= BIT(9);	/* bytes copied for a request that was given up */
	}
	if ((act & DWC2_EP0_ACT_COPY_DATA) != 0U && (ev != DWC2_EP0_EV_DATA_DONE || !buf_waits)) {
		bad |= BIT(10);
	}
	if (ev == DWC2_EP0_EV_SETUP_DONE && (act & DWC2_EP0_ACT_COPY_SETUP) == 0U) {
		bad |= BIT(11);	/* a received SETUP packet is lost */
	}
	if (ev == DWC2_EP0_EV_DATA_DONE && buf_waits && !pre->orphan &&
	    ((act & DWC2_EP0_ACT_COPY_DATA) == 0U ||
	     ((act & DWC2_EP0_ACT_ARM_DATA) != 0U) == ((act & DWC2_EP0_ACT_FINISH_OUT) != 0U))) {
		bad |= BIT(12);	/* data not copied, or the buffer neither continues nor ends */
	}
	if (ev == DWC2_EP0_EV_STATUS_DONE && (act & DWC2_EP0_ACT_FINISH_OUT) == 0U &&
	    !post->status_early) {
		bad |= BIT(13);	/* the status stage is neither finished nor remembered */
	}
	if (ev == DWC2_EP0_EV_LIST_ERROR && pre->armed == DWC2_EP0_ARMED_DATA && buf_waits &&
	    (act & DWC2_EP0_ACT_FINISH_ERR) == 0U) {
		bad |= BIT(14);	/* the waiting data buffer hangs */
	}
	if (ev == DWC2_EP0_EV_LIST_ERROR && post->armed_idx != pre->armed_idx) {
		bad |= BIT(15);	/* the failed list is armed again on the same line */
	}

	return bad;
}

/*
 * LIST_ERROR is only sent while a list is armed. A BNA interrupt with no list armed
 * (waiting for the data buffer) does nothing in the driver and never reaches the step function.
 */
static bool event_allowed(const struct dwc2_ep0_state *s, enum dwc2_ep0_event ev)
{
	switch (ev) {
	case DWC2_EP0_EV_SETUP_DONE:
	case DWC2_EP0_EV_LIST_ERROR:
		return s->armed != DWC2_EP0_ARMED_NONE;
	case DWC2_EP0_EV_STATUS_DONE:
		return s->armed == DWC2_EP0_ARMED_SETUP;
	case DWC2_EP0_EV_DATA_DONE:
		return s->armed == DWC2_EP0_ARMED_DATA;
	default:
		return true;
	}
}

static void visit(const struct node *pre)
{
	struct node taken = *pre;

	if (pre->setup_new) {
		/* the thread takes the SETUP */
		taken.setup_new = false;
		push(&taken);
	}

	for (int ev = 0; ev < DWC2_EP0_EV_COUNT; ev++) {
		if (!event_allowed(&pre->s, ev)) {
			continue;
		}

		for (uint32_t arg = 0U; arg < ARG_COMBOS; arg++) {
			uint32_t full = arg | (pre->setup_new ? DWC2_EP0_ARG_STALE : 0U);
			struct node post = *pre;
			uint32_t act = dwc2_ep0_step(&post.s, ev, full);
			uint32_t bad = check_step(&pre->s, ev, full, &post.s, act) |
				       (check_state(&post.s) << 16);

			zassert_equal(bad, 0U, "event %d arg 0x%x state code %u", ev, full,
				      encode(pre));

			if ((act & DWC2_EP0_ACT_COPY_SETUP) != 0U) {
				post.setup_new = true;
			}
			push(&post);

			if ((act & DWC2_EP0_ACT_CNAK_TRY) != 0U) {
				(void)dwc2_ep0_cnak_take(&post.s, false);
				zassert_equal(check_state(&post.s), 0U);
				push(&post);
			}
		}
	}
}

ZTEST(udc_dwc2_ep0, test_stall_waits_for_no_newer_setup)
{
	zassert_false(dwc2_ep0_stall_stale(false, false, false), "nothing seen");
	zassert_true(dwc2_ep0_stall_stale(true, false, false), "SETUP not taken");
	zassert_true(dwc2_ep0_stall_stale(false, true, false), "SETUP cached");
	zassert_true(dwc2_ep0_stall_stale(false, false, true),
		     "a list written back with a SETUP, its completion may not be raised yet");
	/* A data list or a status stage OUT has no SR bit: it does not suppress a STALL, and
	 * neither does the setup phase done of the request that is refused (no argument).
	 */
}

ZTEST(udc_dwc2_desc, test_written_back_list)
{
	zassert_false(dwc2_desc_written_back(dwc2_desc_out_status(64U)), "published list");
	zassert_false(dwc2_desc_written_back(dwc2_desc_in_status(8U, 64U)), "published list");
	zassert_true(dwc2_desc_written_back(USB_DWC2_DMA_DESC_BS_DMA_BUSY <<
					    USB_DWC2_DMA_DESC_BS_POS), "core works on it");
	zassert_true(dwc2_desc_written_back(USB_DWC2_DMA_DESC_BS_DMA_DONE <<
					    USB_DWC2_DMA_DESC_BS_POS), "core is done");
	zassert_true(dwc2_desc_written_back(DWC2_DESC_IDLE_STATUS), "not ours to run");
	zassert_false(dwc2_desc_has_setup(dwc2_desc_out_status(64U)),
		      "a published list has no SR bit");
}

ZTEST(udc_dwc2_ep0, test_every_reachable_state_keeps_the_invariants)
{
	struct node start = { 0 };
	unsigned int head = 0U;

	memset(seen, 0, sizeof(seen));
	queue_tail = 0U;
	(void)dwc2_ep0_step(&start.s, DWC2_EP0_EV_RESET, 0U);
	push(&start);

	while (head < queue_tail) {
		struct node pre = queue[head++];

		zassert_equal(check_state(&pre.s), 0U, "state code %u", encode(&pre));
		visit(&pre);
	}

	zassert_true(queue_tail > 20U, "explored %u states", queue_tail);
}

/* The checkers must not be vacuous: each hand made violation is caught. */
ZTEST(udc_dwc2_ep0, test_checker_catches_corrupt_states)
{
	struct dwc2_ep0_state a = { .armed = DWC2_EP0_ARMED_SETUP, .data_wait = true };
	struct dwc2_ep0_state b = { .armed = DWC2_EP0_ARMED_NONE };
	struct dwc2_ep0_state c = { .orphan = true, .armed = DWC2_EP0_ARMED_SETUP };
	struct dwc2_ep0_state d = {
		.armed = DWC2_EP0_ARMED_SETUP, .armed_idx = 1, .setup_next = 0
	};
	struct dwc2_ep0_state e = { .data_wait = true, .cnak_want = DWC2_EP0_CNAK_OUT };

	zassert_equal(check_state(&a), BIT(0));
	zassert_equal(check_state(&b), BIT(1));
	zassert_equal(check_state(&c), BIT(2));
	zassert_equal(check_state(&d), BIT(3));
	zassert_equal(check_state(&e), BIT(4));
}

ZTEST(udc_dwc2_ep0, test_checker_catches_corrupt_steps)
{
	struct dwc2_ep0_state pre = { .armed = DWC2_EP0_ARMED_SETUP };
	struct dwc2_ep0_state post = pre;
	struct dwc2_ep0_state orphan = { .armed = DWC2_EP0_ARMED_DATA, .orphan = true };

	/* arming over a running list on a stack event */
	zassert_equal(check_step(&pre, DWC2_EP0_EV_STACK_STATUS_BUF, 0U, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(1));
	/* two lists in one step */
	zassert_equal(check_step(&pre, DWC2_EP0_EV_SETUP_DONE, 0U, &post,
				     DWC2_EP0_ACT_ARM_SETUP | DWC2_EP0_ACT_ARM_DATA),
			BIT(0) | BIT(2) | BIT(7) | BIT(11));
	/* a stale event that changes state */
	post.cnak_want = DWC2_EP0_CNAK_IN;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_ABORT, DWC2_EP0_ARG_STALE, &post, 0U), BIT(4));
	post = pre;
	/* a buffer finished that nobody queued */
	zassert_equal(check_step(&pre, DWC2_EP0_EV_STATUS_DONE, 0U, &post,
				     DWC2_EP0_ACT_FINISH_OUT), BIT(5));
	/* bytes copied for an orphan */
	post = orphan;
	zassert_equal(check_step(&orphan, DWC2_EP0_EV_DATA_DONE, DWC2_EP0_ARG_BUF_WAITS, &post,
				     DWC2_EP0_ACT_COPY_DATA), BIT(9));
	/* a data list without a waited-for data buffer */
	post = pre;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_STACK_DATA_BUF, 0U, &post,
				     DWC2_EP0_ACT_ARM_DATA), BIT(1) | BIT(2) | BIT(7));
	/* a SETUP packet that is not copied */
	post = pre;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_SETUP_DONE, 0U, &post, 0U), BIT(11));
	/* data neither copied nor finished or armed again */
	post = pre;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_DATA_DONE, DWC2_EP0_ARG_BUF_WAITS, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(12));
	/* a status stage that is lost */
	zassert_equal(check_step(&pre, DWC2_EP0_EV_STATUS_DONE, DWC2_EP0_ARG_BUF_WAITS, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(13));
	/* a failed data list whose waiting buffer is not finished */
	pre.armed = DWC2_EP0_ARMED_DATA;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_LIST_ERROR, DWC2_EP0_ARG_BUF_WAITS, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(14));
	/* a failed list armed on the other line */
	pre.armed = DWC2_EP0_ARMED_SETUP;
	post.armed_idx = 1U;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_LIST_ERROR, 0U, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(15));
	post = pre;
	/* a bus reset that moves the line the core may still own */
	pre.setup_next = 1U;
	post = pre;
	post.setup_next = 0U;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_RESET, 0U, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(8));
	/* a list that is armed without the action that writes it */
	pre = (struct dwc2_ep0_state){ .data_wait = true };
	post = (struct dwc2_ep0_state){ .armed = DWC2_EP0_ARMED_SETUP };
	zassert_equal(check_step(&pre, DWC2_EP0_EV_ABORT, 0U, &post, 0U), BIT(7));
	/* an action for a list kind that is not armed */
	post.armed = DWC2_EP0_ARMED_DATA;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_ABORT, 0U, &post,
				     DWC2_EP0_ACT_ARM_SETUP), BIT(7));
	pre = (struct dwc2_ep0_state){ .armed = DWC2_EP0_ARMED_SETUP };
	/* the old IN CNAK survives a new SETUP */
	post = pre;
	post.cnak_want = DWC2_EP0_CNAK_IN;
	zassert_equal(check_step(&pre, DWC2_EP0_EV_SETUP_DONE, 0U, &post,
				     DWC2_EP0_ACT_COPY_SETUP), BIT(6));
}
