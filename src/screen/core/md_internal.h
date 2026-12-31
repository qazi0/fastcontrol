#ifndef FASTCONTROL_SCREEN_CORE_MD_INTERNAL_H
#define FASTCONTROL_SCREEN_CORE_MD_INTERNAL_H

#include "screen/md_crypto.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_types.h"
#include "screen/md_wire.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MD_FEC_TX_RING_SHARDS    8192u
#define MD_FEC_RX_SLOTS          8u
#define MD_FEC_RX_MAX_PARITY     2400u
#define MD_FEC_DISCARD_HIST      16u

#define MD_REL_WINDOW            32u
#define MD_REL_MAX_CHUNK         1280u
#define MD_REL_MAX_QUEUE         128u
#define MD_REL_GENERAL_CAP       104u
#define MD_REL_INPUT_CAP         120u

/* Internal 32-byte BLAKE2b helper (implemented in md_crypto.c). */
void md_blake2b_256(const uint8_t *data, size_t len, uint8_t out[MD_KEY_LEN]);

/* ---- FEC Sender & NACK Retransmission Cache (zero alloc on hot path) ---- */

typedef struct MdTxShardSlot {
    bool valid;
    MdVideoShardHeader hdr;
    uint8_t payload[MD_MAX_VIDEO_PARITY_SHARD];
} MdTxShardSlot;

typedef struct MdFecSender {
    MdTxShardSlot *ring;
    size_t ring_cap;
    size_t ring_head;
    uint32_t current_loss_permille;
    uint32_t current_rtt_us;
} MdFecSender;

typedef MdStatus (*MdEmitShardFn)(void *ctx,
                                  const MdVideoShardHeader *hdr,
                                  const uint8_t *payload);

MdStatus md_fec_sender_init(MdFecSender *sender);
void md_fec_sender_reset(MdFecSender *sender);
void md_fec_sender_destroy(MdFecSender *sender);
void md_fec_sender_set_network(MdFecSender *sender, uint32_t loss_permille, uint32_t rtt_us);
void md_fec_sender_set_loss(MdFecSender *sender, uint32_t loss_permille);

MdStatus md_fec_sender_send_frame(MdFecSender *sender,
                                  const uint8_t *bitstream,
                                  size_t len,
                                  uint32_t frame_id,
                                  uint64_t pts_us,
                                  MdVideoCodec codec,
                                  uint16_t width,
                                  uint16_t height,
                                  uint8_t flags,
                                  MdEmitShardFn emit_fn,
                                  void *emit_ctx);

size_t md_fec_sender_handle_nack(MdFecSender *sender,
                                 const MdVideoNack *nack,
                                 MdEmitShardFn emit_fn,
                                 void *emit_ctx);

/* ---- Zero-Buffer Drop-Late-Frame Video Reassembler + XOR FEC + NACK ---- */

typedef struct MdRxFrameSlot {
    bool active;
    bool completed;
    size_t completed_len;
    uint32_t frame_id;
    uint64_t pts_us;
    uint64_t first_rx_us;
    uint64_t last_nack_us;
    uint8_t nack_rounds;
    uint16_t width;
    uint16_t height;
    uint16_t data_shards;
    uint16_t parity_shards;
    uint16_t highest_shard_seen;
    uint16_t received_data_shards;
    uint8_t codec;
    uint8_t flags;
    uint8_t *data_buf;
    size_t data_cap;
    uint16_t shard_len[MD_MAX_SHARDS_PER_FRAME];
    uint8_t data_present[(MD_MAX_SHARDS_PER_FRAME + 7u) / 8u];
    uint8_t *parity_buf;
    size_t parity_cap;
    uint16_t parity_len[MD_FEC_RX_MAX_PARITY];
    uint8_t parity_present[(MD_FEC_RX_MAX_PARITY + 7u) / 8u];
} MdRxFrameSlot;

typedef struct MdVideoReassembler {
    MdRxFrameSlot slots[MD_FEC_RX_SLOTS];
    uint32_t last_emitted_frame_id;
    bool has_emitted;
    uint32_t discarded_ids[MD_FEC_DISCARD_HIST];
    size_t discarded_head;
    size_t discarded_count;
    uint64_t last_idr_nack_us;
    uint64_t fec_recovered_total;
    uint64_t frames_completed_total;
    uint64_t frames_dropped_total;
    uint64_t shards_received_window;
    uint64_t shards_missing_window;
    uint64_t last_loss_sample_us;
    uint32_t loss_permille;
    uint32_t consecutive_drops;
    uint32_t rtt_us;
    bool pending_idr_recovery;
    uint32_t pending_idr_frame_id;
} MdVideoReassembler;

typedef void (*MdReasmEmitFrameFn)(void *ctx,
                                   const uint8_t *frame_data,
                                   size_t frame_len,
                                   uint32_t frame_id,
                                   uint64_t pts_us,
                                   MdVideoCodec codec,
                                   uint16_t width,
                                   uint16_t height,
                                   uint8_t flags);

typedef void (*MdReasmEmitNackFn)(void *ctx, const MdVideoNack *nack);

MdStatus md_video_reasm_init(MdVideoReassembler *r);
void md_video_reasm_reset(MdVideoReassembler *r);
void md_video_reasm_destroy(MdVideoReassembler *r);
void md_video_reasm_set_rtt_us(MdVideoReassembler *r, uint32_t rtt_us);

void md_video_reasm_push_shard(MdVideoReassembler *r,
                               const MdVideoShardHeader *hdr,
                               const uint8_t *payload,
                               uint64_t now_us,
                               MdReasmEmitFrameFn on_frame,
                               void *frame_ctx,
                               MdReasmEmitNackFn on_nack,
                               void *nack_ctx);

void md_video_reasm_tick(MdVideoReassembler *r,
                         uint64_t now_us,
                         MdReasmEmitNackFn on_nack,
                         void *nack_ctx);

void md_video_reasm_tick_ex(MdVideoReassembler *r,
                            uint64_t now_us,
                            MdReasmEmitFrameFn on_frame,
                            void *frame_ctx,
                            MdReasmEmitNackFn on_nack,
                            void *nack_ctx);

/* ---- Priority Reliable-Ordered Control Channel ---- */

typedef struct MdRelQueuedMsg {
    MdCtrlKind kind;
    bool high_priority;
    uint8_t *data;
    size_t len;
    size_t offset_sent;
} MdRelQueuedMsg;

typedef struct MdRelTxSlot {
    bool active;
    MdReliableHeader hdr;
    uint8_t payload[MD_REL_MAX_CHUNK];
    uint64_t last_tx_us;
    uint32_t rto_us;
    uint8_t retries;
    uint8_t sack_skips;
} MdRelTxSlot;

typedef struct MdRelRxSlot {
    bool active;
    MdReliableHeader hdr;
    uint8_t payload[MD_REL_MAX_CHUNK];
} MdRelRxSlot;

typedef struct MdReliableChannel {
    /* TX pending queue */
    MdRelQueuedMsg queue[MD_REL_MAX_QUEUE];
    size_t queue_count;

    /* TX sliding window */
    MdRelTxSlot tx_win[MD_REL_WINDOW];
    uint32_t tx_next_seq;
    uint32_t tx_unacked_base;
    uint32_t srtt_us;

    /* RX reorder window */
    MdRelRxSlot rx_win[MD_REL_WINDOW];
    uint32_t rx_next_seq;
    bool rx_seen_any;
    bool ack_dirty;
    uint64_t last_ack_tx_us;

    /* RX message reassembly */
    uint8_t *rx_msg_buf;
    size_t rx_msg_cap;
    size_t rx_msg_total;
    size_t rx_msg_received;
    MdCtrlKind rx_msg_kind;
    bool rx_msg_active;
} MdReliableChannel;

typedef MdStatus (*MdRelSendPacketFn)(void *ctx,
                                      uint8_t msg_type,
                                      const MdReliableHeader *hdr,
                                      const uint8_t *payload);

typedef MdStatus (*MdRelDeliverFn)(void *ctx,
                                   MdCtrlKind kind,
                                   const uint8_t *payload,
                                   size_t payload_len);

void md_reliable_init(MdReliableChannel *ch);
void md_reliable_reset(MdReliableChannel *ch);
void md_reliable_destroy(MdReliableChannel *ch);
void md_reliable_set_rtt_us(MdReliableChannel *ch, uint32_t rtt_us);

MdStatus md_reliable_enqueue(MdReliableChannel *ch,
                             MdCtrlKind kind,
                             const uint8_t *payload,
                             size_t payload_len);

MdStatus md_reliable_on_packet(MdReliableChannel *ch,
                               uint8_t msg_type,
                               const MdReliableHeader *hdr,
                               const uint8_t *payload,
                               uint64_t now_us,
                               MdRelDeliverFn on_deliver,
                               void *deliver_ctx);

MdStatus md_reliable_drain_pending(MdReliableChannel *ch,
                                   MdRelDeliverFn on_deliver,
                                   void *deliver_ctx);

bool md_reliable_has_ready_rx(const MdReliableChannel *ch);

void md_reliable_pump(MdReliableChannel *ch,
                      uint64_t now_us,
                      MdRelSendPacketFn send_fn,
                      void *send_ctx);

bool md_reliable_has_pending_work(const MdReliableChannel *ch);

/* ---- Adaptive Bitrate Controller ---- */

typedef struct MdAbrController {
    MdPathKind path_kind;
    MdQualityPreset preset;
    uint16_t configured_max_kbps;
    uint32_t host_max_kbps;
    uint32_t observed_tx_kbps;
    uint32_t min_kbps;
    uint32_t max_kbps;
    uint32_t target_kbps;
    uint32_t base_fps;
    uint32_t target_fps;
    uint32_t last_notified_kbps;
    uint32_t last_notified_fps;
    uint32_t srtt_us;
    uint32_t min_rtt_us;
    uint32_t loss_permille;
    uint64_t last_update_us;
    uint64_t last_notify_us;
    uint64_t last_congestion_us;
    uint32_t congestion_ceiling_kbps;
    uint64_t congestion_ceiling_set_us;
    uint8_t congested_streak;
    uint8_t severe_bloat_streak;
    uint8_t clean_streak;
    uint8_t rtt_spike_streak;
    bool has_observed_tx_kbps;
    bool ceiling_clamped;
    bool initialized;
} MdAbrController;

void md_abr_init(MdAbrController *abr,
                 MdPathKind path_kind,
                 MdQualityPreset preset,
                 uint16_t max_bitrate_kbps,
                 uint16_t target_fps);

void md_abr_set_path(MdAbrController *abr, MdPathKind path_kind);
void md_abr_set_stream_config(MdAbrController *abr, const MdStreamConfig *cfg);
void md_abr_set_host_max_kbps(MdAbrController *abr, uint32_t host_max_kbps);
void md_abr_set_observed_tx_kbps(MdAbrController *abr, uint32_t tx_kbps);

bool md_abr_on_feedback(MdAbrController *abr,
                        uint32_t rtt_us,
                        uint32_t loss_permille,
                        uint64_t now_us,
                        uint32_t *out_target_kbps,
                        uint32_t *out_target_fps);

#endif /* FASTCONTROL_SCREEN_CORE_MD_INTERNAL_H */
