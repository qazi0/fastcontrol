#include "md_endian.h"
#include "md_internal.h"

#include <stdlib.h>
#include <string.h>

#define MD_FEC_FRAME_DEADLINE_US  240000u
#define MD_FEC_IDR_COOLDOWN_US    300000u
#define MD_FEC_INIT_DATA_CAP      (256u * 1024u)
#define MD_FEC_INIT_PARITY_SLOTS  64u

static inline bool md_bit_get(const uint8_t *bits, uint16_t idx) {
    return ((bits[idx >> 3u] >> (idx & 7u)) & 1u) != 0u;
}

static inline void md_bit_set(uint8_t *bits, uint16_t idx) {
    bits[idx >> 3u] = (uint8_t)(bits[idx >> 3u] | (uint8_t)(1u << (idx & 7u)));
}

static inline bool md_frame_after(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

/* Strided/interleaved FEC group mapping: shards g, g + P, g + 2P, ... share parity group g.
 * Every consecutive burst loss of up to P packets hits each group at most once (0-RTT recovery). */
static inline uint16_t md_shard_to_group(uint16_t shard_idx, uint16_t parity_shards) {
    return (uint16_t)(shard_idx % parity_shards);
}

static bool md_slot_ensure_capacity(MdRxFrameSlot *slot,
                                    uint16_t data_shards,
                                    uint16_t parity_shards) {
    size_t need_data = (size_t)data_shards * MD_MAX_VIDEO_DATA_SHARD;
    size_t max_data = (size_t)MD_MAX_SHARDS_PER_FRAME * MD_MAX_VIDEO_DATA_SHARD;
    if (need_data > max_data) {
        return false;
    }
    if (need_data > slot->data_cap) {
        size_t next_cap = (slot->data_cap > 0u) ? slot->data_cap : MD_FEC_INIT_DATA_CAP;
        while (next_cap < need_data) {
            next_cap = (next_cap > max_data / 2u) ? max_data : (next_cap * 2u);
        }
        uint8_t *nb = (uint8_t *)realloc(slot->data_buf, next_cap);
        if (!nb) {
            return false;
        }
        slot->data_buf = nb;
        slot->data_cap = next_cap;
    }

    uint16_t pslots = (parity_shards > MD_FEC_RX_MAX_PARITY)
                        ? (uint16_t)MD_FEC_RX_MAX_PARITY
                        : parity_shards;
    size_t need_parity = (size_t)pslots * MD_MAX_VIDEO_PARITY_SHARD;
    size_t max_parity = (size_t)MD_FEC_RX_MAX_PARITY * MD_MAX_VIDEO_PARITY_SHARD;
    if (need_parity > slot->parity_cap) {
        size_t next_pcap = (slot->parity_cap > 0u)
                             ? slot->parity_cap
                             : ((size_t)MD_FEC_INIT_PARITY_SLOTS * MD_MAX_VIDEO_PARITY_SHARD);
        while (next_pcap < need_parity) {
            next_pcap = (next_pcap > max_parity / 2u) ? max_parity : (next_pcap * 2u);
        }
        uint8_t *np = (uint8_t *)realloc(slot->parity_buf, next_pcap);
        if (!np) {
            return false;
        }
        slot->parity_buf = np;
        slot->parity_cap = next_pcap;
    }
    return true;
}

/* ---- Sender ---- */

MdStatus md_fec_sender_init(MdFecSender *sender) {
    if (!sender) {
        return MD_ERR_INVALID_ARG;
    }
    memset(sender, 0, sizeof(*sender));
    sender->ring = (MdTxShardSlot *)calloc(MD_FEC_TX_RING_SHARDS, sizeof(MdTxShardSlot));
    if (!sender->ring) {
        return MD_ERR_NOMEM;
    }
    sender->ring_cap = MD_FEC_TX_RING_SHARDS;
    sender->ring_head = 0u;
    sender->current_loss_permille = 0u;
    sender->current_rtt_us = 0u;
    return MD_OK;
}

void md_fec_sender_reset(MdFecSender *sender) {
    if (!sender || !sender->ring) {
        return;
    }
    for (size_t i = 0u; i < sender->ring_cap; ++i) {
        sender->ring[i].valid = false;
    }
    sender->ring_head = 0u;
    sender->current_loss_permille = 0u;
    sender->current_rtt_us = 0u;
}

void md_fec_sender_destroy(MdFecSender *sender) {
    if (!sender) {
        return;
    }
    free(sender->ring);
    memset(sender, 0, sizeof(*sender));
}

void md_fec_sender_set_network(MdFecSender *sender, uint32_t loss_permille, uint32_t rtt_us) {
    if (!sender) {
        return;
    }
    sender->current_loss_permille = loss_permille;
    sender->current_rtt_us = rtt_us;
}

void md_fec_sender_set_loss(MdFecSender *sender, uint32_t loss_permille) {
    if (!sender) {
        return;
    }
    md_fec_sender_set_network(sender, loss_permille, sender->current_rtt_us);
}

static void md_fec_ring_store(MdFecSender *sender,
                              const MdVideoShardHeader *hdr,
                              const uint8_t *payload) {
    if (!sender->ring || sender->ring_cap == 0u) {
        return;
    }
    MdTxShardSlot *slot = &sender->ring[sender->ring_head];
    slot->valid = true;
    slot->hdr = *hdr;
    if (hdr->payload_len > 0u) {
        memcpy(slot->payload, payload, hdr->payload_len);
    }
    sender->ring_head = (sender->ring_head + 1u) % sender->ring_cap;
}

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
                                  void *emit_ctx) {
    if (!sender || !bitstream || len == 0u || len > MD_MAX_VIDEO_FRAME_LEN || !emit_fn) {
        return MD_ERR_INVALID_ARG;
    }

    size_t d_count = (len + MD_MAX_VIDEO_DATA_SHARD - 1u) / MD_MAX_VIDEO_DATA_SHARD;
    if (d_count == 0u || d_count > MD_MAX_SHARDS_PER_FRAME) {
        return MD_ERR_INVALID_ARG;
    }
    uint16_t data_shards = (uint16_t)d_count;

    /* Choose congestion-safe interleaved parity density: keep parity conservative during
     * Wi-Fi queue bloat (>= 140 ms RTT) so FEC never inflates congestion, while preserving
     * strong 0-RTT XOR protection for keyframes and RF loss on low-RTT links (< 120 ms). */
    bool is_keyframe = (flags & MD_VIDEO_FLAG_KEYFRAME) != 0u;
    uint16_t target_group = 8u;
    if (sender->current_rtt_us >= 140000u) {
        target_group = is_keyframe ? 6u : 8u;
    } else if (sender->current_rtt_us >= 120000u) {
        if (is_keyframe) {
            target_group = 4u;
        } else if (sender->current_loss_permille >= 15u) {
            target_group = 6u;
        } else {
            target_group = 8u;
        }
    } else {
        if (is_keyframe || sender->current_loss_permille >= 40u) {
            target_group = 3u;
        } else if (sender->current_loss_permille >= 15u) {
            target_group = 4u;
        } else if (sender->current_loss_permille >= 5u) {
            target_group = 6u;
        }
    }

    uint32_t p_calc = ((uint32_t)data_shards + (uint32_t)target_group - 1u) / (uint32_t)target_group;
    if (p_calc == 0u) {
        p_calc = 1u;
    }
    if (p_calc > (uint32_t)data_shards) {
        p_calc = (uint32_t)data_shards;
    }
    if (p_calc > MD_FEC_RX_MAX_PARITY) {
        p_calc = MD_FEC_RX_MAX_PARITY;
    }
    uint32_t min_p = ((uint32_t)data_shards + MD_FEC_GROUP_MAX_DATA - 1u) / MD_FEC_GROUP_MAX_DATA;
    if (p_calc < min_p) {
        p_calc = min_p;
    }
    uint16_t parity_shards = (uint16_t)p_calc;
    uint8_t base_flags = (uint8_t)(flags & (uint8_t)(~MD_VIDEO_FLAG_PARITY));

    /* Pass 1: Emit all data shards in sequential order (strided group = idx % parity_shards). */
    for (uint16_t idx = 0u; idx < data_shards; ++idx) {
        size_t off = (size_t)idx * MD_MAX_VIDEO_DATA_SHARD;
        size_t rem = len - off;
        uint16_t plen = (rem > MD_MAX_VIDEO_DATA_SHARD)
                          ? (uint16_t)MD_MAX_VIDEO_DATA_SHARD
                          : (uint16_t)rem;
        const uint8_t *chunk = bitstream + off;

        MdVideoShardHeader hdr;
        hdr.frame_id = frame_id;
        hdr.pts_us = pts_us;
        hdr.width = width;
        hdr.height = height;
        hdr.shard_idx = idx;
        hdr.data_shards = data_shards;
        hdr.parity_shards = parity_shards;
        hdr.payload_len = plen;
        hdr.codec = (uint8_t)codec;
        hdr.flags = base_flags;
        hdr.fec_group_id = md_shard_to_group(idx, parity_shards);

        md_fec_ring_store(sender, &hdr, chunk);
        MdStatus st = emit_fn(emit_ctx, &hdr, chunk);
        if (st != MD_OK) {
            return st;
        }
    }

    /* Pass 2: Emit parity shards in phase-aligned order g = (data_shards + k) % parity_shards
     * so every parity shard sits at exact packet distance P from its last data shard. */
    uint8_t parity_buf[MD_MAX_VIDEO_PARITY_SHARD];
    for (uint16_t k = 0u; k < parity_shards; ++k) {
        uint16_t g = (uint16_t)(((uint32_t)data_shards + (uint32_t)k) % (uint32_t)parity_shards);
        uint16_t max_len = 0u;
        uint16_t xor_len = 0u;

        for (uint32_t idx = g; idx < (uint32_t)data_shards; idx += (uint32_t)parity_shards) {
            size_t off = (size_t)idx * MD_MAX_VIDEO_DATA_SHARD;
            size_t rem = len - off;
            uint16_t plen = (rem > MD_MAX_VIDEO_DATA_SHARD)
                              ? (uint16_t)MD_MAX_VIDEO_DATA_SHARD
                              : (uint16_t)rem;
            if (plen > max_len) {
                max_len = plen;
            }
        }
        memset(parity_buf, 0, (size_t)max_len + 2u);

        for (uint32_t idx = g; idx < (uint32_t)data_shards; idx += (uint32_t)parity_shards) {
            size_t off = (size_t)idx * MD_MAX_VIDEO_DATA_SHARD;
            size_t rem = len - off;
            uint16_t plen = (rem > MD_MAX_VIDEO_DATA_SHARD)
                              ? (uint16_t)MD_MAX_VIDEO_DATA_SHARD
                              : (uint16_t)rem;
            const uint8_t *chunk = bitstream + off;

            xor_len = (uint16_t)(xor_len ^ plen);
            for (uint16_t b = 0u; b < plen; ++b) {
                parity_buf[b] = (uint8_t)(parity_buf[b] ^ chunk[b]);
            }
        }

        md_put_u16_le(parity_buf + max_len, xor_len);
        MdVideoShardHeader phdr;
        phdr.frame_id = frame_id;
        phdr.pts_us = pts_us;
        phdr.width = width;
        phdr.height = height;
        phdr.shard_idx = (uint16_t)(data_shards + g);
        phdr.data_shards = data_shards;
        phdr.parity_shards = parity_shards;
        phdr.payload_len = (uint16_t)(max_len + 2u);
        phdr.codec = (uint8_t)codec;
        phdr.flags = (uint8_t)(base_flags | MD_VIDEO_FLAG_PARITY);
        phdr.fec_group_id = g;

        /* Parity shards are never retransmitted via NACK; reserve TX ring strictly for data shards. */
        MdStatus st = emit_fn(emit_ctx, &phdr, parity_buf);
        if (st != MD_OK) {
            return st;
        }
    }

    return MD_OK;
}

size_t md_fec_sender_handle_nack(MdFecSender *sender,
                                 const MdVideoNack *nack,
                                 MdEmitShardFn emit_fn,
                                 void *emit_ctx) {
    if (!sender || !sender->ring || !nack || !emit_fn || nack->missing_mask == 0u) {
        return 0u;
    }
    size_t resent = 0u;
    uint64_t mask = nack->missing_mask;

    for (size_t i = 0u; i < sender->ring_cap && mask != 0u; ++i) {
        const MdTxShardSlot *slot = &sender->ring[i];
        if (!slot->valid || slot->hdr.frame_id != nack->frame_id) {
            continue;
        }
        if ((slot->hdr.flags & MD_VIDEO_FLAG_PARITY) != 0u) {
            continue;
        }
        if (slot->hdr.shard_idx < nack->base_shard) {
            continue;
        }
        uint16_t bit = (uint16_t)(slot->hdr.shard_idx - nack->base_shard);
        if (bit >= 64u) {
            continue;
        }
        if ((mask & (1ULL << bit)) != 0u) {
            if (emit_fn(emit_ctx, &slot->hdr, slot->payload) == MD_OK) {
                ++resent;
            }
            mask &= ~(1ULL << bit);
        }
    }
    return resent;
}

/* ---- Receiver (In-Order Predictive Reassembly Window + Strided XOR FEC + Selective NACK) ---- */

MdStatus md_video_reasm_init(MdVideoReassembler *r) {
    if (!r) {
        return MD_ERR_INVALID_ARG;
    }
    memset(r, 0, sizeof(*r));
    size_t init_parity_bytes = (size_t)MD_FEC_INIT_PARITY_SLOTS * MD_MAX_VIDEO_PARITY_SHARD;
    for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
        r->slots[i].data_buf = (uint8_t *)malloc(MD_FEC_INIT_DATA_CAP);
        r->slots[i].parity_buf = (uint8_t *)malloc(init_parity_bytes);
        if (!r->slots[i].data_buf || !r->slots[i].parity_buf) {
            md_video_reasm_destroy(r);
            return MD_ERR_NOMEM;
        }
        r->slots[i].data_cap = MD_FEC_INIT_DATA_CAP;
        r->slots[i].parity_cap = init_parity_bytes;
    }
    return MD_OK;
}

void md_video_reasm_reset(MdVideoReassembler *r) {
    if (!r) {
        return;
    }
    for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
        r->slots[i].active = false;
        r->slots[i].completed = false;
        r->slots[i].completed_len = 0u;
    }
    r->has_emitted = false;
    r->last_emitted_frame_id = 0u;
    r->discarded_head = 0u;
    r->discarded_count = 0u;
    r->last_idr_nack_us = 0u;
    r->shards_received_window = 0u;
    r->shards_missing_window = 0u;
    r->last_loss_sample_us = 0u;
    r->loss_permille = 0u;
    r->consecutive_drops = 0u;
    r->rtt_us = 0u;
    r->pending_idr_recovery = false;
    r->pending_idr_frame_id = 0u;
}

void md_video_reasm_set_rtt_us(MdVideoReassembler *r, uint32_t rtt_us) {
    if (!r) {
        return;
    }
    r->rtt_us = rtt_us;
}

static inline uint64_t md_reasm_frame_deadline_us(const MdVideoReassembler *r) {
    if (r->rtt_us == 0u) {
        return MD_FEC_FRAME_DEADLINE_US;
    }
    uint64_t deadline = (uint64_t)r->rtt_us * 4u + 80000u;
    if (deadline < 100000u) {
        deadline = 100000u;
    }
    if (deadline > MD_FEC_FRAME_DEADLINE_US) {
        deadline = MD_FEC_FRAME_DEADLINE_US;
    }
    return deadline;
}

static inline uint64_t md_reasm_nack_interval_us(const MdVideoReassembler *r) {
    uint64_t lan_iv = (uint64_t)r->rtt_us * 2u + 6000u;
    uint64_t wan_iv = (uint64_t)r->rtt_us + 15000u;
    uint64_t interval = (lan_iv < wan_iv) ? lan_iv : wan_iv;
    if (interval < 12000u) {
        interval = 12000u;
    }
    if (interval > 150000u) {
        interval = 150000u;
    }
    return interval;
}

static inline uint64_t md_reasm_initial_tick_wait_us(const MdVideoReassembler *r) {
    uint64_t wait_us = (uint64_t)r->rtt_us + 4000u;
    if (wait_us < 6000u) {
        wait_us = 6000u;
    }
    if (wait_us > 60000u) {
        wait_us = 60000u;
    }
    return wait_us;
}

static inline uint8_t md_reasm_max_nack_rounds(const MdVideoReassembler *r) {
    return (r->rtt_us >= 120000u) ? 3u : 6u;
}

static inline uint64_t md_reasm_idr_cooldown_us(const MdVideoReassembler *r) {
    uint64_t cooldown = (uint64_t)r->rtt_us * 2u;
    if (cooldown < MD_FEC_IDR_COOLDOWN_US) {
        cooldown = MD_FEC_IDR_COOLDOWN_US;
    }
    if (cooldown > 1200000u) {
        cooldown = 1200000u;
    }
    return cooldown;
}

void md_video_reasm_destroy(MdVideoReassembler *r) {
    if (!r) {
        return;
    }
    for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
        free(r->slots[i].data_buf);
        free(r->slots[i].parity_buf);
    }
    memset(r, 0, sizeof(*r));
}

static void md_reasm_record_discarded(MdVideoReassembler *r, uint32_t frame_id) {
    r->discarded_ids[r->discarded_head] = frame_id;
    r->discarded_head = (r->discarded_head + 1u) % MD_FEC_DISCARD_HIST;
    if (r->discarded_count < MD_FEC_DISCARD_HIST) {
        r->discarded_count += 1u;
    }
}

static bool md_reasm_is_discarded(const MdVideoReassembler *r, uint32_t frame_id) {
    for (size_t i = 0u; i < r->discarded_count; ++i) {
        if (r->discarded_ids[i] == frame_id) {
            return true;
        }
    }
    return false;
}

static void md_reasm_update_loss(MdVideoReassembler *r, uint64_t now_us) {
    uint64_t total = r->shards_received_window + r->shards_missing_window;
    if (total >= 20u ||
        (r->last_loss_sample_us > 0u && now_us >= r->last_loss_sample_us + 500000u)) {
        if (total > 0u) {
            uint64_t pm = (r->shards_missing_window * 1000ULL) / total;
            if (pm > 1000u) {
                pm = 1000u;
            }
            r->loss_permille = (uint32_t)((r->loss_permille + (uint32_t)pm * 3u) / 4u);
        } else {
            r->loss_permille = (r->loss_permille * 3u) / 4u;
        }
        r->shards_received_window = 0u;
        r->shards_missing_window = 0u;
        r->last_loss_sample_us = now_us;
    } else if (r->last_loss_sample_us == 0u) {
        r->last_loss_sample_us = now_us;
    }
}

/* Centralized drop accounting, discard history tracking, and rate-limited IDR recovery. */
static void md_reasm_discard_slot(MdVideoReassembler *r,
                                  MdRxFrameSlot *slot,
                                  uint64_t now_us,
                                  bool allow_idr,
                                  MdReasmEmitNackFn on_nack,
                                  void *nack_ctx) {
    if (!slot->active) {
        return;
    }
    uint32_t dropped_id = slot->frame_id;
    bool was_key = (slot->flags & MD_VIDEO_FLAG_KEYFRAME) != 0u;
    if (!slot->completed && slot->data_shards > slot->received_data_shards) {
        r->shards_missing_window += (uint64_t)(slot->data_shards - slot->received_data_shards);
    }
    r->frames_dropped_total += 1u;
    r->consecutive_drops += 1u;
    slot->active = false;
    slot->completed = false;
    slot->completed_len = 0u;
    md_reasm_record_discarded(r, dropped_id);
    md_reasm_update_loss(r, now_us);

    if (allow_idr && (was_key || r->consecutive_drops >= 1u)) {
        r->pending_idr_recovery = true;
        r->pending_idr_frame_id = dropped_id;
        if (on_nack) {
            uint64_t idr_cooldown_us = md_reasm_idr_cooldown_us(r);
            if (r->last_idr_nack_us == 0u || now_us >= r->last_idr_nack_us + idr_cooldown_us) {
                MdVideoNack idr;
                idr.frame_id = dropped_id;
                idr.base_shard = 0u;
                idr.flags = (uint16_t)MD_NACK_FLAG_FORCE_IDR;
                idr.missing_mask = 0u;
                r->last_idr_nack_us = now_us;
                r->consecutive_drops = 0u;
                on_nack(nack_ctx, &idr);
            }
        }
    }
}

static void md_reasm_try_fec_group(MdVideoReassembler *r, MdRxFrameSlot *slot, uint16_t g) {
    if (slot->parity_shards == 0u || g >= slot->parity_shards || g >= MD_FEC_RX_MAX_PARITY) {
        return;
    }
    if (!md_bit_get(slot->parity_present, g)) {
        return;
    }

    uint16_t missing_count = 0u;
    uint16_t missing_idx = 0u;
    for (uint32_t idx = g; idx < (uint32_t)slot->data_shards; idx += (uint32_t)slot->parity_shards) {
        if (!md_bit_get(slot->data_present, (uint16_t)idx)) {
            missing_idx = (uint16_t)idx;
            ++missing_count;
            if (missing_count > 1u) {
                return;
            }
        }
    }
    if (missing_count != 1u) {
        return;
    }

    uint16_t plen = slot->parity_len[g];
    if (plen < 2u || plen > MD_MAX_VIDEO_PARITY_SHARD) {
        return;
    }
    uint16_t max_len = (uint16_t)(plen - 2u);
    if (max_len > MD_MAX_VIDEO_DATA_SHARD) {
        return;
    }

    const uint8_t *pbytes = slot->parity_buf + (size_t)g * MD_MAX_VIDEO_PARITY_SHARD;
    uint16_t recovered_len = md_get_u16_le(pbytes + max_len);
    for (uint32_t idx = g; idx < (uint32_t)slot->data_shards; idx += (uint32_t)slot->parity_shards) {
        if ((uint16_t)idx != missing_idx) {
            recovered_len = (uint16_t)(recovered_len ^ slot->shard_len[idx]);
        }
    }
    if (recovered_len > max_len || recovered_len > MD_MAX_VIDEO_DATA_SHARD) {
        return;
    }

    uint8_t *dst = slot->data_buf + (size_t)missing_idx * MD_MAX_VIDEO_DATA_SHARD;
    memcpy(dst, pbytes, recovered_len);
    for (uint32_t idx = g; idx < (uint32_t)slot->data_shards; idx += (uint32_t)slot->parity_shards) {
        if ((uint16_t)idx == missing_idx) {
            continue;
        }
        const uint8_t *src = slot->data_buf + (size_t)idx * MD_MAX_VIDEO_DATA_SHARD;
        uint16_t slen = slot->shard_len[idx];
        uint16_t xlen = (slen < recovered_len) ? slen : recovered_len;
        for (uint16_t b = 0u; b < xlen; ++b) {
            dst[b] = (uint8_t)(dst[b] ^ src[b]);
        }
    }

    slot->shard_len[missing_idx] = recovered_len;
    md_bit_set(slot->data_present, missing_idx);
    slot->received_data_shards += 1u;
    r->fec_recovered_total += 1u;
}

static bool md_reasm_emit_nack_for_slot(MdRxFrameSlot *slot,
                                        uint64_t now_us,
                                        bool force_idr,
                                        uint16_t scan_limit,
                                        MdReasmEmitNackFn on_nack,
                                        void *nack_ctx) {
    if (!on_nack || !slot->active || slot->completed) {
        return false;
    }
    uint16_t limit = (scan_limit < slot->data_shards) ? scan_limit : slot->data_shards;
    const uint8_t max_windows = 8u; /* Up to 8 x 64 = 512 missing shards requested per RTT. */
    uint8_t emitted = 0u;
    uint16_t cursor = 0u;

    while (cursor < limit && emitted < max_windows) {
        while (cursor < limit && md_bit_get(slot->data_present, cursor)) {
            ++cursor;
        }
        if (cursor >= limit) {
            break;
        }
        uint64_t mask = 0u;
        for (uint16_t off = 0u; off < 64u && (uint32_t)cursor + off < (uint32_t)limit; ++off) {
            uint16_t idx = (uint16_t)(cursor + off);
            if (!md_bit_get(slot->data_present, idx)) {
                mask |= (1ULL << off);
            }
        }
        if (mask != 0u) {
            MdVideoNack nack;
            nack.frame_id = slot->frame_id;
            nack.base_shard = cursor;
            nack.flags = (force_idr && emitted == 0u) ? (uint16_t)MD_NACK_FLAG_FORCE_IDR : 0u;
            nack.missing_mask = mask;
            on_nack(nack_ctx, &nack);
            ++emitted;
        }
        uint32_t next_cursor = (uint32_t)cursor + 64u;
        cursor = (next_cursor >= (uint32_t)limit) ? limit : (uint16_t)next_cursor;
    }

    if (emitted == 0u) {
        if (!force_idr) {
            return false;
        }
        MdVideoNack nack;
        nack.frame_id = slot->frame_id;
        nack.base_shard = 0u;
        nack.flags = (uint16_t)MD_NACK_FLAG_FORCE_IDR;
        nack.missing_mask = 0u;
        on_nack(nack_ctx, &nack);
    }

    slot->last_nack_us = now_us;
    slot->nack_rounds += 1u;
    return true;
}

static size_t md_reasm_compact_frame(MdRxFrameSlot *slot) {
    bool contiguous = true;
    for (uint16_t idx = 0u; idx + 1u < slot->data_shards; ++idx) {
        if (slot->shard_len[idx] != MD_MAX_VIDEO_DATA_SHARD) {
            contiguous = false;
            break;
        }
    }
    if (contiguous) {
        return (size_t)(slot->data_shards - 1u) * MD_MAX_VIDEO_DATA_SHARD +
               (size_t)slot->shard_len[slot->data_shards - 1u];
    }
    size_t write_pos = 0u;
    for (uint16_t idx = 0u; idx < slot->data_shards; ++idx) {
        size_t src_off = (size_t)idx * MD_MAX_VIDEO_DATA_SHARD;
        uint16_t slen = slot->shard_len[idx];
        if (write_pos != src_off && slen > 0u) {
            memmove(slot->data_buf + write_pos, slot->data_buf + src_off, slen);
        }
        write_pos += slen;
    }
    return write_pos;
}

/* Emit all oldest-first contiguous completed frames without evicting older in-flight frames. */
static void md_reasm_flush_ready(MdVideoReassembler *r,
                                 uint64_t now_us,
                                 MdReasmEmitFrameFn on_frame,
                                 void *frame_ctx,
                                 MdReasmEmitNackFn on_nack,
                                 void *nack_ctx) {
    for (;;) {
        MdRxFrameSlot *oldest = NULL;
        for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
            if (!r->slots[i].active) {
                continue;
            }
            if (!oldest || md_frame_after(oldest->frame_id, r->slots[i].frame_id)) {
                oldest = &r->slots[i];
            }
        }
        if (!oldest || !oldest->completed) {
            return;
        }

        size_t total_len = oldest->completed_len;
        uint32_t done_id = oldest->frame_id;
        uint64_t done_pts = oldest->pts_us;
        MdVideoCodec done_codec = (MdVideoCodec)oldest->codec;
        uint16_t done_w = oldest->width;
        uint16_t done_h = oldest->height;
        uint8_t done_flags = oldest->flags;
        const uint8_t *frame_ptr = oldest->data_buf;
        bool is_key = (done_flags & MD_VIDEO_FLAG_KEYFRAME) != 0u;
        bool had_prev = r->has_emitted;
        uint32_t prev_id = r->last_emitted_frame_id;
        bool has_gap = had_prev && !is_key &&
                       md_frame_after(done_id, prev_id) &&
                       (uint32_t)(done_id - prev_id) > 1u;

        oldest->active = false;
        oldest->completed = false;
        oldest->completed_len = 0u;
        r->has_emitted = true;
        r->last_emitted_frame_id = done_id;
        r->frames_completed_total += 1u;
        r->consecutive_drops = 0u;
        if (is_key) {
            r->pending_idr_recovery = false;
        } else if (has_gap) {
            /* An upstream gap (frame dropped before UDP) breaks HEVC/H.264 delta references
             * even with zero UDP packet loss; trigger immediate IDR recovery. */
            r->pending_idr_recovery = true;
            r->pending_idr_frame_id = prev_id + 1u;
            if (on_nack) {
                uint64_t idr_cooldown_us = md_reasm_idr_cooldown_us(r);
                if (r->last_idr_nack_us == 0u || now_us >= r->last_idr_nack_us + idr_cooldown_us) {
                    MdVideoNack idr;
                    idr.frame_id = prev_id + 1u;
                    idr.base_shard = 0u;
                    idr.flags = (uint16_t)MD_NACK_FLAG_FORCE_IDR;
                    idr.missing_mask = 0u;
                    r->last_idr_nack_us = now_us;
                    on_nack(nack_ctx, &idr);
                }
            }
        }
        md_reasm_update_loss(r, now_us);

        if (on_frame && total_len > 0u) {
            on_frame(frame_ctx, frame_ptr, total_len, done_id, done_pts,
                     done_codec, done_w, done_h, done_flags);
        }
    }
}

void md_video_reasm_push_shard(MdVideoReassembler *r,
                               const MdVideoShardHeader *hdr,
                               const uint8_t *payload,
                               uint64_t now_us,
                               MdReasmEmitFrameFn on_frame,
                               void *frame_ctx,
                               MdReasmEmitNackFn on_nack,
                               void *nack_ctx) {
    if (!r || !hdr) {
        return;
    }
    if (hdr->data_shards == 0u || hdr->data_shards > MD_MAX_SHARDS_PER_FRAME) {
        return;
    }
    if (r->has_emitted && !md_frame_after(hdr->frame_id, r->last_emitted_frame_id)) {
        return;
    }
    if (md_reasm_is_discarded(r, hdr->frame_id)) {
        return;
    }

    /* Enforce adaptive deadline on active incomplete slots so stalled frames release quickly. */
    uint64_t frame_deadline_us = md_reasm_frame_deadline_us(r);
    MdRxFrameSlot *slot = NULL;
    for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
        MdRxFrameSlot *cand = &r->slots[i];
        if (!cand->active) {
            continue;
        }
        if (!cand->completed) {
            uint64_t age_us = (now_us >= cand->first_rx_us) ? (now_us - cand->first_rx_us) : 0u;
            if (age_us >= frame_deadline_us) {
                bool was_target = (cand->frame_id == hdr->frame_id);
                md_reasm_discard_slot(r, cand, now_us, true, on_nack, nack_ctx);
                if (was_target) {
                    md_reasm_flush_ready(r, now_us, on_frame, frame_ctx, on_nack, nack_ctx);
                    return;
                }
                continue;
            }
        }
        if (cand->frame_id == hdr->frame_id) {
            slot = cand;
        }
    }
    /* Drain any completed head-of-line frames unblocked by an earlier tick() or expiry above. */
    md_reasm_flush_ready(r, now_us, on_frame, frame_ctx, on_nack, nack_ctx);
    if (slot && !slot->active) {
        slot = NULL;
    }

    if (slot && slot->completed) {
        /* Duplicate late shard for a frame already reassembled and awaiting head-of-line flush. */
        return;
    }

    if (!slot) {
        /* If a newer keyframe arrives, discard all older active slots immediately. */
        if ((hdr->flags & MD_VIDEO_FLAG_KEYFRAME) != 0u) {
            for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
                if (r->slots[i].active && md_frame_after(hdr->frame_id, r->slots[i].frame_id)) {
                    md_reasm_discard_slot(r, &r->slots[i], now_us, false, on_nack, nack_ctx);
                }
            }
        }

        for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
            if (!r->slots[i].active) {
                slot = &r->slots[i];
                break;
            }
        }
        if (!slot) {
            MdRxFrameSlot *oldest = &r->slots[0];
            for (size_t i = 1u; i < MD_FEC_RX_SLOTS; ++i) {
                if (md_frame_after(oldest->frame_id, r->slots[i].frame_id)) {
                    oldest = &r->slots[i];
                }
            }
            if (!md_frame_after(hdr->frame_id, oldest->frame_id)) {
                return;
            }
            bool incoming_is_key = (hdr->flags & MD_VIDEO_FLAG_KEYFRAME) != 0u;
            md_reasm_discard_slot(r, oldest, now_us, !incoming_is_key, on_nack, nack_ctx);
            md_reasm_flush_ready(r, now_us, on_frame, frame_ctx, on_nack, nack_ctx);
            slot = oldest;
        }

        if (!md_slot_ensure_capacity(slot, hdr->data_shards, hdr->parity_shards)) {
            return;
        }

        slot->active = true;
        slot->completed = false;
        slot->completed_len = 0u;
        slot->frame_id = hdr->frame_id;
        slot->pts_us = hdr->pts_us;
        slot->first_rx_us = now_us;
        slot->last_nack_us = 0u;
        slot->nack_rounds = 0u;
        slot->width = hdr->width;
        slot->height = hdr->height;
        slot->data_shards = hdr->data_shards;
        slot->parity_shards = hdr->parity_shards;
        slot->highest_shard_seen = 0u;
        slot->received_data_shards = 0u;
        slot->codec = hdr->codec;
        slot->flags = (uint8_t)(hdr->flags & (uint8_t)(~MD_VIDEO_FLAG_PARITY));
        memset(slot->data_present, 0, ((size_t)hdr->data_shards + 7u) / 8u);
        uint16_t pclear = (hdr->parity_shards < MD_FEC_RX_MAX_PARITY)
                            ? hdr->parity_shards
                            : (uint16_t)MD_FEC_RX_MAX_PARITY;
        if (pclear > 0u) {
            memset(slot->parity_present, 0, ((size_t)pclear + 7u) / 8u);
        }
    }

    if (slot->data_shards != hdr->data_shards || slot->parity_shards != hdr->parity_shards) {
        return;
    }

    bool is_parity = (hdr->flags & MD_VIDEO_FLAG_PARITY) != 0u;
    if (!is_parity) {
        if (hdr->shard_idx >= slot->data_shards || hdr->payload_len > MD_MAX_VIDEO_DATA_SHARD) {
            return;
        }
        if (!md_bit_get(slot->data_present, hdr->shard_idx)) {
            if (hdr->payload_len > 0u && payload) {
                memcpy(slot->data_buf + (size_t)hdr->shard_idx * MD_MAX_VIDEO_DATA_SHARD,
                       payload, hdr->payload_len);
            }
            slot->shard_len[hdr->shard_idx] = hdr->payload_len;
            md_bit_set(slot->data_present, hdr->shard_idx);
            slot->received_data_shards += 1u;
            r->shards_received_window += 1u;
            if (hdr->shard_idx > slot->highest_shard_seen) {
                slot->highest_shard_seen = hdr->shard_idx;
            }
            if (slot->parity_shards > 0u) {
                uint16_t g = md_shard_to_group(hdr->shard_idx, slot->parity_shards);
                md_reasm_try_fec_group(r, slot, g);
            }
        }
    } else {
        uint16_t g = hdr->fec_group_id;
        if (g >= slot->parity_shards || g >= MD_FEC_RX_MAX_PARITY ||
            hdr->payload_len < 2u || hdr->payload_len > MD_MAX_VIDEO_PARITY_SHARD) {
            return;
        }
        if (!md_bit_get(slot->parity_present, g)) {
            if (payload) {
                memcpy(slot->parity_buf + (size_t)g * MD_MAX_VIDEO_PARITY_SHARD,
                       payload, hdr->payload_len);
            }
            slot->parity_len[g] = hdr->payload_len;
            md_bit_set(slot->parity_present, g);
            r->shards_received_window += 1u;
            md_reasm_try_fec_group(r, slot, g);
        }
    }

    if (slot->received_data_shards == slot->data_shards) {
        slot->completed_len = md_reasm_compact_frame(slot);
        slot->completed = true;

        /* Only a completed KEYFRAME discards older incomplete frames; completed P-frames wait
         * in-order so older frames can finish fast NACK recovery without triggering IDR storms. */
        if ((slot->flags & MD_VIDEO_FLAG_KEYFRAME) != 0u) {
            for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
                if (r->slots[i].active &&
                    &r->slots[i] != slot &&
                    !md_frame_after(r->slots[i].frame_id, slot->frame_id)) {
                    md_reasm_discard_slot(r, &r->slots[i], now_us, false, on_nack, nack_ctx);
                }
            }
        }
        md_reasm_flush_ready(r, now_us, on_frame, frame_ctx, on_nack, nack_ctx);
        return;
    }

    /* Fast gap-triggered selective NACK whenever a strided group already has >= 2 missing shards
     * (unrecoverable by 1-parity XOR FEC -> NACK immediately without waiting for end-of-frame),
     * paced by RTT so retries never outrun in-flight retransmissions. */
    uint8_t max_rounds = md_reasm_max_nack_rounds(r);
    uint64_t nack_interval_us = md_reasm_nack_interval_us(r);
    if (on_nack && slot->nack_rounds < max_rounds &&
        (slot->last_nack_us == 0u || now_us >= slot->last_nack_us + nack_interval_us)) {
        if (slot->parity_shards > 0u) {
            uint16_t g = is_parity ? hdr->fec_group_id
                                   : md_shard_to_group(hdr->shard_idx, slot->parity_shards);
            if (g < slot->parity_shards) {
                uint16_t miss = 0u;
                for (uint32_t idx = g; idx < (uint32_t)slot->data_shards;
                     idx += (uint32_t)slot->parity_shards) {
                    if (!is_parity && idx + 2u > (uint32_t)slot->highest_shard_seen) {
                        break;
                    }
                    if (!md_bit_get(slot->data_present, (uint16_t)idx)) {
                        ++miss;
                        if (miss >= 2u) {
                            break;
                        }
                    }
                }
                if (miss >= 2u) {
                    uint16_t gap_limit = is_parity ? slot->data_shards : slot->highest_shard_seen;
                    (void)md_reasm_emit_nack_for_slot(slot, now_us, false, gap_limit, on_nack, nack_ctx);
                }
            }
        } else if (!is_parity && slot->highest_shard_seen >= 2u) {
            for (uint16_t idx = 0u; idx + 2u <= slot->highest_shard_seen; ++idx) {
                if (!md_bit_get(slot->data_present, idx)) {
                    (void)md_reasm_emit_nack_for_slot(slot, now_us, false, slot->highest_shard_seen, on_nack, nack_ctx);
                    break;
                }
            }
        }
    }
}

void md_video_reasm_tick_ex(MdVideoReassembler *r,
                            uint64_t now_us,
                            MdReasmEmitFrameFn on_frame,
                            void *frame_ctx,
                            MdReasmEmitNackFn on_nack,
                            void *nack_ctx) {
    if (!r) {
        return;
    }
    uint64_t frame_deadline_us = md_reasm_frame_deadline_us(r);
    uint64_t init_wait_us = md_reasm_initial_tick_wait_us(r);
    uint64_t nack_interval_us = md_reasm_nack_interval_us(r);
    uint8_t max_rounds = md_reasm_max_nack_rounds(r);
    bool discarded_any = false;
    for (size_t i = 0u; i < MD_FEC_RX_SLOTS; ++i) {
        MdRxFrameSlot *slot = &r->slots[i];
        if (!slot->active || slot->completed) {
            continue;
        }
        uint64_t age_us = (now_us >= slot->first_rx_us) ? (now_us - slot->first_rx_us) : 0u;
        if (age_us >= frame_deadline_us) {
            md_reasm_discard_slot(r, slot, now_us, true, on_nack, nack_ctx);
            discarded_any = true;
        } else if (age_us >= init_wait_us && slot->nack_rounds < max_rounds &&
                   (slot->last_nack_us == 0u || now_us >= slot->last_nack_us + nack_interval_us)) {
            (void)md_reasm_emit_nack_for_slot(slot, now_us, false, slot->data_shards, on_nack, nack_ctx);
        }
    }
    if (discarded_any && on_frame) {
        md_reasm_flush_ready(r, now_us, on_frame, frame_ctx, on_nack, nack_ctx);
    }
    if (r->pending_idr_recovery && on_nack) {
        uint64_t idr_cooldown_us = md_reasm_idr_cooldown_us(r);
        if (r->last_idr_nack_us == 0u || now_us >= r->last_idr_nack_us + idr_cooldown_us) {
            MdVideoNack idr;
            idr.frame_id = r->pending_idr_frame_id;
            idr.base_shard = 0u;
            idr.flags = (uint16_t)MD_NACK_FLAG_FORCE_IDR;
            idr.missing_mask = 0u;
            r->last_idr_nack_us = now_us;
            on_nack(nack_ctx, &idr);
        }
    }
    md_reasm_update_loss(r, now_us);
}

void md_video_reasm_tick(MdVideoReassembler *r,
                         uint64_t now_us,
                         MdReasmEmitNackFn on_nack,
                         void *nack_ctx) {
    md_video_reasm_tick_ex(r, now_us, NULL, NULL, on_nack, nack_ctx);
}
