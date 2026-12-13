/* SPDX-License-Identifier: Apache-2.0 */
#include "link/data.h"
#include <string.h>
#include <zephyr/sys/__assert.h>

/* Automatic v15 uses the high three DATA sequence bits for fragmentation.
 * The remaining four match the cumulative ACK and exceed twice the window.
 * Per-attempt replay protection still uses the independent frame counter. */
#define PREFIX     0x40U
#define SUFFIX     0x20U
#define PREFIX_ACK 0x10U

BUILD_ASSERT(ZLRS_AUTO_FAST_MTU > ZLRS_AUTO_SHORT_MTU &&
	     ZLRS_AUTO_FAST_MTU <= 2U * ZLRS_AUTO_SHORT_MTU);
BUILD_ASSERT(ZLRS_BURST_ACK_MASK >= 2U * ZLRS_ARQ_WINDOW);

static bool adaptive(const zlrs_link_cfg_t *cfg)
{
	return cfg->burst && cfg->automatic_band;
}

static uint16_t pool_mtu(const zlrs_link_cfg_t *cfg)
{
	/* Stable stride keeps sealed packets intact across a downgrade. */
	return adaptive(cfg) && cfg->data_mtu >= ZLRS_AUTO_SHORT_MTU ? ZLRS_AUTO_FAST_MTU
								     : cfg->data_mtu;
}

/* Single-owner packet FIFO and direct payload admission. */

static uint16_t packet_stride(uint16_t mtu)
{
	return (uint16_t)((ZLRS_DATA_HEADROOM + mtu + ZLRS_TAG_LEN + 3U) & ~3U);
}

static uint16_t packet_limit(const zlrs_link_t *link)
{
	const uint16_t mtu = pool_mtu(&link->status.cfg);
	if (mtu == link->tx_pool_mtu) {
		return link->tx_pool_limit;
	}
	/* Only an empty pool can adopt a different MTU. */
	if (link->tx_packet_count || mtu == 0U || mtu > ZLRS_DATA_MAX_LEN) {
		return 0U;
	}
	const uint16_t count = ZLRS_LINK_TX_STORAGE_LEN / packet_stride(mtu);
	return count < ZLRS_LINK_TX_PACKETS ? count : ZLRS_LINK_TX_PACKETS;
}

static uint16_t packet_index(const zlrs_link_t *link, uint16_t offset)
{
	/* Both the head and the offset are bounded by one lap of the pool. */
	const uint16_t index = link->queue_head + offset;
	return index < link->tx_pool_limit ? index : index - link->tx_pool_limit;
}

static uint8_t *link_packet_bytes(zlrs_link_t *link, uint16_t index)
{
	return &link->tx_storage[index * packet_stride(link->tx_pool_mtu)];
}

uint16_t link_next_data_len(const zlrs_link_t *link)
{
	if (link->arq_cursor >= link->tx_packet_count) {
		return 0U;
	}
	const uint16_t len = link->tx_packets[packet_index(link, link->arq_cursor)].len;
	if (len <= link->status.cfg.data_mtu) {
		return len;
	}
	/* Only the oldest outstanding packet can progress in two pieces. */
	if (link->arq_cursor || link->status.cfg.data_mtu != ZLRS_AUTO_SHORT_MTU) {
		return 0U;
	}
	return link->tx_prefix_acked ? len - ZLRS_AUTO_SHORT_MTU : ZLRS_AUTO_SHORT_MTU;
}

static void link_release_data(zlrs_link_t *link)
{
	__ASSERT_NO_MSG(link->tx_packet_count != 0U);
	zlrs_tx_packet_t *packet = &link->tx_packets[link->queue_head];
	link->status.queue_count -= packet->len;
	packet->len = 0U;
	packet->sealed = false;
	link->queue_head = packet_index(link, 1U);
	link->tx_packet_count--;
}

/* Identify the first writable packet and all available bytes in one pass. */
static uint16_t tx_space(const zlrs_link_t *link, uint16_t limit, uint16_t *index)
{
	const uint16_t mtu = link->status.cfg.data_mtu;
	const uint16_t count = link->tx_packet_count;
	if (limit == 0U) {
		return 0U;
	}
	uint32_t space = (limit - count) * mtu;
	*index = link->queue_head;
	if (count != 0U) {
		const uint16_t tail = packet_index(link, count - 1U);
		const zlrs_tx_packet_t *packet = &link->tx_packets[tail];
		const uint16_t room = packet->sealed || packet->len >= mtu ? 0U : mtu - packet->len;
		space += room;
		*index = room ? tail : packet_index(link, count);
	}
	const uint16_t budget = ZLRS_LINK_TX_QUEUE_LEN - link->status.queue_count;
	return space < budget ? (uint16_t)space : budget;
}

uint16_t zlrs_link_tx_space(const zlrs_link_t *link)
{
	uint16_t index;
	return tx_space(link, packet_limit(link), &index);
}

uint8_t *zlrs_link_tx_reserve(zlrs_link_t *link, uint16_t *capacity)
{
	*capacity = 0U;
	__ASSERT_NO_MSG(link->tx_claim_len == 0U);
	const uint16_t limit = packet_limit(link);
	uint16_t index;
	const uint16_t space = tx_space(link, limit, &index);
	if (space == 0U) {
		return NULL;
	}
	const uint16_t mtu = link->status.cfg.data_mtu;
	if (link->tx_packet_count == 0U) {
		link->tx_pool_mtu = pool_mtu(&link->status.cfg);
		link->tx_pool_limit = limit;
		if (index >= limit) {
			index %= limit;
			link->queue_head = index;
		}
	}
	zlrs_tx_packet_t *packet = &link->tx_packets[index];
	const uint16_t room = mtu - packet->len;
	link->tx_claim_len = room < space ? room : space;
	link->tx_claim_index = index;
	*capacity = link->tx_claim_len;
	return link_packet_bytes(link, index) + ZLRS_DATA_HEADROOM + packet->len;
}

void zlrs_link_tx_commit(zlrs_link_t *link, uint16_t written)
{
	__ASSERT_NO_MSG(written <= link->tx_claim_len);
	if (written != 0U) {
		zlrs_tx_packet_t *packet = &link->tx_packets[link->tx_claim_index];
		if (packet->len == 0U) {
			link->tx_packet_count++;
		}
		packet->len += written;
		link->status.queue_count += written;
	}
	link->tx_claim_len = 0U;
}

/* Packet storage owns user bytes from admission until ACK (or best-effort TX).
 * Headers and tags are rebuilt in place; retrying never copies the payload. */

void link_complete_data(zlrs_link_t *link, bool success, uint32_t now_ms)
{
	/* TX bytes and configuration remain fixed until this completion. */
	if ((link->req.buf[0] & ZLRS_FRAME_TYPE_MASK) > ZLRS_PKT_DATA_F2L) {
		return;
	}
	const uint16_t data_len = link->req.size - ZLRS_DATA_HEADROOM -
				  zlrs_profile_tag_len(link->status.cfg.profile);
	if (!success) {
		if (link->status.cfg.arq && data_len != 0U) {
			link->arq_local_failed = true;
		}
		return;
	}
	link->status.arq_ack_pending = false;
	link->offer_slot = false;
	if (link->status.cfg.burst && data_len != 0U) {
		link->arq_cursor++;
		link->last_payload_ms = link->slot_ms;
	}
	link->sess_ack_due = false;
	link->last_feedback_tx_ms = now_ms;
	if (data_len == 0U) {
		link->status.stats.tx_ack_only_frames++;
	} else {
		link->status.stats.tx_data_frames++;
		link->status.stats.tx_data_ack_frames += link->status.cfg.arq != 0U;
		link->status.stats.tx_data_bytes += data_len;
		link->status.stats.tx_full_data_frames += data_len == link->status.cfg.data_mtu;
	}
	if (!link->status.cfg.arq && data_len != 0U) {
		link_release_data(link);
	}
}

static void arq_commit_ack(zlrs_link_t *link)
{
	link_release_data(link);
	link->tx_prefix_acked = false;
	link->status.arq_used--;
	link->arq_launched = link->status.arq_used != 0U;
	link->arq_local_failed = false;
	link->status.arq_seq = (uint8_t)((link->status.arq_seq + 1U) & ZLRS_DATA_SEQ_MASK);
	link->arq_retries = 0U;
}

/* Payload has already been written at HEADROOM. Only mutable wire fields are
 * touched here. The complete frame remains frozen until radio completion. */
static uint16_t encode_data(zlrs_link_t *link, uint8_t *buf, uint16_t len, uint8_t seq)
{
	const int16_t rssi = link->status.stats.last_rssi;
	const zlrs_link_cfg_t *cfg = &link->status.cfg;
	const uint8_t ack = cfg->arq && link->arq_rx_started ? link->status.arq_rx_seq + 1U : 0U;
	/* Only lend an otherwise empty slot. A missing grant leaves two listeners,
	 * never two transmitters. The slot after that resumes the normal schedule. */
	const bool grant =
		cfg->burst && !len && !link->tx_packet_count && link->offer_slot &&
		!link->grant_slots &&
		/* Preserve the return path while either side has interactive traffic. */
		(!link->last_payload_ms ||
		 (uint32_t)(link->slot_ms - link->last_payload_ms) >= 100U) &&
		!link->status.radio_acquiring && !link->status.band_plan.switch_frame &&
		cfg->region == ZLRS_REGION_ISM2400 && !zlrs_phys[cfg->phy].lora_sf &&
		(!cfg->resync_every_n || (link->status.frame_index + 1U) % cfg->resync_every_n);
	zlrs_frame_t frame = {
		.type = link->status.cfg.role == ZLRS_ROLE_LEADER ? ZLRS_PKT_DATA_L2F
								  : ZLRS_PKT_DATA_F2L,
		.body.data.header =
			{
				.data_seq = seq,
				.ack = ack & (cfg->burst ? ZLRS_BURST_ACK_MASK : 1U),
				.grant = grant,
				.burst = cfg->burst,
				.rssi_magnitude =
					rssi < 0 ? (uint8_t)(-rssi > 255 ? 255 : -rssi) : 0U,
				.lq_percent = link->status.stats.lq_percent,
				.lq_toggle = link->status.stats.lq_generation & 1U,
			},
		.seq = link->tx_seq,
	};
	const uint16_t size = link_build_frame(link, &frame, buf, len);
	if (grant && size) {
		link->grant_slots = 3U;
	}
	return size;
}

bool link_arq_retry_due(const zlrs_link_t *link, uint32_t now_ms)
{
	const uint16_t timeout = link->status.cfg.arq_timeout_ms > 0U
					 ? link->status.cfg.arq_timeout_ms
					 : ZLRS_ARQ_TIMEOUT_MS;
	return link->status.arq_used != 0U &&
	       (link->arq_local_failed ||
		(link->arq_launched && (int32_t)(now_ms - link->arq_sent_ms) >= timeout));
}

uint8_t *link_build_data(zlrs_link_t *link, uint16_t data_len, uint16_t *size)
{
	uint8_t *buf = link->tx_buf;
	const zlrs_link_cfg_t *cfg = &link->status.cfg;
	uint8_t seq = cfg->arq || !data_len
			      ? (link->status.arq_seq + link->arq_cursor) & ZLRS_DATA_SEQ_MASK
			      : 0U;
	if (adaptive(cfg)) {
		seq = (seq & ZLRS_BURST_ACK_MASK) | (link->rx_prefix_ready ? PREFIX_ACK : 0U);
	}
	if (data_len != 0U) {
		if (link->arq_cursor >= ZLRS_ARQ_WINDOW || data_len != link_next_data_len(link)) {
			return NULL;
		}
		if (link->status.cfg.arq && link->arq_cursor < link->status.arq_used) {
			if (link->arq_retries >= ZLRS_ARQ_MAX_RETRIES) {
				link->arq_retries = 0U;
				link->status.stats.tx_arq_retry_runs++;
			}
			link->arq_retries++;
			link->status.stats.tx_retries++;
			zlrs_timing_record(&link->status.stats.tx_retry_age_ms,
					   link->arq_launched ? link->slot_ms - link->arq_sent_ms
							      : 0U);
		}
		const uint16_t index = packet_index(link, link->arq_cursor);
		uint8_t *packet = link_packet_bytes(link, index);
		if (link->tx_packets[index].len > data_len) {
			/* Never overwrite a retained suffix with the prefix's tag. */
			const uint16_t offset = link->tx_prefix_acked ? ZLRS_AUTO_SHORT_MTU : 0U;
			seq |= offset ? SUFFIX : PREFIX;
			memcpy(buf + ZLRS_DATA_HEADROOM, packet + ZLRS_DATA_HEADROOM + offset,
			       data_len);
		} else {
			buf = packet;
		}
	}
	*size = encode_data(link, buf, data_len, seq);
	if (*size == 0U) {
		return NULL;
	}
	if (data_len != 0U) {
		link->tx_packets[packet_index(link, link->arq_cursor)].sealed = true;
		link->arq_local_failed = false;
		if (link->status.cfg.arq && !link->status.cfg.burst &&
		    link->status.arq_used == 0U) {
			link->arq_launched = false;
			link->status.arq_used = 1U;
			link->arq_retries = 0U;
		}
	}
	return buf;
}

static void handle_ack(zlrs_link_t *link, uint8_t ack, uint32_t now_ms)
{
	const uint8_t mask = link->status.cfg.burst ? ZLRS_BURST_ACK_MASK : 1U;
	const uint8_t count = (ack - link->status.arq_seq) & mask;
	if (!count || count > link->status.arq_used || !link->arq_launched) {
		return;
	}
	for (uint8_t i = 0; i < count; i++) {
		const uint32_t sent =
			link->status.cfg.burst ? link->window_first_ms[i] : link->arq_first_sent_ms;
		const int32_t elapsed = (int32_t)(now_ms - sent);
		const uint32_t delay = elapsed > 0 ? (uint32_t)elapsed : 0U;
		zlrs_timing_record(&link->status.stats.tx_ack_delay_ms, delay);
		link->status.stats.tx_ack_delay_ms_sum += delay;
		link->status.stats.tx_ack_entries++;
		arq_commit_ack(link);
	}
	for (uint8_t i = 0; i < link->status.arq_used; i++) {
		link->window_first_ms[i] = link->window_first_ms[i + count];
	}
	link->arq_cursor = 0U;
	link->arq_sent_ms = now_ms;
}

static bool deliver_data(zlrs_link_t *link, const uint8_t *bytes, uint16_t len)
{
	return link->ev.on_data != NULL && len != 0U && link->ev.on_data(link->ev.ctx, bytes, len);
}

bool link_data_valid(const zlrs_link_cfg_t *cfg, const zlrs_data_view_t *view)
{
	if (view->header.burst != cfg->burst) {
		return false;
	}
	if (!adaptive(cfg)) {
		return true;
	}
	const uint8_t part = view->header.data_seq & (PREFIX | SUFFIX);
	if (!part) {
		return view->len <= cfg->data_mtu;
	}
	if (cfg->data_mtu != ZLRS_AUTO_SHORT_MTU || !view->len) {
		return false;
	}
	return part == PREFIX
		       ? view->len == ZLRS_AUTO_SHORT_MTU
		       : part == SUFFIX && view->len <= ZLRS_AUTO_FAST_MTU - ZLRS_AUTO_SHORT_MTU;
}

void link_handle_data(zlrs_link_t *link, const zlrs_data_view_t *view, uint32_t now_ms)
{
	const zlrs_data_header_t *const data = &view->header;
	const zlrs_link_cfg_t *cfg = &link->status.cfg;
	const bool split = adaptive(cfg);
	const uint8_t mask = split ? ZLRS_BURST_ACK_MASK : ZLRS_DATA_SEQ_MASK;
	const uint8_t part = split ? data->data_seq & (PREFIX | SUFFIX) : 0U;
	uint16_t data_len = view->len;
	const uint8_t *bytes = view->bytes;
	if (cfg->arq) {
		handle_ack(link, data->ack, now_ms);
		if (split && link->status.arq_used && (data->data_seq & PREFIX_ACK) &&
		    data->ack == (link->status.arq_seq & ZLRS_BURST_ACK_MASK) &&
		    link->tx_packets[link->queue_head].len > ZLRS_AUTO_SHORT_MTU) {
			link->tx_prefix_acked = true;
		}
		if (link->status.cfg.burst && data->grant && !link->grant_slots) {
			link->grant_slots = 3U;
		}
	}
	if (data->rssi_magnitude != 0U) {
		const uint32_t gap_ms = link->status.cfg.lq_feedback_gap_ms != 0U
						? link->status.cfg.lq_feedback_gap_ms
						: 1000U;
		const bool baseline =
			link->status.peer_lq_percent == ZLRS_LQ_UNAVAILABLE ||
			(uint32_t)(now_ms - link->status.last_peer_feedback_ms) >= gap_ms;
		const uint8_t quality = data->lq_percent;
		const bool toggle = data->lq_toggle != 0U;

		link->status.peer_rssi_dbm = -(int16_t)data->rssi_magnitude;
		link->status.last_peer_feedback_ms = now_ms;
		if (quality <= 100U && (baseline || toggle != link->peer_lq_toggle)) {
			link->status.peer_lq_percent = quality;
			link->peer_lq_toggle = toggle;
			/* A skipped RAM generation denotes an uncertain baseline, not a new window.
			 */
			link->status.peer_lq_generation +=
				baseline && link->status.peer_lq_generation != 0U ? 2U : 1U;
		} else if (quality > 100U) {
			link->status.peer_lq_percent = ZLRS_LQ_UNAVAILABLE;
		}
	}
	if (data_len == 0U) {
		return;
	}
	if (link->status.cfg.arq) {
		const uint8_t seq = data->data_seq & mask;
		const uint8_t next =
			link->arq_rx_started ? (link->status.arq_rx_seq + 1U) & mask : 0U;
		link->status.arq_ack_pending = true;
		if (seq != next) {
			if (link->arq_rx_started && seq == link->status.arq_rx_seq) {
				link->status.stats.rx_dup++;
			} else {
				link->status.stats.rx_out_of_order++;
			}
			return;
		}
		if (part == PREFIX) {
			memcpy(link->reassembly, bytes, data_len);
			link->rx_prefix_ready = true;
			link->offer_slot = false;
			return;
		}
		if (part == SUFFIX) {
			if (!link->rx_prefix_ready) {
				return;
			}
			memcpy(link->reassembly + ZLRS_AUTO_SHORT_MTU, bytes, data_len);
			bytes = link->reassembly;
			data_len += ZLRS_AUTO_SHORT_MTU;
		}
		if (deliver_data(link, bytes, data_len)) {
			link->rx_prefix_ready = false;
			link->offer_slot = data_len == link->status.cfg.data_mtu;
			link->arq_rx_started = true;
			link->status.arq_rx_seq = seq;
		}
		return;
	}
	if (!deliver_data(link, view->bytes, data_len)) {
		link->status.stats.data_drop_bytes += data_len;
	}
}

void link_quality_reset(zlrs_link_t *link)
{
	link->lq_last_seq = 0U;
	link->status.stats.lq_rx = 0U;
	link->status.stats.lq_expected = 0U;
	link->status.stats.lq_percent = ZLRS_LQ_UNAVAILABLE;
	link->status.stats.lq_generation = 0U;
	link->status.stats.last_rssi = 0;
	link->status.peer_rssi_dbm = 0;
	link->status.peer_lq_percent = ZLRS_LQ_UNAVAILABLE;
	link->status.peer_lq_generation = 0U;
	link->peer_lq_toggle = false;
	link->status.last_peer_feedback_ms = 0U;
}

void link_lq_account(zlrs_link_t *link, uint32_t seq)
{
	uint32_t delta = seq - link->lq_last_seq;

	if (link->lq_last_seq == 0U) {
		/* Only the first sample of a session has no preceding sequence to compare. */
		delta = 1U;
	}

	link->lq_last_seq = seq;
	link->status.stats.lq_rx++;
	const uint64_t expected = (uint64_t)link->status.stats.lq_expected + delta;

	if (expected >= ZLRS_LQ_WINDOW_FRAMES) {
		link->status.stats.lq_percent =
			(uint8_t)(((uint64_t)link->status.stats.lq_rx * 100U) / expected);
		link->status.stats.lq_generation++;
		link->status.stats.lq_rx = 0U;
		link->status.stats.lq_expected = 0U;
	} else {
		link->status.stats.lq_expected = (uint16_t)expected;
	}
}
