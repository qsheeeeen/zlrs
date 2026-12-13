/*
 * Link layer: one instance per link, running the state machine and superframe slots.
 *
 * Each superframe: advance, plan and finalize produce a transaction; the caller runs it and
 * zlrs_link_complete() closes it; slot advancement handles state deadlines.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once
#include "platform/timing.h"

#include <stdalign.h>
#include <stdbool.h>
#include <stdint.h>

#include "link/radio.h"
#include "proto/crypto.h"
#include "proto/fhss.h"
#include "proto/frame.h"
#include "proto/limits.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Peers share no slot phase while pairing, so each step repeats until the next arrives.
 * The initiator sends this many PAIR_CFM before completing the handshake.
 */
#define ZLRS_PAIR_CFM_REPEATS    16U
/* Frames between two listen windows on the pairing channel while SEARCHING (see the DATA slot) */
#define ZLRS_PAIR_SCAN_FRAMES    4U
/*
 * Session confirm window. Same story as pairing: the two ends only share a slot phase once the
 * session is up. For this long after entering CONNECTED the initiator keeps listening on the sync
 * channel, where a responder that missed the confirm is still repeating its answer, and answers
 * each repeat with another confirm.
 */
#define ZLRS_SESS_CONFIRM_MS     500U
#define ZLRS_DATA_CONFIRM_FRAMES 16U

#include "link/state.h"

/* Completion status: the port layer folds the radio result into these two */
#define ZLRS_RADIO_OK   0
#define ZLRS_RADIO_FAIL 1

typedef struct {
	zlrs_role_t role;
	zlrs_region_id_t region;
	zlrs_profile_t profile;
	zlrs_phy_t phy;
	int8_t tx_power_dbm;
	int8_t pair_tx_power_dbm; /* Dedicated setpoint for every pairing transmission. */
	uint16_t sync_period_ms;  /* SYNC period while SEARCHING */
	uint16_t pair_period_ms;  /* PAIR_REQ repeat period */
	uint16_t pair_window_ms;  /* pairing window */
	uint16_t data_mtu;        /* data frame payload cap */
	uint8_t arq;              /* 1 = passthrough uses the ARQ profile, 0 = best-effort */
	/* ARQ retransmit timeout (ms). 0 = ZLRS_ARQ_TIMEOUT_MS, right for sub-ms FLRC frames */
	uint16_t arq_timeout_ms;
	uint16_t feedback_period_ms; /* empty DATA heartbeat while idle; 0 disables it */
	/* Safe observation gap for the one-bit quality marker; 0 uses 1000 ms. */
	uint32_t lq_feedback_gap_ms;
	/*
	 * Per-frame hopping. 0 = stay on the sync channel (entry 0 of the hop table), which is how
	 * layer isolation looks at timing and the hop table separately.
	 */
	uint8_t hopping;
	/*
	 * Periodic SYNC interval while connected, in frames. 0 = no periodic resync (the hop index
	 * is only aligned when the link comes up); >0 = a SYNC every this many frames lets the peer
	 * correct drift and notice a peer that changed sessions (reboot/re-pair) and re-handshake.
	 */
	uint16_t resync_every_n;
	bool automatic_band;
	bool burst; /* v15, authenticated cumulative ACKs */
} zlrs_link_cfg_t;

typedef struct {
	/* True only after the entire packet has been accepted; false keeps its ACK unchanged. */
	bool (*on_data)(void *ctx, const uint8_t *data, uint16_t len);
	void (*on_state)(void *ctx, zlrs_link_state_t state);
	void *ctx;
} zlrs_link_events_t;

typedef struct {
	uint32_t tx_frame_builds;     /* Finalized wire frames, including cancelled attempts. */
	uint32_t tx_cancelled_frames; /* Finalized but never launched. */
	uint32_t tx_failed_frames;    /* Launched, local completion failed or timed out. */
	uint32_t tx_auth_tags;        /* TX authentication only; RX validation is separate. */
	uint32_t tx_frames;
	uint32_t tx_bytes;
	uint32_t tx_data_frames;
	uint32_t tx_data_bytes; /* User bytes on air, including retransmissions. */
	uint32_t tx_full_data_frames;
	uint32_t tx_ack_only_frames;
	/* ACK coverage, confirmation delay and time spent waiting for ACKs. */
	uint32_t tx_data_ack_frames;
	uint32_t tx_arq_wait_stalls;
	zlrs_timing_t tx_retry_age_ms;
	zlrs_timing_t tx_ack_delay_ms;
	uint32_t tx_ack_delay_ms_sum;
	uint32_t tx_ack_entries;
	uint32_t rx_frames;
	uint32_t rx_bytes;
	/* Transactions per DATA direction (ZLRS_SLOT_*): sent, listened, heard a frame, failed */
	uint32_t slot_tx[ZLRS_SLOT_COUNT];
	uint32_t slot_rx[ZLRS_SLOT_COUNT];
	uint32_t slot_hit[ZLRS_SLOT_COUNT];
	uint32_t slot_fail[ZLRS_SLOT_COUNT];
	uint32_t rx_bad_tag;
	uint32_t rx_bad_frame;
	uint32_t rx_dup;
	uint32_t rx_out_of_order;   /* ARQ: drops caused by sequence-number jumps */
	uint32_t tx_retries;        /* ARQ: retransmissions */
	uint32_t tx_arq_retry_runs; /* ARQ: long retry runs (bytes are kept) */
	uint32_t rx_syncs;          /* SYNC frames received */
	uint32_t tx_syncs;          /* SYNC frames sent */
	uint32_t sess_resp_rx;      /* Leader: peer answered a SYNC */
	uint32_t sess_resp_tx;      /* Follower: answered a SYNC */
	uint32_t sess_cfm_rx;       /* Follower: session confirmed */
	uint32_t sess_cfm_tx;       /* Leader: confirmations sent */
	uint32_t hop_resync;        /* hop-index corrections received through SYNC */
	uint32_t hop_advances;      /* times this link moved its hop index by itself */
	/* Pairing handshake frames sent and received, per message type: this handshake loses frames
	 */
	uint32_t pair_req_tx;
	uint32_t pair_resp_tx;
	uint32_t pair_cfm_tx;
	uint32_t pair_req_rx;
	uint32_t pair_resp_rx;
	uint32_t pair_cfm_rx;
	uint32_t pair_rejects; /* pairing frames that arrived with a foreign id or nonce */
	uint32_t radio_fail;
	int16_t last_rssi;
	int16_t rssi_min; /* weakest and strongest frame heard: the bench looks at the spread */
	int16_t rssi_max;
	int8_t last_snr; /* the radio stack cannot provide it under FLRC */
	/* Uplink quality: frames really received in the last window vs. what the sequence predicts
	 */
	uint8_t lq_percent;     /* 127 until the first complete window. */
	uint32_t lq_generation; /* RAM only: completed windows since session/radio reset. */
	uint16_t lq_rx;
	uint16_t lq_expected;
	/* Passthrough backpressure: bytes dropped because the air-side queue was full */
	uint32_t data_drop_bytes;
} zlrs_link_stats_t;

/* Logical byte budget includes queued and unacknowledged DATA. Packet storage
 * adds head/tag/alignment room and one short retained packet. Production MTUs
 * are >=128; smaller diagnostic MTUs may reach the descriptor bound first. */
#define ZLRS_LINK_TX_QUEUE_LEN    4096U
#define ZLRS_LINK_TX_POOL_MIN_MTU 128U
#define ZLRS_LINK_TX_PACKETS                                                                       \
	((ZLRS_LINK_TX_QUEUE_LEN + ZLRS_LINK_TX_POOL_MIN_MTU - 1U) / ZLRS_LINK_TX_POOL_MIN_MTU + 1U)
#define ZLRS_DATA_HEADROOM (ZLRS_FRAME_HDR_LEN + ZLRS_DATA_PREFIX_LEN)
#define ZLRS_LINK_TX_STORAGE_LEN                                                                   \
	(ZLRS_LINK_TX_QUEUE_LEN + 2U * ZLRS_FRAME_MAX_LEN +                                        \
	 ZLRS_LINK_TX_PACKETS * (ZLRS_DATA_HEADROOM + ZLRS_TAG_LEN + 3U))

/* Keep a single logical packet identity across automatic PHY changes. */
#define ZLRS_AUTO_SHORT_MTU (ZLRS_LORA_FRAME_MAX_LEN - ZLRS_DATA_HEADROOM - ZLRS_TAG_LEN)
#define ZLRS_AUTO_FAST_MTU  307U

static inline uint16_t zlrs_link_auto_mtu(zlrs_region_id_t region, zlrs_phy_t phy)
{
	return region == ZLRS_REGION_ISM2400 && phy == ZLRS_PHY_FLRC_2600 ? ZLRS_AUTO_FAST_MTU
									  : ZLRS_AUTO_SHORT_MTU;
}

typedef struct {
	uint16_t len;
	bool sealed;
} zlrs_tx_packet_t;

/* One normal TX, one borrowed TX and one normal TX before the next ACK. */
#define ZLRS_ARQ_WINDOW      3U
#define ZLRS_ARQ_TIMEOUT_MS  30U
/* Count long retry runs for diagnostics; continue retransmitting without resetting progress. */
#define ZLRS_ARQ_MAX_RETRIES 64U

typedef enum {
	ZLRS_OP_IDLE,
	ZLRS_OP_RX,
	ZLRS_OP_TX,
} zlrs_link_op_t;

/* A read-only decision valid until the owner's next link mutation. */
typedef struct {
	zlrs_link_op_t op;
	zlrs_pkt_type_t type;
	zlrs_radio_req_t radio; /* No buffer reference until finalization. */
	uint32_t frame_index;
	uint32_t now_ms;
	uint8_t slot;
	bool arq_wait;
} zlrs_link_plan_t;

/* Canonical non-secret link state. Owner-thread views expire at the next mutation. */
typedef struct {
	zlrs_link_cfg_t cfg;
	zlrs_link_stats_t stats;
	uint8_t dev_id[ZLRS_DEV_ID_LEN];
	bool paired;
	zlrs_pairing_t pairing;
	bool session_valid;
	uint32_t sess_nonce_leader;   /* Leader nonce */
	uint32_t sess_nonce_follower; /* Follower nonce */
	bool sess_cfm_due;            /* Leader: SESS_CFM due in slot A */
	zlrs_link_state_t state;
	uint32_t last_rx_ms;
	uint32_t accepted_rx_events;
	uint32_t last_rx_frame; /* Authenticated DATA hop epoch, for sparse-SYNC reacquisition. */
	uint32_t pair_nonce;    /* pairing: initiator nonce_a */
	uint32_t pair_nonce_b;  /* pairing: responder nonce_b */
	bool pair_cfm_pending;  /* Leader got PAIR_RESP: PAIR_CFM due in slot A */
	uint8_t pair_cfm_sent;  /* PAIR_CFM of this handshake already sent */
	uint32_t frame_index;   /* DATA_A slots run */
	zlrs_fhss_t fhss;
	zlrs_band_plan_t band_plan;
	bool radio_acquiring;
	bool radio_sync_seen;
	uint16_t queue_count; /* User bytes, including the packet awaiting ACK. */
	uint8_t arq_seq;
	uint8_t arq_used;
	int16_t peer_rssi_dbm;
	uint8_t peer_lq_percent;
	uint32_t peer_lq_generation; /* RAM only: +1 new window, +2 uncertain baseline. */
	uint32_t last_peer_feedback_ms;
	uint8_t arq_rx_seq;
	bool arq_ack_pending;
	bool busy;
} zlrs_link_status_t;

/* Policy consumers borrow the same facts with an explicit observation clock. */
typedef struct {
	const zlrs_link_status_t *link;
	uint32_t now_ms, settle_ms;
} zlrs_link_observation_t;

typedef struct {
	zlrs_link_status_t status;
	bool (*random)(void *ctx, uint32_t *out);
	void *random_ctx;
	zlrs_link_events_t ev;

	/* configuration and keys */
	uint8_t root_key[ZLRS_KEY_LEN];
	uint8_t auth_key[ZLRS_KEY_LEN];
	/*
	 * The two nonces exchanged while pairing (initiator first) feed the pair_key derivation and
	 * are stored with the pairing record: every pairing replaces them, so old captures can no
	 * longer reproduce a session.
	 */
	uint8_t pair_key[ZLRS_KEY_LEN];
	/*
	 * Per-frame tag keys are direction-split (sender -> receiver) with both dev_ids as context:
	 * out tags our frames (local id first), in verifies the peer's (peer id first).
	 * Each end derives both with no negotiation and no roles. One shared key would let our own
	 * frames pass verification when reflected.
	 */
	uint8_t link_auth_out[ZLRS_KEY_LEN];
	uint8_t link_auth_in[ZLRS_KEY_LEN];
	uint8_t sync_word[ZLRS_SYNC_WORD_LEN];
	uint8_t session_key_out[ZLRS_KEY_LEN];
	uint8_t session_key_in[ZLRS_KEY_LEN];
	/*
	 * Session setup mirrors pairing. The initiator offers nonce_leader,
	 * the responder answers with nonce_follower, both feed the KDF, and the last message
	 * carries nonce_follower to prove the peer derived the same key. Follower only adopts the
	 * session after that proof, so replaying an old SYNC yields no old session key.
	 */
	bool session_pending;     /* Leader waits for response; Follower waits for confirm */
	uint32_t sess_rx_seq;     /* Candidate handshake's receive baseline. */
	bool sess_nonce_valid;    /* A local nonce has been drawn before, including zero. */
	bool sess_ack_due;        /* Received DATA: session-key authenticated empty ACK due */
	uint32_t sess_sync_frame; /* Last DATA confirm's shared frame index. */

	/* Pending handshake identity is never exposed as the committed peer above. */
	uint8_t pair_peer_id[ZLRS_DEV_ID_LEN];

	/* state and timing */
	uint32_t state_ms;
	uint32_t last_sync_ms;
	uint32_t last_pair_tx_ms;

	bool pair_request_valid; /* A responder request exists, including nonce_a == 0. */
	bool pair_nonce_valid;   /* A local pairing nonce exists independently of pending state. */
	uint32_t pair_rx_seq;    /* Pairing exchange's receive baseline. */
	uint32_t pair_tx_seq;    /* Pairing attempts, including delayed confirms after pairing. */

	/* sequence numbers and hopping */
	uint32_t tx_seq; /* Next attempt, starting at one; never wraps. */
	uint32_t last_rx_seq;
	uint32_t lq_last_seq;
	bool band_announced;

	/* Packet FIFO: storage is partitioned into aligned slots at the configured MTU.
	 * All packets in flight are sealed. Only the unsealed tail is appendable. */
	alignas(uint32_t) uint8_t tx_storage[ZLRS_LINK_TX_STORAGE_LEN];
	zlrs_tx_packet_t tx_packets[ZLRS_LINK_TX_PACKETS];
	uint16_t tx_packet_count;
	uint16_t tx_pool_mtu;
	uint16_t tx_pool_limit;
	uint16_t tx_claim_len;
	uint16_t tx_claim_index;
	uint16_t queue_head; /* Packet index, not a byte offset. */

	/* v15 Go-Back-N. Offsets are relative to queue_head until the next RX. */
	uint8_t arq_cursor;
	uint32_t window_first_ms[ZLRS_ARQ_WINDOW];
	/* Countdown including the current slot. A grant reverses exactly one slot. */
	uint8_t grant_slots;
	bool offer_slot;
	uint32_t last_payload_ms;
	/* v13 retains one packet until the peer ACK bit changes. */
	uint32_t arq_first_sent_ms;
	/* Retransmissions preserve the data sequence and payload. */
	bool arq_launched;     /* At least one attempt reached SET_TX. */
	bool arq_local_failed; /* No successful local TX: retry at the next legal opportunity. */
	uint8_t arq_retries;
	uint32_t arq_sent_ms;
	uint32_t last_feedback_tx_ms;
	bool peer_lq_toggle;
	/* ARQ receiver: ACK encodes the next expected sequence modulo 2 or 16. */
	bool arq_rx_started;
	/* A prefix receipt never retires the original queued packet. */
	bool tx_prefix_acked;
	bool rx_prefix_ready;
	uint8_t reassembly[ZLRS_AUTO_FAST_MTU];

	/* Control/fragment scratch and independently owned RX storage. */
	/* Word alignment keeps the hardware SHA backend on its word-feed path. */
	alignas(uint32_t) uint8_t tx_buf[ZLRS_LORA_FRAME_MAX_LEN];
	alignas(uint32_t) uint8_t rx_buf[ZLRS_FRAME_MAX_LEN];

	/* transaction to submit next */
	zlrs_radio_req_t req;
	bool req_started;
	bool slot_idle; /* State transition consumes this slot without radio work. */
	uint8_t slot;   /* ZLRS_SLOT_*: the slot the pending transaction serves (stats and logs) */
	uint32_t slot_ms; /* Current slot time, used for the session-confirm slot B window. */
} zlrs_link_t;

/* Storage layout permits static allocation; frontends consume const owner-thread views. */
/* Read-only views are valid on the link owner thread; do not retain across async work. */

/* Only nonce generation is injected; the caller executes each returned radio request. */
void zlrs_link_init(zlrs_link_t *link, const zlrs_link_cfg_t *cfg,
		    bool (*random)(void *ctx, uint32_t *out), void *random_ctx,
		    const zlrs_link_events_t *events);

/* Safe between transactions: retune and acquire at now_ms, preserving session/ARQ/queues. */
bool zlrs_link_reconfigure_radio(zlrs_link_t *link, const zlrs_link_cfg_t *cfg, uint32_t now_ms);
bool zlrs_link_plan_radio(zlrs_link_t *link, bool target_subg, zlrs_phy_t target_phy,
			  uint32_t switch_frame);
void zlrs_link_acquire_radio(zlrs_link_t *link, uint32_t now_ms);
/* RF verifies physical phase after a valid SYNC/confirm, before reverse DATA proof. */
bool zlrs_link_radio_captured(zlrs_link_t *link);

/* Advance the assigned slot once, then inspect a read-only operation plan.
 * Selection/finalization run in the owner without intervening link mutations. */
bool zlrs_link_next_tx_slot(const zlrs_link_t *link, uint8_t slot);
bool zlrs_link_advance_slot(zlrs_link_t *link, uint8_t slot, uint32_t now_ms);
void zlrs_link_plan(const zlrs_link_t *link, zlrs_link_plan_t *plan);
const zlrs_radio_req_t *zlrs_link_finalize(zlrs_link_t *link, const zlrs_link_plan_t *plan);

/* Advance a missed slot without building a packet, consuming data or changing session state. */
void zlrs_link_skip_slot(zlrs_link_t *link, uint8_t slot);
/* Skip whole frames starting with DATA_A, preserving the hop cadence. */
void zlrs_link_skip_frames(zlrs_link_t *link, uint32_t frames);

/* Call after successful SET_TX. Successful completion also supplies a fallback
 * for radios without a separate launch notification. */
void zlrs_link_tx_started(zlrs_link_t *link, uint32_t now_ms);

/* Close the pending radio transaction once; ignore duplicate completions. */
void zlrs_link_complete(zlrs_link_t *link, int status, uint16_t rx_len, int16_t rssi, int8_t snr,
			uint32_t now_ms);

bool link_new_nonce(const zlrs_link_t *link, uint32_t previous, bool *have_previous, uint32_t *out);
uint32_t link_sync_freq_hz(const zlrs_link_t *link);
uint32_t link_slot_freq_hz(const zlrs_link_t *link);
void link_set_state(zlrs_link_t *link, zlrs_link_state_t state, uint32_t now_ms);
uint16_t link_build_frame(zlrs_link_t *link, zlrs_frame_t *frame, uint8_t *buf, uint16_t data_len);
void link_plan_rx(const zlrs_link_t *link, zlrs_link_plan_t *plan, uint32_t freq,
		  uint8_t sync_slot);
void link_plan_tx(const zlrs_link_t *link, zlrs_link_plan_t *plan, uint8_t type, uint16_t data_len);
bool link_band_plan_valid(const zlrs_link_t *link, const zlrs_band_plan_t *plan,
			  uint32_t frame_index);
void link_adopt_band_plan(zlrs_link_t *link, const zlrs_band_plan_t *plan);

#ifdef __cplusplus
}
#endif
