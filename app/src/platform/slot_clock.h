/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include "proto/limits.h"

#include <stdint.h>

struct slot_clock {
	uint32_t period_us;
	uint32_t origin_us;
	uint32_t frame;
	uint32_t published_origin_us;
	uint8_t slot;
	int32_t shift_us;
	uint32_t guard_us;
};

static inline uint32_t slot_clock_deadline(const struct slot_clock *clock)
{
	return clock->origin_us +
	       (clock->slot == ZLRS_SLOT_DATA_A ? 0U : clock->period_us / ZLRS_SLOT_COUNT);
}

static inline uint32_t slot_clock_next_origin(const struct slot_clock *clock)
{
	return clock->slot == ZLRS_SLOT_DATA_A
		       ? clock->origin_us
		       : clock->origin_us + clock->period_us + (uint32_t)clock->shift_us +
				 clock->guard_us;
}

/* Slot A is due. Any pending correction belongs to a slot B that is still in the future. */
static inline uint32_t slot_clock_advance_regular(struct slot_clock *clock, uint32_t late_us)
{
	const uint32_t period = clock->period_us;
	uint32_t frames = 0U;
	if (late_us >= period) {
		frames = late_us / period;
		const uint32_t skipped_us = frames * period;
		clock->origin_us += skipped_us;
		late_us -= skipped_us;
	}
	clock->published_origin_us = clock->origin_us;
	clock->frame += frames + 1U;
	if (late_us >= period / ZLRS_SLOT_COUNT) {
		clock->origin_us += period;
		clock->slot = ZLRS_SLOT_DATA_A;
		return (frames + 1U) * ZLRS_SLOT_COUNT;
	}
	clock->slot = ZLRS_SLOT_DATA_B;
	return frames * ZLRS_SLOT_COUNT + 1U;
}

static inline uint32_t slot_clock_advance(struct slot_clock *clock, uint32_t now_us)
{
	uint32_t late_us = now_us - slot_clock_deadline(clock);
	if (late_us > INT32_MAX) {
		return 0U;
	}

	uint32_t boundaries = 1U;
	if (clock->slot == ZLRS_SLOT_DATA_A) {
		if (late_us < clock->period_us / ZLRS_SLOT_COUNT ||
		    (clock->shift_us == 0 && clock->guard_us == 0U)) {
			return slot_clock_advance_regular(clock, late_us);
		}
		clock->published_origin_us = clock->origin_us;
		clock->frame++;
		boundaries++;
	}

	/* Consume the first due slot B and apply the one-time correction. */
	clock->origin_us += clock->period_us + (uint32_t)clock->shift_us + clock->guard_us;
	clock->slot = ZLRS_SLOT_DATA_A;
	clock->shift_us = 0;
	clock->guard_us = 0U;
	late_us = now_us - clock->origin_us;
	if (late_us <= INT32_MAX) {
		boundaries += slot_clock_advance_regular(clock, late_us);
	}
	return boundaries;
}
