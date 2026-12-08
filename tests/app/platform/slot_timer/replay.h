/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "platform/slot_clock.h"

/* Pre-batching implementation, kept as an independent oracle and benchmark baseline. */
static inline uint32_t replay_slot_clock(struct slot_clock *clock, uint32_t now_us)
{
	uint32_t boundaries = 0U;
	uint32_t next_us =
		clock->origin_us + (uint64_t)clock->period_us * clock->slot / ZLRS_SLOT_COUNT;
	while ((int32_t)(now_us - next_us) >= 0) {
		if (clock->slot == 0U) {
			clock->published_origin_us = clock->origin_us;
			clock->frame++;
		}
		if (++clock->slot == ZLRS_SLOT_COUNT) {
			clock->slot = 0U;
			clock->origin_us +=
				clock->period_us + (uint32_t)clock->shift_us + clock->guard_us;
			clock->shift_us = 0;
			clock->guard_us = 0U;
		}
		next_us = clock->origin_us +
			  (uint64_t)clock->period_us * clock->slot / ZLRS_SLOT_COUNT;
		boundaries++;
	}
	return boundaries;
}
