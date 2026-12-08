/* SPDX-License-Identifier: Apache-2.0 */
#include <zephyr/ztest.h>
#include <initializer_list>
#include <cstdint>
#include <cstdio>

#include "platform/lr2021.h"
#include "platform/slot_timer.h"
#include <string.h>

ZTEST(RadioHelpers, test_PeriodicSyncAcquisition)
{
	const struct {
		uint32_t cadence_us;
		uint16_t sync_frames;
		uint32_t window_us;
	} bands[] = {{11092U, 450U, 4000U}, {48134U, 103U, 20000U}, {22184U, 225U, 9000U}};

	for (size_t band = 0U; band < sizeof(bands) / sizeof(bands[0]); band++) {
		const uint32_t cadence = bands[band].cadence_us;
		const uint32_t receiver_period =
			cadence + zlrs_slot_timer_scan_step_us(cadence, bands[band].sync_frames);
		const uint32_t sync_us = cadence * bands[band].sync_frames;

		/* Try every initial clock offset: a quiet connected Leader only sends periodic
		 * SYNC. The searching Follower must hear one within three such opportunities. */
		for (uint32_t phase = 0U; phase < cadence; phase++) {
			bool heard = false;

			for (uint32_t attempt = 1U; attempt <= 3U; attempt++) {
				const uint32_t offset =
					(attempt * sync_us + phase) % receiver_period;

				heard |= offset < bands[band].window_us;
			}
			if (!heard) {
				printf("SYNC acquisition failed: cadence=%u phase=%u\n", cadence,
				       phase);
				zexpect_true(heard);
				break;
			}
		}
	}
}

ZTEST(RadioHelpers, test_TransmitDeadlineReservesWholePacketAcrossTimerWrap)
{
	const uint32_t targets[] = {0U, 1234U, UINT32_MAX - 15U, UINT32_MAX};
	const uint32_t airtimes[] = {0U, 100U, 1100U, 40000U, INT32_MAX, UINT32_MAX};
	for (uint32_t target : targets) {
		for (uint32_t airtime : airtimes) {
			const uint64_t required = (uint64_t)airtime + ZLRS_LR2021_TX_COMMAND_US +
						  ZLRS_LR2021_STARTUP_US;
			const uint32_t cap = ZLRS_LR2021_TX_MAX_LATE_US;
			const uint32_t durations[] = {0U, INT32_MAX, 0x80000000U, UINT32_MAX,
				(uint32_t)(required - 1U), (uint32_t)required, (uint32_t)(required + 1U),
				(uint32_t)(required + cap - 1U), (uint32_t)(required + cap),
				(uint32_t)(required + cap + 1U)};
			for (uint32_t duration : durations) {
				const bool fits = duration <= INT32_MAX && duration >= required;
				uint32_t latest = target - 1U;
				zassert_equal(zlrs_lr2021_tx_deadline(target, target + duration,
								    airtime, &latest), fits);
				if (fits) {
					const uint32_t late = latest - target;
					zexpect_true(late <= cap);
					zexpect_true(late + required <= duration);
					zexpect_true(late == cap || late + required == duration);
				} else {
					zexpect_equal(latest, target - 1U);
				}
			}
		}
	}
}

ZTEST(RadioHelpers, test_TemperatureConversions)
{
	/* ADC unit values are signed 13-bit Q8.5, including below-zero temperatures. */
	zexpect_equal(zlrs_lr2021_temperature_centi_c(0U), 0);
	zexpect_equal(zlrs_lr2021_temperature_centi_c(1U), 3);
	zexpect_equal(zlrs_lr2021_temperature_centi_c(800U), 2500);
	zexpect_equal(zlrs_lr2021_temperature_centi_c(0x1FFFU), -3);
	zexpect_equal(zlrs_lr2021_temperature_centi_c(0x1FE0U), -100);
	zexpect_equal(zlrs_lr2021_temperature_centi_c(0x0FFFU), 12796);
	zexpect_equal(zlrs_lr2021_temperature_centi_c(0x1000U), -12800);
}

ZTEST_SUITE(RadioHelpers, NULL, NULL, NULL, NULL, NULL);
