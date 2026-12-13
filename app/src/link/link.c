/* SPDX-License-Identifier: Apache-2.0 */
#include "link/link.h"
#include "link/data.h"
#include "link/handshake.h"
#include <string.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

/* Link lifecycle, slot scheduling, frame authentication and radio completion. */

bool link_new_nonce(const zlrs_link_t *link, uint32_t previous, bool *have_previous, uint32_t *out)
{
	if (link->random == NULL) {
		return false;
	}
	for (unsigned int i = 0U; i < 4U; i++) {
		uint32_t nonce;
		if (!link->random(link->random_ctx, &nonce)) {
			return false;
		}
		if (!*have_previous || nonce != previous) {
			*have_previous = true;
			*out = nonce;
			return true;
		}
	}
	return false;
}

uint32_t link_sync_freq_hz(const zlrs_link_t *link)
{
	const zlrs_region_t *region = &zlrs_regions[link->status.cfg.region];
	const uint8_t channel = (uint8_t)(region->channel_count / 2U);

	return region->start_hz + (uint32_t)channel * region->step_hz;
}

static bool sync_frame(const zlrs_link_t *link)
{
	return link->status.cfg.resync_every_n > 0U &&
	       (link->status.frame_index % link->status.cfg.resync_every_n) == 0U;
}

uint32_t link_slot_freq_hz(const zlrs_link_t *link)
{
	if (link->status.radio_acquiring || link->band_announced || sync_frame(link) ||
	    link->status.sess_cfm_due || link->sess_ack_due) {
		return link_sync_freq_hz(link);
	}
	/* Both ends count from the confirmed frame, including repeated confirms after lost ACKs.
	 * Keep initial DATA on the same channel where the peer is waiting for confirmation. */
	if (link->status.session_valid &&
	    (uint32_t)(link->status.frame_index - link->sess_sync_frame) <
		    ZLRS_DATA_CONFIRM_FRAMES) {
		return link_sync_freq_hz(link);
	}
	/* Both ends keep fresh-session slot B on the confirmation channel. */
	if ((link->slot == ZLRS_SLOT_DATA_B) &&
	    (uint32_t)(link->slot_ms - link->state_ms) < ZLRS_SESS_CONFIRM_MS) {
		return link_sync_freq_hz(link);
	}

	return zlrs_fhss_current_hz(&link->status.fhss);
}

void link_set_state(zlrs_link_t *link, zlrs_link_state_t state, uint32_t now_ms)
{
	if (link->status.state == state) {
		return;
	}

	link->status.state = state;
	link->grant_slots = 0U;
	link->offer_slot = false;
	link->arq_cursor = 0U;
	link->state_ms = now_ms;
	if (link->ev.on_state != NULL) {
		link->ev.on_state(link->ev.ctx, state);
	}

	/* Leader is the authority: every return to SEARCHING rolls a new session nonce. */
	if (state == ZLRS_STATE_SEARCHING && link->status.cfg.role == ZLRS_ROLE_LEADER) {
		link_roll_session(link);
		/* Send a SYNC right away instead of waiting a full period, to shorten the reconnect
		 */
		link->last_sync_ms = (uint32_t)(now_ms - link->status.cfg.sync_period_ms);
	}
}

static const uint8_t *link_tag_key_for(const zlrs_link_t *link, uint8_t type, bool outbound)
{
	const uint8_t *link_auth = outbound ? link->link_auth_out : link->link_auth_in;
	const uint8_t *session = outbound ? link->session_key_out : link->session_key_in;

	switch (zlrs_packet_layouts[type].auth) {
	case ZLRS_AUTH_ROOT:
		return link->auth_key;
	case ZLRS_AUTH_LINK:
		return link_auth;
	case ZLRS_AUTH_SESSION:
		return session;
	case ZLRS_AUTH_DATA:
		return link->status.session_valid ? session : link_auth;
	}
	return NULL;
}

uint16_t link_build_frame(zlrs_link_t *link, zlrs_frame_t *frame, uint8_t *buf, uint16_t data_len)
{
	const uint16_t payload_len = zlrs_packet_layouts[frame->type].payload_len + data_len;
	uint32_t *const counter =
		frame->type >= ZLRS_PKT_PAIR_REQ && frame->type <= ZLRS_PKT_PAIR_CFM
			? &link->pair_tx_seq
			: &link->tx_seq;
	if (*counter == 0U || *counter == UINT32_MAX) {
		return 0U;
	}
	frame->seq = *counter;
	const uint8_t tag_len = zlrs_profile_tag_len(link->status.cfg.profile);
	if (link->status.cfg.profile > ZLRS_PROFILE_P1 || data_len > link->status.cfg.data_mtu ||
	    payload_len > ZLRS_PAYLOAD_MAX_LEN - tag_len) {
		return 0U;
	}
	const uint16_t len = zlrs_frame_len(payload_len, tag_len);
	const uint16_t total = zlrs_frame_encode(
		frame, buf, data_len ? ZLRS_FRAME_MAX_LEN : sizeof(link->tx_buf), len, tag_len);
	if (total == 0U) {
		return 0U;
	}
	if (tag_len != 0U) {
		const uint16_t mac_len = total - tag_len;
		zlrs_tag(link_tag_key_for(link, frame->type, true), ZLRS_KEY_LEN, buf, mac_len,
			 buf + mac_len);
		link->status.stats.tx_auth_tags++;
	}
	(*counter)++;
	link->status.stats.tx_frame_builds++;
	return total;
}

static bool handle_rx(zlrs_link_t *link, uint16_t len, uint32_t now_ms)
{
	const uint8_t tag_len = zlrs_profile_tag_len(link->status.cfg.profile);
	zlrs_frame_t frame;

	if (!zlrs_frame_decode(&frame, link->rx_buf, len, tag_len)) {
		link->status.stats.rx_bad_frame++;
		return false;
	}

	/* Packet type selects the candidate session key even before session adoption. */
	if (tag_len != 0U) {
		uint8_t expected[ZLRS_TAG_LEN];
		zlrs_tag(link_tag_key_for(link, frame.type, false), ZLRS_KEY_LEN, link->rx_buf,
			 len - tag_len, expected);
		if (!zlrs_ct_equal(expected, link->rx_buf + len - tag_len, tag_len)) {
			link->status.stats.rx_bad_tag++;
			return false;
		}
	}

	link->status.stats.rx_frames++;
	link->status.stats.rx_bytes = (uint32_t)(link->status.stats.rx_bytes + len);

	if (frame.type == ZLRS_PKT_PAIR_REQ || frame.type == ZLRS_PKT_PAIR_RESP ||
	    frame.type == ZLRS_PKT_PAIR_CFM) {
		/*
		 * SEARCHING as well: the responder repeats its answer until the confirmation
		 * arrives, and an initiator that already moved on has to be able to answer that
		 * repeat with another confirmation (the handshake has no other acknowledgement).
		 */
		if (link->status.state != ZLRS_STATE_PAIRING &&
		    link->status.state != ZLRS_STATE_SEARCHING) {
			return false;
		}
		return link_handle_pair_frame(link, &frame, now_ms);
	}

	if (frame.type == ZLRS_PKT_SYNC || frame.type == ZLRS_PKT_SESS_CFM) {
		return link_handle_schedule(link, &frame, now_ms);
	}

	if (frame.type == ZLRS_PKT_SESS_RESP) {
		return link_handle_sess_resp(link, &frame, now_ms);
	}

	if (link->status.state != ZLRS_STATE_CONNECTED || !link->status.session_valid ||
	    (link->status.cfg.role == ZLRS_ROLE_FOLLOWER && link->status.radio_acquiring) ||
	    frame.type != (link->status.cfg.role == ZLRS_ROLE_LEADER ? ZLRS_PKT_DATA_F2L
								     : ZLRS_PKT_DATA_L2F)) {
		return false;
	}
	if (!link_data_valid(&link->status.cfg, &frame.body.data)) {
		link->status.stats.rx_bad_frame++;
		return false;
	}
	if (frame.seq <= link->last_rx_seq) {
		link->status.stats.rx_dup++;
		return false;
	}
	link->last_rx_seq = frame.seq;
	link->status.last_rx_ms = now_ms;
	link->status.last_rx_frame = link->status.frame_index;
	if (link->status.cfg.role == ZLRS_ROLE_LEADER) {
		link->status.sess_cfm_due = false;
		link->status.radio_acquiring = false;
	}
	link_lq_account(link, frame.seq);
	link_handle_data(link, &frame.body.data, now_ms);
	return true;
}

static void advance_hops(zlrs_link_t *link, uint32_t frames, uint8_t slots)
{
	if (link->status.cfg.hopping == 0U || link->status.state != ZLRS_STATE_CONNECTED) {
		return;
	}

	zlrs_fhss_t *fhss = &link->status.fhss;
	link->status.stats.hop_advances += frames * ZLRS_SLOT_COUNT + slots;
	if (fhss->sequence_count != 0U) {
		/* Reduce before multiplying so even a wrapping counter leaves the hop in phase. */
		const uint16_t offset = frames == 0U
					? slots
					: (frames % fhss->sequence_count) * ZLRS_SLOT_COUNT + slots;
		zlrs_fhss_set_index(fhss, fhss->index + offset);
	}
}

void link_plan_rx(const zlrs_link_t *link, zlrs_link_plan_t *plan, uint32_t freq, uint8_t sync_slot)
{
	plan->op = ZLRS_OP_RX;
	plan->radio = (zlrs_radio_req_t){.freq_hz = freq,
					 .phy = link->status.cfg.phy,
					 .sync_slot = sync_slot,
					 .max_rx_size = ZLRS_FRAME_MAX_LEN,
					 .tx_power_dbm = link->status.cfg.tx_power_dbm};
	memcpy(plan->radio.sync_word,
	       sync_slot == ZLRS_SYNC_SLOT_PAIRING ? pairing_sync_word : link->sync_word,
	       ZLRS_SYNC_WORD_LEN);
}

void link_plan_tx(const zlrs_link_t *link, zlrs_link_plan_t *plan, uint8_t type, uint16_t data_len)
{
	const bool pairing = zlrs_packet_layouts[type].auth == ZLRS_AUTH_ROOT;
	const uint16_t payload_len = zlrs_packet_layouts[type].payload_len + data_len;
	plan->op = ZLRS_OP_TX;
	plan->type = type;
	plan->radio = (zlrs_radio_req_t){
		.freq_hz = type <= ZLRS_PKT_DATA_F2L ? link_slot_freq_hz(link)
						     : link_sync_freq_hz(link),
		.phy = link->status.cfg.phy,
		.sync_slot = pairing ? ZLRS_SYNC_SLOT_PAIRING : ZLRS_SYNC_SLOT_DATA,
		.is_tx = true,
		.tx_power_dbm = pairing ? link->status.cfg.pair_tx_power_dbm
					: link->status.cfg.tx_power_dbm,
		.size = zlrs_frame_len(payload_len,
				       zlrs_profile_tag_len(link->status.cfg.profile))};
	memcpy(plan->radio.sync_word, pairing ? pairing_sync_word : link->sync_word,
	       ZLRS_SYNC_WORD_LEN);
}

static bool assigned_tx(const zlrs_link_t *link, uint8_t slot, uint8_t grant_slots)
{
	const bool normal =
		(link->status.cfg.role == ZLRS_ROLE_LEADER) == (slot == ZLRS_SLOT_DATA_A);
	return normal != (grant_slots == 1U);
}

bool zlrs_link_next_tx_slot(const zlrs_link_t *link, uint8_t slot)
{
	return assigned_tx(link, slot, link->grant_slots ? link->grant_slots - 1U : 0U);
}

void zlrs_link_plan(const zlrs_link_t *link, zlrs_link_plan_t *plan)
{
	*plan = (zlrs_link_plan_t){.frame_index = link->status.frame_index,
				   .now_ms = link->slot_ms,
				   .slot = link->slot};
	if (link->status.busy || link->slot_idle) {
		return;
	}
	const bool searching = link->status.state == ZLRS_STATE_SEARCHING;
	if (link->status.state == ZLRS_STATE_PAIRING ||
	    (searching && link->status.pair_cfm_pending)) {
		link_pair_plan(link, plan);
		return;
	}
	if (!searching && link->status.state != ZLRS_STATE_CONNECTED) {
		return;
	}
	const bool leader = link->status.cfg.role == ZLRS_ROLE_LEADER;
	const uint32_t now_ms = link->slot_ms;
	if (!assigned_tx(link, link->slot, link->grant_slots)) {
		const bool sync_channel =
			searching ||
			(!leader && link->status.cfg.resync_every_n > 0U &&
			 (uint32_t)(link->status.frame_index - link->status.last_rx_frame) >
				 2U * link->status.cfg.resync_every_n);
		link_plan_rx(link, plan,
			     sync_channel ? link_sync_freq_hz(link) : link_slot_freq_hz(link),
			     ZLRS_SYNC_SLOT_DATA);
		return;
	}
	const bool sync_due =
		(uint32_t)(now_ms - link->last_sync_ms) >= link->status.cfg.sync_period_ms;
	if (searching) {
		if (leader && (link->session_pending || link->status.session_valid)) {
			if (link->status.sess_cfm_due && !sync_due) {
				link_plan_tx(link, plan, ZLRS_PKT_SESS_CFM, 0U);
			} else if (sync_due || sync_frame(link)) {
				link_plan_tx(link, plan, ZLRS_PKT_SYNC, 0U);
			}
		} else if (!leader && link->session_pending) {
			link_plan_tx(link, plan, ZLRS_PKT_SESS_RESP, 0U);
		}
		return;
	}
	if (link->status.radio_acquiring && (!leader || !link->status.sess_cfm_due)) {
		if (leader && sync_due) {
			link_plan_tx(link, plan, ZLRS_PKT_SYNC, 0U);
		}
		return;
	}
	const uint8_t data_type = leader ? ZLRS_PKT_DATA_L2F : ZLRS_PKT_DATA_F2L;
	if (link->sess_ack_due) {
		link_plan_tx(link, plan, data_type, 0U);
		return;
	}
	if (leader && link->slot == ZLRS_SLOT_DATA_A &&
	    (link->status.sess_cfm_due || sync_frame(link) ||
	     ((link->status.radio_acquiring || link->band_announced) && sync_due))) {
		link_plan_tx(link, plan,
			     link->status.sess_cfm_due && !sync_due ? ZLRS_PKT_SESS_CFM
								    : ZLRS_PKT_SYNC,
			     0U);
		return;
	}
	/* In v15 each RX opportunity closes a burst. Until then transmit consecutive
	 * retained packets, never more than one window ahead of the last ACK. */
	const bool waiting = link->status.cfg.burst
				     ? link->arq_cursor >= ZLRS_ARQ_WINDOW
				     : link->status.cfg.arq && link->status.arq_used &&
					       !link_arq_retry_due(link, now_ms);
	const uint16_t queued_len = waiting ? 0U : link_next_data_len(link);
	const bool heartbeat =
		link->status.cfg.arq &&
		(link->status.arq_ack_pending || (link->status.cfg.feedback_period_ms > 0U &&
						  (uint32_t)(now_ms - link->last_feedback_tx_ms) >=
							  link->status.cfg.feedback_period_ms));
	if (queued_len || heartbeat) {
		link_plan_tx(link, plan, data_type, queued_len);
	}
	plan->arq_wait = waiting;
}

const zlrs_radio_req_t *zlrs_link_finalize(zlrs_link_t *link, const zlrs_link_plan_t *plan)
{
	if (link->status.busy || plan->frame_index != link->status.frame_index ||
	    plan->slot != link->slot || plan->now_ms != link->slot_ms) {
		return NULL;
	}
	link->status.stats.tx_arq_wait_stalls += plan->arq_wait;
	if (plan->op == ZLRS_OP_IDLE) {
		return NULL;
	}
	zlrs_radio_req_t req = plan->radio;
	req.buf = link->rx_buf;
	const bool data = plan->op == ZLRS_OP_TX && plan->type <= ZLRS_PKT_DATA_F2L;
	const uint16_t data_len = data ? req.size - ZLRS_DATA_HEADROOM -
						  zlrs_profile_tag_len(link->status.cfg.profile)
				       : 0U;
	if (plan->op == ZLRS_OP_TX) {
		req.buf = link->tx_buf;
		if (data) {
			req.buf = link_build_data(link, data_len, &req.size);
		} else {
			req.size = link_build_handshake(link, plan->type);
		}
		if (req.buf == NULL || req.size == 0U) {
			return NULL;
		}
	}
	link->req = req;
	link->req_started = false;
	link->status.busy = true;
	return &link->req;
}

void zlrs_link_init(zlrs_link_t *link, const zlrs_link_cfg_t *cfg,
		    bool (*random)(void *ctx, uint32_t *out), void *random_ctx,
		    const zlrs_link_events_t *events)
{
	memset(link, 0, sizeof(*link));
	link->status.cfg = *cfg;
	link->status.cfg.burst = cfg->burst && cfg->arq && cfg->profile == ZLRS_PROFILE_P1;
	const uint16_t max_frame = cfg->automatic_band || zlrs_phys[cfg->phy].lora_sf != 0U
					   ? ZLRS_LORA_FRAME_MAX_LEN
					   : ZLRS_FRAME_MAX_LEN;
	const uint16_t mtu =
		cfg->automatic_band && link->status.cfg.burst
			? zlrs_link_auto_mtu(cfg->region, cfg->phy)
			: max_frame - ZLRS_DATA_HEADROOM - zlrs_profile_tag_len(cfg->profile);
	link->status.cfg.data_mtu = MIN(cfg->data_mtu, mtu);
	link->random = random;
	link->random_ctx = random_ctx;
	if (events != NULL) {
		link->ev = *events;
	}

	link->tx_seq = 1U;
	link->pair_tx_seq = 1U;
	link_quality_reset(link);
	link->status.state = ZLRS_STATE_UNCONFIGURED;
	link->status.radio_acquiring = cfg->automatic_band;
}

bool link_band_plan_valid(const zlrs_link_t *link, const zlrs_band_plan_t *plan,
			  uint32_t frame_index)
{
	const uint8_t phy =
		link->status.cfg.region == ZLRS_REGION_ISM2400 ? link->status.cfg.phy : 0U;
	if (plan->region != link->status.cfg.region ||
	    plan->automatic != link->status.cfg.automatic_band || plan->phy != phy ||
	    plan->target_phy >= ZLRS_PHY_COUNT ||
	    (plan->automatic &&
	     (plan->phy >= ZLRS_PHY_AUTO_COUNT || plan->target_phy >= ZLRS_PHY_AUTO_COUNT)) ||
	    (plan->target_subg && plan->target_phy != 0U)) {
		return false;
	}
	if (plan->switch_frame == 0U) {
		return true;
	}
	return plan->automatic && plan->switch_frame > frame_index &&
	       plan->switch_frame - frame_index <= UINT16_MAX &&
	       (plan->target_subg != (link->status.cfg.region != ZLRS_REGION_ISM2400) ||
		(!plan->target_subg && plan->target_phy != phy));
}

void link_adopt_band_plan(zlrs_link_t *link, const zlrs_band_plan_t *plan)
{
	link->status.band_plan = *plan;
	link->band_announced = plan->switch_frame != 0U;
}

void zlrs_link_acquire_radio(zlrs_link_t *link, uint32_t now_ms)
{
	link->grant_slots = 0U;
	link->offer_slot = false;
	link->arq_cursor = 0U;
	link->status.band_plan = (zlrs_band_plan_t){
		.region = link->status.cfg.region,
		.automatic = link->status.cfg.automatic_band,
		.phy = link->status.cfg.region == ZLRS_REGION_ISM2400 ? link->status.cfg.phy : 0U,
		.target_subg = link->status.cfg.region != ZLRS_REGION_ISM2400};
	link->band_announced = false;
	link->status.radio_acquiring = true;
	link->status.radio_sync_seen = false;
	link->sess_ack_due = false;
	link->last_sync_ms = now_ms - link->status.cfg.sync_period_ms;
}

bool zlrs_link_radio_captured(zlrs_link_t *link)
{
	if (link->status.cfg.role != ZLRS_ROLE_FOLLOWER || !link->status.radio_acquiring ||
	    !link->status.radio_sync_seen || !link->status.session_valid) {
		return false;
	}
	link->status.radio_acquiring = false;
	link->sess_ack_due = true;
	return true;
}

bool zlrs_link_plan_radio(zlrs_link_t *link, bool target_subg, zlrs_phy_t target_phy,
			  uint32_t switch_frame)
{
	if ((unsigned int)target_phy >= ZLRS_PHY_AUTO_COUNT) {
		return false;
	}
	zlrs_band_plan_t plan = {
		.region = link->status.cfg.region,
		.automatic = 1U,
		.phy = link->status.cfg.region == ZLRS_REGION_ISM2400 ? link->status.cfg.phy : 0U,
		.target_phy = target_phy,
		.target_subg = target_subg,
		.switch_frame = switch_frame};
	if (link->status.busy || link->status.cfg.role != ZLRS_ROLE_LEADER ||
	    !link->status.session_valid ||
	    !link_band_plan_valid(link, &plan, link->status.frame_index) || switch_frame == 0U) {
		return false;
	}
	link->status.band_plan = plan;
	/* First announcement uses a periodic SYNC that the hopping peer expects. */
	link->band_announced = false;
	return true;
}

bool zlrs_link_reconfigure_radio(zlrs_link_t *link, const zlrs_link_cfg_t *cfg, uint32_t now_ms)
{
	const zlrs_link_cfg_t *old = &link->status.cfg;
	uint16_t mtu = old->data_mtu;
	if (old->automatic_band && old->burst && mtu >= ZLRS_AUTO_SHORT_MTU) {
		mtu = zlrs_link_auto_mtu(cfg->region, cfg->phy);
	}
	if (link->status.busy || link->tx_claim_len || cfg->region >= ZLRS_REGION_COUNT ||
	    (unsigned int)cfg->phy >= ZLRS_PHY_COUNT || cfg->role != old->role ||
	    cfg->profile != old->profile || cfg->arq != old->arq || cfg->data_mtu != mtu ||
	    cfg->burst != old->burst || cfg->automatic_band != old->automatic_band) {
		return false;
	}
	uint8_t seed[4];
	zlrs_kdf(link->pair_key, ZLRS_KEY_LEN, "zlrs/fhss", NULL, 0U, seed, sizeof(seed));
	link->status.cfg = *cfg;
	zlrs_fhss_init(&link->status.fhss, cfg->region, sys_get_le32(seed));
	zlrs_link_acquire_radio(link, now_ms);
	/* Quality/power samples belong to the old RF path; replay/ARQ state does not. */
	link_quality_reset(link);
	return true;
}

static void advance_grant(zlrs_link_t *link, uint8_t slot)
{
	if (link->grant_slots) {
		link->grant_slots--;
	}
	/* Go back to the first unacknowledged packet after each receive opportunity,
	 * even if the ACK was lost or the slot was skipped. */
	if (link->arq_cursor && !assigned_tx(link, slot, link->grant_slots)) {
		link->arq_cursor = 0U;
	}
}

bool zlrs_link_advance_slot(zlrs_link_t *link, uint8_t slot, uint32_t now_ms)
{
	if (link->status.busy || slot >= ZLRS_SLOT_COUNT) {
		return false;
	}
	advance_grant(link, slot);
	link->slot = slot;
	link->slot_ms = now_ms;
	if (link->tx_seq == UINT32_MAX && (link->status.state == ZLRS_STATE_CONNECTED ||
					   link->status.state == ZLRS_STATE_SEARCHING)) {
		/* Rekey before exhausting the counter; keep all queued/unacknowledged bytes. */
		link->status.session_valid = false;
		link->session_pending = false;
		const bool was_searching = link->status.state == ZLRS_STATE_SEARCHING;
		link_set_state(link, ZLRS_STATE_SEARCHING, now_ms);
		if (was_searching && link->status.cfg.role == ZLRS_ROLE_LEADER) {
			link_roll_session(link);
		}
		link->last_sync_ms = now_ms - link->status.cfg.sync_period_ms;
	}

	link->slot_idle = false;
	const bool pairing =
		link->status.state == ZLRS_STATE_PAIRING ||
		(link->status.state == ZLRS_STATE_SEARCHING && link->status.pair_cfm_pending);
	if (slot == ZLRS_SLOT_DATA_A) {
		link->status.frame_index++;
	}
	if (pairing) {
		link->slot_idle = link_pair_advance(link);
	} else if (link->status.state == ZLRS_STATE_CONNECTED) {
		advance_hops(link, 0U, 1U);
	} else if (link->status.state == ZLRS_STATE_SEARCHING &&
		   link->status.cfg.role == ZLRS_ROLE_LEADER && !link->status.session_valid &&
		   !link->session_pending) {
		link_roll_session(link);
	}
	return true;
}

void zlrs_link_skip_slot(zlrs_link_t *link, uint8_t slot)
{
	advance_grant(link, slot);
	link->slot = slot;
	if (slot == ZLRS_SLOT_DATA_A) {
		link->status.frame_index++;
	}
	advance_hops(link, 0U, 1U);
}

void zlrs_link_skip_frames(zlrs_link_t *link, uint32_t frames)
{
	if (frames == 0U) {
		return;
	}
	if (frames == 1U) {
		advance_grant(link, ZLRS_SLOT_DATA_A);
		advance_grant(link, ZLRS_SLOT_DATA_B);
	} else {
		link->grant_slots = 0U;
		link->arq_cursor = 0U;
	}
	link->slot = ZLRS_SLOT_DATA_B;
	link->status.frame_index += frames;
	advance_hops(link, frames, 0U);
}

void zlrs_link_tx_started(zlrs_link_t *link, uint32_t now_ms)
{
	if (!link->status.busy || !link->req.is_tx || link->req_started) {
		return;
	}
	link->req_started = true;
	const uint8_t type = link->req.buf[0] & ZLRS_FRAME_TYPE_MASK;
	if (type == ZLRS_PKT_PAIR_CFM) {
		link->status.pair_cfm_sent++;
	} else if (type == ZLRS_PKT_SESS_CFM && link->status.state == ZLRS_STATE_SEARCHING) {
		link_set_state(link, ZLRS_STATE_CONNECTED, now_ms);
	}
	if (type <= ZLRS_PKT_DATA_F2L && link->status.cfg.arq &&
	    link->req.size > ZLRS_DATA_HEADROOM + zlrs_profile_tag_len(link->status.cfg.profile)) {
		if (link->status.cfg.burst && link->arq_cursor == link->status.arq_used) {
			link->window_first_ms[link->status.arq_used++] = now_ms;
		}
		if (!link->arq_launched) {
			link->arq_first_sent_ms = now_ms;
		}
		link->arq_launched = true;
		link->arq_sent_ms = now_ms;
	}
}

void zlrs_link_complete(zlrs_link_t *link, int status, uint16_t rx_len, int16_t rssi, int8_t snr,
			uint32_t now_ms)
{
	if (!link->status.busy) {
		return;
	}
	if (status == ZLRS_RADIO_OK) {
		zlrs_link_tx_started(link, now_ms);
	}
	const bool was_tx = link->req.is_tx;
	const uint8_t slot = (link->slot < ZLRS_SLOT_COUNT) ? link->slot : 0U;

	link->status.busy = false;

	if (status != ZLRS_RADIO_OK) {
		link->status.stats.radio_fail++;
		link->status.stats.slot_fail[slot]++;
		if (was_tx) {
			link->status.stats.tx_cancelled_frames += !link->req_started;
			link->status.stats.tx_failed_frames += link->req_started;
			link_complete_data(link, false, now_ms);
		}
		return;
	}

	if (was_tx) {
		link->status.stats.slot_tx[slot]++;
		link->status.stats.tx_frames++;
		link->status.stats.tx_bytes =
			(uint32_t)(link->status.stats.tx_bytes + link->req.size);
		link_complete_data(link, true, now_ms);
		return;
	}

	link->status.stats.slot_rx[slot]++;
	if (rx_len > 0U && rssi != 0) {
		if (link->status.stats.rssi_min == 0 || rssi < link->status.stats.rssi_min) {
			link->status.stats.rssi_min = rssi;
		}
		if (link->status.stats.rssi_max == 0 || rssi > link->status.stats.rssi_max) {
			link->status.stats.rssi_max = rssi;
		}
	}
	if (rx_len > 0U) {
		link->status.stats.slot_hit[slot]++;
		if (handle_rx(link, rx_len, now_ms)) {
			link->status.stats.last_rssi = rssi;
			link->status.stats.last_snr = snr;
			link->status.accepted_rx_events++;
		}
	}
}

const char *zlrs_link_state_name(zlrs_link_state_t state)
{
	static const char *const names[] = {
		[ZLRS_STATE_UNCONFIGURED] = "unconfigured", [ZLRS_STATE_UNPAIRED] = "unpaired",
		[ZLRS_STATE_PAIRING] = "pairing",           [ZLRS_STATE_SEARCHING] = "searching",
		[ZLRS_STATE_CONNECTED] = "connected",
	};
	return (unsigned int)state < ARRAY_SIZE(names) && names[state] != NULL ? names[state]
									       : "unknown";
}
