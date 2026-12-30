#include "md_internal.h"
#include "screen/md_input.h"

#include <stdlib.h>
#include <string.h>

/* 3-tier TX queue admission:
 *   Tier 1 (104): general non-input controls (clipboard, window/agent lists, stream config).
 *   Tier 2 (120): input press/move/scroll/text/macro events.
 *   Tier 3 (128): input release events (key-up, mouse-up) + disconnect (8 emergency slots). */
static size_t md_rel_queue_limit(MdCtrlKind kind, const uint8_t *payload, size_t payload_len) {
    if (kind == MD_CTRL_DISCONNECT || kind == MD_CTRL_FREEFALL_STOP) {
        return MD_REL_MAX_QUEUE;
    }
    if (kind == MD_CTRL_INPUT_KEY) {
        MdKeyEvent ke;
        if (payload && md_input_decode_key(payload, payload_len, &ke) == MD_OK &&
            ke.is_down == 0u) {
            return MD_REL_MAX_QUEUE;
        }
        return MD_REL_INPUT_CAP;
    }
    if (kind == MD_CTRL_INPUT_MOUSE) {
        MdMouseEvent me;
        if (payload && md_input_decode_mouse(payload, payload_len, &me) == MD_OK &&
            (me.action == MD_MOUSE_UP || me.action == MD_MOUSE_UP_AT_CURSOR)) {
            return MD_REL_MAX_QUEUE;
        }
        return MD_REL_INPUT_CAP;
    }
    if (kind == MD_CTRL_INPUT_SCROLL ||
        kind == MD_CTRL_INPUT_TEXT ||
        kind == MD_CTRL_INPUT_MACRO ||
        kind == MD_CTRL_ANDROID_ACTION ||
        kind == MD_CTRL_ANDROID_STATE) {
        return MD_REL_INPUT_CAP;
    }
    return MD_REL_GENERAL_CAP;
}

static bool md_rel_validate_header_ingress(const MdReliableHeader *hdr) {
    if (!hdr || hdr->seq == 0u || hdr->payload_len > MD_REL_MAX_CHUNK) {
        return false;
    }
    if (hdr->total_len > MD_MAX_CTRL_PAYLOAD) {
        return false;
    }
    if ((hdr->frag_flags & (uint8_t)~(MD_FRAG_FIRST | MD_FRAG_LAST)) != 0u) {
        return false;
    }
    bool is_first = (hdr->frag_flags & MD_FRAG_FIRST) != 0u;
    bool is_last = (hdr->frag_flags & MD_FRAG_LAST) != 0u;
    if (is_first && hdr->frag_offset != 0u) {
        return false;
    }
    if (!is_first && hdr->frag_offset == 0u) {
        return false;
    }
    if (hdr->frag_offset > hdr->total_len) {
        return false;
    }
    size_t remaining = (size_t)(hdr->total_len - hdr->frag_offset);
    if ((size_t)hdr->payload_len > remaining) {
        return false;
    }
    size_t end_off = (size_t)hdr->frag_offset + (size_t)hdr->payload_len;
    if (is_last) {
        if (end_off != (size_t)hdr->total_len) {
            return false;
        }
    } else {
        if (hdr->payload_len == 0u || end_off >= (size_t)hdr->total_len) {
            return false;
        }
    }
    return true;
}

static bool md_rel_is_high_priority(MdCtrlKind kind) {
    switch (kind) {
        case MD_CTRL_INPUT_MOUSE:
        case MD_CTRL_INPUT_SCROLL:
        case MD_CTRL_INPUT_KEY:
        case MD_CTRL_INPUT_TEXT:
        case MD_CTRL_INPUT_MACRO:
        case MD_CTRL_REQUEST_IDR:
        case MD_CTRL_STREAM_CONFIG:
        case MD_CTRL_FOCUS_WINDOW:
        case MD_CTRL_WAKE_DISPLAY:
        case MD_CTRL_DISCONNECT:
        case MD_CTRL_FREEFALL_TASK:
        case MD_CTRL_FREEFALL_STOP:
        case MD_CTRL_FREEFALL_CONFIG:
        case MD_CTRL_FREEFALL_EVENT:
        case MD_CTRL_ANDROID_ACTION:
        case MD_CTRL_ANDROID_STATE:
            return true;
        default:
            return false;
    }
}

/* Sequence numbers live on the non-zero ring [1 .. UINT32_MAX] (0 = none). */
static inline uint32_t md_seq_inc(uint32_t s) {
    return (s == UINT32_MAX || s == 0u) ? 1u : (s + 1u);
}

static inline uint32_t md_seq_dec(uint32_t s) {
    return (s <= 1u) ? UINT32_MAX : (s - 1u);
}

static inline uint32_t md_seq_add(uint32_t s, uint32_t k) {
    if (s == 0u) {
        s = 1u;
    }
    uint64_t zero_based = (uint64_t)(s - 1u) + (uint64_t)k;
    return (uint32_t)(zero_based % (uint64_t)UINT32_MAX) + 1u;
}

static inline int32_t md_seq_diff(uint32_t a, uint32_t b) {
    uint64_t fwd = (a >= b)
                     ? (uint64_t)(a - b)
                     : ((uint64_t)UINT32_MAX - (uint64_t)b + (uint64_t)a);
    if (fwd <= 0x7FFFFFFFULL) {
        return (int32_t)fwd;
    }
    return -(int32_t)((uint64_t)UINT32_MAX - fwd);
}

static inline uint32_t md_seq_dist_fwd(uint32_t from, uint32_t to) {
    int32_t d = md_seq_diff(to, from);
    return (d > 0) ? (uint32_t)d : 0u;
}

static MdRelTxSlot *md_rel_find_tx(MdReliableChannel *ch, uint32_t seq) {
    for (size_t i = 0u; i < MD_REL_WINDOW; ++i) {
        if (ch->tx_win[i].active && ch->tx_win[i].hdr.seq == seq) {
            return &ch->tx_win[i];
        }
    }
    return NULL;
}

static MdRelTxSlot *md_rel_alloc_tx(MdReliableChannel *ch) {
    for (size_t i = 0u; i < MD_REL_WINDOW; ++i) {
        if (!ch->tx_win[i].active) {
            return &ch->tx_win[i];
        }
    }
    return NULL;
}

static MdRelRxSlot *md_rel_find_rx(const MdReliableChannel *ch, uint32_t seq) {
    for (size_t i = 0u; i < MD_REL_WINDOW; ++i) {
        if (ch->rx_win[i].active && ch->rx_win[i].hdr.seq == seq) {
            return (MdRelRxSlot *)&ch->rx_win[i];
        }
    }
    return NULL;
}

static MdRelRxSlot *md_rel_alloc_rx(MdReliableChannel *ch) {
    for (size_t i = 0u; i < MD_REL_WINDOW; ++i) {
        if (!ch->rx_win[i].active) {
            return &ch->rx_win[i];
        }
    }
    return NULL;
}

static uint32_t md_rel_base_rto_us(const MdReliableChannel *ch, uint32_t seq) {
    uint32_t rto = ch->srtt_us * 2u + 12000u;
    if (rto < 20000u) {
        rto = 20000u;
    }
    if (rto > 300000u) {
        rto = 300000u;
    }
    uint32_t jitter = (seq * 7919u) % 4000u;
    return rto + jitter;
}

void md_reliable_init(MdReliableChannel *ch) {
    if (!ch) {
        return;
    }
    memset(ch, 0, sizeof(*ch));
    ch->tx_next_seq = 1u;
    ch->tx_unacked_base = 1u;
    ch->rx_next_seq = 1u;
    ch->rx_seen_any = false;
    ch->srtt_us = 10000u;
}

void md_reliable_reset(MdReliableChannel *ch) {
    if (!ch) {
        return;
    }
    for (size_t i = 0u; i < ch->queue_count; ++i) {
        free(ch->queue[i].data);
        ch->queue[i].data = NULL;
    }
    ch->queue_count = 0u;
    memset(ch->tx_win, 0, sizeof(ch->tx_win));
    memset(ch->rx_win, 0, sizeof(ch->rx_win));
    ch->tx_next_seq = 1u;
    ch->tx_unacked_base = 1u;
    ch->rx_next_seq = 1u;
    ch->rx_seen_any = false;
    ch->ack_dirty = false;
    ch->last_ack_tx_us = 0u;
    ch->rx_msg_total = 0u;
    ch->rx_msg_received = 0u;
    ch->rx_msg_active = false;
}

void md_reliable_destroy(MdReliableChannel *ch) {
    if (!ch) {
        return;
    }
    md_reliable_reset(ch);
    free(ch->rx_msg_buf);
    memset(ch, 0, sizeof(*ch));
}

void md_reliable_set_rtt_us(MdReliableChannel *ch, uint32_t rtt_us) {
    if (!ch || rtt_us == 0u) {
        return;
    }
    if (ch->srtt_us == 0u) {
        ch->srtt_us = rtt_us;
    } else {
        ch->srtt_us = (ch->srtt_us * 3u + rtt_us) / 4u;
    }
}

MdStatus md_reliable_enqueue(MdReliableChannel *ch,
                             MdCtrlKind kind,
                             const uint8_t *payload,
                             size_t payload_len) {
    if (!ch || payload_len > MD_MAX_CTRL_PAYLOAD) {
        return MD_ERR_INVALID_ARG;
    }
    if (payload_len > 0u && !payload) {
        return MD_ERR_INVALID_ARG;
    }
    size_t queue_limit = md_rel_queue_limit(kind, payload, payload_len);
    if (ch->queue_count >= queue_limit) {
        return MD_ERR_BUSY;
    }

    uint8_t *copy = NULL;
    if (payload_len > 0u) {
        copy = (uint8_t *)malloc(payload_len);
        if (!copy) {
            return MD_ERR_NOMEM;
        }
        memcpy(copy, payload, payload_len);
    }

    MdRelQueuedMsg msg;
    msg.kind = kind;
    msg.high_priority = md_rel_is_high_priority(kind);
    msg.data = copy;
    msg.len = payload_len;
    msg.offset_sent = 0u;

    size_t insert_at = ch->queue_count;
    if (msg.high_priority) {
        for (size_t i = 0u; i < ch->queue_count; ++i) {
            if (!ch->queue[i].high_priority && ch->queue[i].offset_sent == 0u) {
                insert_at = i;
                break;
            }
        }
        for (size_t j = ch->queue_count; j > insert_at; --j) {
            ch->queue[j] = ch->queue[j - 1u];
        }
    }
    ch->queue[insert_at] = msg;
    ch->queue_count += 1u;
    return MD_OK;
}

static void md_rel_compute_ack(const MdReliableChannel *ch, uint32_t *out_ack, uint32_t *out_bits) {
    uint32_t ack = ch->rx_seen_any ? md_seq_dec(ch->rx_next_seq) : 0u;
    uint32_t bits = 0u;
    /* Bit k represents seq = ack + 1 + k (or 1 + k when ack == 0).
     * Start at k = 1 so bit 0 (rx_next_seq, potentially buffered while blocked on
     * transient delivery backpressure) is NEVER marked SACKed before delivery. */
    for (uint32_t k = 1u; k < MD_REL_WINDOW; ++k) {
        uint32_t seq = ch->rx_seen_any ? md_seq_add(ack, 1u + k) : md_seq_add(1u, k);
        if (seq != ch->rx_next_seq && md_rel_find_rx(ch, seq) != NULL) {
            bits |= (1u << k);
        }
    }
    *out_ack = ack;
    *out_bits = bits;
}

static void md_rel_process_peer_ack(MdReliableChannel *ch,
                                    uint32_t peer_ack,
                                    uint32_t peer_bits,
                                    uint64_t now_us) {
    uint32_t highest_sacked = 0u;
    bool saw_sack = false;

    for (uint32_t i = 0u; i < MD_REL_WINDOW; ++i) {
        MdRelTxSlot *slot = &ch->tx_win[i];
        if (!slot->active) {
            continue;
        }
        uint32_t seq = slot->hdr.seq;
        if (peer_ack != 0u && md_seq_diff(seq, peer_ack) <= 0) {
            slot->active = false;
            continue;
        }
        int32_t rel_diff = (peer_ack != 0u)
                             ? md_seq_diff(seq, peer_ack)
                             : (md_seq_diff(seq, 1u) + 1);
        if (rel_diff >= 1 && rel_diff <= (int32_t)MD_REL_WINDOW) {
            uint32_t bit = (uint32_t)(rel_diff - 1);
            if ((peer_bits & (1u << bit)) != 0u) {
                slot->active = false;
                if (!saw_sack || md_seq_diff(seq, highest_sacked) > 0) {
                    highest_sacked = seq;
                    saw_sack = true;
                }
            }
        }
    }

    if (saw_sack) {
        for (uint32_t i = 0u; i < MD_REL_WINDOW; ++i) {
            MdRelTxSlot *slot = &ch->tx_win[i];
            if (!slot->active) {
                continue;
            }
            if (md_seq_diff(highest_sacked, slot->hdr.seq) > 0) {
                slot->sack_skips += 1u;
                if (slot->sack_skips >= 1u && now_us >= slot->last_tx_us + 2000u) {
                    slot->last_tx_us = 0u; /* Trigger immediate fast retransmit. */
                }
            }
        }
    }

    while (ch->tx_unacked_base != ch->tx_next_seq) {
        if (md_rel_find_tx(ch, ch->tx_unacked_base) != NULL) {
            break;
        }
        ch->tx_unacked_base = md_seq_inc(ch->tx_unacked_base);
    }
}

static MdStatus md_rel_reassemble_chunk(MdReliableChannel *ch,
                                        const MdReliableHeader *hdr,
                                        const uint8_t *payload,
                                        MdRelDeliverFn on_deliver,
                                        void *deliver_ctx) {
    if (!md_rel_validate_header_ingress(hdr) || (hdr->payload_len > 0u && !payload)) {
        return MD_ERR_PROTOCOL;
    }

    bool prev_active = ch->rx_msg_active;
    size_t prev_received = ch->rx_msg_received;
    size_t prev_total = ch->rx_msg_total;
    MdCtrlKind prev_kind = ch->rx_msg_kind;

    if ((hdr->frag_flags & MD_FRAG_FIRST) != 0u) {
        if (ch->rx_msg_active) {
            /* Unexpected FIRST while mid-message: reject without wiping active reassembly. */
            return MD_ERR_PROTOCOL;
        }
        if (hdr->total_len > ch->rx_msg_cap) {
            uint8_t *nb = (uint8_t *)realloc(ch->rx_msg_buf, hdr->total_len);
            if (!nb) {
                /* Reserve failed before advancing rx_next_seq; caller retries without losing chunk. */
                return MD_ERR_NOMEM;
            }
            ch->rx_msg_buf = nb;
            ch->rx_msg_cap = hdr->total_len;
        }
        ch->rx_msg_total = hdr->total_len;
        ch->rx_msg_received = 0u;
        ch->rx_msg_kind = (MdCtrlKind)hdr->ctrl_kind;
        ch->rx_msg_active = true;
    } else {
        if (!ch->rx_msg_active) {
            return MD_ERR_PROTOCOL;
        }
        if ((uint8_t)ch->rx_msg_kind != hdr->ctrl_kind ||
            ch->rx_msg_total != hdr->total_len ||
            hdr->frag_offset != ch->rx_msg_received ||
            hdr->frag_offset + (size_t)hdr->payload_len > ch->rx_msg_total) {
            /* Bad continuation fragment: reject WITHOUT wiping rx_msg_active so a
             * valid retransmission can complete the in-progress message cleanly. */
            return MD_ERR_PROTOCOL;
        }
    }

    if (hdr->payload_len > 0u) {
        memcpy(ch->rx_msg_buf + ch->rx_msg_received, payload, hdr->payload_len);
        ch->rx_msg_received += hdr->payload_len;
    }
    if ((hdr->frag_flags & MD_FRAG_LAST) != 0u) {
        if (ch->rx_msg_received != ch->rx_msg_total) {
            ch->rx_msg_active = prev_active;
            ch->rx_msg_received = prev_received;
            ch->rx_msg_total = prev_total;
            ch->rx_msg_kind = prev_kind;
            return MD_ERR_PROTOCOL;
        }
        MdCtrlKind kind = ch->rx_msg_kind;
        size_t total = ch->rx_msg_total;
        if (on_deliver) {
            MdStatus st = on_deliver(deliver_ctx, kind,
                                     (total > 0u) ? ch->rx_msg_buf : NULL, total);
            if (st != MD_OK) {
                /* Restore reassembly cursor so chunk stays buffered for retry. */
                ch->rx_msg_active = prev_active;
                ch->rx_msg_received = prev_received;
                ch->rx_msg_total = prev_total;
                ch->rx_msg_kind = prev_kind;
                return st;
            }
        }
        ch->rx_msg_active = false;
    }
    return MD_OK;
}

MdStatus md_reliable_drain_pending(MdReliableChannel *ch,
                                   MdRelDeliverFn on_deliver,
                                   void *deliver_ctx) {
    if (!ch) {
        return MD_ERR_INVALID_ARG;
    }
    for (;;) {
        MdRelRxSlot *next = md_rel_find_rx(ch, ch->rx_next_seq);
        if (!next) {
            break;
        }
        MdStatus st = md_rel_reassemble_chunk(
            ch, &next->hdr,
            (next->hdr.payload_len > 0u) ? next->payload : NULL,
            on_deliver, deliver_ctx);
        if (st == MD_ERR_NOMEM || st == MD_ERR_BUSY) {
            return st;
        }
        if (st != MD_OK) {
            /* Malformed chunk: drop slot without advancing rx_next_seq or cumulative ACK. */
            next->active = false;
            return st;
        }
        next->active = false;
        ch->rx_next_seq = md_seq_inc(ch->rx_next_seq);
        ch->rx_seen_any = true;
        ch->ack_dirty = true;
    }
    return MD_OK;
}

bool md_reliable_has_ready_rx(const MdReliableChannel *ch) {
    if (!ch) {
        return false;
    }
    return md_rel_find_rx(ch, ch->rx_next_seq) != NULL;
}

MdStatus md_reliable_on_packet(MdReliableChannel *ch,
                               uint8_t msg_type,
                               const MdReliableHeader *hdr,
                               const uint8_t *payload,
                               uint64_t now_us,
                               MdRelDeliverFn on_deliver,
                               void *deliver_ctx) {
    if (!ch || !hdr) {
        return MD_ERR_INVALID_ARG;
    }
    md_rel_process_peer_ack(ch, hdr->ack, hdr->ack_bits, now_us);

    if (msg_type != (uint8_t)MD_MSG_RELIABLE_CTRL) {
        return MD_OK;
    }
    if (!md_rel_validate_header_ingress(hdr) || (hdr->payload_len > 0u && !payload)) {
        return MD_ERR_PROTOCOL;
    }

    ch->ack_dirty = true;

    int32_t delta = md_seq_diff(hdr->seq, ch->rx_next_seq);
    if (delta < 0) {
        /* Duplicate already-delivered packet; ack_dirty ensures peer gets updated ACK. */
        return MD_OK;
    }
    if ((uint32_t)delta >= MD_REL_WINDOW) {
        return MD_OK;
    }

    if (md_rel_find_rx(ch, hdr->seq) == NULL) {
        MdRelRxSlot *slot = md_rel_alloc_rx(ch);
        if (!slot) {
            return MD_ERR_BUSY;
        }
        slot->active = true;
        slot->hdr = *hdr;
        if (hdr->payload_len > 0u) {
            memcpy(slot->payload, payload, hdr->payload_len);
        }
    }

    return md_reliable_drain_pending(ch, on_deliver, deliver_ctx);
}

void md_reliable_pump(MdReliableChannel *ch,
                      uint64_t now_us,
                      MdRelSendPacketFn send_fn,
                      void *send_ctx) {
    if (!ch || !send_fn) {
        return;
    }
    uint32_t ack = 0u;
    uint32_t ack_bits = 0u;
    md_rel_compute_ack(ch, &ack, &ack_bits);

    /* 1. Retransmit timed-out or fast-retransmit slots in sequence order. */
    uint32_t in_flight = md_seq_dist_fwd(ch->tx_unacked_base, ch->tx_next_seq);
    for (uint32_t off = 0u; off < in_flight && off < MD_REL_WINDOW; ++off) {
        uint32_t seq = md_seq_add(ch->tx_unacked_base, off);
        MdRelTxSlot *slot = md_rel_find_tx(ch, seq);
        if (!slot) {
            continue;
        }
        bool due = (slot->last_tx_us == 0u) ||
                   (now_us >= slot->last_tx_us && now_us - slot->last_tx_us >= slot->rto_us);
        if (due) {
            slot->hdr.ack = ack;
            slot->hdr.ack_bits = ack_bits;
            if (send_fn(send_ctx, (uint8_t)MD_MSG_RELIABLE_CTRL, &slot->hdr,
                        slot->hdr.payload_len > 0u ? slot->payload : NULL) == MD_OK) {
                slot->last_tx_us = now_us;
                slot->sack_skips = 0u;
                if (slot->retries < 8u) {
                    slot->retries += 1u;
                }
                uint32_t next_rto = slot->rto_us + (slot->rto_us / 2u);
                if (next_rto > 1000000u) {
                    next_rto = 1000000u;
                }
                slot->rto_us = next_rto;
                ch->ack_dirty = false;
                ch->last_ack_tx_us = now_us;
            }
        }
    }

    /* 2. Fill open TX sliding window slots from queued messages. */
    while (ch->queue_count > 0u &&
           md_seq_dist_fwd(ch->tx_unacked_base, ch->tx_next_seq) < MD_REL_WINDOW) {
        MdRelTxSlot *slot = md_rel_alloc_tx(ch);
        if (!slot) {
            break;
        }
        MdRelQueuedMsg *q = &ch->queue[0];
        uint32_t seq = ch->tx_next_seq;

        size_t rem = (q->len >= q->offset_sent) ? (q->len - q->offset_sent) : 0u;
        uint16_t chunk_len = (rem > MD_REL_MAX_CHUNK) ? (uint16_t)MD_REL_MAX_CHUNK : (uint16_t)rem;
        uint8_t fflags = 0u;
        if (q->offset_sent == 0u) {
            fflags |= (uint8_t)MD_FRAG_FIRST;
        }
        bool is_last = (q->offset_sent + (size_t)chunk_len >= q->len);
        if (is_last) {
            fflags |= (uint8_t)MD_FRAG_LAST;
        }

        slot->active = true;
        slot->hdr.seq = seq;
        slot->hdr.ack = ack;
        slot->hdr.ack_bits = ack_bits;
        slot->hdr.ctrl_kind = (uint8_t)q->kind;
        slot->hdr.frag_flags = fflags;
        slot->hdr.payload_len = chunk_len;
        slot->hdr.total_len = (uint32_t)q->len;
        slot->hdr.frag_offset = (uint32_t)q->offset_sent;
        if (chunk_len > 0u) {
            memcpy(slot->payload, q->data + q->offset_sent, chunk_len);
        }
        slot->last_tx_us = now_us;
        slot->rto_us = md_rel_base_rto_us(ch, seq);
        slot->retries = 0u;
        slot->sack_skips = 0u;

        ch->tx_next_seq = md_seq_inc(ch->tx_next_seq);
        q->offset_sent += chunk_len;
        if (is_last) {
            free(q->data);
            for (size_t i = 1u; i < ch->queue_count; ++i) {
                ch->queue[i - 1u] = ch->queue[i];
            }
            ch->queue_count -= 1u;
        }

        if (send_fn(send_ctx, (uint8_t)MD_MSG_RELIABLE_CTRL, &slot->hdr,
                    chunk_len > 0u ? slot->payload : NULL) == MD_OK) {
            ch->ack_dirty = false;
            ch->last_ack_tx_us = now_us;
        } else {
            slot->last_tx_us = 0u;
            break;
        }
    }

    /* 3. Flush standalone ACK if receiver state is dirty. */
    if (ch->ack_dirty) {
        MdReliableHeader ah;
        memset(&ah, 0, sizeof(ah));
        ah.ack = ack;
        ah.ack_bits = ack_bits;
        if (send_fn(send_ctx, (uint8_t)MD_MSG_RELIABLE_ACK, &ah, NULL) == MD_OK) {
            ch->ack_dirty = false;
            ch->last_ack_tx_us = now_us;
        }
    }
}

bool md_reliable_has_pending_work(const MdReliableChannel *ch) {
    if (!ch) {
        return false;
    }
    return ch->ack_dirty ||
           ch->queue_count > 0u ||
           (ch->tx_unacked_base != ch->tx_next_seq) ||
           md_reliable_has_ready_rx(ch);
}
