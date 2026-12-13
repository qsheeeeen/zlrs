/* SPDX-License-Identifier: Apache-2.0 */
#include "proto/frame.h"
#include "proto/mod.h"
#include <string.h>
#include <zephyr/sys/byteorder.h>

_Static_assert(ZLRS_PKT_SESS_CFM == ZLRS_FRAME_TYPE_MASK, "eight types require three bits");
_Static_assert(ZLRS_PROTO_VERSION <= 15U && ZLRS_BURST_VERSION <= 15U,
	       "SYNC version requires a new format above 15");
_Static_assert(ZLRS_PROFILE_P1 == 1, "SYNC profile has one bit for P0/P1");

const zlrs_packet_layout_t zlrs_packet_layouts[ZLRS_FRAME_TYPE_MASK + 1U] = {
	[ZLRS_PKT_DATA_L2F] = {ZLRS_DATA_PREFIX_LEN, ZLRS_AUTH_DATA},
	[ZLRS_PKT_DATA_F2L] = {ZLRS_DATA_PREFIX_LEN, ZLRS_AUTH_DATA},
	[ZLRS_PKT_SYNC] = {15U, ZLRS_AUTH_LINK},
	[ZLRS_PKT_PAIR_REQ] = {8U, ZLRS_AUTH_ROOT},
	[ZLRS_PKT_PAIR_RESP] = {16U, ZLRS_AUTH_ROOT},
	[ZLRS_PKT_PAIR_CFM] = {16U, ZLRS_AUTH_ROOT},
	[ZLRS_PKT_SESS_RESP] = {8U, ZLRS_AUTH_LINK},
	[ZLRS_PKT_SESS_CFM] = {15U, ZLRS_AUTH_SESSION},
};

static void encode_band_plan(uint8_t *p, const zlrs_band_plan_t *plan)
{
	p[0] = plan->region | (plan->automatic << 3U) | (plan->target_subg << 4U);
	sys_put_le32(plan->switch_frame, p + 1U);
	p[5] = plan->phy | (plan->target_phy << 3U);
}

static bool decode_band_plan(zlrs_band_plan_t *plan, const uint8_t *p)
{
	if ((p[0] & 0xe0U) != 0U || (p[0] & 7U) >= ZLRS_REGION_COUNT || (p[5] & 0xc0U) != 0U ||
	    (p[5] & 7U) >= ZLRS_PHY_COUNT || ((p[5] >> 3U) & 7U) >= ZLRS_PHY_COUNT) {
		return false;
	}
	*plan = (zlrs_band_plan_t){.region = p[0] & 7U,
				   .automatic = (p[0] >> 3U) & 1U,
				   .target_subg = (p[0] >> 4U) & 1U,
				   .phy = p[5] & 7U,
				   .target_phy = (p[5] >> 3U) & 7U,
				   .switch_frame = sys_get_le32(p + 1U)};
	return plan->automatic || plan->switch_frame == 0U;
}

static bool payload_len_valid(uint8_t type, uint16_t payload_len)
{
	return type <= ZLRS_FRAME_TYPE_MASK &&
	       (type <= ZLRS_PKT_DATA_F2L
			? payload_len >= ZLRS_DATA_PREFIX_LEN && payload_len <= ZLRS_PAYLOAD_MAX_LEN
			: payload_len == zlrs_packet_layouts[type].payload_len);
}

uint16_t zlrs_frame_encode(const zlrs_frame_t *frame, uint8_t *buf, uint16_t cap, uint16_t len,
			   uint8_t tag_len)
{
	if (frame == NULL || buf == NULL || frame->seq == 0U || len > cap ||
	    len > ZLRS_FRAME_MAX_LEN || len < ZLRS_FRAME_HDR_LEN + tag_len ||
	    (tag_len != 0U && tag_len != ZLRS_TAG_LEN)) {
		return 0U;
	}
	const uint16_t payload_len = len - ZLRS_FRAME_HDR_LEN - tag_len;
	if (!payload_len_valid(frame->type, payload_len)) {
		return 0U;
	}
	buf[0] = frame->type;
	sys_put_le32(frame->seq, buf + 1U);
	uint8_t *const p = buf + ZLRS_FRAME_HDR_LEN;
	switch (frame->type) {
	case ZLRS_PKT_DATA_L2F:
	case ZLRS_PKT_DATA_F2L: {
		const zlrs_data_header_t *header = &frame->body.data.header;
		if (header->data_seq > ZLRS_DATA_SEQ_MASK || header->ack > ZLRS_BURST_ACK_MASK ||
		    (!header->burst && (header->grant || header->ack > 1U)) ||
		    (header->grant && payload_len != ZLRS_DATA_PREFIX_LEN) ||
		    header->lq_percent > ZLRS_LQ_VALUE_MASK) {
			return 0U;
		}
		buf[0] |= (header->burst ? ZLRS_DATA_BURST : 0U) | ((header->ack >> 1U) << 3U) |
			  (header->grant ? ZLRS_DATA_GRANT : 0U);
		p[0] = (header->data_seq << ZLRS_DATA_SEQ_SHIFT) |
		       (header->ack & ZLRS_DATA_ACK_MASK);
		p[1] = header->rssi_magnitude;
		p[2] = header->lq_percent | (header->lq_toggle ? ZLRS_LQ_TOGGLE_MASK : 0U);
		return len; /* Payload and tag belong to the reserved packet storage. */
	}
	case ZLRS_PKT_SYNC:
	case ZLRS_PKT_SESS_CFM: {
		const zlrs_schedule_frame_t *schedule = &frame->body.schedule;
		const bool sync = frame->type == ZLRS_PKT_SYNC;
		if (sync) {
			buf[0] |= (schedule->profile << ZLRS_SYNC_PROFILE_SHIFT) |
				  (schedule->version << ZLRS_SYNC_VERSION_SHIFT);
		}
		p[sync ? 0U : 4U] = schedule->hop_index;
		sys_put_le32(schedule->nonce, p + (sync ? 1U : 0U));
		sys_put_le32(schedule->frame_index, p + 5U);
		encode_band_plan(p + 9U, &schedule->band_plan);
		break;
	}
	case ZLRS_PKT_PAIR_REQ:
		memcpy(p, frame->body.pair.dev_a, ZLRS_DEV_ID_LEN);
		sys_put_le32(frame->body.pair.nonce_a, p + 4U);
		break;
	case ZLRS_PKT_PAIR_RESP:
	case ZLRS_PKT_PAIR_CFM: {
		const zlrs_pair_frame_t *const pair = &frame->body.pair;
		memcpy(p, pair->dev_a, ZLRS_DEV_ID_LEN);
		memcpy(p + 4U, pair->dev_b, ZLRS_DEV_ID_LEN);
		sys_put_le32(pair->nonce_a, p + 8U);
		sys_put_le32(pair->nonce_b, p + 12U);
		break;
	}
	case ZLRS_PKT_SESS_RESP:
		sys_put_le32(frame->body.sess_resp.nonce_leader, p);
		sys_put_le32(frame->body.sess_resp.nonce_follower, p + 4U);
		break;
	}
	return len;
}

bool zlrs_frame_decode(zlrs_frame_t *frame, const uint8_t *buf, uint16_t len, uint8_t tag_len)
{
	if (frame == NULL || buf == NULL || len < ZLRS_FRAME_HDR_LEN + tag_len ||
	    len > ZLRS_FRAME_MAX_LEN || (tag_len != 0U && tag_len != ZLRS_TAG_LEN)) {
		return false;
	}
	const uint8_t type = buf[0] & ZLRS_FRAME_TYPE_MASK;
	if ((type > ZLRS_PKT_SYNC && (buf[0] & ~ZLRS_FRAME_TYPE_MASK) != 0U) ||
	    sys_get_le32(buf + 1U) == 0U) {
		return false;
	}
	const uint16_t payload_len = len - ZLRS_FRAME_HDR_LEN - tag_len;
	if (!payload_len_valid(type, payload_len)) {
		return false;
	}
	const uint8_t *const p = buf + ZLRS_FRAME_HDR_LEN;
	*frame = (zlrs_frame_t){.type = type};
	frame->seq = sys_get_le32(buf + 1U);
	switch (frame->type) {
	case ZLRS_PKT_DATA_L2F:
	case ZLRS_PKT_DATA_F2L:
		if ((!(buf[0] & ZLRS_DATA_BURST) && buf[0] != type) ||
		    ((buf[0] & ZLRS_DATA_GRANT) && payload_len != ZLRS_DATA_PREFIX_LEN)) {
			return false;
		}
		frame->body.data = (zlrs_data_view_t){
			.header = {.data_seq = p[0] >> ZLRS_DATA_SEQ_SHIFT,
				   .ack = ((buf[0] >> 3U) & 7U) * 2U + (p[0] & ZLRS_DATA_ACK_MASK),
				   .grant = (buf[0] & ZLRS_DATA_GRANT) != 0U,
				   .burst = (buf[0] & ZLRS_DATA_BURST) != 0U,
				   .rssi_magnitude = p[1],
				   .lq_percent = p[2] & ZLRS_LQ_VALUE_MASK,
				   .lq_toggle = (p[2] & ZLRS_LQ_TOGGLE_MASK) != 0U},
			.bytes = p + ZLRS_DATA_PREFIX_LEN,
			.len = payload_len - ZLRS_DATA_PREFIX_LEN,
		};
		break;
	case ZLRS_PKT_SYNC:
	case ZLRS_PKT_SESS_CFM: {
		zlrs_schedule_frame_t *schedule = &frame->body.schedule;
		const bool sync = frame->type == ZLRS_PKT_SYNC;
		schedule->version = buf[0] >> ZLRS_SYNC_VERSION_SHIFT;
		schedule->profile = (buf[0] >> ZLRS_SYNC_PROFILE_SHIFT) & 1U;
		schedule->hop_index = p[sync ? 0U : 4U];
		schedule->nonce = sys_get_le32(p + (sync ? 1U : 0U));
		schedule->frame_index = sys_get_le32(p + 5U);
		return decode_band_plan(&schedule->band_plan, p + 9U);
	}
	case ZLRS_PKT_PAIR_REQ:
		memcpy(frame->body.pair.dev_a, p, ZLRS_DEV_ID_LEN);
		frame->body.pair.nonce_a = sys_get_le32(p + 4U);
		break;
	case ZLRS_PKT_PAIR_RESP:
	case ZLRS_PKT_PAIR_CFM: {
		zlrs_pair_frame_t *const pair = &frame->body.pair;
		memcpy(pair->dev_a, p, ZLRS_DEV_ID_LEN);
		memcpy(pair->dev_b, p + 4U, ZLRS_DEV_ID_LEN);
		pair->nonce_a = sys_get_le32(p + 8U);
		pair->nonce_b = sys_get_le32(p + 12U);
		break;
	}
	case ZLRS_PKT_SESS_RESP:
		frame->body.sess_resp.nonce_leader = sys_get_le32(p);
		frame->body.sess_resp.nonce_follower = sys_get_le32(p + 4U);
		break;
	}
	return true;
}
