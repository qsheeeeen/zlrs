/* SPDX-License-Identifier: Apache-2.0 */

#include <stdalign.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/irq.h>
#include <zephyr/ztest.h>

#include "platform/sha256.h"
#include "platform/slot_timer.h"

static K_SEM_DEFINE(owner_wake, 0, 1);

ZTEST(slot_timer, test_scan_delay)
{
	zassert_equal(zlrs_slot_timer_scan_delay_ms(14580U, 255U, false), 300U);
	zassert_equal(zlrs_slot_timer_scan_delay_ms(14580U, 255U, true), 7451U);
	zassert_equal(zlrs_slot_timer_scan_delay_ms(11092U, 300U, true), 6667U);
	zassert_equal(zlrs_slot_timer_scan_delay_ms(100000U, 5U, true), 1100U);
	zassert_equal(zlrs_slot_timer_scan_delay_ms(1000U, 5U, true), 300U);
	zassert_equal(zlrs_slot_timer_scan_delay_ms(100000U, 0U, true), 300U);
}

ZTEST(slot_timer, test_timer_advances_and_applies_phase_shift)
{
	uint32_t start_us;
	uint32_t frame = 0U;

	zassert_ok(zlrs_slot_timer_init());
	const uint32_t before_us = zlrs_slot_timer_now_us();

	zlrs_slot_timer_start(4000U, 0U, &owner_wake);
	zlrs_slot_timer_shift(5000);
	zlrs_slot_timer_wait_frame(&start_us, &frame);
	zassert_equal(frame, 1U);
	zassert_true((int32_t)(start_us - before_us) > 0);
	zassert_equal(zlrs_slot_timer_next_frame_us() - start_us, 4250U);
	zlrs_slot_timer_stop();
}

ZTEST_SUITE(slot_timer, NULL, NULL, NULL, NULL, NULL);

ZTEST(slot_timer, test_band_transition_preserves_frame_and_physical_guard)
{
	uint32_t first_us, next_us, first = 0U, next;
	zassert_ok(zlrs_slot_timer_init());
	zlrs_slot_timer_start(4000U, 300U, &owner_wake);
	zlrs_slot_timer_wait_frame(&first_us, &first);
	zlrs_slot_timer_hold_next_frame(12000U);
	zlrs_slot_timer_wait_until(first_us + 3000U, NULL);
	zlrs_slot_timer_reconfigure(20000U, 6000U, 0U);
	next = first;
	zlrs_slot_timer_wait_frame(&next_us, &next);
	zassert_equal(next, first + 1U);
	zassert_equal(next_us - first_us, 16000U);
	zassert_equal(zlrs_slot_timer_next_frame_us() - next_us, 20000U);
	zlrs_slot_timer_stop();
}

ZTEST(slot_timer, test_shared_notifications_preserve_deadlines_and_frame_identity)
{
	uint32_t start_us, first = 0U;
	zassert_ok(zlrs_slot_timer_init());
	zlrs_slot_timer_start(40000U, 0U, &owner_wake);
	zlrs_slot_timer_wait_frame(&start_us, &first);
	zassert_equal(first, 1U);

	/* A radio notification is only a wakeup, never proof of a new frame. */
	k_sem_give(&owner_wake);
	uint32_t next_us, next = first;
	zlrs_slot_timer_wait_frame(&next_us, &next);
	zassert_equal(next, first + 1U);
	zassert_equal(next_us - start_us, 40000U);

	/* The same notification may arrive while waiting for preparation. */
	const uint32_t deadline = zlrs_slot_timer_now_us() + 2000U;
	struct zlrs_slot_timer_wait timing;
	k_sem_give(&owner_wake);
	zlrs_slot_timer_wait_until(deadline, &timing);
	zassert_true(timing.armed);
	zassert_true((int32_t)(timing.irq_us - deadline) >= 0);
	zassert_true((int32_t)(timing.wake_us - deadline) >= 0);
	zlrs_slot_timer_stop();
}

ZTEST(slot_timer, test_alarm_catches_up_after_1024_frames_with_irqs_masked)
{
	const uint32_t period_us = 128U;
	const uint32_t missed_frames = 1024U;
	uint32_t frame = 0U;
	uint32_t started_us;
	struct zlrs_slot_timer_stats before, after;

	zassert_ok(zlrs_slot_timer_init());
	zlrs_slot_timer_stats(&before);
	const unsigned int key = irq_lock();
	zlrs_slot_timer_start(period_us, 0U, &owner_wake);
	const uint32_t origin_us = zlrs_slot_timer_next_frame_us();
	const uint32_t resume_us = origin_us + missed_frames * period_us;
	while ((int32_t)(zlrs_slot_timer_now_us() - resume_us) < 0) {
	}
	const uint32_t unlocked_us = zlrs_slot_timer_now_us();
	irq_unlock(key);
	zlrs_slot_timer_wait_frame(&started_us, &frame);
	const uint32_t resumed_us = zlrs_slot_timer_now_us();
	zlrs_slot_timer_stop();
	zlrs_slot_timer_stats(&after);
	const uint32_t missed = after.missed_boundaries - before.missed_boundaries;
	printk("SLOT_CATCHUP requested_frames=%u frame=%u missed_boundaries=%u resume_us=%u\n",
	       missed_frames, frame, missed, resumed_us - unlocked_us);
	zassert_true(frame >= missed_frames + 1U);
	zassert_equal(started_us, origin_us + (frame - 1U) * period_us);
	zassert_true(missed >= missed_frames * 2U);
}

static volatile bool launch_fired;
static volatile uint32_t launch_irq_us;

static void __ramfunc record_launch(uint32_t irq_us)
{
	launch_irq_us = irq_us;
	launch_fired = true;
}

ZTEST(slot_timer, test_launch_jitter_during_sha_and_entropy_load)
{
	static alignas(uint32_t) uint8_t input[1024];
	uint8_t digest[ZLRS_SHA256_LEN];
	uint32_t max_late_us = 0;
	unsigned int hashes = 0;
	unsigned int nonce_ready = 0, nonce_miss = 0;
	const struct device *const entropy = DEVICE_DT_GET(DT_CHOSEN(zephyr_entropy));
	uint8_t discard[48];
	zassert_true(entropy_get_entropy_isr(entropy, discard, sizeof(discard), 0U) >= 0);
	zassert_ok(zlrs_slot_timer_init());
	zlrs_slot_timer_stop();
	for (unsigned int sample = 0; sample < 128; sample++) {
		launch_fired = false;
		const uint32_t target_us = zlrs_slot_timer_now_us() + 250U;
		zassert_true(zlrs_slot_timer_launch_at(target_us, record_launch));
		while (!launch_fired && (int32_t)(zlrs_slot_timer_now_us() - target_us) < 2000) {
			input[0] = (uint8_t)sample;
			zlrs_sha256(input, sizeof(input), NULL, 0, digest);
			hashes++;
			uint32_t nonce;
			const int rc = entropy_get_entropy_isr(entropy, (uint8_t *)&nonce,
							       sizeof(nonce), 0U);
			zassert_true(rc >= 0 && rc <= sizeof(nonce));
			nonce_ready += rc == sizeof(nonce);
			nonce_miss += rc != sizeof(nonce);
		}
		zlrs_slot_timer_cancel_launch();
		zassert_true(launch_fired, "launch alarm did not fire, sample %u", sample);
		const int32_t late_us = (int32_t)(launch_irq_us - target_us);
		zassert_true(late_us >= 0, "launch alarm fired early");
		max_late_us = MAX(max_late_us, (uint32_t)late_us);
		k_yield(); /* Let deferred health-check recovery run between alarm windows. */
	}
	zlrs_slot_timer_stop();
	printk("LAUNCH_JITTER samples=128 sha_bytes=1024 hashes=%u max_late_us=%u budget_us=%u "
	       "entropy_ready=%u entropy_miss=%u\n",
	       hashes, max_late_us, ZLRS_SLOT_TIMER_LAUNCH_JITTER_US, nonce_ready, nonce_miss);
	zassert_true(hashes > 0);
	zassert_true(nonce_ready > 0 && nonce_miss > 0, "TRNG refill was not exercised");
	zassert_true(max_late_us <= ZLRS_SLOT_TIMER_LAUNCH_JITTER_US,
		     "loaded alarm latency exceeds the jitter target");
}
