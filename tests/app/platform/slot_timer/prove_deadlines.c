/* SPDX-License-Identifier: Apache-2.0 */
#include "band.h"
#include "platform/lr2021.h"
#include "platform/slot_clock.h"
#include "platform/slot_timer.h"

#include <assert.h>

uint32_t nondet_u32(void);
int32_t nondet_i32(void);

void prove_launch_ready(void)
{
	const uint32_t now = nondet_u32();
	const uint32_t lead = nondet_u32();
	const int32_t offset = nondet_i32();
	const uint32_t target = (uint32_t)((int64_t)now + offset);
	assert(zlrs_slot_timer_launch_ready(now, target, lead) ==
	       (lead != 0U && (int64_t)offset >= lead));
}

void prove_packet_deadline(void)
{
	const uint32_t target = nondet_u32();
	const uint32_t airtime = nondet_u32();
	const int32_t duration = nondet_i32();
	const uint64_t required =
		(uint64_t)airtime + ZLRS_LR2021_TX_COMMAND_US + ZLRS_LR2021_STARTUP_US;
	uint32_t latest = target - 1U;
	const bool fits = zlrs_lr2021_tx_deadline(target, (uint32_t)((int64_t)target + duration),
						  airtime, &latest);
	assert(fits == (duration >= 0 && (uint32_t)duration >= required));
	if (fits) {
		const uint32_t late = latest - target;
		assert(late <= ZLRS_LR2021_TX_MAX_LATE_US);
		assert(late + required <= (uint32_t)duration);
		assert(late == ZLRS_LR2021_TX_MAX_LATE_US || late + required == (uint32_t)duration);
	} else {
		assert(latest == target - 1U);
	}
}

void prove_band_deadline(void)
{
	const uint32_t target = nondet_u32();
	const int32_t offset = nondet_i32();
	const uint32_t frame = (uint32_t)((int64_t)target - 1 + offset);
	assert(zlrs_band_switch_due(frame, target) == (target != 0U && offset >= 0));
}

/* The minimum period produces the largest possible boundary count. */
void prove_minimum_period_clock(void)
{
	const uint32_t period = ZLRS_SLOT_COUNT;
	const uint32_t origin = nondet_u32();
	const uint32_t frame = nondet_u32();
	const uint32_t previous_origin = nondet_u32();
	const int32_t elapsed = nondet_i32();
	struct slot_clock clock = {
		.period_us = period,
		.origin_us = origin,
		.frame = frame,
		.published_origin_us = previous_origin,
	};
	const uint32_t now = (uint32_t)((int64_t)origin + elapsed);
	const uint32_t count = slot_clock_advance(&clock, now);
	if (elapsed < 0) {
		assert(count == 0);
		assert(clock.origin_us == origin);
		assert(clock.frame == frame);
		assert(clock.published_origin_us == previous_origin);
		assert(clock.slot == ZLRS_SLOT_DATA_A);
	} else {
		const uint32_t complete = (uint32_t)elapsed / period;
		const bool second_due = (uint32_t)elapsed % period >= period / 2U;
		assert(count == 2U * complete + 1U + second_due);
		assert(clock.published_origin_us == origin + complete * period);
		assert(clock.frame == frame + complete + 1U);
		assert(clock.origin_us == clock.published_origin_us + (second_due ? period : 0U));
		assert(clock.slot == (second_due ? ZLRS_SLOT_DATA_A : ZLRS_SLOT_DATA_B));
		const uint32_t until_next = slot_clock_deadline(&clock) - now;
		assert(until_next > 0U && until_next <= period);
	}
	assert(clock.shift_us == 0);
	assert(clock.guard_us == 0);
}
