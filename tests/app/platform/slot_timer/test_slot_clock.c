/* SPDX-License-Identifier: Apache-2.0 */
#include "platform/slot_clock.h"
#include "platform/slot_timer.h"
#include "replay.h"

#include <zephyr/ztest.h>

static void compare_with_replay(struct slot_clock initial, uint32_t now)
{
	struct slot_clock clock = initial;
	struct slot_clock expected = initial;
	const uint32_t count = replay_slot_clock(&expected, now);
	zassert_equal(slot_clock_advance(&clock, now), count,
		      "period=%u origin=%u slot=%u shift=%d guard=%u now=%u", clock.period_us,
		      initial.origin_us, initial.slot, initial.shift_us, initial.guard_us, now);
	zassert_equal(clock.origin_us, expected.origin_us);
	zassert_equal(clock.published_origin_us, expected.published_origin_us);
	zassert_equal(clock.frame, expected.frame);
	zassert_equal(clock.slot, expected.slot);
	zassert_equal(clock.shift_us, expected.shift_us);
	zassert_equal(clock.guard_us, expected.guard_us);
	zassert_equal(slot_clock_advance(&clock, now), 0U);
}

ZTEST(slot_clock, test_batched_clock_matches_boundary_replay)
{
	const uint32_t periods[] = {2U, 3U, 101U, 3600U, 20001U};
	const uint32_t gaps[] = {0U, 1U, 2U, 127U, 8192U};

	const struct {
		uint32_t origin;
		int32_t shift_direction;
		uint32_t guard;
	} cases[] = {
		{0U, 0, 0U},
		{0x80000000U, -1, 0U},
		{0x80000000U, 1, 0U},
		{UINT32_MAX - 1U, 0, 0U},
		{UINT32_MAX - 1U, -1, 12000U},
		{UINT32_MAX - 1U, 0, 12000U},
		{UINT32_MAX - 1U, 1, 12000U},
	};

	for (size_t p = 0; p < ARRAY_SIZE(periods); p++) {
		const uint32_t period = periods[p];
		const int32_t half = period / 2U;
		const int32_t offsets[] = {-1, 0, 1, half - 1, half, (int32_t)period - 1};
		for (uint8_t slot = 0; slot < ZLRS_SLOT_COUNT; slot++) {
			for (size_t c = 0; c < ARRAY_SIZE(cases); c++) {
				const struct slot_clock clock = {
					.period_us = period,
					.origin_us = cases[c].origin,
					.frame = UINT32_MAX - 1U,
					.published_origin_us = cases[c].origin - period,
					.slot = slot,
					.shift_us =
						(int32_t)(period / 16U) * cases[c].shift_direction,
					.guard_us = cases[c].guard,
				};
				for (size_t g = 0; g < ARRAY_SIZE(gaps); g++) {
					for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
						const uint32_t now = clock.origin_us +
								     gaps[g] * period +
								     half * slot + offsets[i];
						compare_with_replay(clock, now);
					}
				}
			}
		}
	}
}

ZTEST(slot_clock, test_largest_unambiguous_delay_wraps_origin_and_frame)
{
	const uint32_t origin = UINT32_MAX - 1U;
	struct slot_clock clock = {.period_us = 2U, .origin_us = origin, .frame = UINT32_MAX};
	const uint32_t now = origin + INT32_MAX;
	zassert_equal(slot_clock_advance(&clock, now), (uint32_t)INT32_MAX + 1U);
	zassert_equal(clock.frame, (uint32_t)INT32_MAX / 2U);
	zassert_equal(clock.published_origin_us, now - 1U);
	zassert_equal(slot_clock_deadline(&clock), now + 1U);
	zassert_equal(slot_clock_advance(&clock, now), 0U);
}

ZTEST(slot_clock, test_launch_requires_a_forward_deadline_and_enough_lead)
{
	const uint32_t starts[] = {0U, 1000U, 0x80000000U, UINT32_MAX - 15U, UINT32_MAX};
	const uint32_t leads[] = {0U, 1U, 25U, INT32_MAX, (uint32_t)INT32_MAX + 1U, UINT32_MAX};
	for (size_t i = 0; i < ARRAY_SIZE(starts); i++) {
		for (size_t j = 0; j < ARRAY_SIZE(leads); j++) {
			const uint32_t lead = leads[j];
			const int64_t offsets[] = {
				INT32_MIN,        -1, 0, 1, INT32_MAX, (int64_t)lead - 1, lead,
				(int64_t)lead + 1};
			for (size_t k = 0; k < ARRAY_SIZE(offsets); k++) {
				const int64_t offset = offsets[k];
				if (offset > INT32_MAX) {
					continue;
				}
				zassert_equal(zlrs_slot_timer_launch_ready(
						      starts[i], starts[i] + offset, lead),
					      lead != 0U && offset >= lead,
					      "start=%u offset=%lld lead=%u", starts[i],
					      (long long)offset, lead);
			}
		}
	}
}

ZTEST_SUITE(slot_clock, NULL, NULL, NULL, NULL, NULL);
