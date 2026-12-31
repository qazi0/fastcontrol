#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#endif

#include "screen/md_input.h"
#include "screen/md_transport.h"
#include "md_endian.h"
#include "md_internal.h"

#if defined(_WIN32)
#include "fc_win32_compat.h"
#include <stdatomic.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

#define MD_RESUME_PROBE_DOMAIN   "machdesk-resume-probe-v1"
#define MD_REAUTH_HINT_DOMAIN    "machdesk-reauth-hint-v1"

#define MD_RESUME_PROBE_AAD_LEN  (MD_OUTER_HDR_LEN + MD_CLIENT_HINT_LEN + 8u + MD_REAUTH_TAG_LEN)
#define MD_RESUME_PROBE_PT_LEN   16u
#define MD_RESUME_PROBE_PKT_LEN  (MD_RESUME_PROBE_AAD_LEN + MD_RESUME_PROBE_PT_LEN + MD_AEAD_TAG_LEN)

#define MD_RESUME_ACK_PT_LEN     16u
#define MD_RESUME_ACK_PKT_LEN    (MD_OUTER_HDR_LEN + MD_RESUME_ACK_PT_LEN + MD_AEAD_TAG_LEN)

#define MD_REAUTH_HINT_BODY_LEN  (8u + MD_REAUTH_TAG_LEN)
#define MD_REAUTH_HINT_PKT_LEN   (MD_OUTER_HDR_LEN + MD_REAUTH_HINT_BODY_LEN)

#define MD_KEEPALIVE_PT_LEN      16u
#define MD_CLIENT_TELEMETRY_LEN  16u
#define MD_HOST_TELEMETRY_LEN    28u

#define MD_HS_CACHE_TTL_US       10000000ULL /* 10 s Msg 2 retry window */
#define MD_HOST_INACTIVE_US      20000000ULL /* 20 s host inactivity timeout */
#define MD_CLIENT_INACTIVE_US    15000000ULL /* 15 s client host-inactivity watchdog */
#define MD_IDR_COALESCE_US       250000ULL   /* 250 ms minimum host IDR spacing */

typedef enum MdClientOpKind {
    MD_OP_NONE = 0,
    MD_OP_PAIR = 1,
    MD_OP_CONNECT = 2,
    MD_OP_RESUME = 3
} MdClientOpKind;

typedef struct MdResolvedPath {
    MdEndpoint ep;
    struct sockaddr_in addr;
    bool resolved;
} MdResolvedPath;

struct MdTransport {
    bool is_host;
    MdTransportCallbacks cb;

    /* Strict lock hierarchy: video_send_mu -> mu -> tx_mu -> sess_mu -> meta_mu. */
    bool locks_init;
    pthread_mutex_t video_send_mu;
    pthread_mutex_t mu;
    pthread_cond_t cond;
    pthread_cond_t state_cb_cv;
    bool state_cb_busy;
    pthread_t state_cb_owner;
    uint32_t state_cb_depth;
    uint64_t last_published_state_seq;
    bool stopping;
    uint32_t stop_waiters;
    pthread_mutex_t tx_mu;
    pthread_mutex_t sess_mu;
    pthread_mutex_t meta_mu;
    pthread_rwlock_t sock_rwlock;

    /* Monotonic session generation & state sequence numbers. */
    _Atomic uint64_t session_gen;
    uint64_t state_seq; /* Protected by mu. */

    /* Worker thread and wakeup self-pipe (thread flags protected by mu). */
    pthread_t io_thread;
    bool thread_started;
    bool thread_joinable;
    bool io_thread_active;
    _Atomic bool running;
    int sock_fd;
    int wake_pipe[2];
    _Atomic uint16_t bound_port;

    /* Identity & pairing state. */
    MdIdentity local_id;
    MdDeviceStore *device_store; /* Host only (borrowed). */
    MdPairingOffer pairing_offer; /* Host only (protected by mu). */
    uint8_t host_x25519_pk[MD_KEY_LEN]; /* Client only. */
    uint8_t client_static_dh[MD_KEY_LEN]; /* Client only. */
    char local_name[MD_MAX_NAME_LEN];

    /* Host completed Msg 2 path-independent retry cache (protected by mu). */
    bool hs_cache_valid;
    _Atomic bool hs_cache_active;
    uint8_t hs_cache_msg1_hash[MD_KEY_LEN];
    uint8_t hs_cache_client_pk[MD_KEY_LEN];
    uint8_t hs_cache_client_epk[MD_KEY_LEN];
    uint64_t hs_cache_handshake_seq;
    uint64_t hs_cache_session_gen;
    uint8_t hs_cache_resp_body[MD_MAX_UDP_PACKET];
    size_t hs_cache_resp_body_len;
    uint64_t hs_cache_session_id;
    uint64_t hs_cache_created_us;

    /* Host IDR callback coalescing (protected by mu). */
    uint64_t last_idr_cb_us;

    /* Active crypto session and peer endpoint (protected by sess_mu). */
    MdCryptoSession sess;
    struct sockaddr_in peer_addr;
    bool has_peer_addr;
    uint32_t host_migration_gen;
    uint64_t migration_min_counter;
    bool has_migration_floor;
    uint64_t last_path_meta_counter;
    bool has_path_meta_counter;
    uint64_t last_telemetry_rx_counter;
    bool has_telemetry_rx_counter;
    uint64_t last_resume_probe_nonce;
    uint32_t fast_mouse_tx_seq;
    uint64_t last_fast_mouse_tx_us;
    uint32_t fast_mouse_rx_seq;
    bool fast_mouse_rx_seen;
    uint64_t rtt_epoch_us;
    /* Host video shard micro-pacing state (protected by video_send_mu). */
    uint32_t shard_pace_counter;
    uint32_t shard_pace_frame_id;
    uint32_t shard_pace_accum_us;
    uint64_t shard_pace_session_gen;
    bool shard_pace_has_frame;

    /* Client multi-path racing state (protected by mu). */
    MdResolvedPath paths[MD_MAX_PATHS];
    size_t path_count;
    size_t active_path_idx;
    MdStreamConfig stream_cfg;
    bool stream_cfg_dirty;
    _Atomic uint64_t handshake_seq;
    uint32_t client_migration_gen;

    /* Pending client handshake/resume/disconnect operation (protected by mu). */
    bool op_in_flight;
    bool disconnect_in_flight;
    bool disconnect_bypass_pending;
    MdClientOpKind pending_op;
    uint32_t op_generation;
    MdStatus op_result;
    bool op_done;
    bool op_rebind_socket;
    uint8_t op_pair_token[MD_TOKEN_LEN];
    uint64_t op_start_us;
    uint64_t op_last_tx_us;
    uint64_t op_probe_nonce;
    uint32_t op_migration_gen;
    uint64_t op_hs_nonce;
    bool op_in_hs_phase;
    bool op_hs_active;
    /* Single path-independent Noise IK Msg 1 shared across all candidate paths. */
    MdNoiseHandshake pending_hs;
    uint8_t pending_msg1[MD_OUTER_HDR_LEN + MD_NOISE_IK_MSG1_OVERHEAD + 256u];
    size_t pending_msg1_len;
    bool force_idr_nack_pending;

    /* Subsystems. */
    MdFecSender fec_sender;        /* Host only (protected by tx_mu). */
    MdVideoReassembler reassembler; /* Client only (owned by io_thread). */
    MdReliableChannel reliable;    /* Protected by mu. */
    MdAbrController abr;           /* Host only (owned by io_thread). */

    /* Timing (owned by io_thread). */
    uint64_t last_keepalive_tx_us;
    uint64_t last_telemetry_tx_us;
    uint64_t last_rx_us;
    uint64_t last_tx_bytes_sample;
    uint64_t last_tx_sample_us;
    uint32_t last_sent_focus_wid;
    uint32_t last_sent_crop_wid;
    uint32_t last_sent_codec;
    bool last_sent_video_active;

    /* Host authoritative effective codec and dynamic link-PHY max bitrate ceiling. */
    _Atomic uint32_t host_active_codec;
    _Atomic uint32_t host_max_kbps;
    _Atomic bool host_max_kbps_dirty;

    /* Lock-free atomic telemetry counters. */
    _Atomic uint32_t t_fps_x10;
    _Atomic uint32_t t_capture_encode_us;
    _Atomic uint32_t t_decode_us;
    _Atomic uint32_t t_rtt_us;
    _Atomic uint32_t t_reconnect_last_us;
    _Atomic uint32_t t_bitrate_kbps;
    _Atomic uint32_t t_measured_bitrate_kbps;
    _Atomic uint32_t t_packet_loss_permille;
    _Atomic uint64_t t_fec_recovered;
    _Atomic uint64_t t_frames_sent;
    _Atomic uint64_t t_frames_received;
    _Atomic uint64_t t_frames_dropped;
    _Atomic uint64_t t_bytes_sent;
    _Atomic uint64_t t_bytes_received;
    _Atomic uint16_t t_video_width;
    _Atomic uint16_t t_video_height;
    _Atomic uint32_t t_focused_window_id;
    _Atomic uint32_t t_cropped_window_id;
    _Atomic uint32_t t_active_path;
    _Atomic uint32_t t_codec;
    _Atomic uint32_t t_session_state;
    _Atomic bool t_video_active;

    /* Peer metadata strings (protected by meta_mu). */
    char peer_ip[MD_MAX_HOST_LEN];
    char peer_name[MD_MAX_NAME_LEN];
};

/* ---- Socket, Pipe & State Serialization Helpers ---- */

static bool md_set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return false;
    }
    int fdflags = fcntl(fd, F_GETFD, 0);
    if (fdflags < 0) {
        return false;
    }
    if (fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC) < 0) {
        return false;
    }
    return true;
}

static void md_wake_io(MdTransport *tr) {
    if (tr && tr->wake_pipe[1] >= 0) {
        uint8_t b = 1u;
        ssize_t r = write(tr->wake_pipe[1], &b, 1u);
        (void)r;
    }
}

static void md_drain_wake(MdTransport *tr) {
    uint8_t buf[64];
    for (;;) {
        ssize_t r = read(tr->wake_pipe[0], buf, sizeof(buf));
        if (r <= 0) {
            break;
        }
    }
}

static MdStatus md_open_udp_socket(uint16_t bind_port, int *out_fd, uint16_t *out_bound_port) {
#if defined(_WIN32)
    if (fc_win32_net_init() != 0) {
        return MD_ERR_SOCKET;
    }
#endif
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return MD_ERR_SOCKET;
    }
#if defined(_WIN32)
    {
        /* Belt-and-suspenders: suppress ICMP Port Unreachable -> WSAECONNRESET on UDP recvfrom. */
        SOCKET raw_s = fc_win_fd_to_socket(fd);
        if (raw_s != INVALID_SOCKET) {
            BOOL disable_reset = FALSE;
            DWORD bytes_ret = 0u;
            (void)WSAIoctl(raw_s, SIO_UDP_CONNRESET, &disable_reset, sizeof(disable_reset),
                           NULL, 0, &bytes_ret, NULL, NULL);
        }
    }
#endif
    if (!md_set_nonblock(fd)) {
        close(fd);
        return MD_ERR_SOCKET;
    }

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, (socklen_t)sizeof(one));
#if defined(SO_NOSIGPIPE)
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
#endif
#if defined(SO_NET_SERVICE_TYPE) && defined(NET_SERVICE_TYPE_VI)
    /* Apple interactive low-latency video/control service class (maps to Wi-Fi WMM AC_VI). */
    int svc_type = NET_SERVICE_TYPE_VI;
    (void)setsockopt(fd, SOL_SOCKET, SO_NET_SERVICE_TYPE, &svc_type, (socklen_t)sizeof(svc_type));
#endif
#if defined(IP_TOS)
    /* DSCP EF (0xB8) on ephemeral client sockets prioritizes uplink mouse/keepalives (WMM AC_VO),
     * while DSCP AF41 (0x88) on host sockets maps downlink video into WMM Interactive Video (AC_VI). */
    int dscp = (bind_port == 0u) ? 0xB8 : 0x88;
    (void)setsockopt(fd, IPPROTO_IP, IP_TOS, &dscp, (socklen_t)sizeof(dscp));
#endif

    int buf_sz = 8 * 1024 * 1024;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, (socklen_t)sizeof(buf_sz)) != 0) {
        buf_sz = 4 * 1024 * 1024;
        if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, (socklen_t)sizeof(buf_sz)) != 0) {
            buf_sz = 1024 * 1024;
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, (socklen_t)sizeof(buf_sz));
        }
    }
    /* Bound SO_SNDBUF to 512 KB (256 KB fallback) to prevent Wi-Fi kernel TX bufferbloat;
     * multi-MB 3.5K/5K/6K keyframes drain cleanly via bounded ENOBUFS micro-retries in emit_shard. */
    buf_sz = 512 * 1024;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, (socklen_t)sizeof(buf_sz)) != 0) {
        buf_sz = 256 * 1024;
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, (socklen_t)sizeof(buf_sz));
    }

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_ANY);
    sin.sin_port = htons(bind_port);
    if (bind(fd, (const struct sockaddr *)&sin, (socklen_t)sizeof(sin)) != 0) {
        close(fd);
        return MD_ERR_SOCKET;
    }

    struct sockaddr_in actual;
    socklen_t alen = (socklen_t)sizeof(actual);
    memset(&actual, 0, sizeof(actual));
    if (getsockname(fd, (struct sockaddr *)&actual, &alen) != 0) {
        close(fd);
        return MD_ERR_SOCKET;
    }

    *out_fd = fd;
    *out_bound_port = ntohs(actual.sin_port);
    return MD_OK;
}

static bool md_resolve_ipv4(const MdEndpoint *ep, struct sockaddr_in *out_addr) {
    if (!ep || ep->host[0] == '\0' || ep->port == 0u || !out_addr) {
        return false;
    }
#if defined(_WIN32)
    (void)fc_win32_net_init();
#endif
    memset(out_addr, 0, sizeof(*out_addr));
    out_addr->sin_family = AF_INET;
    out_addr->sin_port = htons(ep->port);
    if (inet_pton(AF_INET, ep->host, &out_addr->sin_addr) == 1) {
        return true;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(ep->host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    bool ok = false;
    if (res->ai_family == AF_INET && res->ai_addrlen >= sizeof(struct sockaddr_in)) {
        memcpy(out_addr, res->ai_addr, sizeof(struct sockaddr_in));
        out_addr->sin_port = htons(ep->port);
        ok = true;
    }
    freeaddrinfo(res);
    return ok;
}

static void md_set_peer_meta(MdTransport *tr,
                             const struct sockaddr_in *addr,
                             const char *peer_name) {
    char ip_buf[MD_MAX_HOST_LEN];
    ip_buf[0] = '\0';
    if (addr) {
        (void)inet_ntop(AF_INET, &addr->sin_addr, ip_buf, (socklen_t)sizeof(ip_buf));
    }
    pthread_mutex_lock(&tr->meta_mu);
    if (addr) {
        md_copy_cstr(tr->peer_ip, sizeof(tr->peer_ip), ip_buf);
    }
    if (peer_name) {
        md_copy_cstr(tr->peer_name, sizeof(tr->peer_name), peer_name);
    }
    pthread_mutex_unlock(&tr->meta_mu);
}

/* Publishes t_session_state and allocates monotonic state_seq while caller holds tr->mu. */
static uint64_t md_publish_state_locked(MdTransport *tr, MdSessionState state) {
    tr->state_seq += 1u;
    atomic_store_explicit(&tr->t_session_state, (uint32_t)state, memory_order_release);
    return tr->state_seq;
}

/* Serializes on_session_state callbacks strictly in monotonic state_seq order via a
 * stop-interruptible condvar gate (never holds mu across callback; never deadlocks on stop). */
static void md_emit_state_cb(MdTransport *tr, MdSessionState state, uint64_t seq) {
    if (!tr || !tr->cb.on_session_state || !tr->locks_init) {
        return;
    }
    pthread_t self = pthread_self();
    bool should_invoke = false;

    pthread_mutex_lock(&tr->mu);
    while (tr->state_cb_busy && !pthread_equal(tr->state_cb_owner, self) && !tr->stopping) {
        pthread_cond_wait(&tr->state_cb_cv, &tr->mu);
    }
    if (tr->stopping && !(tr->state_cb_busy && pthread_equal(tr->state_cb_owner, self))) {
        pthread_mutex_unlock(&tr->mu);
        return;
    }
    if (seq > tr->last_published_state_seq) {
        tr->last_published_state_seq = seq;
        tr->state_cb_busy = true;
        tr->state_cb_owner = self;
        tr->state_cb_depth += 1u;
        should_invoke = true;
    }
    pthread_mutex_unlock(&tr->mu);

    if (!should_invoke) {
        return;
    }

    MdTelemetrySnapshot snap;
    md_transport_get_telemetry(tr, &snap);
    snap.session_state = state;
    tr->cb.on_session_state(tr->cb.user_ctx, state, &snap);

    pthread_mutex_lock(&tr->mu);
    if (tr->state_cb_depth > 0u) {
        tr->state_cb_depth -= 1u;
    }
    if (tr->state_cb_depth == 0u) {
        tr->state_cb_busy = false;
        pthread_cond_broadcast(&tr->state_cb_cv);
    }
    pthread_mutex_unlock(&tr->mu);
}

static void md_host_request_idr(MdTransport *tr,
                                uint64_t now_us,
                                uint64_t expected_gen,
                                bool bypass_coalesce) {
    if (!tr || !tr->is_host || !tr->cb.on_idr_requested) {
        return;
    }
    bool fire = false;
    uint32_t cur_rtt = atomic_load_explicit(&tr->t_rtt_us, memory_order_relaxed);
    uint64_t cooldown_us = MD_IDR_COALESCE_US;
    if (!bypass_coalesce && cur_rtt > 125000u) {
        uint64_t scaled = (uint64_t)cur_rtt * 2u;
        if (scaled > 1200000u) {
            scaled = 1200000u;
        }
        if (scaled > cooldown_us) {
            cooldown_us = scaled;
        }
    }
    pthread_mutex_lock(&tr->mu);
    bool gen_ok = (atomic_load_explicit(&tr->session_gen, memory_order_acquire) == expected_gen);
    if (gen_ok &&
        (bypass_coalesce ||
         tr->last_idr_cb_us == 0u ||
         now_us >= tr->last_idr_cb_us + cooldown_us)) {
        tr->last_idr_cb_us = now_us;
        fire = true;
    }
    pthread_mutex_unlock(&tr->mu);
    if (fire && atomic_load_explicit(&tr->session_gen, memory_order_acquire) == expected_gen) {
        tr->cb.on_idr_requested(tr->cb.user_ctx);
    }
}

static void md_host_notify_abr_if_clamped(MdTransport *tr, uint64_t now_us) {
    if (!tr || !tr->is_host || !tr->abr.ceiling_clamped) {
        return;
    }
    tr->abr.ceiling_clamped = false;
    tr->abr.last_notified_kbps = tr->abr.target_kbps;
    tr->abr.last_notified_fps = tr->abr.target_fps;
    tr->abr.last_notify_us = now_us;
    atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps, memory_order_relaxed);
    if (tr->cb.on_bitrate_target) {
        tr->cb.on_bitrate_target(tr->cb.user_ctx, tr->abr.target_kbps, tr->abr.target_fps);
    }
}

static MdStatus md_raw_sendto(MdTransport *tr,
                              const uint8_t *buf,
                              size_t len,
                              const struct sockaddr_in *dst) {
    if (!tr || !dst || len == 0u || !tr->locks_init) {
        return MD_ERR_SOCKET;
    }
    pthread_rwlock_rdlock(&tr->sock_rwlock);
    int fd = tr->sock_fd;
    if (fd < 0) {
        pthread_rwlock_unlock(&tr->sock_rwlock);
        return MD_ERR_SOCKET;
    }
    ssize_t sent = sendto(fd, buf, len, 0,
                          (const struct sockaddr *)dst, (socklen_t)sizeof(*dst));
    int saved_errno = errno;
    pthread_rwlock_unlock(&tr->sock_rwlock);
    if (sent < 0) {
        if (saved_errno == EAGAIN || saved_errno == EWOULDBLOCK || saved_errno == ENOBUFS) {
            return MD_ERR_BUSY;
        }
        return MD_ERR_SOCKET;
    }
    atomic_fetch_add_explicit(&tr->t_bytes_sent, (uint64_t)sent, memory_order_relaxed);
    return MD_OK;
}

static MdStatus md_send_encrypted_pkt(MdTransport *tr,
                                      MdPktType pkt_type,
                                      uint16_t flags,
                                      const uint8_t *plaintext,
                                      size_t plaintext_len,
                                      const struct sockaddr_in *explicit_dst) {
    if (plaintext_len > MD_MAX_PLAINTEXT_LEN) {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t wire[MD_MAX_UDP_PACKET];
    struct sockaddr_in dst;
    size_t ct_len = 0u;

    pthread_mutex_lock(&tr->sess_mu);
    if (!tr->sess.valid) {
        pthread_mutex_unlock(&tr->sess_mu);
        return MD_ERR_NOT_PAIRED;
    }
    if (explicit_dst) {
        dst = *explicit_dst;
    } else if (tr->has_peer_addr) {
        dst = tr->peer_addr;
    } else {
        pthread_mutex_unlock(&tr->sess_mu);
        return MD_ERR_SOCKET;
    }

    MdOuterHeader outer;
    outer.magic = MD_WIRE_MAGIC;
    outer.version = (uint8_t)MD_PROTO_VERSION;
    outer.pkt_type = (uint8_t)pkt_type;
    outer.flags = flags;
    outer.session_id = tr->sess.session_id;
    outer.counter = tr->sess.send_counter;

    if (md_wire_encode_outer(&outer, wire, sizeof(wire)) != MD_OK) {
        pthread_mutex_unlock(&tr->sess_mu);
        return MD_ERR_PROTOCOL;
    }
    uint64_t used_counter = 0u;
    MdStatus st = md_session_encrypt(&tr->sess, wire, MD_OUTER_HDR_LEN,
                                     plaintext, plaintext_len,
                                     &used_counter,
                                     wire + MD_OUTER_HDR_LEN,
                                     sizeof(wire) - MD_OUTER_HDR_LEN,
                                     &ct_len);
    pthread_mutex_unlock(&tr->sess_mu);
    if (st != MD_OK) {
        return st;
    }
    return md_raw_sendto(tr, wire, MD_OUTER_HDR_LEN + ct_len, &dst);
}

/* ---- Reliable & Video Helper Callbacks ---- */

typedef struct MdRelSendCtx {
    MdTransport *tr;
} MdRelSendCtx;

static MdStatus md_tr_rel_send_cb(void *ctx,
                                  uint8_t msg_type,
                                  const MdReliableHeader *hdr,
                                  const uint8_t *payload) {
    MdRelSendCtx *sc = (MdRelSendCtx *)ctx;
    uint8_t pt[MD_MAX_PLAINTEXT_LEN];
    pt[0] = msg_type;
    size_t body_len = 0u;
    MdStatus st = md_wire_encode_reliable(hdr, payload, pt + 1u, sizeof(pt) - 1u, &body_len);
    if (st != MD_OK) {
        return st;
    }
    return md_send_encrypted_pkt(sc->tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
}

typedef struct MdDeliveredCtrl {
    bool has_msg;
    MdCtrlKind kind;
    uint8_t *data;
    size_t len;
} MdDeliveredCtrl;

typedef struct MdCtrlBatch {
    uint64_t session_gen;
    MdDeliveredCtrl items[MD_REL_WINDOW];
    size_t count;
} MdCtrlBatch;

static MdStatus md_tr_rel_collect_cb(void *ctx,
                                     MdCtrlKind kind,
                                     const uint8_t *payload,
                                     size_t payload_len) {
    MdCtrlBatch *batch = (MdCtrlBatch *)ctx;
    if (batch->count >= MD_REL_WINDOW) {
        return MD_ERR_BUSY;
    }
    uint8_t *copy = NULL;
    if (payload_len > 0u) {
        if (!payload) {
            return MD_ERR_PROTOCOL;
        }
        copy = (uint8_t *)malloc(payload_len);
        if (!copy) {
            return MD_ERR_NOMEM;
        }
        memcpy(copy, payload, payload_len);
    }
    batch->items[batch->count].has_msg = true;
    batch->items[batch->count].kind = kind;
    batch->items[batch->count].data = copy;
    batch->items[batch->count].len = payload_len;
    batch->count += 1u;
    return MD_OK;
}

static MdStatus md_host_emit_nack_shard_cb(void *ctx,
                                           const MdVideoShardHeader *hdr,
                                           const uint8_t *payload) {
    MdTransport *tr = (MdTransport *)ctx;
    uint8_t pt[MD_MAX_PLAINTEXT_LEN];
    pt[0] = (uint8_t)MD_MSG_VIDEO_SHARD;
    size_t body_len = 0u;
    MdStatus st = md_wire_encode_video_shard(hdr, payload, pt + 1u, sizeof(pt) - 1u, &body_len);
    if (st != MD_OK) {
        return st;
    }
    st = md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
    return (st == MD_ERR_BUSY) ? MD_OK : st;
}

static MdStatus md_host_emit_shard_cb(void *ctx,
                                      const MdVideoShardHeader *hdr,
                                      const uint8_t *payload) {
    MdTransport *tr = (MdTransport *)ctx;
    if (!atomic_load_explicit(&tr->running, memory_order_acquire) ||
        atomic_load_explicit(&tr->session_gen, memory_order_acquire) != tr->shard_pace_session_gen) {
        return MD_ERR_IO;
    }
    uint8_t pt[MD_MAX_PLAINTEXT_LEN];
    pt[0] = (uint8_t)MD_MSG_VIDEO_SHARD;
    size_t body_len = 0u;
    MdStatus st = md_wire_encode_video_shard(hdr, payload, pt + 1u, sizeof(pt) - 1u, &body_len);
    if (st != MD_OK) {
        return st;
    }
    if (!tr->shard_pace_has_frame || tr->shard_pace_frame_id != hdr->frame_id) {
        tr->shard_pace_has_frame = true;
        tr->shard_pace_frame_id = hdr->frame_id;
        tr->shard_pace_counter = 0u;
        tr->shard_pace_accum_us = 0u;
    }
    bool is_key = (hdr->flags & MD_VIDEO_FLAG_KEYFRAME) != 0u;
    bool large_key = (is_key && hdr->data_shards > 160u);
#if defined(__ANDROID__)
    /* Mobile Wi-Fi TX ring pacing budgets: <= 4.5 ms per P-frame, <= 12 ms per IDR. */
    uint32_t frame_pace_budget_us = is_key ? 12000u : 4500u;
#else
    uint32_t frame_pace_budget_us = 1200u;
    if (large_key) {
        uint32_t scaled = (uint32_t)hdr->data_shards * 20u;
        if (scaled < 6000u) {
            scaled = 6000u;
        }
        if (scaled > 25000u) {
            scaled = 25000u;
        }
        frame_pace_budget_us = scaled;
    } else if (is_key) {
        frame_pace_budget_us = 4000u;
    }
#endif

    st = md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
    if (st == MD_ERR_BUSY) {
        /* Briefly retry transient ENOBUFS/EAGAIN within the bounded per-frame budget
         * (3 short 200 us retries on P-frames, 6-8 on keyframes) while releasing tx_mu across
         * sleeps so NACK retransmits on io_thread are never blocked behind pacing/backpressure. */
        int retries = large_key ? 8 : (is_key ? 6 : 3);
        for (int r = 0; r < retries && st == MD_ERR_BUSY && tr->shard_pace_accum_us < frame_pace_budget_us; ++r) {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 200000L;
            pthread_mutex_unlock(&tr->tx_mu);
            (void)nanosleep(&ts, NULL);
            pthread_mutex_lock(&tr->tx_mu);
            if (!atomic_load_explicit(&tr->running, memory_order_acquire) ||
                atomic_load_explicit(&tr->session_gen, memory_order_acquire) != tr->shard_pace_session_gen) {
                return MD_ERR_IO;
            }
            tr->shard_pace_accum_us += 200u;
            st = md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
        }
        if (st == MD_ERR_BUSY) {
            return MD_OK;
        }
    }

#if defined(__ANDROID__)
    /* Android mobile Wi-Fi TX micro-pacing: scale wire burst rate dynamically from
     * min(effective_target * 1.4, host_max * 1.4) so 2.4 GHz 11n (~12 Mbps) paces gently
     * around 16-18 Mbps wire (<= 4.5 ms P-frame, <= 12 ms IDR) without overflowing the TX
     * ring during SEC 0-1, while 5/6 GHz scales smoothly up to 36 Mbps. Releases tx_mu
     * across every nanosleep so urgent NACK retransmits on io_thread never block. */
    if (st == MD_OK && (large_key || hdr->data_shards > 16u)) {
        tr->shard_pace_counter += 1u;
        uint32_t cur_kbps = atomic_load_explicit(&tr->t_bitrate_kbps, memory_order_relaxed);
        uint32_t hmax_kbps = atomic_load_explicit(&tr->host_max_kbps, memory_order_relaxed);
        uint32_t eff_kbps = (cur_kbps >= 4000u) ? cur_kbps : 12000u;
        if (hmax_kbps > 0u && eff_kbps > hmax_kbps) {
            eff_kbps = hmax_kbps;
        }
        uint32_t wire_cap_kbps = (eff_kbps * 14u) / 10u;
        if (wire_cap_kbps < 8000u) {
            wire_cap_kbps = 8000u;
        }
        uint32_t burst_shards = (wire_cap_kbps <= 22000u) ? 6u : 8u;
        uint32_t total_shards = (uint32_t)hdr->data_shards + (uint32_t)hdr->parity_shards;
        uint32_t est_gaps = (total_shards > burst_shards)
                              ? ((total_shards - 1u) / burst_shards)
                              : 1u;
        uint32_t wire_us = (uint32_t)(((uint64_t)burst_shards * 1300ULL * 8000ULL) /
                                      (uint64_t)wire_cap_kbps);
        uint32_t budget_per_gap = frame_pace_budget_us / est_gaps;
        uint32_t pace_us = (wire_us < budget_per_gap) ? wire_us : budget_per_gap;
        uint32_t max_gap_us = (wire_cap_kbps <= 22000u) ? 1200u : 900u;
        if (pace_us < 150u) {
            pace_us = 150u;
        }
        if (pace_us > max_gap_us) {
            pace_us = max_gap_us;
        }
        if (tr->shard_pace_counter < total_shards &&
            (tr->shard_pace_counter % burst_shards) == 0u &&
            tr->shard_pace_accum_us < frame_pace_budget_us) {
            uint32_t remain_us = frame_pace_budget_us - tr->shard_pace_accum_us;
            uint32_t wait_us = (pace_us <= remain_us) ? pace_us : remain_us;
            uint64_t start_us = md_now_us();
            pthread_mutex_unlock(&tr->tx_mu);
            if (wait_us >= 150u) {
                struct timespec ts;
                ts.tv_sec = 0;
                ts.tv_nsec = (long)wait_us * 1000L;
                (void)nanosleep(&ts, NULL);
            } else {
                uint64_t deadline = start_us + (uint64_t)wait_us;
                while (md_now_us() < deadline) {
                    sched_yield();
                }
            }
            pthread_mutex_lock(&tr->tx_mu);
            if (!atomic_load_explicit(&tr->running, memory_order_acquire) ||
                atomic_load_explicit(&tr->session_gen, memory_order_acquire) != tr->shard_pace_session_gen) {
                return MD_ERR_IO;
            }
            uint64_t end_us = md_now_us();
            uint64_t actual = (end_us >= start_us) ? (end_us - start_us) : (uint64_t)wait_us;
            if (actual < (uint64_t)wait_us) {
                actual = (uint64_t)wait_us;
            }
            if (actual >= (uint64_t)remain_us) {
                tr->shard_pace_accum_us = frame_pace_budget_us;
            } else {
                tr->shard_pace_accum_us += (uint32_t)actual;
            }
        }
    }
#else
    /* Bitrate-aware micro-pacing:
     * - Clean LAN (wired or Wi-Fi < 12 ms RTT, < 0.5% loss): zero per-P-frame spin so encoder
     *   and reader threads never stall during 60-120 fps motion.
     * - Large keyframes (> 160 shards) or noisy/WAN links: pace smoothly while releasing tx_mu
     *   across sleeps so urgent NACK retransmits never queue behind keyframe pacing. */
    uint32_t cur_rtt = atomic_load_explicit(&tr->t_rtt_us, memory_order_relaxed);
    uint32_t cur_loss = atomic_load_explicit(&tr->t_packet_loss_permille, memory_order_relaxed);
    uint32_t cur_path = atomic_load_explicit(&tr->t_active_path, memory_order_relaxed);
    bool clean_lan = (cur_path == (uint32_t)MD_PATH_LAN &&
                      cur_rtt < 12000u && cur_loss < 5u);
    bool wired_lan = (clean_lan && cur_rtt > 0u && cur_rtt < 2500u);
    if (st == MD_OK && (large_key || (hdr->data_shards > 24u && !clean_lan))) {
        tr->shard_pace_counter += 1u;
        uint32_t cur_kbps = atomic_load_explicit(&tr->t_bitrate_kbps, memory_order_relaxed);
        uint32_t burst_shards = large_key ? 16u : ((cur_kbps == 0u || cur_kbps >= 10000u) ? 8u : 6u);
        uint32_t pace_us = 0u;
        if (large_key) {
            if (tr->shard_pace_counter > 64u) {
                if (wired_lan) {
                    pace_us = 80u;
                } else {
                    uint32_t eff_kbps = (cur_kbps >= 8000u) ? cur_kbps : 24000u;
                    /* Target ~4x active bitrate burst rate (bounded 120..350 us per 16 shards). */
                    uint32_t wire_us = (uint32_t)((16ULL * 1400ULL * 8000ULL) / ((uint64_t)eff_kbps * 4ULL));
                    if (wire_us < 120u) {
                        wire_us = 120u;
                    }
                    if (wire_us > 350u) {
                        wire_us = 350u;
                    }
                    pace_us = wire_us;
                }
            }
        } else {
            pace_us = (cur_kbps == 0u || cur_kbps >= 10000u) ? 40u : 75u;
        }
        if (pace_us > 0u &&
            (tr->shard_pace_counter % burst_shards) == 0u &&
            tr->shard_pace_accum_us < frame_pace_budget_us) {
            uint32_t remain_us = frame_pace_budget_us - tr->shard_pace_accum_us;
            uint32_t wait_us = (pace_us <= remain_us) ? pace_us : remain_us;
            uint64_t start_us = md_now_us();
            pthread_mutex_unlock(&tr->tx_mu);
            if (wait_us >= 150u) {
                struct timespec ts;
                ts.tv_sec = 0;
                ts.tv_nsec = (long)wait_us * 1000L;
                (void)nanosleep(&ts, NULL);
            } else {
                uint64_t deadline = start_us + (uint64_t)wait_us;
                while (md_now_us() < deadline) {
                    sched_yield();
                }
            }
            pthread_mutex_lock(&tr->tx_mu);
            if (!atomic_load_explicit(&tr->running, memory_order_acquire) ||
                atomic_load_explicit(&tr->session_gen, memory_order_acquire) != tr->shard_pace_session_gen) {
                return MD_ERR_IO;
            }
            uint64_t end_us = md_now_us();
            uint64_t actual = (end_us >= start_us) ? (end_us - start_us) : (uint64_t)wait_us;
            if (actual < (uint64_t)wait_us) {
                actual = (uint64_t)wait_us;
            }
            if (actual >= (uint64_t)remain_us) {
                tr->shard_pace_accum_us = frame_pace_budget_us;
            } else {
                tr->shard_pace_accum_us += (uint32_t)actual;
            }
        }
    }
#endif
    return st;
}

static void md_client_emit_nack_cb(void *ctx, const MdVideoNack *nack) {
    MdTransport *tr = (MdTransport *)ctx;
    uint8_t pt[1u + 16u];
    pt[0] = (uint8_t)MD_MSG_VIDEO_NACK;
    size_t body_len = 0u;
    if (md_wire_encode_nack(nack, pt + 1u, sizeof(pt) - 1u, &body_len) == MD_OK) {
        (void)md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
    }
}

static void md_client_emit_frame_cb(void *ctx,
                                    const uint8_t *frame_data,
                                    size_t frame_len,
                                    uint32_t frame_id,
                                    uint64_t pts_us,
                                    MdVideoCodec codec,
                                    uint16_t width,
                                    uint16_t height,
                                    uint8_t flags) {
    MdTransport *tr = (MdTransport *)ctx;
    atomic_fetch_add_explicit(&tr->t_frames_received, 1u, memory_order_relaxed);
    atomic_store_explicit(&tr->t_video_width, width, memory_order_relaxed);
    atomic_store_explicit(&tr->t_video_height, height, memory_order_relaxed);
    atomic_store_explicit(&tr->t_codec, (uint32_t)codec, memory_order_relaxed);
    atomic_store_explicit(&tr->t_fec_recovered, tr->reassembler.fec_recovered_total,
                          memory_order_relaxed);
    atomic_store_explicit(&tr->t_frames_dropped, tr->reassembler.frames_dropped_total,
                          memory_order_relaxed);
    atomic_store_explicit(&tr->t_packet_loss_permille, tr->reassembler.loss_permille,
                          memory_order_relaxed);

    if (tr->cb.on_video_frame) {
        tr->cb.on_video_frame(tr->cb.user_ctx, frame_data, frame_len,
                              frame_id, pts_us, codec, width, height, flags);
    }
}

/* ---- Client Session Invalidation & Handshake Builders ---- */

static void md_client_wipe_pending_hs_locked(MdTransport *tr) {
    md_noise_handshake_wipe(&tr->pending_hs);
    tr->pending_msg1_len = 0u;
    tr->op_hs_active = false;
}

static void md_client_invalidate_session_locked(MdTransport *tr, uint64_t *out_state_seq) {
    md_reliable_reset(&tr->reliable);
    tr->stream_cfg_dirty = false;
    pthread_mutex_lock(&tr->sess_mu);
    md_crypto_session_wipe(&tr->sess);
    tr->has_peer_addr = false;
    tr->last_telemetry_rx_counter = 0u;
    tr->has_telemetry_rx_counter = false;
    atomic_fetch_add_explicit(&tr->session_gen, 1u, memory_order_acq_rel);
    pthread_mutex_unlock(&tr->sess_mu);
    atomic_store_explicit(&tr->t_video_active, false, memory_order_relaxed);
    uint64_t seq = md_publish_state_locked(tr, MD_STATE_DISCONNECTED);
    if (out_state_seq) {
        *out_state_seq = seq;
    }
}

static void md_client_flush_stream_cfg_locked(MdTransport *tr) {
    if (!tr->stream_cfg_dirty) {
        return;
    }
    uint8_t sc_wire[32];
    size_t sc_len = 0u;
    if (md_wire_encode_stream_config(&tr->stream_cfg, sc_wire,
                                     sizeof(sc_wire), &sc_len) == MD_OK) {
        if (md_reliable_enqueue(&tr->reliable, MD_CTRL_STREAM_CONFIG,
                                sc_wire, sc_len) == MD_OK) {
            tr->stream_cfg_dirty = false;
        }
    } else {
        tr->stream_cfg_dirty = false;
    }
}

static void md_client_finish_op_locked(MdTransport *tr, MdStatus st) {
    tr->pending_op = MD_OP_NONE;
    tr->op_result = st;
    tr->op_done = true;
    tr->op_in_hs_phase = false;
    md_secure_wipe(tr->op_pair_token, sizeof(tr->op_pair_token));
    md_client_wipe_pending_hs_locked(tr);
    pthread_cond_broadcast(&tr->cond);
}

/* Prepares ONE path-independent Noise IK Msg 1 shared across all candidate paths. */
static MdStatus md_client_prepare_hs_msg1_locked(MdTransport *tr,
                                                 bool is_pairing,
                                                 uint64_t now_us) {
    size_t resolved_count = 0u;
    MdPathKind single_kind = MD_PATH_UNKNOWN;
    for (size_t i = 0u; i < tr->path_count; ++i) {
        if (tr->paths[i].resolved) {
            single_kind = tr->paths[i].ep.kind;
            ++resolved_count;
        }
    }
    if (resolved_count == 0u) {
        return MD_ERR_INVALID_ARG;
    }

    uint64_t seq = atomic_fetch_add_explicit(&tr->handshake_seq, 1u, memory_order_acq_rel) + 1u;

    uint8_t nonce_bytes[8];
    MdStatus st = md_random_bytes(nonce_bytes, sizeof(nonce_bytes));
    if (st != MD_OK) {
        return st;
    }
    tr->op_hs_nonce = md_get_u64_le(nonce_bytes);
    md_client_wipe_pending_hs_locked(tr);

    MdHandshakeInitPayload init_p;
    memset(&init_p, 0, sizeof(init_p));
    init_p.handshake_seq = seq;
    init_p.client_time_us = now_us;
    /* Preserve 0x0 ("Native") end-to-end instead of silently forcing 1920x1080. */
    init_p.viewport_width = tr->stream_cfg.target_width;
    init_p.viewport_height = tr->stream_cfg.target_height;
    init_p.target_fps = tr->stream_cfg.target_fps ? tr->stream_cfg.target_fps : 60u;
    init_p.max_bitrate_kbps = tr->stream_cfg.max_bitrate_kbps;
    init_p.codec = (uint8_t)(tr->stream_cfg.codec ? tr->stream_cfg.codec : MD_CODEC_HEVC);
    init_p.preset = (uint8_t)tr->stream_cfg.preset;
    init_p.focus_window_id = tr->stream_cfg.focus_window_id;
    init_p.hs_flags = (uint8_t)(MD_HS_FLAG_WANT_IDR | (is_pairing ? MD_HS_FLAG_PAIRING : 0u));
    init_p.crop_to_window = tr->stream_cfg.crop_to_window ? 1u : 0u;
    init_p.hi_dpi = tr->stream_cfg.hi_dpi;
    init_p.path_kind = (resolved_count == 1u) ? (uint8_t)single_kind : (uint8_t)MD_PATH_UNKNOWN;

    if (is_pairing) {
        memcpy(init_p.pair_token, tr->op_pair_token, MD_TOKEN_LEN);
        memcpy(init_p.client_ed25519_pk, tr->local_id.ed25519_pk, MD_ED25519_PK_LEN);
        uint8_t digest[MD_KEY_LEN];
        md_pairing_binding_digest(tr->host_x25519_pk, tr->local_id.x25519_pk,
                                  tr->op_pair_token, digest);
        md_ed25519_sign(&tr->local_id, digest, sizeof(digest), init_p.binding_sig);
        md_secure_wipe(digest, sizeof(digest));
        md_copy_cstr(init_p.device_name, sizeof(init_p.device_name), tr->local_name);
    }

    uint8_t payload_wire[256];
    size_t payload_len = 0u;
    st = md_wire_encode_hs_init_payload(&init_p, payload_wire, sizeof(payload_wire), &payload_len);
    if (st != MD_OK) {
        return st;
    }

    size_t noise_len = 0u;
    st = md_noise_ik_write_msg1(&tr->pending_hs, &tr->local_id, tr->host_x25519_pk,
                                payload_wire, payload_len,
                                tr->pending_msg1 + MD_OUTER_HDR_LEN,
                                sizeof(tr->pending_msg1) - MD_OUTER_HDR_LEN,
                                &noise_len);
    md_secure_wipe(payload_wire, sizeof(payload_wire));
    if (st != MD_OK) {
        md_client_wipe_pending_hs_locked(tr);
        return st;
    }

    tr->pending_msg1_len = MD_OUTER_HDR_LEN + noise_len;
    tr->op_hs_active = true;
    tr->op_in_hs_phase = true;
    /* Any config changes that arrived before Msg 1 was built are already embedded in Msg 1. */
    tr->stream_cfg_dirty = false;
    return MD_OK;
}

static void md_client_send_hs_msg1_all_paths(MdTransport *tr, uint64_t now_us) {
    MdResolvedPath local_paths[MD_MAX_PATHS];
    uint8_t pkt[sizeof(tr->pending_msg1)];
    size_t pkt_len = 0u;
    size_t pcount = 0u;
    uint64_t hs_nonce = 0u;

    pthread_mutex_lock(&tr->mu);
    if (!tr->op_hs_active || tr->pending_msg1_len < MD_OUTER_HDR_LEN) {
        pthread_mutex_unlock(&tr->mu);
        return;
    }
    pcount = tr->path_count;
    memcpy(local_paths, tr->paths, pcount * sizeof(MdResolvedPath));
    pkt_len = tr->pending_msg1_len;
    memcpy(pkt, tr->pending_msg1, pkt_len);
    hs_nonce = tr->op_hs_nonce;
    tr->op_last_tx_us = now_us;
    pthread_mutex_unlock(&tr->mu);

    for (size_t i = 0u; i < pcount; ++i) {
        if (!local_paths[i].resolved) {
            continue;
        }
        MdOuterHeader oh;
        oh.magic = MD_WIRE_MAGIC;
        oh.version = (uint8_t)MD_PROTO_VERSION;
        oh.pkt_type = (uint8_t)MD_PKT_HANDSHAKE_INIT;
        /* Low nibble = path index; high nibble = MdPathKind for host ABR initialization. */
        oh.flags = (uint16_t)((i & 0x0Fu) | ((((uint16_t)local_paths[i].ep.kind) & 0x0Fu) << 4u));
        oh.session_id = 0u;
        oh.counter = hs_nonce;
        if (md_wire_encode_outer(&oh, pkt, sizeof(pkt)) == MD_OK) {
            (void)md_raw_sendto(tr, pkt, pkt_len, &local_paths[i].addr);
        }
    }
}

static void md_client_send_resume_probe_all_paths(MdTransport *tr, uint64_t now_us) {
    MdResolvedPath local_paths[MD_MAX_PATHS];
    size_t pcount = 0u;
    uint64_t probe_nonce = 0u;
    uint32_t mig_gen = 0u;

    pthread_mutex_lock(&tr->mu);
    pcount = tr->path_count;
    memcpy(local_paths, tr->paths, pcount * sizeof(MdResolvedPath));
    probe_nonce = tr->op_probe_nonce;
    mig_gen = tr->op_migration_gen;
    tr->op_last_tx_us = now_us;
    pthread_mutex_unlock(&tr->mu);

    for (size_t i = 0u; i < pcount; ++i) {
        if (!local_paths[i].resolved) {
            continue;
        }
        uint8_t pkt[MD_RESUME_PROBE_PKT_LEN];
        uint8_t pt[MD_RESUME_PROBE_PT_LEN];
        memset(pt, 0, sizeof(pt));
        md_put_u64_le(pt + 0u, now_us);
        pt[8u] = 1u; /* want_idr */
        pt[9u] = (uint8_t)local_paths[i].ep.kind;
        md_put_u32_le(pt + 10u, mig_gen);

        size_t ct_len = 0u;
        MdStatus st = MD_ERR_NOT_PAIRED;

        pthread_mutex_lock(&tr->sess_mu);
        if (tr->sess.valid) {
            MdOuterHeader oh;
            oh.magic = MD_WIRE_MAGIC;
            oh.version = (uint8_t)MD_PROTO_VERSION;
            oh.pkt_type = (uint8_t)MD_PKT_RESUME_PROBE;
            oh.flags = (uint16_t)i;
            oh.session_id = tr->sess.session_id;
            oh.counter = tr->sess.send_counter;

            (void)md_wire_encode_outer(&oh, pkt, sizeof(pkt));
            memcpy(pkt + MD_OUTER_HDR_LEN, tr->local_id.client_hint, MD_CLIENT_HINT_LEN);
            md_put_u64_le(pkt + MD_OUTER_HDR_LEN + MD_CLIENT_HINT_LEN, probe_nonce);
            md_compute_reauth_tag(tr->sess.static_dh, MD_RESUME_PROBE_DOMAIN,
                                  tr->sess.session_id, probe_nonce,
                                  pkt + MD_OUTER_HDR_LEN + MD_CLIENT_HINT_LEN + 8u);

            uint64_t used_ctr = 0u;
            st = md_session_encrypt(&tr->sess, pkt, MD_RESUME_PROBE_AAD_LEN,
                                    pt, sizeof(pt), &used_ctr,
                                    pkt + MD_RESUME_PROBE_AAD_LEN,
                                    sizeof(pkt) - MD_RESUME_PROBE_AAD_LEN,
                                    &ct_len);
        }
        pthread_mutex_unlock(&tr->sess_mu);

        if (st == MD_OK) {
            (void)md_raw_sendto(tr, pkt, MD_RESUME_PROBE_AAD_LEN + ct_len, &local_paths[i].addr);
        }
    }
}

static void md_client_send_disconnect_bypass(MdTransport *tr) {
    uint8_t pt[1u + MD_RELIABLE_HDR_LEN];
    pt[0u] = (uint8_t)MD_MSG_RELIABLE_CTRL;
    MdReliableHeader dh;
    memset(&dh, 0, sizeof(dh));
    dh.seq = 0u; /* Priority out-of-band disconnect bypass recognized by host. */
    dh.ctrl_kind = (uint8_t)MD_CTRL_DISCONNECT;
    dh.frag_flags = (uint8_t)(MD_FRAG_FIRST | MD_FRAG_LAST);
    size_t body_len = 0u;
    if (md_wire_encode_reliable(&dh, NULL, pt + 1u, sizeof(pt) - 1u, &body_len) == MD_OK) {
        (void)md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
        (void)md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 1u + body_len, NULL);
    }
}

/* ---- Host Packet Handlers (called inside io_thread) ---- */

static void md_host_send_cached_msg2(MdTransport *tr,
                                     const MdOuterHeader *incoming_outer,
                                     uint64_t cached_sid,
                                     const uint8_t *cached_body,
                                     size_t cached_body_len,
                                     const struct sockaddr_in *src) {
    uint8_t pkt[MD_MAX_UDP_PACKET];
    if (MD_OUTER_HDR_LEN + cached_body_len > sizeof(pkt)) {
        return;
    }
    MdOuterHeader oh;
    oh.magic = MD_WIRE_MAGIC;
    oh.version = (uint8_t)MD_PROTO_VERSION;
    oh.pkt_type = (uint8_t)MD_PKT_HANDSHAKE_RESP;
    oh.flags = incoming_outer->flags;
    oh.session_id = cached_sid;
    oh.counter = incoming_outer->counter;
    if (md_wire_encode_outer(&oh, pkt, sizeof(pkt)) == MD_OK) {
        memcpy(pkt + MD_OUTER_HDR_LEN, cached_body, cached_body_len);
        (void)md_raw_sendto(tr, pkt, MD_OUTER_HDR_LEN + cached_body_len, src);
    }
}

static void md_host_handle_hs_init(MdTransport *tr,
                                   const MdOuterHeader *outer,
                                   const uint8_t *body,
                                   size_t body_len,
                                   const struct sockaddr_in *src,
                                   uint64_t now_us) {
    if (body_len < MD_NOISE_IK_MSG1_OVERHEAD) {
        return;
    }

    uint8_t msg1_hash[MD_KEY_LEN];
    md_blake2b_256(body, body_len, msg1_hash);

    /* Fast path: exact Msg 1 ciphertext hash match in 10s retry cache (path-independent).
     * Verify !revoked and session_gen and transmit non-blocking Msg 2 inside tr->mu. */
    bool cache_hit = false;

    pthread_mutex_lock(&tr->mu);
    if (tr->hs_cache_valid &&
        now_us >= tr->hs_cache_created_us &&
        now_us - tr->hs_cache_created_us <= MD_HS_CACHE_TTL_US &&
        md_ct_equal(tr->hs_cache_msg1_hash, msg1_hash, MD_KEY_LEN)) {
        const MdPairedDevice *cdev = tr->device_store
                                       ? md_device_store_find_by_pk(tr->device_store,
                                                                    tr->hs_cache_client_pk)
                                       : NULL;
        bool valid_sess = false;
        pthread_mutex_lock(&tr->sess_mu);
        if (cdev && !cdev->revoked &&
            tr->sess.valid &&
            tr->sess.session_id == tr->hs_cache_session_id &&
            atomic_load_explicit(&tr->session_gen, memory_order_acquire) ==
                tr->hs_cache_session_gen &&
            tr->hs_cache_resp_body_len <= sizeof(tr->hs_cache_resp_body)) {
            valid_sess = true;
        }
        pthread_mutex_unlock(&tr->sess_mu);
        if (valid_sess) {
            cache_hit = true;
            md_host_send_cached_msg2(tr, outer, tr->hs_cache_session_id,
                                     tr->hs_cache_resp_body, tr->hs_cache_resp_body_len, src);
        }
    }
    pthread_mutex_unlock(&tr->mu);

    if (cache_hit) {
        tr->last_rx_us = now_us;
        return;
    }

    MdNoiseHandshake hs;
    uint8_t client_pk[MD_KEY_LEN];
    uint8_t payload_buf[256];
    size_t payload_len = 0u;

    if (md_noise_ik_read_msg1(&hs, &tr->local_id, body, body_len,
                              client_pk, payload_buf, sizeof(payload_buf),
                              &payload_len) != MD_OK) {
        return;
    }

    MdHandshakeInitPayload init_p;
    if (md_wire_decode_hs_init_payload(payload_buf, payload_len, &init_p) != MD_OK) {
        md_noise_handshake_wipe(&hs);
        return;
    }

    /* Secondary cache lookup keyed by (client_pk, handshake_seq, client_ephemeral_pk) so a
     * fresh handshake attempt with a new ephemeral key NEVER receives an incompatible Msg 2. */
    pthread_mutex_lock(&tr->mu);
    if (tr->hs_cache_valid &&
        now_us >= tr->hs_cache_created_us &&
        now_us - tr->hs_cache_created_us <= MD_HS_CACHE_TTL_US &&
        tr->hs_cache_handshake_seq == init_p.handshake_seq &&
        md_ct_equal(tr->hs_cache_client_pk, client_pk, MD_KEY_LEN) &&
        md_ct_equal(tr->hs_cache_client_epk, body, MD_KEY_LEN)) {
        const MdPairedDevice *cdev = tr->device_store
                                       ? md_device_store_find_by_pk(tr->device_store, client_pk)
                                       : NULL;
        bool valid_sess = false;
        pthread_mutex_lock(&tr->sess_mu);
        if (cdev && !cdev->revoked &&
            tr->sess.valid &&
            tr->sess.session_id == tr->hs_cache_session_id &&
            atomic_load_explicit(&tr->session_gen, memory_order_acquire) ==
                tr->hs_cache_session_gen &&
            tr->hs_cache_resp_body_len <= sizeof(tr->hs_cache_resp_body)) {
            valid_sess = true;
        }
        pthread_mutex_unlock(&tr->sess_mu);
        if (valid_sess) {
            cache_hit = true;
            md_host_send_cached_msg2(tr, outer, tr->hs_cache_session_id,
                                     tr->hs_cache_resp_body, tr->hs_cache_resp_body_len, src);
        }
    }
    pthread_mutex_unlock(&tr->mu);

    if (cache_hit) {
        md_noise_handshake_wipe(&hs);
        tr->last_rx_us = now_us;
        return;
    }

    uint64_t now_unix = md_now_unix_s();
    bool is_pairing = (init_p.hs_flags & MD_HS_FLAG_PAIRING) != 0u;
    bool paired_now = false;
    MdPairedDevice paired_dev_copy;
    memset(&paired_dev_copy, 0, sizeof(paired_dev_copy));
    char peer_name[MD_MAX_NAME_LEN];
    peer_name[0] = '\0';
    uint64_t pre_gen = 0u;

    /* Step A: Authenticate and durably persist device registry under tr->mu. */
    pthread_mutex_lock(&tr->mu);
    if (!tr->device_store) {
        pthread_mutex_unlock(&tr->mu);
        md_noise_handshake_wipe(&hs);
        return;
    }

    MdDeviceStore store_backup = *tr->device_store;
    MdPairingOffer offer_backup = tr->pairing_offer;

    if (is_pairing) {
        if (md_pairing_offer_verify_and_consume(&tr->pairing_offer,
                                                init_p.pair_token,
                                                now_unix) != MD_OK) {
            pthread_mutex_unlock(&tr->mu);
            md_noise_handshake_wipe(&hs);
            return;
        }
        uint8_t digest[MD_KEY_LEN];
        md_pairing_binding_digest(tr->local_id.x25519_pk, client_pk,
                                  init_p.pair_token, digest);
        bool sig_ok = md_ed25519_verify(init_p.client_ed25519_pk,
                                        digest, sizeof(digest),
                                        init_p.binding_sig);
        md_secure_wipe(digest, sizeof(digest));
        if (!sig_ok) {
            tr->pairing_offer = offer_backup;
            md_pairing_offer_clear(&offer_backup);
            pthread_mutex_unlock(&tr->mu);
            md_noise_handshake_wipe(&hs);
            return;
        }

        MdPairedDevice dev;
        memset(&dev, 0, sizeof(dev));
        memcpy(dev.x25519_pk, client_pk, MD_KEY_LEN);
        memcpy(dev.ed25519_pk, init_p.client_ed25519_pk, MD_ED25519_PK_LEN);
        md_identity_compute_hint(client_pk, dev.client_hint);
        md_copy_cstr(dev.device_name, sizeof(dev.device_name),
                     init_p.device_name[0] ? init_p.device_name : "MachDesk Client");
        dev.paired_at_unix = now_unix;
        dev.last_seen_unix = now_unix;
        dev.last_handshake_seq = init_p.handshake_seq;
        dev.revoked = false;

        if (md_device_store_upsert(tr->device_store, &dev) != MD_OK ||
            md_device_store_save(tr->device_store) != MD_OK) {
            *tr->device_store = store_backup;
            tr->pairing_offer = offer_backup;
            md_pairing_offer_clear(&offer_backup);
            pthread_mutex_unlock(&tr->mu);
            md_noise_handshake_wipe(&hs);
            return;
        }
        paired_dev_copy = dev;
        paired_now = true;
        md_copy_cstr(peer_name, sizeof(peer_name), dev.device_name);
    } else {
        const MdPairedDevice *existing = md_device_store_find_by_pk(tr->device_store, client_pk);
        if (!existing || existing->revoked) {
            md_pairing_offer_clear(&offer_backup);
            pthread_mutex_unlock(&tr->mu);
            md_noise_handshake_wipe(&hs);
            return;
        }
        if (md_device_store_advance_seq(tr->device_store, client_pk,
                                        init_p.handshake_seq, now_unix) != MD_OK ||
            md_device_store_save(tr->device_store) != MD_OK) {
            *tr->device_store = store_backup;
            md_pairing_offer_clear(&offer_backup);
            pthread_mutex_unlock(&tr->mu);
            md_noise_handshake_wipe(&hs);
            return;
        }
        md_copy_cstr(peer_name, sizeof(peer_name), existing->device_name);
    }
    md_pairing_offer_clear(&offer_backup);
    pre_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
    pthread_mutex_unlock(&tr->mu);

    /* Step B: Fire on_device_paired BEFORE finalizing/sending Msg 2 so synchronous
     * revocation inside on_device_paired immediately blocks session installation. */
    if (paired_now && tr->cb.on_device_paired) {
        tr->cb.on_device_paired(tr->cb.user_ctx, &paired_dev_copy);
    }

    pthread_mutex_lock(&tr->mu);
    const MdPairedDevice *post_pair_dev =
        tr->device_store ? md_device_store_find_by_pk(tr->device_store, client_pk) : NULL;
    bool still_allowed = (post_pair_dev != NULL && !post_pair_dev->revoked &&
                          atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pre_gen);
    pthread_mutex_unlock(&tr->mu);
    if (!still_allowed) {
        md_noise_handshake_wipe(&hs);
        return;
    }

    /* Step C: Negotiate stream config with host BEFORE constructing Msg 2 so host
     * validates/reconfigures encoder and updates host_active_codec synchronously. */
    if (tr->cb.on_ctrl_msg) {
        MdStreamConfig scfg;
        scfg.target_width = init_p.viewport_width;
        scfg.target_height = init_p.viewport_height;
        scfg.target_fps = init_p.target_fps;
        scfg.max_bitrate_kbps = init_p.max_bitrate_kbps;
        scfg.codec = (MdVideoCodec)init_p.codec;
        scfg.preset = (MdQualityPreset)init_p.preset;
        scfg.focus_window_id = init_p.focus_window_id;
        scfg.crop_to_window = init_p.crop_to_window;
        scfg.hi_dpi = init_p.hi_dpi;
        uint8_t sc_wire[32];
        size_t sc_len = 0u;
        if (md_wire_encode_stream_config(&scfg, sc_wire, sizeof(sc_wire), &sc_len) == MD_OK) {
            tr->cb.on_ctrl_msg(tr->cb.user_ctx, MD_CTRL_STREAM_CONFIG, sc_wire, sc_len);
        }
    }

    /* Step D: Build Msg 2 with host's authoritative effective codec. */
    uint8_t sid_bytes[8];
    uint64_t new_sid = 0u;
    for (int tries = 0; tries < 4 && new_sid == 0u; ++tries) {
        if (md_random_bytes(sid_bytes, sizeof(sid_bytes)) == MD_OK) {
            new_sid = md_get_u64_le(sid_bytes);
        }
    }
    if (new_sid == 0u) {
        new_sid = 1u;
    }

    uint32_t eff_codec = atomic_load_explicit(&tr->host_active_codec, memory_order_acquire);
    uint8_t resp_codec = (eff_codec == (uint32_t)MD_CODEC_HEVC || eff_codec == (uint32_t)MD_CODEC_H264)
                           ? (uint8_t)eff_codec
                           : ((init_p.codec == (uint8_t)MD_CODEC_HEVC ||
                               init_p.codec == (uint8_t)MD_CODEC_H264)
                                ? init_p.codec
                                : (uint8_t)MD_CODEC_HEVC);

    MdHandshakeRespPayload resp_p;
    memset(&resp_p, 0, sizeof(resp_p));
    resp_p.session_id = new_sid;
    resp_p.server_time_us = now_us;
    resp_p.display_width = atomic_load_explicit(&tr->t_video_width, memory_order_relaxed);
    resp_p.display_height = atomic_load_explicit(&tr->t_video_height, memory_order_relaxed);
    resp_p.stream_fps = init_p.target_fps ? init_p.target_fps : 60u;
    resp_p.codec = resp_codec;
    resp_p.paired_now = paired_now ? 1u : 0u;
    md_copy_cstr(resp_p.host_name, sizeof(resp_p.host_name), tr->local_name);

    uint8_t resp_wire[128];
    size_t resp_wire_len = 0u;
    if (md_wire_encode_hs_resp_payload(&resp_p, resp_wire, sizeof(resp_wire), &resp_wire_len) != MD_OK) {
        md_noise_handshake_wipe(&hs);
        return;
    }

    uint8_t pkt[MD_MAX_UDP_PACKET];
    size_t noise2_len = 0u;
    MdCryptoSession new_sess;
    if (md_noise_ik_write_msg2(&hs, &tr->local_id, new_sid,
                               resp_wire, resp_wire_len,
                               pkt + MD_OUTER_HDR_LEN,
                               sizeof(pkt) - MD_OUTER_HDR_LEN,
                               &noise2_len, &new_sess) != MD_OK) {
        md_noise_handshake_wipe(&hs);
        return;
    }
    md_noise_handshake_wipe(&hs);

    uint8_t outer_path_raw = (uint8_t)((outer->flags >> 4u) & 0x0Fu);
    MdPathKind init_path_kind = MD_PATH_LAN;
    if (outer_path_raw >= (uint8_t)MD_PATH_LAN && outer_path_raw <= (uint8_t)MD_PATH_DIRECT) {
        init_path_kind = (MdPathKind)outer_path_raw;
    } else if (init_p.path_kind >= (uint8_t)MD_PATH_LAN &&
               init_p.path_kind <= (uint8_t)MD_PATH_DIRECT) {
        init_path_kind = (MdPathKind)init_p.path_kind;
    }

    /* Step E: Final atomic revocation/generation verify, session commit, and Msg 2 transmit. */
    bool replacing_active = false;
    uint64_t idle_seq = 0u;
    uint64_t conn_seq = 0u;
    uint64_t new_gen = 0u;

    pthread_mutex_lock(&tr->mu);
    const MdPairedDevice *cur_dev =
        tr->device_store ? md_device_store_find_by_pk(tr->device_store, client_pk) : NULL;
    if (!cur_dev || cur_dev->revoked ||
        atomic_load_explicit(&tr->session_gen, memory_order_acquire) != pre_gen) {
        pthread_mutex_unlock(&tr->mu);
        md_crypto_session_wipe(&new_sess);
        return;
    }

    pthread_mutex_lock(&tr->tx_mu);
    md_fec_sender_reset(&tr->fec_sender);
    pthread_mutex_lock(&tr->sess_mu);
    replacing_active = tr->sess.valid;
    md_crypto_session_wipe(&tr->sess);
    tr->sess = new_sess;
    tr->peer_addr = *src;
    tr->has_peer_addr = true;
    tr->host_migration_gen = 0u;
    tr->migration_min_counter = 0u;
    tr->has_migration_floor = false;
    tr->last_path_meta_counter = 0u;
    tr->has_path_meta_counter = false;
    tr->last_telemetry_rx_counter = 0u;
    tr->has_telemetry_rx_counter = false;
    tr->last_resume_probe_nonce = 0u;
    new_gen = atomic_fetch_add_explicit(&tr->session_gen, 1u, memory_order_acq_rel) + 1u;
    pthread_mutex_unlock(&tr->sess_mu);
    pthread_mutex_unlock(&tr->tx_mu);

    md_reliable_reset(&tr->reliable);
    tr->last_idr_cb_us = 0u;
    memcpy(tr->hs_cache_msg1_hash, msg1_hash, MD_KEY_LEN);
    memcpy(tr->hs_cache_client_pk, client_pk, MD_KEY_LEN);
    memcpy(tr->hs_cache_client_epk, body, MD_KEY_LEN);
    tr->hs_cache_handshake_seq = init_p.handshake_seq;
    tr->hs_cache_session_gen = new_gen;
    memcpy(tr->hs_cache_resp_body, pkt + MD_OUTER_HDR_LEN, noise2_len);
    tr->hs_cache_resp_body_len = noise2_len;
    tr->hs_cache_session_id = new_sid;
    tr->hs_cache_created_us = now_us;
    tr->hs_cache_valid = true;
    atomic_store_explicit(&tr->hs_cache_active, true, memory_order_release);

    tr->last_rx_us = now_us;
    md_abr_init(&tr->abr, init_path_kind, (MdQualityPreset)init_p.preset,
                init_p.max_bitrate_kbps, init_p.target_fps);
    {
        uint32_t hmax = atomic_load_explicit(&tr->host_max_kbps, memory_order_acquire);
        if (hmax > 0u) {
            md_abr_set_host_max_kbps(&tr->abr, hmax);
            tr->abr.ceiling_clamped = false;
            tr->abr.last_notified_kbps = tr->abr.target_kbps;
        }
    }
    tr->abr.last_notify_us = now_us;
    tr->last_tx_bytes_sample = atomic_load_explicit(&tr->t_bytes_sent, memory_order_relaxed);
    tr->last_tx_sample_us = now_us;
    atomic_store_explicit(&tr->t_codec, (uint32_t)resp_codec, memory_order_relaxed);
    atomic_store_explicit(&tr->t_active_path, (uint32_t)init_path_kind, memory_order_relaxed);
    atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps, memory_order_relaxed);
    atomic_store_explicit(&tr->t_reconnect_last_us, 0u, memory_order_release);
    md_set_peer_meta(tr, src, peer_name);

    if (replacing_active) {
        idle_seq = md_publish_state_locked(tr, MD_STATE_IDLE);
    }
    conn_seq = md_publish_state_locked(tr, MD_STATE_CONNECTED);

    /* Transmit non-blocking Msg 2 right inside verified window so revoked sessions never get Msg 2. */
    MdOuterHeader oh;
    oh.magic = MD_WIRE_MAGIC;
    oh.version = (uint8_t)MD_PROTO_VERSION;
    oh.pkt_type = (uint8_t)MD_PKT_HANDSHAKE_RESP;
    oh.flags = outer->flags;
    oh.session_id = new_sid;
    oh.counter = outer->counter;
    if (md_wire_encode_outer(&oh, pkt, sizeof(pkt)) == MD_OK) {
        (void)md_raw_sendto(tr, pkt, MD_OUTER_HDR_LEN + noise2_len, src);
    }
    pthread_mutex_unlock(&tr->mu);
    md_crypto_session_wipe(&new_sess);

    /* Step F: Serialized state callbacks (outside tr->mu). */
    if (replacing_active) {
        md_emit_state_cb(tr, MD_STATE_IDLE, idle_seq);
    }
    md_emit_state_cb(tr, MD_STATE_CONNECTED, conn_seq);

    if ((init_p.hs_flags & MD_HS_FLAG_WANT_IDR) != 0u) {
        md_host_request_idr(tr, now_us, new_gen, true);
    }
}

static void md_host_handle_resume_probe(MdTransport *tr,
                                        const MdOuterHeader *outer,
                                        const uint8_t *raw_pkt,
                                        size_t raw_len,
                                        const struct sockaddr_in *src,
                                        uint64_t now_us) {
    if (raw_len != MD_RESUME_PROBE_PKT_LEN) {
        return;
    }
    const uint8_t *client_hint = raw_pkt + MD_OUTER_HDR_LEN;
    uint64_t probe_nonce = md_get_u64_le(raw_pkt + MD_OUTER_HDR_LEN + MD_CLIENT_HINT_LEN);
    const uint8_t *reauth_tag = raw_pkt + MD_OUTER_HDR_LEN + MD_CLIENT_HINT_LEN + 8u;
    const uint8_t *aead_ct = raw_pkt + MD_RESUME_PROBE_AAD_LEN;

    /* Path A: Hot 0-RTT resume if active session matches session_id and AEAD + tag verify. */
    uint8_t pt[MD_RESUME_PROBE_PT_LEN];
    size_t pt_len = 0u;
    bool send_ack = false;
    bool migration_won = false;
    bool fire_idr = false;
    uint64_t probe_session_gen = 0u;
    uint8_t ack_wire[MD_RESUME_ACK_PKT_LEN];
    size_t ack_ct_len = 0u;
    MdPathKind new_path_kind = MD_PATH_UNKNOWN;

    pthread_mutex_lock(&tr->sess_mu);
    if (tr->sess.valid && tr->sess.session_id == outer->session_id) {
        if (md_verify_reauth_tag(tr->sess.static_dh, MD_RESUME_PROBE_DOMAIN,
                                 outer->session_id, probe_nonce, reauth_tag) &&
            md_session_decrypt(&tr->sess, outer->counter,
                               raw_pkt, MD_RESUME_PROBE_AAD_LEN,
                               aead_ct, MD_RESUME_PROBE_PT_LEN + MD_AEAD_TAG_LEN,
                               pt, sizeof(pt), &pt_len) == MD_OK &&
            pt_len == MD_RESUME_PROBE_PT_LEN) {
            uint64_t client_time_us = md_get_u64_le(pt + 0u);
            bool want_idr = (pt[8u] != 0u);
            MdPathKind cand_path = (pt[9u] <= (uint8_t)MD_PATH_DIRECT)
                                     ? (MdPathKind)pt[9u]
                                     : MD_PATH_UNKNOWN;
            uint32_t probe_gen = md_get_u32_le(pt + 10u);

            if (probe_gen < tr->host_migration_gen) {
                /* Stale delayed probe from an older resume: drop silently. */
                pthread_mutex_unlock(&tr->sess_mu);
                return;
            }

            probe_session_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);

            if (probe_gen > tr->host_migration_gen) {
                /* Winning migration candidate: latch peer_addr, counter floor, path, and ABR. */
                tr->host_migration_gen = probe_gen;
                tr->last_resume_probe_nonce = probe_nonce;
                tr->peer_addr = *src;
                tr->has_peer_addr = true;
                tr->migration_min_counter = outer->counter;
                tr->has_migration_floor = true;
                tr->last_path_meta_counter = outer->counter;
                tr->has_path_meta_counter = true;
                tr->last_telemetry_rx_counter = outer->counter;
                tr->has_telemetry_rx_counter = true;
                migration_won = true;
                new_path_kind = cand_path;
                fire_idr = want_idr;
                send_ack = true;
            } else {
                /* Same migration_gen: ONLY ACK retransmissions on the already-latched winning path
                 * so host and client always converge on the exact same winning path. */
                bool same_winning_peer =
                    tr->has_peer_addr &&
                    tr->peer_addr.sin_addr.s_addr == src->sin_addr.s_addr &&
                    tr->peer_addr.sin_port == src->sin_port;
                if (!same_winning_peer) {
                    pthread_mutex_unlock(&tr->sess_mu);
                    return;
                }
                send_ack = true;
            }

            if (send_ack) {
                MdOuterHeader aoh;
                aoh.magic = MD_WIRE_MAGIC;
                aoh.version = (uint8_t)MD_PROTO_VERSION;
                aoh.pkt_type = (uint8_t)MD_PKT_RESUME_ACK;
                aoh.flags = outer->flags;
                aoh.session_id = tr->sess.session_id;
                aoh.counter = tr->sess.send_counter;
                (void)md_wire_encode_outer(&aoh, ack_wire, sizeof(ack_wire));

                uint8_t ack_pt[MD_RESUME_ACK_PT_LEN];
                md_put_u64_le(ack_pt + 0u, probe_nonce);
                md_put_u64_le(ack_pt + 8u, client_time_us);
                uint64_t used_ctr = 0u;
                if (md_session_encrypt(&tr->sess, ack_wire, MD_OUTER_HDR_LEN,
                                       ack_pt, sizeof(ack_pt), &used_ctr,
                                       ack_wire + MD_OUTER_HDR_LEN,
                                       sizeof(ack_wire) - MD_OUTER_HDR_LEN,
                                       &ack_ct_len) != MD_OK) {
                    send_ack = false;
                }
            }
        }
    }
    pthread_mutex_unlock(&tr->sess_mu);

    if (send_ack) {
        uint64_t prev_rx_us = tr->last_rx_us;
        tr->last_rx_us = now_us;
        if (migration_won) {
            if (new_path_kind != MD_PATH_UNKNOWN) {
                atomic_store_explicit(&tr->t_active_path, (uint32_t)new_path_kind,
                                      memory_order_relaxed);
                md_abr_set_path(&tr->abr, new_path_kind);
                atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps,
                                      memory_order_relaxed);
                md_host_notify_abr_if_clamped(tr, now_us);
            }
            md_set_peer_meta(tr, src, NULL);
        }
        /* Core P1-1: re-verify session_gen and session_valid under tr->mu after ABR callback
         * BEFORE publishing host resume marker, sending RESUME_ACK, or triggering on_idr_requested. */
        bool still_valid = false;
        pthread_mutex_lock(&tr->mu);
        pthread_mutex_lock(&tr->sess_mu);
        still_valid = (atomic_load_explicit(&tr->session_gen, memory_order_acquire) ==
                           probe_session_gen &&
                       tr->sess.valid && tr->sess.session_id == outer->session_id);
        pthread_mutex_unlock(&tr->sess_mu);
        if (still_valid) {
            if (migration_won) {
                uint64_t elapsed = (prev_rx_us > 0u && now_us > prev_rx_us)
                                     ? (now_us - prev_rx_us)
                                     : 1u;
                uint32_t rec_us = (elapsed > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)elapsed;
                if (rec_us == 0u) {
                    rec_us = 1u;
                }
                uint32_t prev_rec = atomic_load_explicit(&tr->t_reconnect_last_us, memory_order_relaxed);
                if (rec_us == prev_rec) {
                    rec_us = (rec_us == UINT32_MAX) ? 1u : (rec_us + 1u);
                }
                atomic_store_explicit(&tr->t_reconnect_last_us, rec_us, memory_order_release);
            }
            (void)md_raw_sendto(tr, ack_wire, MD_OUTER_HDR_LEN + ack_ct_len, src);
        }
        pthread_mutex_unlock(&tr->mu);

        if (still_valid && fire_idr) {
            md_host_request_idr(tr, now_us, probe_session_gen, true);
        }
        return;
    }

    /* Path B: Cold session eviction / host restart. */
    uint8_t matched_static_dh[MD_KEY_LEN];
    bool cold_verified = false;

    pthread_mutex_lock(&tr->mu);
    if (tr->device_store) {
        for (size_t i = 0u; i < tr->device_store->count; ++i) {
            const MdPairedDevice *dev = &tr->device_store->devices[i];
            if (dev->revoked) {
                continue;
            }
            if (!md_ct_equal(dev->client_hint, client_hint, MD_CLIENT_HINT_LEN)) {
                continue;
            }
            uint8_t sdh[MD_KEY_LEN];
            if (md_compute_static_dh(tr->local_id.x25519_sk, dev->x25519_pk, sdh) == MD_OK) {
                if (md_verify_reauth_tag(sdh, MD_RESUME_PROBE_DOMAIN,
                                         outer->session_id, probe_nonce, reauth_tag)) {
                    memcpy(matched_static_dh, sdh, MD_KEY_LEN);
                    cold_verified = true;
                    md_secure_wipe(sdh, sizeof(sdh));
                    break;
                }
                md_secure_wipe(sdh, sizeof(sdh));
            }
        }
    }
    pthread_mutex_unlock(&tr->mu);

    if (!cold_verified) {
        return;
    }

    uint8_t hint_pkt[MD_REAUTH_HINT_PKT_LEN];
    MdOuterHeader hoh;
    hoh.magic = MD_WIRE_MAGIC;
    hoh.version = (uint8_t)MD_PROTO_VERSION;
    hoh.pkt_type = (uint8_t)MD_PKT_REAUTH_HINT;
    hoh.flags = outer->flags;
    hoh.session_id = outer->session_id;
    hoh.counter = probe_nonce;
    (void)md_wire_encode_outer(&hoh, hint_pkt, sizeof(hint_pkt));
    md_put_u64_le(hint_pkt + MD_OUTER_HDR_LEN, now_us);
    md_compute_reauth_tag(matched_static_dh, MD_REAUTH_HINT_DOMAIN,
                          outer->session_id, probe_nonce,
                          hint_pkt + MD_OUTER_HDR_LEN + 8u);
    md_secure_wipe(matched_static_dh, sizeof(matched_static_dh));

    (void)md_raw_sendto(tr, hint_pkt, sizeof(hint_pkt), src);
}

/* ---- Client Handshake & Resume Packet Handlers ---- */

static void md_client_handle_hs_resp(MdTransport *tr,
                                     const MdOuterHeader *outer,
                                     const uint8_t *body,
                                     size_t body_len,
                                     const struct sockaddr_in *src,
                                     uint64_t now_us) {
    if (outer->session_id == 0u) {
        return;
    }
    uint8_t resp_wire[128];
    size_t resp_len = 0u;
    MdCryptoSession new_sess;
    bool accepted = false;
    MdHandshakeRespPayload resp_p;
    MdPathKind won_kind = MD_PATH_LAN;
    uint32_t rtt_us = 0u;
    uint32_t reconnect_us = 0u;
    uint64_t conn_seq = 0u;

    pthread_mutex_lock(&tr->mu);
    size_t pidx = (size_t)(outer->flags & 0x0Fu);
    if (tr->op_hs_active && outer->counter == tr->op_hs_nonce && pidx < tr->path_count) {
        if (md_noise_ik_read_msg2(&tr->pending_hs, &tr->local_id, outer->session_id,
                                  body, body_len,
                                  resp_wire, sizeof(resp_wire), &resp_len,
                                  &new_sess) == MD_OK &&
            md_wire_decode_hs_resp_payload(resp_wire, resp_len, &resp_p) == MD_OK &&
            resp_p.session_id == outer->session_id) {
            accepted = true;
            tr->active_path_idx = pidx;
            won_kind = tr->paths[pidx].ep.kind;
            if (now_us >= tr->op_last_tx_us) {
                rtt_us = (uint32_t)(now_us - tr->op_last_tx_us);
            }
            if (now_us >= tr->op_start_us) {
                reconnect_us = (uint32_t)(now_us - tr->op_start_us);
            }
            tr->client_migration_gen = 0u;
            md_reliable_reset(&tr->reliable);
            if (rtt_us > 0u) {
                md_reliable_set_rtt_us(&tr->reliable, rtt_us);
            }

            /* Preserve any md_transport_client_set_stream_config() updated while handshake was in flight. */
            md_client_flush_stream_cfg_locked(tr);

            pthread_mutex_lock(&tr->sess_mu);
            md_crypto_session_wipe(&tr->sess);
            tr->sess = new_sess;
            tr->peer_addr = *src;
            tr->has_peer_addr = true;
            tr->last_telemetry_rx_counter = 0u;
            tr->has_telemetry_rx_counter = false;
            tr->fast_mouse_tx_seq = 0u;
            tr->last_fast_mouse_tx_us = 0u;
            tr->fast_mouse_rx_seq = 0u;
            tr->fast_mouse_rx_seen = false;
            tr->rtt_epoch_us = now_us;
            atomic_fetch_add_explicit(&tr->session_gen, 1u, memory_order_acq_rel);
            pthread_mutex_unlock(&tr->sess_mu);
            md_crypto_session_wipe(&new_sess);

            md_video_reasm_reset(&tr->reassembler);
            md_video_reasm_set_rtt_us(&tr->reassembler, rtt_us);
            atomic_store_explicit(&tr->t_rtt_us, rtt_us, memory_order_relaxed);
            atomic_store_explicit(&tr->t_reconnect_last_us, reconnect_us, memory_order_relaxed);
            atomic_store_explicit(&tr->t_active_path, (uint32_t)won_kind, memory_order_relaxed);
            atomic_store_explicit(&tr->t_codec, (uint32_t)resp_p.codec, memory_order_relaxed);
            if (resp_p.display_width > 0u && resp_p.display_height > 0u) {
                atomic_store_explicit(&tr->t_video_width, resp_p.display_width, memory_order_relaxed);
                atomic_store_explicit(&tr->t_video_height, resp_p.display_height, memory_order_relaxed);
            }
            md_set_peer_meta(tr, src, resp_p.host_name);
            conn_seq = md_publish_state_locked(tr, MD_STATE_CONNECTED);

            md_client_finish_op_locked(tr, MD_OK);
        }
    }
    pthread_mutex_unlock(&tr->mu);

    if (accepted) {
        tr->last_rx_us = now_us;
        /* Confirm winning path immediately with an authenticated keepalive so host latches
         * peer_addr/ABR to the path that delivered Msg 2 and invalidates the Msg 2 retry cache. */
        uint8_t confirm_ka[MD_KEEPALIVE_PT_LEN];
        memset(confirm_ka, 0, sizeof(confirm_ka));
        confirm_ka[0u] = 1u;
        confirm_ka[1u] = (uint8_t)won_kind;
        md_put_u64_le(confirm_ka + 8u, now_us);
        (void)md_send_encrypted_pkt(tr, MD_PKT_KEEPALIVE, 0u,
                                    confirm_ka, sizeof(confirm_ka), src);
        tr->last_keepalive_tx_us = now_us;
        md_emit_state_cb(tr, MD_STATE_CONNECTED, conn_seq);
    }
}

static void md_client_handle_resume_ack(MdTransport *tr,
                                        const MdOuterHeader *outer,
                                        const uint8_t *raw_pkt,
                                        size_t raw_len,
                                        const struct sockaddr_in *src,
                                        uint64_t now_us) {
    if (raw_len != MD_RESUME_ACK_PKT_LEN) {
        return;
    }
    uint8_t pt[MD_RESUME_ACK_PT_LEN];
    size_t pt_len = 0u;
    bool decrypted = false;

    pthread_mutex_lock(&tr->sess_mu);
    if (tr->sess.valid && tr->sess.session_id == outer->session_id) {
        if (md_session_decrypt(&tr->sess, outer->counter,
                               raw_pkt, MD_OUTER_HDR_LEN,
                               raw_pkt + MD_OUTER_HDR_LEN,
                               raw_len - MD_OUTER_HDR_LEN,
                               pt, sizeof(pt), &pt_len) == MD_OK &&
            pt_len == MD_RESUME_ACK_PT_LEN) {
            decrypted = true;
        }
    }
    pthread_mutex_unlock(&tr->sess_mu);
    if (!decrypted) {
        return;
    }

    uint64_t echoed_nonce = md_get_u64_le(pt + 0u);
    uint64_t echoed_client_us = md_get_u64_le(pt + 8u);
    bool completed = false;
    MdPathKind won_kind = MD_PATH_LAN;
    uint32_t rtt_us = (now_us >= echoed_client_us) ? (uint32_t)(now_us - echoed_client_us) : 0u;
    uint32_t reconnect_us = 0u;
    uint64_t conn_seq = 0u;

    pthread_mutex_lock(&tr->mu);
    if (tr->pending_op == MD_OP_RESUME && !tr->op_in_hs_phase &&
        echoed_nonce == tr->op_probe_nonce) {
        completed = true;
        size_t pidx = (size_t)(outer->flags & 0x0Fu);
        if (pidx < tr->path_count) {
            tr->active_path_idx = pidx;
            won_kind = tr->paths[pidx].ep.kind;
        }
        if (now_us >= tr->op_start_us) {
            reconnect_us = (uint32_t)(now_us - tr->op_start_us);
        }
        if (rtt_us > 0u) {
            md_reliable_set_rtt_us(&tr->reliable, rtt_us);
        }
        md_client_flush_stream_cfg_locked(tr);

        pthread_mutex_lock(&tr->sess_mu);
        tr->peer_addr = *src;
        tr->has_peer_addr = true;
        tr->rtt_epoch_us = now_us;
        pthread_mutex_unlock(&tr->sess_mu);

        md_video_reasm_set_rtt_us(&tr->reassembler, rtt_us);
        atomic_store_explicit(&tr->t_rtt_us, rtt_us, memory_order_relaxed);
        atomic_store_explicit(&tr->t_reconnect_last_us, reconnect_us, memory_order_relaxed);
        atomic_store_explicit(&tr->t_active_path, (uint32_t)won_kind, memory_order_relaxed);
        md_set_peer_meta(tr, src, NULL);
        conn_seq = md_publish_state_locked(tr, MD_STATE_CONNECTED);

        md_client_finish_op_locked(tr, MD_OK);
    }
    pthread_mutex_unlock(&tr->mu);

    if (completed) {
        tr->last_rx_us = now_us;
        md_emit_state_cb(tr, MD_STATE_CONNECTED, conn_seq);
    }
}

static void md_client_handle_reauth_hint(MdTransport *tr,
                                         const MdOuterHeader *outer,
                                         const uint8_t *body,
                                         size_t body_len,
                                         uint64_t now_us) {
    if (body_len != MD_REAUTH_HINT_BODY_LEN) {
        return;
    }
    const uint8_t *hint_tag = body + 8u;
    bool trigger_hs = false;

    pthread_mutex_lock(&tr->mu);
    if (tr->pending_op == MD_OP_RESUME && !tr->op_in_hs_phase &&
        outer->counter == tr->op_probe_nonce) {
        if (md_verify_reauth_tag(tr->client_static_dh, MD_REAUTH_HINT_DOMAIN,
                                 outer->session_id, outer->counter, hint_tag)) {
            if (md_client_prepare_hs_msg1_locked(tr, false, now_us) == MD_OK) {
                trigger_hs = true;
            }
        }
    }
    pthread_mutex_unlock(&tr->mu);

    if (trigger_hs) {
        md_client_send_hs_msg1_all_paths(tr, now_us);
    }
}

/* ---- Encrypted Data & Keepalive Handlers (shared host + client) ---- */

static void md_handle_keepalive(MdTransport *tr,
                                const MdOuterHeader *outer,
                                const uint8_t *raw_pkt,
                                size_t raw_len,
                                const struct sockaddr_in *src,
                                uint64_t now_us) {
    uint8_t pt[MD_KEEPALIVE_PT_LEN];
    size_t pt_len = 0u;
    bool ok = false;
    bool allow_path_meta = false;
    uint64_t ka_session_gen = 0u;

    pthread_mutex_lock(&tr->sess_mu);
    if (tr->sess.valid && tr->sess.session_id == outer->session_id) {
        if (md_session_decrypt(&tr->sess, outer->counter,
                               raw_pkt, MD_OUTER_HDR_LEN,
                               raw_pkt + MD_OUTER_HDR_LEN,
                               raw_len - MD_OUTER_HDR_LEN,
                               pt, sizeof(pt), &pt_len) == MD_OK &&
            pt_len == MD_KEEPALIVE_PT_LEN) {
            ok = true;
            ka_session_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
            if (tr->is_host &&
                (!tr->has_migration_floor || outer->counter > tr->migration_min_counter)) {
                tr->peer_addr = *src;
                tr->has_peer_addr = true;
                if (!tr->has_path_meta_counter || outer->counter > tr->last_path_meta_counter) {
                    tr->last_path_meta_counter = outer->counter;
                    tr->has_path_meta_counter = true;
                    allow_path_meta = true;
                }
            }
        }
    }
    pthread_mutex_unlock(&tr->sess_mu);
    if (!ok) {
        return;
    }

    tr->last_rx_us = now_us;
    if (tr->is_host && atomic_load_explicit(&tr->hs_cache_active, memory_order_acquire)) {
        pthread_mutex_lock(&tr->mu);
        tr->hs_cache_valid = false;
        atomic_store_explicit(&tr->hs_cache_active, false, memory_order_release);
        pthread_mutex_unlock(&tr->mu);
    }
    uint8_t echo_flag = pt[0u];
    uint64_t ts_us = md_get_u64_le(pt + 8u);
    if (echo_flag == 1u) {
        if (tr->is_host && allow_path_meta &&
            pt[1u] > (uint8_t)MD_PATH_UNKNOWN && pt[1u] <= (uint8_t)MD_PATH_DIRECT) {
            MdPathKind ka_path = (MdPathKind)pt[1u];
            if (ka_path != tr->abr.path_kind) {
                md_abr_set_path(&tr->abr, ka_path);
                atomic_store_explicit(&tr->t_active_path, (uint32_t)ka_path, memory_order_relaxed);
                atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps, memory_order_relaxed);
                md_host_notify_abr_if_clamped(tr, now_us);
            }
            if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) != ka_session_gen) {
                return;
            }
            md_set_peer_meta(tr, src, NULL);
        }
        if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) != ka_session_gen) {
            return;
        }
        uint8_t reply[MD_KEEPALIVE_PT_LEN];
        memset(reply, 0, sizeof(reply));
        reply[0u] = 0u;
        reply[1u] = pt[1u];
        md_put_u64_le(reply + 8u, ts_us);
        (void)md_send_encrypted_pkt(tr, MD_PKT_KEEPALIVE, 0u, reply, sizeof(reply), src);
    } else if (now_us >= ts_us) {
        /* Reject stale pre-sleep/pre-resume buffered keepalive echoes (>3s or older than epoch). */
        uint64_t rtt_epoch = 0u;
        pthread_mutex_lock(&tr->sess_mu);
        rtt_epoch = tr->rtt_epoch_us;
        pthread_mutex_unlock(&tr->sess_mu);
        uint64_t rtt64 = now_us - ts_us;
        if (ts_us >= rtt_epoch && rtt64 <= 5000000ULL) {
            uint32_t sample = (uint32_t)rtt64;
            uint32_t prev = atomic_load_explicit(&tr->t_rtt_us, memory_order_relaxed);
            uint32_t smoothed = (prev == 0u || prev > 5000000u || sample * 2u < prev)
                                  ? sample
                                  : ((prev * 3u + sample) / 4u);
            atomic_store_explicit(&tr->t_rtt_us, smoothed, memory_order_relaxed);
            if (!tr->is_host) {
                md_video_reasm_set_rtt_us(&tr->reassembler, smoothed);
            } else {
                pthread_mutex_lock(&tr->tx_mu);
                md_fec_sender_set_network(&tr->fec_sender,
                                          tr->fec_sender.current_loss_permille,
                                          smoothed);
                pthread_mutex_unlock(&tr->tx_mu);
            }
            pthread_mutex_lock(&tr->mu);
            md_reliable_set_rtt_us(&tr->reliable, smoothed);
            pthread_mutex_unlock(&tr->mu);
        }
    }
}

static void md_transport_deliver_ctrl_batch(MdTransport *tr,
                                            MdCtrlBatch *batch,
                                            uint64_t now_us) {
    bool peer_disconnected = false;
    bool session_valid = true;

    for (size_t i = 0u; i < batch->count; ++i) {
        MdDeliveredCtrl *item = &batch->items[i];
        /* Re-verify session_gen before each callback so disconnect/revoke stops remaining callbacks. */
        if (session_valid &&
            atomic_load_explicit(&tr->session_gen, memory_order_acquire) != batch->session_gen) {
            session_valid = false;
        }
        if (session_valid && !peer_disconnected) {
            if (tr->is_host && item->kind == MD_CTRL_DISCONNECT) {
                peer_disconnected = true;
            } else if (tr->is_host && item->kind == MD_CTRL_REQUEST_IDR) {
                /* Always enforce RTT-aware IDR cooldown so lossy Wi-Fi never triggers 15+ IDR/s storms. */
                md_host_request_idr(tr, now_us, batch->session_gen, false);
            } else {
                if (tr->is_host && item->kind == MD_CTRL_STREAM_CONFIG) {
                    MdStreamConfig scfg;
                    if (md_wire_decode_stream_config(item->data, item->len, &scfg) == MD_OK) {
                        md_abr_set_stream_config(&tr->abr, &scfg);
                        if (tr->abr.last_notify_us == 0u) {
                            tr->abr.last_notify_us = now_us;
                        }
                        atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps,
                                              memory_order_relaxed);
                        md_host_notify_abr_if_clamped(tr, now_us);
                        /* Re-check session_gen after callback in case peer disconnected/revoked. */
                        if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) !=
                            batch->session_gen) {
                            session_valid = false;
                        }
                    }
                }
                if (session_valid && tr->cb.on_ctrl_msg) {
                    tr->cb.on_ctrl_msg(tr->cb.user_ctx, item->kind, item->data, item->len);
                }
            }
        }
        free(item->data);
        item->data = NULL;
    }
    batch->count = 0u;
    if (peer_disconnected &&
        atomic_load_explicit(&tr->session_gen, memory_order_acquire) == batch->session_gen) {
        md_transport_host_disconnect_peer(tr);
    }
}

static void md_transport_drain_reliable_rx(MdTransport *tr, uint64_t now_us) {
    MdCtrlBatch batch;
    memset(&batch, 0, sizeof(batch));
    bool had_ready = false;

    pthread_mutex_lock(&tr->mu);
    if (md_reliable_has_ready_rx(&tr->reliable)) {
        had_ready = true;
        batch.session_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
        MdStatus st = md_reliable_drain_pending(&tr->reliable, md_tr_rel_collect_cb, &batch);
        (void)st;
    }
    pthread_mutex_unlock(&tr->mu);

    if (had_ready && batch.count > 0u) {
        md_transport_deliver_ctrl_batch(tr, &batch, now_us);
    }
}

static void md_handle_data_pkt(MdTransport *tr,
                               const MdOuterHeader *outer,
                               const uint8_t *raw_pkt,
                               size_t raw_len,
                               const struct sockaddr_in *src,
                               uint64_t now_us) {
    uint8_t pt[MD_MAX_PLAINTEXT_LEN];
    size_t pt_len = 0u;
    bool ok = false;
    uint64_t pkt_session_gen = 0u;

    pthread_mutex_lock(&tr->sess_mu);
    if (tr->sess.valid && tr->sess.session_id == outer->session_id) {
        if (md_session_decrypt(&tr->sess, outer->counter,
                               raw_pkt, MD_OUTER_HDR_LEN,
                               raw_pkt + MD_OUTER_HDR_LEN,
                               raw_len - MD_OUTER_HDR_LEN,
                               pt, sizeof(pt), &pt_len) == MD_OK &&
            pt_len >= 1u) {
            ok = true;
            pkt_session_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
            if (tr->is_host &&
                (!tr->has_migration_floor || outer->counter > tr->migration_min_counter)) {
                tr->peer_addr = *src;
                tr->has_peer_addr = true;
            }
        }
    }
    pthread_mutex_unlock(&tr->sess_mu);
    if (!ok) {
        return;
    }

    tr->last_rx_us = now_us;
    if (tr->is_host && atomic_load_explicit(&tr->hs_cache_active, memory_order_acquire)) {
        pthread_mutex_lock(&tr->mu);
        tr->hs_cache_valid = false;
        atomic_store_explicit(&tr->hs_cache_active, false, memory_order_release);
        pthread_mutex_unlock(&tr->mu);
    }
    uint8_t msg_type = pt[0u];
    const uint8_t *msg_body = pt + 1u;
    size_t msg_len = pt_len - 1u;

    switch (msg_type) {
        case MD_MSG_VIDEO_SHARD: {
            if (!tr->is_host) {
                MdVideoShardHeader shdr;
                const uint8_t *spayload = NULL;
                if (md_wire_decode_video_shard(msg_body, msg_len, &shdr, &spayload) == MD_OK) {
                    md_video_reasm_push_shard(&tr->reassembler, &shdr, spayload, now_us,
                                              md_client_emit_frame_cb, tr,
                                              md_client_emit_nack_cb, tr);
                }
            }
            break;
        }
        case MD_MSG_VIDEO_NACK: {
            if (tr->is_host) {
                MdVideoNack nack;
                if (md_wire_decode_nack(msg_body, msg_len, &nack) == MD_OK) {
                    if (nack.missing_mask != 0u) {
                        pthread_mutex_lock(&tr->tx_mu);
                        (void)md_fec_sender_handle_nack(&tr->fec_sender, &nack,
                                                        md_host_emit_nack_shard_cb, tr);
                        pthread_mutex_unlock(&tr->tx_mu);
                    }
                    if ((nack.flags & MD_NACK_FLAG_FORCE_IDR) != 0u) {
                        md_host_request_idr(tr, now_us, pkt_session_gen, false);
                    }
                }
            }
            break;
        }
        case MD_MSG_RELIABLE_CTRL:
        case MD_MSG_RELIABLE_ACK: {
            MdReliableHeader rhdr;
            const uint8_t *rpayload = NULL;
            if (md_wire_decode_reliable(msg_body, msg_len, &rhdr, &rpayload) == MD_OK) {
                /* Priority out-of-band MD_CTRL_DISCONNECT bypass (seq == 0) preempts bulk queues. */
                if (tr->is_host && msg_type == (uint8_t)MD_MSG_RELIABLE_CTRL &&
                    rhdr.seq == 0u && rhdr.ctrl_kind == (uint8_t)MD_CTRL_DISCONNECT &&
                    rhdr.payload_len == 0u) {
                    if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pkt_session_gen) {
                        md_transport_host_disconnect_peer(tr);
                    }
                    break;
                }

                MdCtrlBatch batch;
                memset(&batch, 0, sizeof(batch));

                pthread_mutex_lock(&tr->mu);
                batch.session_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
                MdStatus rst = MD_OK;
                if (batch.session_gen == pkt_session_gen) {
                    rst = md_reliable_on_packet(&tr->reliable, msg_type, &rhdr, rpayload,
                                                now_us, md_tr_rel_collect_cb, &batch);
                }
                pthread_mutex_unlock(&tr->mu);

                if (batch.count > 0u) {
                    md_transport_deliver_ctrl_batch(tr, &batch, now_us);
                }
                if (rst == MD_ERR_NOMEM || rst == MD_ERR_BUSY) {
                    md_wake_io(tr);
                }
            }
            break;
        }
        case MD_MSG_MOUSE_FAST: {
            if (tr->is_host && msg_len > 4u && msg_len <= 36u) {
                uint32_t mseq = md_get_u32_le(msg_body);
                bool fresh_move = false;
                pthread_mutex_lock(&tr->sess_mu);
                if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pkt_session_gen &&
                    (!tr->fast_mouse_rx_seen || (int32_t)(mseq - tr->fast_mouse_rx_seq) > 0)) {
                    tr->fast_mouse_rx_seq = mseq;
                    tr->fast_mouse_rx_seen = true;
                    fresh_move = true;
                }
                pthread_mutex_unlock(&tr->sess_mu);
                if (fresh_move && tr->cb.on_ctrl_msg &&
                    atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pkt_session_gen) {
                    tr->cb.on_ctrl_msg(tr->cb.user_ctx, MD_CTRL_INPUT_MOUSE,
                                       msg_body + 4u, msg_len - 4u);
                }
            }
            break;
        }
        case MD_MSG_CURSOR_POS: {
            if (!tr->is_host && (msg_len == 4u || msg_len == 8u || msg_len == 12u) &&
                tr->cb.on_cursor_pos &&
                atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pkt_session_gen) {
                uint16_t nx = md_get_u16_le(msg_body + 0u);
                uint16_t ny = md_get_u16_le(msg_body + 2u);
                uint32_t ack_seq = (msg_len >= 8u) ? md_get_u32_le(msg_body + 4u) : 0u;
                uint16_t disp_w = (msg_len >= 12u) ? md_get_u16_le(msg_body + 8u) : 0u;
                uint16_t disp_h = (msg_len >= 12u) ? md_get_u16_le(msg_body + 10u) : 0u;

                bool suppress_stale = false;
                if (msg_len >= 8u) {
                    pthread_mutex_lock(&tr->sess_mu);
                    uint32_t local_seq = tr->fast_mouse_tx_seq;
                    uint64_t last_tx = tr->last_fast_mouse_tx_us;
                    pthread_mutex_unlock(&tr->sess_mu);
                    if (local_seq != 0u &&
                        (int32_t)(ack_seq - local_seq) < 0 &&
                        now_us < last_tx + 200000ULL) {
                        suppress_stale = true;
                    }
                }
                if (!suppress_stale) {
                    tr->cb.on_cursor_pos(tr->cb.user_ctx, nx, ny, disp_w, disp_h);
                }
            }
            break;
        }
        case MD_MSG_AUDIO_FRAME: {
            if (!tr->is_host && msg_len > MD_AUDIO_HDR_LEN &&
                msg_len <= MD_AUDIO_HDR_LEN + MD_MAX_AUDIO_PAYLOAD &&
                tr->cb.on_audio_frame &&
                atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pkt_session_gen) {
                uint32_t aseq = md_get_u32_le(msg_body + 0u);
                uint64_t apts = md_get_u64_le(msg_body + 4u);
                uint32_t srate = md_get_u32_le(msg_body + 12u);
                uint8_t ch = msg_body[16u];
                uint8_t fmt = msg_body[17u];
                uint16_t fsamp = md_get_u16_le(msg_body + 18u);
                tr->cb.on_audio_frame(tr->cb.user_ctx,
                                      msg_body + MD_AUDIO_HDR_LEN,
                                      msg_len - MD_AUDIO_HDR_LEN,
                                      aseq, apts, srate, ch, fmt, fsamp);
            }
            break;
        }
        case MD_MSG_TELEMETRY: {
            bool fresh_telem = false;
            pthread_mutex_lock(&tr->sess_mu);
            if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) == pkt_session_gen &&
                !(tr->is_host && tr->has_migration_floor && outer->counter <= tr->migration_min_counter) &&
                (!tr->has_telemetry_rx_counter || outer->counter > tr->last_telemetry_rx_counter)) {
                tr->last_telemetry_rx_counter = outer->counter;
                tr->has_telemetry_rx_counter = true;
                fresh_telem = true;
            }
            pthread_mutex_unlock(&tr->sess_mu);
            if (!fresh_telem) {
                break;
            }

            if (tr->is_host && msg_len == MD_CLIENT_TELEMETRY_LEN) {
                uint32_t loss_pm = md_get_u32_le(msg_body + 0u);
                uint32_t dec_us = md_get_u32_le(msg_body + 4u);
                uint32_t rtt_us = md_get_u32_le(msg_body + 8u);
                atomic_store_explicit(&tr->t_packet_loss_permille, loss_pm, memory_order_relaxed);
                atomic_store_explicit(&tr->t_decode_us, dec_us, memory_order_relaxed);
                if (rtt_us > 0u) {
                    atomic_store_explicit(&tr->t_rtt_us, rtt_us, memory_order_relaxed);
                    pthread_mutex_lock(&tr->mu);
                    md_reliable_set_rtt_us(&tr->reliable, rtt_us);
                    pthread_mutex_unlock(&tr->mu);
                }
                uint32_t eff_rtt_us = (rtt_us > 0u)
                                          ? rtt_us
                                          : atomic_load_explicit(&tr->t_rtt_us, memory_order_relaxed);
                pthread_mutex_lock(&tr->tx_mu);
                md_fec_sender_set_network(&tr->fec_sender, loss_pm, eff_rtt_us);
                pthread_mutex_unlock(&tr->tx_mu);

                /* Measure observed host TX throughput over >= 300 ms windows so ABR detects
                 * app-limited idle screens and ignores Wi-Fi DTIM power-save RTT blips. */
                uint64_t cur_tx_bytes = atomic_load_explicit(&tr->t_bytes_sent, memory_order_relaxed);
                if (tr->last_tx_sample_us > 0u && now_us >= tr->last_tx_sample_us + 300000ULL) {
                    uint64_t dt_us = now_us - tr->last_tx_sample_us;
                    uint64_t dbytes = (cur_tx_bytes >= tr->last_tx_bytes_sample)
                                        ? (cur_tx_bytes - tr->last_tx_bytes_sample)
                                        : 0u;
                    uint64_t obs_kbps = (dbytes * 8000ULL) / dt_us;
                    if (obs_kbps > 1000000u) {
                        obs_kbps = 1000000u;
                    }
                    md_abr_set_observed_tx_kbps(&tr->abr, (uint32_t)obs_kbps);
                    tr->last_tx_bytes_sample = cur_tx_bytes;
                    tr->last_tx_sample_us = now_us;
                } else if (tr->last_tx_sample_us == 0u) {
                    tr->last_tx_bytes_sample = cur_tx_bytes;
                    tr->last_tx_sample_us = now_us;
                }

                uint32_t new_kbps = 0u;
                uint32_t new_fps = 0u;
                if (md_abr_on_feedback(&tr->abr, rtt_us, loss_pm, now_us, &new_kbps, &new_fps)) {
                    atomic_store_explicit(&tr->t_bitrate_kbps, new_kbps, memory_order_relaxed);
                    if (tr->cb.on_bitrate_target &&
                        atomic_load_explicit(&tr->session_gen, memory_order_acquire) ==
                            pkt_session_gen) {
                        tr->cb.on_bitrate_target(tr->cb.user_ctx, new_kbps, new_fps);
                    }
                }
            } else if (!tr->is_host && msg_len == MD_HOST_TELEMETRY_LEN) {
                uint32_t fps_x10 = md_get_u32_le(msg_body + 0u);
                uint32_t cap_enc_us = md_get_u32_le(msg_body + 4u);
                uint32_t kbps = md_get_u32_le(msg_body + 8u);
                uint16_t vw = md_get_u16_le(msg_body + 12u);
                uint16_t vh = md_get_u16_le(msg_body + 14u);
                uint32_t fwid = md_get_u32_le(msg_body + 16u);
                uint32_t cwid = md_get_u32_le(msg_body + 20u);
                uint8_t codec = msg_body[24u];
                bool vactive = (msg_body[26u] != 0u);

                atomic_store_explicit(&tr->t_fps_x10, fps_x10, memory_order_relaxed);
                atomic_store_explicit(&tr->t_capture_encode_us, cap_enc_us, memory_order_relaxed);
                atomic_store_explicit(&tr->t_bitrate_kbps, kbps, memory_order_relaxed);
                if (vw > 0u && vh > 0u) {
                    atomic_store_explicit(&tr->t_video_width, vw, memory_order_relaxed);
                    atomic_store_explicit(&tr->t_video_height, vh, memory_order_relaxed);
                }
                atomic_store_explicit(&tr->t_focused_window_id, fwid, memory_order_relaxed);
                atomic_store_explicit(&tr->t_cropped_window_id, cwid, memory_order_relaxed);
                if (codec == (uint8_t)MD_CODEC_HEVC || codec == (uint8_t)MD_CODEC_H264) {
                    atomic_store_explicit(&tr->t_codec, (uint32_t)codec, memory_order_relaxed);
                }
                /* Client is authoritative for its own latched active_path; never overwrite from telemetry. */
                atomic_store_explicit(&tr->t_video_active, vactive, memory_order_relaxed);
            }
            break;
        }
        default:
            break;
    }
}

/* ---- Client Pending Op State Machine (inside io_thread) ---- */

static void md_client_drive_pending_op(MdTransport *tr, uint64_t now_us) {
    bool need_rebind = false;
    bool start_hs_pair = false;
    bool start_hs_conn = false;
    bool start_resume_probe = false;
    bool retransmit_hs = false;
    bool retransmit_probe = false;
    bool fallback_to_hs = false;
    bool timed_out = false;
    uint64_t timeout_seq = 0u;
    bool force_idr_nack = false;
    bool send_disconnect_bypass = false;

    pthread_mutex_lock(&tr->mu);
    if (tr->disconnect_bypass_pending) {
        send_disconnect_bypass = true;
    }
    if (tr->force_idr_nack_pending) {
        tr->force_idr_nack_pending = false;
        force_idr_nack = true;
    }

    if (tr->pending_op != MD_OP_NONE) {
        if (tr->op_rebind_socket) {
            tr->op_rebind_socket = false;
            need_rebind = true;
        }
        uint64_t elapsed_us = (now_us >= tr->op_start_us) ? (now_us - tr->op_start_us) : 0u;
        uint64_t since_tx_us = (now_us >= tr->op_last_tx_us) ? (now_us - tr->op_last_tx_us) : 0u;

        if (elapsed_us >= 4000000u) {
            timed_out = true;
            md_client_invalidate_session_locked(tr, &timeout_seq);
            md_client_finish_op_locked(tr, MD_ERR_TIMEOUT);
        } else if (tr->pending_op == MD_OP_PAIR) {
            if (!tr->op_hs_active) {
                start_hs_pair = true;
            } else if (since_tx_us >= 150000u) {
                retransmit_hs = true;
            }
        } else if (tr->pending_op == MD_OP_CONNECT) {
            if (!tr->op_hs_active) {
                start_hs_conn = true;
            } else if (since_tx_us >= 150000u) {
                retransmit_hs = true;
            }
        } else if (tr->pending_op == MD_OP_RESUME) {
            if (!tr->op_in_hs_phase) {
                if (tr->op_last_tx_us == 0u) {
                    start_resume_probe = true;
                } else if (elapsed_us >= 500000u) {
                    fallback_to_hs = true;
                } else if (since_tx_us >= 60000u) {
                    retransmit_probe = true;
                }
            } else if (since_tx_us >= 150000u) {
                retransmit_hs = true;
            }
        }
    }
    pthread_mutex_unlock(&tr->mu);

    if (send_disconnect_bypass) {
        md_client_send_disconnect_bypass(tr);
        pthread_mutex_lock(&tr->mu);
        tr->disconnect_bypass_pending = false;
        pthread_cond_broadcast(&tr->cond);
        pthread_mutex_unlock(&tr->mu);
    }

    if (timed_out) {
        md_emit_state_cb(tr, MD_STATE_DISCONNECTED, timeout_seq);
        return;
    }

    if (need_rebind) {
        int new_fd = -1;
        uint16_t new_port = 0u;
        if (md_open_udp_socket(0u, &new_fd, &new_port) == MD_OK) {
            pthread_rwlock_wrlock(&tr->sock_rwlock);
            int old_fd = tr->sock_fd;
            tr->sock_fd = new_fd;
            if (old_fd >= 0) {
                close(old_fd);
            }
            pthread_rwlock_unlock(&tr->sock_rwlock);
            atomic_store_explicit(&tr->bound_port, new_port, memory_order_release);
        } else {
            uint64_t disc_seq = 0u;
            pthread_mutex_lock(&tr->mu);
            md_client_invalidate_session_locked(tr, &disc_seq);
            md_client_finish_op_locked(tr, MD_ERR_SOCKET);
            pthread_mutex_unlock(&tr->mu);
            md_emit_state_cb(tr, MD_STATE_DISCONNECTED, disc_seq);
            return;
        }
    }

    if (start_hs_pair || start_hs_conn || fallback_to_hs) {
        MdStatus prep_st = MD_OK;
        bool ok = false;
        uint64_t fail_seq = 0u;
        bool failed = false;
        pthread_mutex_lock(&tr->mu);
        if (tr->pending_op != MD_OP_NONE) {
            prep_st = md_client_prepare_hs_msg1_locked(tr, start_hs_pair, now_us);
            ok = (prep_st == MD_OK);
            if (!ok) {
                md_client_invalidate_session_locked(tr, &fail_seq);
                md_client_finish_op_locked(tr, prep_st);
                failed = true;
            }
        }
        pthread_mutex_unlock(&tr->mu);
        if (failed) {
            md_emit_state_cb(tr, MD_STATE_DISCONNECTED, fail_seq);
            return;
        }
        if (ok) {
            md_client_send_hs_msg1_all_paths(tr, now_us);
        }
    } else if (retransmit_hs) {
        md_client_send_hs_msg1_all_paths(tr, now_us);
    } else if (start_resume_probe || retransmit_probe) {
        bool has_sess = false;
        pthread_mutex_lock(&tr->sess_mu);
        has_sess = tr->sess.valid;
        pthread_mutex_unlock(&tr->sess_mu);
        if (!has_sess) {
            bool ok = false;
            bool failed = false;
            uint64_t fail_seq = 0u;
            pthread_mutex_lock(&tr->mu);
            if (tr->pending_op == MD_OP_RESUME) {
                MdStatus prep_st = md_client_prepare_hs_msg1_locked(tr, false, now_us);
                ok = (prep_st == MD_OK);
                if (!ok) {
                    md_client_invalidate_session_locked(tr, &fail_seq);
                    md_client_finish_op_locked(tr, prep_st);
                    failed = true;
                }
            }
            pthread_mutex_unlock(&tr->mu);
            if (failed) {
                md_emit_state_cb(tr, MD_STATE_DISCONNECTED, fail_seq);
                return;
            }
            if (ok) {
                md_client_send_hs_msg1_all_paths(tr, now_us);
            }
        } else {
            md_client_send_resume_probe_all_paths(tr, now_us);
        }
    }

    if (force_idr_nack) {
        MdVideoNack idr;
        memset(&idr, 0, sizeof(idr));
        idr.flags = (uint16_t)MD_NACK_FLAG_FORCE_IDR;
        md_client_emit_nack_cb(tr, &idr);
    }
}

/* ---- Main Non-Blocking Poll I/O Loop ---- */

static void md_transport_pump_reliable(MdTransport *tr, uint64_t now_us) {
    if (!tr->is_host) {
        pthread_mutex_lock(&tr->mu);
        bool op_busy = (tr->pending_op != MD_OP_NONE);
        pthread_mutex_unlock(&tr->mu);
        if (op_busy) {
            return;
        }
    }

    bool sess_ready = false;
    pthread_mutex_lock(&tr->sess_mu);
    sess_ready = tr->sess.valid && tr->has_peer_addr;
    pthread_mutex_unlock(&tr->sess_mu);
    if (!sess_ready) {
        return;
    }

    MdRelSendCtx sctx;
    sctx.tr = tr;
    pthread_mutex_lock(&tr->mu);
    if (!tr->is_host && tr->pending_op == MD_OP_NONE && tr->stream_cfg_dirty) {
        md_client_flush_stream_cfg_locked(tr);
    }
    md_reliable_pump(&tr->reliable, now_us, md_tr_rel_send_cb, &sctx);
    pthread_mutex_unlock(&tr->mu);
}

static void md_host_send_telemetry_if_due(MdTransport *tr, uint64_t now_us) {
    if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) !=
        (uint32_t)MD_STATE_CONNECTED) {
        return;
    }
    uint32_t fwid = atomic_load_explicit(&tr->t_focused_window_id, memory_order_relaxed);
    uint32_t cwid = atomic_load_explicit(&tr->t_cropped_window_id, memory_order_relaxed);
    uint32_t codec = atomic_load_explicit(&tr->t_codec, memory_order_relaxed);
    bool vactive = atomic_load_explicit(&tr->t_video_active, memory_order_relaxed);
    bool changed = (fwid != tr->last_sent_focus_wid) ||
                   (cwid != tr->last_sent_crop_wid) ||
                   (codec != tr->last_sent_codec) ||
                   (vactive != tr->last_sent_video_active);

    if (!changed && tr->last_telemetry_tx_us != 0u &&
        now_us < tr->last_telemetry_tx_us + 250000u) {
        return;
    }

    uint8_t tm[1u + MD_HOST_TELEMETRY_LEN];
    tm[0u] = (uint8_t)MD_MSG_TELEMETRY;
    md_put_u32_le(tm + 1u, atomic_load_explicit(&tr->t_fps_x10, memory_order_relaxed));
    md_put_u32_le(tm + 5u, atomic_load_explicit(&tr->t_capture_encode_us, memory_order_relaxed));
    md_put_u32_le(tm + 9u, atomic_load_explicit(&tr->t_bitrate_kbps, memory_order_relaxed));
    md_put_u16_le(tm + 13u, atomic_load_explicit(&tr->t_video_width, memory_order_relaxed));
    md_put_u16_le(tm + 15u, atomic_load_explicit(&tr->t_video_height, memory_order_relaxed));
    md_put_u32_le(tm + 17u, fwid);
    md_put_u32_le(tm + 21u, cwid);
    tm[25u] = (uint8_t)codec;
    tm[26u] = (uint8_t)atomic_load_explicit(&tr->t_active_path, memory_order_relaxed);
    tm[27u] = vactive ? 1u : 0u;
    tm[28u] = 0u;

    if (md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, tm, sizeof(tm), NULL) == MD_OK) {
        tr->last_telemetry_tx_us = now_us;
        tr->last_sent_focus_wid = fwid;
        tr->last_sent_crop_wid = cwid;
        tr->last_sent_codec = codec;
        tr->last_sent_video_active = vactive;
    }
}

static void md_transport_process_rx(MdTransport *tr) {
    uint8_t buf[MD_MAX_UDP_PACKET + 64u];
    for (int iter = 0; iter < 256; ++iter) {
        struct sockaddr_in src;
        socklen_t slen = (socklen_t)sizeof(src);
        ssize_t n = recvfrom(tr->sock_fd, buf, sizeof(buf), 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0) {
            break;
        }
        atomic_fetch_add_explicit(&tr->t_bytes_received, (uint64_t)n, memory_order_relaxed);
        size_t pkt_len = (size_t)n;
        MdOuterHeader outer;
        if (md_wire_decode_outer(buf, pkt_len, &outer) != MD_OK) {
            continue;
        }
        uint64_t now_us = md_now_us();

        switch (outer.pkt_type) {
            case MD_PKT_HANDSHAKE_INIT:
                if (tr->is_host) {
                    md_host_handle_hs_init(tr, &outer, buf + MD_OUTER_HDR_LEN,
                                           pkt_len - MD_OUTER_HDR_LEN, &src, now_us);
                }
                break;
            case MD_PKT_HANDSHAKE_RESP:
                if (!tr->is_host) {
                    md_client_handle_hs_resp(tr, &outer, buf + MD_OUTER_HDR_LEN,
                                             pkt_len - MD_OUTER_HDR_LEN, &src, now_us);
                }
                break;
            case MD_PKT_RESUME_PROBE:
                if (tr->is_host) {
                    md_host_handle_resume_probe(tr, &outer, buf, pkt_len, &src, now_us);
                }
                break;
            case MD_PKT_RESUME_ACK:
                if (!tr->is_host) {
                    md_client_handle_resume_ack(tr, &outer, buf, pkt_len, &src, now_us);
                }
                break;
            case MD_PKT_REAUTH_HINT:
                if (!tr->is_host) {
                    md_client_handle_reauth_hint(tr, &outer, buf + MD_OUTER_HDR_LEN,
                                                 pkt_len - MD_OUTER_HDR_LEN, now_us);
                }
                break;
            case MD_PKT_KEEPALIVE:
                md_handle_keepalive(tr, &outer, buf, pkt_len, &src, now_us);
                break;
            case MD_PKT_DATA:
                md_handle_data_pkt(tr, &outer, buf, pkt_len, &src, now_us);
                break;
            default:
                break;
        }
    }
}

static void *md_io_thread_main(void *arg) {
    MdTransport *tr = (MdTransport *)arg;

    while (atomic_load_explicit(&tr->running, memory_order_acquire)) {
        uint64_t now_us = md_now_us();

        if (tr->is_host) {
            if (atomic_exchange_explicit(&tr->host_max_kbps_dirty, false, memory_order_acq_rel)) {
                uint32_t hmax = atomic_load_explicit(&tr->host_max_kbps, memory_order_acquire);
                md_abr_set_host_max_kbps(&tr->abr, hmax);
                atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps,
                                      memory_order_relaxed);
                if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) ==
                    (uint32_t)MD_STATE_CONNECTED) {
                    md_host_notify_abr_if_clamped(tr, now_us);
                } else {
                    tr->abr.ceiling_clamped = false;
                    tr->abr.last_notified_kbps = tr->abr.target_kbps;
                }
            }
            if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) ==
                (uint32_t)MD_STATE_CONNECTED) {
                if (tr->last_rx_us > 0u && now_us >= tr->last_rx_us + MD_HOST_INACTIVE_US) {
                    md_transport_host_disconnect_peer(tr);
                } else {
                    md_host_send_telemetry_if_due(tr, now_us);
                }
            }
        } else {
            md_client_drive_pending_op(tr, now_us);
            md_video_reasm_tick_ex(&tr->reassembler, now_us,
                                   md_client_emit_frame_cb, tr,
                                   md_client_emit_nack_cb, tr);
            atomic_store_explicit(&tr->t_fec_recovered, tr->reassembler.fec_recovered_total,
                                  memory_order_relaxed);
            atomic_store_explicit(&tr->t_frames_dropped, tr->reassembler.frames_dropped_total,
                                  memory_order_relaxed);
            atomic_store_explicit(&tr->t_packet_loss_permille, tr->reassembler.loss_permille,
                                  memory_order_relaxed);

            if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) ==
                (uint32_t)MD_STATE_CONNECTED) {
                /* Client host-inactivity watchdog (15s without any host packet). */
                bool inactive_trip = false;
                uint64_t disc_seq = 0u;
                if (tr->last_rx_us > 0u && now_us >= tr->last_rx_us + MD_CLIENT_INACTIVE_US) {
                    pthread_mutex_lock(&tr->mu);
                    if (tr->pending_op == MD_OP_NONE && !tr->disconnect_in_flight &&
                        atomic_load_explicit(&tr->t_session_state, memory_order_acquire) ==
                            (uint32_t)MD_STATE_CONNECTED) {
                        md_client_invalidate_session_locked(tr, &disc_seq);
                        inactive_trip = true;
                    }
                    pthread_mutex_unlock(&tr->mu);
                }
                if (inactive_trip) {
                    md_emit_state_cb(tr, MD_STATE_DISCONNECTED, disc_seq);
                } else {
                    if (now_us >= tr->last_keepalive_tx_us + 150000u) {
                        uint8_t ka[MD_KEEPALIVE_PT_LEN];
                        memset(ka, 0, sizeof(ka));
                        ka[0u] = 1u;
                        ka[1u] = (uint8_t)atomic_load_explicit(&tr->t_active_path, memory_order_relaxed);
                        md_put_u64_le(ka + 8u, now_us);
                        (void)md_send_encrypted_pkt(tr, MD_PKT_KEEPALIVE, 0u, ka, sizeof(ka), NULL);
                        tr->last_keepalive_tx_us = now_us;
                    }
                    if (now_us >= tr->last_telemetry_tx_us + 150000u) {
                        uint8_t tm[1u + MD_CLIENT_TELEMETRY_LEN];
                        tm[0u] = (uint8_t)MD_MSG_TELEMETRY;
                        md_put_u32_le(tm + 1u, tr->reassembler.loss_permille);
                        md_put_u32_le(tm + 5u, atomic_load_explicit(&tr->t_decode_us, memory_order_relaxed));
                        md_put_u32_le(tm + 9u, atomic_load_explicit(&tr->t_rtt_us, memory_order_relaxed));
                        md_put_u32_le(tm + 13u, 0u);
                        (void)md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, tm, sizeof(tm), NULL);
                        tr->last_telemetry_tx_us = now_us;
                    }
                }
            }
        }

        md_transport_drain_reliable_rx(tr, now_us);
        md_transport_pump_reliable(tr, now_us);

        uint32_t cur_state = atomic_load_explicit(&tr->t_session_state, memory_order_acquire);
        /* True 0.0% idle dormancy on host: block indefinitely on poll(sock_fd, wake_pipe)
         * when no viewer is connected, no Msg 2 retry cache is active, and no reliable work
         * is pending. Incoming UDP packets and wake_pipe wake poll() in microseconds. */
        int poll_ms = 50;
        if (cur_state == (uint32_t)MD_STATE_CONNECTED) {
            poll_ms = tr->is_host ? 25 : 4;
        } else if (tr->is_host) {
            poll_ms = -1;
        }
        pthread_mutex_lock(&tr->mu);
        if (tr->is_host && tr->hs_cache_valid) {
            if (now_us >= tr->hs_cache_created_us &&
                now_us - tr->hs_cache_created_us > MD_HS_CACHE_TTL_US) {
                tr->hs_cache_valid = false;
                atomic_store_explicit(&tr->hs_cache_active, false, memory_order_release);
            } else if (poll_ms < 0) {
                uint64_t elapsed = (now_us >= tr->hs_cache_created_us)
                                     ? (now_us - tr->hs_cache_created_us)
                                     : 0u;
                uint64_t rem_ms = (MD_HS_CACHE_TTL_US - elapsed + 999u) / 1000u;
                poll_ms = (rem_ms > 10000u) ? 10000 : (int)(rem_ms > 0u ? rem_ms : 1u);
            }
        }
        if (tr->pending_op != MD_OP_NONE || tr->disconnect_bypass_pending ||
            tr->stream_cfg_dirty || md_reliable_has_pending_work(&tr->reliable)) {
            poll_ms = 2;
        }
        pthread_mutex_unlock(&tr->mu);

        struct pollfd fds[2];
        fds[0].fd = tr->sock_fd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = tr->wake_pipe[0];
        fds[1].events = POLLIN;
        fds[1].revents = 0;

        int prc = poll(fds, 2u, poll_ms);
        if (prc > 0) {
            if ((fds[1].revents & POLLIN) != 0) {
                md_drain_wake(tr);
            }
            if ((fds[0].revents & POLLIN) != 0) {
                md_transport_process_rx(tr);
            }
        }
    }

    pthread_mutex_lock(&tr->mu);
    tr->io_thread_active = false;
    tr->thread_started = false;
    if (tr->stop_waiters == 0u) {
        tr->stopping = false;
    }
    pthread_cond_broadcast(&tr->cond);
    pthread_mutex_unlock(&tr->mu);
    return NULL;
}

/* ---- Common Init / Start / Stop / Destroy ---- */

static MdStatus md_transport_init_common(MdTransport *tr,
                                         bool is_host,
                                         const MdIdentity *id,
                                         const char *local_name,
                                         const MdTransportCallbacks *cb,
                                         uint16_t bind_port) {
    memset(tr, 0, sizeof(*tr));
    tr->is_host = is_host;
    tr->sock_fd = -1;
    tr->wake_pipe[0] = -1;
    tr->wake_pipe[1] = -1;
    tr->local_id = *id;
    md_copy_cstr(tr->local_name, sizeof(tr->local_name), local_name);
    if (cb) {
        tr->cb = *cb;
    }

    if (pthread_mutex_init(&tr->video_send_mu, NULL) != 0) {
        return MD_ERR_IO;
    }
    if (pthread_mutex_init(&tr->mu, NULL) != 0) {
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    if (pthread_cond_init(&tr->cond, NULL) != 0) {
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    if (pthread_cond_init(&tr->state_cb_cv, NULL) != 0) {
        pthread_cond_destroy(&tr->cond);
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    if (pthread_mutex_init(&tr->tx_mu, NULL) != 0) {
        pthread_cond_destroy(&tr->state_cb_cv);
        pthread_cond_destroy(&tr->cond);
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    if (pthread_mutex_init(&tr->sess_mu, NULL) != 0) {
        pthread_mutex_destroy(&tr->tx_mu);
        pthread_cond_destroy(&tr->state_cb_cv);
        pthread_cond_destroy(&tr->cond);
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    if (pthread_mutex_init(&tr->meta_mu, NULL) != 0) {
        pthread_mutex_destroy(&tr->sess_mu);
        pthread_mutex_destroy(&tr->tx_mu);
        pthread_cond_destroy(&tr->state_cb_cv);
        pthread_cond_destroy(&tr->cond);
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    if (pthread_rwlock_init(&tr->sock_rwlock, NULL) != 0) {
        pthread_mutex_destroy(&tr->meta_mu);
        pthread_mutex_destroy(&tr->sess_mu);
        pthread_mutex_destroy(&tr->tx_mu);
        pthread_cond_destroy(&tr->state_cb_cv);
        pthread_cond_destroy(&tr->cond);
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        return MD_ERR_IO;
    }
    tr->locks_init = true;

#if defined(_WIN32)
    if (fc_wakeup_pipe(tr->wake_pipe) != 0) {
        return MD_ERR_IO;
    }
#else
    if (pipe(tr->wake_pipe) != 0) {
        return MD_ERR_IO;
    }
#endif
    (void)fcntl(tr->wake_pipe[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(tr->wake_pipe[1], F_SETFD, FD_CLOEXEC);
    if (!md_set_nonblock(tr->wake_pipe[0]) || !md_set_nonblock(tr->wake_pipe[1])) {
        return MD_ERR_IO;
    }

    uint16_t actual_port = 0u;
    MdStatus st = md_open_udp_socket(bind_port, &tr->sock_fd, &actual_port);
    if (st != MD_OK) {
        return st;
    }
    atomic_store_explicit(&tr->bound_port, actual_port, memory_order_release);
    atomic_store_explicit(&tr->t_session_state, (uint32_t)MD_STATE_IDLE, memory_order_release);
    atomic_store_explicit(&tr->t_video_active, false, memory_order_release);
    atomic_store_explicit(&tr->session_gen, 1u, memory_order_release);

    md_reliable_init(&tr->reliable);
    return MD_OK;
}

static MdStatus md_transport_start_thread(MdTransport *tr) {
    pthread_mutex_lock(&tr->mu);
    if (tr->stopping) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    if (tr->io_thread_active && pthread_equal(pthread_self(), tr->io_thread)) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    if (tr->thread_started) {
        pthread_mutex_unlock(&tr->mu);
        return MD_OK;
    }
    while (tr->io_thread_active) {
        if (tr->stopping) {
            pthread_mutex_unlock(&tr->mu);
            return MD_ERR_BUSY;
        }
        pthread_cond_wait(&tr->cond, &tr->mu);
    }
    if (tr->stopping) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    tr->io_thread_active = true;
    atomic_store_explicit(&tr->running, true, memory_order_release);
    if (pthread_create(&tr->io_thread, NULL, md_io_thread_main, tr) != 0) {
        atomic_store_explicit(&tr->running, false, memory_order_release);
        tr->io_thread_active = false;
        pthread_cond_broadcast(&tr->cond);
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_IO;
    }
    tr->thread_started = true;
    tr->thread_joinable = true;
    pthread_mutex_unlock(&tr->mu);
    return MD_OK;
}

/* ---- Public Host API ---- */

MdStatus md_transport_host_create(const MdHostTransportConfig *cfg, MdTransport **out_tr) {
    if (!cfg || !cfg->host_identity || !cfg->device_store || !out_tr) {
        return MD_ERR_INVALID_ARG;
    }
    MdTransport *tr = (MdTransport *)calloc(1u, sizeof(MdTransport));
    if (!tr) {
        return MD_ERR_NOMEM;
    }
    MdStatus st = md_transport_init_common(tr, true, cfg->host_identity,
                                           cfg->host_name, &cfg->callbacks,
                                           cfg->listen_port);
    if (st != MD_OK) {
        md_transport_destroy(tr);
        return st;
    }
    tr->device_store = cfg->device_store;
    st = md_fec_sender_init(&tr->fec_sender);
    if (st != MD_OK) {
        md_transport_destroy(tr);
        return st;
    }
    md_abr_init(&tr->abr, MD_PATH_LAN, MD_QUALITY_CRISP_TEXT, 0u, 60u);
    atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps, memory_order_relaxed);
    *out_tr = tr;
    return MD_OK;
}

MdStatus md_transport_host_start(MdTransport *tr) {
    if (!tr || !tr->is_host) {
        return MD_ERR_INVALID_ARG;
    }
    return md_transport_start_thread(tr);
}

uint16_t md_transport_get_bound_port(const MdTransport *tr) {
    if (!tr) {
        return 0u;
    }
    return atomic_load_explicit(&tr->bound_port, memory_order_acquire);
}

MdStatus md_transport_host_set_pairing_offer(MdTransport *tr, const MdPairingOffer *offer) {
    if (!tr || !tr->is_host || !offer) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&tr->mu);
    tr->pairing_offer = *offer;
    pthread_mutex_unlock(&tr->mu);
    return MD_OK;
}

void md_transport_host_clear_pairing_offer(MdTransport *tr) {
    if (!tr || !tr->is_host) {
        return;
    }
    pthread_mutex_lock(&tr->mu);
    md_pairing_offer_clear(&tr->pairing_offer);
    pthread_mutex_unlock(&tr->mu);
}

MdStatus md_transport_host_send_video(MdTransport *tr,
                                      const uint8_t *bitstream,
                                      size_t len,
                                      uint32_t frame_id,
                                      uint64_t pts_us,
                                      MdVideoCodec codec,
                                      uint16_t width,
                                      uint16_t height,
                                      uint8_t flags) {
    if (!tr || !tr->is_host || !bitstream || len == 0u || len > MD_MAX_VIDEO_FRAME_LEN) {
        return MD_ERR_INVALID_ARG;
    }
    if (!atomic_load_explicit(&tr->running, memory_order_acquire)) {
        return MD_ERR_IO;
    }

    pthread_mutex_lock(&tr->video_send_mu);
    uint64_t send_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
    if (tr->shard_pace_session_gen != send_gen) {
        tr->shard_pace_session_gen = send_gen;
        tr->shard_pace_has_frame = false;
        tr->shard_pace_counter = 0u;
        tr->shard_pace_frame_id = 0u;
        tr->shard_pace_accum_us = 0u;
    }
    pthread_mutex_lock(&tr->tx_mu);
    MdStatus st = md_fec_sender_send_frame(&tr->fec_sender, bitstream, len,
                                           frame_id, pts_us, codec, width, height, flags,
                                           md_host_emit_shard_cb, tr);
    pthread_mutex_unlock(&tr->tx_mu);
    pthread_mutex_unlock(&tr->video_send_mu);

    if (st == MD_OK) {
        atomic_fetch_add_explicit(&tr->t_frames_sent, 1u, memory_order_relaxed);
        atomic_store_explicit(&tr->t_video_width, width, memory_order_relaxed);
        atomic_store_explicit(&tr->t_video_height, height, memory_order_relaxed);
        atomic_store_explicit(&tr->t_codec, (uint32_t)codec, memory_order_relaxed);
    }
    return st;
}

MdStatus md_transport_host_send_ctrl(MdTransport *tr,
                                     MdCtrlKind kind,
                                     const uint8_t *payload,
                                     size_t payload_len) {
    if (!tr || !tr->is_host) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&tr->mu);
    MdStatus st = md_reliable_enqueue(&tr->reliable, kind, payload, payload_len);
    pthread_mutex_unlock(&tr->mu);
    if (st == MD_OK) {
        md_wake_io(tr);
    }
    return st;
}

MdStatus md_transport_host_send_cursor_pos_ex(MdTransport *tr,
                                              uint16_t norm_x,
                                              uint16_t norm_y,
                                              uint16_t disp_w,
                                              uint16_t disp_h) {
    if (!tr || !tr->is_host || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) !=
        (uint32_t)MD_STATE_CONNECTED) {
        return MD_ERR_NOT_PAIRED;
    }
    uint32_t ack_seq = 0u;
    pthread_mutex_lock(&tr->sess_mu);
    ack_seq = tr->fast_mouse_rx_seq;
    pthread_mutex_unlock(&tr->sess_mu);

    uint8_t pt[13];
    pt[0] = (uint8_t)MD_MSG_CURSOR_POS;
    md_put_u16_le(pt + 1u, norm_x);
    md_put_u16_le(pt + 3u, norm_y);
    md_put_u32_le(pt + 5u, ack_seq);
    md_put_u16_le(pt + 9u, disp_w);
    md_put_u16_le(pt + 11u, disp_h);
    return md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, sizeof(pt), NULL);
}

MdStatus md_transport_host_send_cursor_pos(MdTransport *tr,
                                           uint16_t norm_x,
                                           uint16_t norm_y) {
    return md_transport_host_send_cursor_pos_ex(tr, norm_x, norm_y, 0u, 0u);
}

MdStatus md_transport_host_send_audio(MdTransport *tr,
                                      const uint8_t *audio_data,
                                      size_t audio_len,
                                      uint32_t seq,
                                      uint64_t pts_us,
                                      uint32_t sample_rate,
                                      uint8_t channels,
                                      uint8_t format,
                                      uint16_t frame_samples) {
    if (!tr || !tr->is_host || !audio_data || audio_len == 0u ||
        audio_len > MD_MAX_AUDIO_PAYLOAD) {
        return MD_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) !=
        (uint32_t)MD_STATE_CONNECTED) {
        return MD_ERR_IO;
    }
    uint8_t pt[1u + MD_AUDIO_HDR_LEN + MD_MAX_AUDIO_PAYLOAD];
    pt[0] = (uint8_t)MD_MSG_AUDIO_FRAME;
    md_put_u32_le(pt + 1u + 0u, seq);
    md_put_u64_le(pt + 1u + 4u, pts_us);
    md_put_u32_le(pt + 1u + 12u, sample_rate);
    pt[1u + 16u] = channels;
    pt[1u + 17u] = format;
    md_put_u16_le(pt + 1u + 18u, frame_samples);
    memcpy(pt + 1u + MD_AUDIO_HDR_LEN, audio_data, audio_len);
    return md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt,
                                 1u + MD_AUDIO_HDR_LEN + audio_len, NULL);
}

void md_transport_host_disconnect_peer(MdTransport *tr) {
    if (!tr || !tr->is_host || !tr->locks_init) {
        return;
    }
    uint64_t idle_seq = 0u;
    pthread_mutex_lock(&tr->mu);
    tr->hs_cache_valid = false;
    atomic_store_explicit(&tr->hs_cache_active, false, memory_order_release);
    tr->last_idr_cb_us = 0u;
    pthread_mutex_lock(&tr->tx_mu);
    pthread_mutex_lock(&tr->sess_mu);
    md_crypto_session_wipe(&tr->sess);
    tr->has_peer_addr = false;
    tr->host_migration_gen = 0u;
    tr->migration_min_counter = 0u;
    tr->has_migration_floor = false;
    tr->last_path_meta_counter = 0u;
    tr->has_path_meta_counter = false;
    tr->last_telemetry_rx_counter = 0u;
    tr->has_telemetry_rx_counter = false;
    tr->last_resume_probe_nonce = 0u;
    tr->fast_mouse_rx_seq = 0u;
    tr->fast_mouse_rx_seen = false;
    atomic_fetch_add_explicit(&tr->session_gen, 1u, memory_order_acq_rel);
    pthread_mutex_unlock(&tr->sess_mu);
    md_fec_sender_reset(&tr->fec_sender);
    pthread_mutex_unlock(&tr->tx_mu);
    md_reliable_reset(&tr->reliable);
    atomic_store_explicit(&tr->t_video_active, false, memory_order_relaxed);
    atomic_store_explicit(&tr->t_reconnect_last_us, 0u, memory_order_release);
    idle_seq = md_publish_state_locked(tr, MD_STATE_IDLE);
    pthread_mutex_unlock(&tr->mu);

    md_emit_state_cb(tr, MD_STATE_IDLE, idle_seq);
}

MdStatus md_transport_host_register_device(MdTransport *tr,
                                           const uint8_t x25519_pk[MD_KEY_LEN],
                                           const uint8_t ed25519_pk[MD_ED25519_PK_LEN],
                                           const char *device_name,
                                           uint64_t *out_handshake_seq_floor) {
    if (!tr || !tr->is_host || !x25519_pk || !ed25519_pk || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    if (out_handshake_seq_floor) {
        *out_handshake_seq_floor = 0u;
    }

    uint64_t now_unix = md_now_unix_s();
    pthread_mutex_lock(&tr->mu);
    if (!tr->device_store) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_INVALID_ARG;
    }
    MdDeviceStore backup = *tr->device_store;
    const MdPairedDevice *existing = md_device_store_find_by_pk(tr->device_store, x25519_pk);

    MdPairedDevice dev;
    memset(&dev, 0, sizeof(dev));
    memcpy(dev.x25519_pk, x25519_pk, MD_KEY_LEN);
    memcpy(dev.ed25519_pk, ed25519_pk, MD_ED25519_PK_LEN);
    md_identity_compute_hint(x25519_pk, dev.client_hint);
    md_copy_cstr(dev.device_name, sizeof(dev.device_name),
                 (device_name && device_name[0] != '\0') ? device_name : "FastControl Client");
    dev.paired_at_unix = existing ? existing->paired_at_unix : now_unix;
    dev.last_seen_unix = now_unix;
    dev.last_handshake_seq = existing ? existing->last_handshake_seq : 0u;
    dev.revoked = false;

    MdStatus st = md_device_store_upsert(tr->device_store, &dev);
    if (st == MD_OK) {
        st = md_device_store_save(tr->device_store);
    }
    if (st != MD_OK) {
        *tr->device_store = backup;
        pthread_mutex_unlock(&tr->mu);
        return st;
    }
    if (out_handshake_seq_floor) {
        *out_handshake_seq_floor = dev.last_handshake_seq;
    }
    pthread_mutex_unlock(&tr->mu);
    return MD_OK;
}

MdStatus md_transport_host_revoke_device(MdTransport *tr, const uint8_t x25519_pk[MD_KEY_LEN]) {
    if (!tr || !tr->is_host || !x25519_pk || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    bool disconnect_active = false;
    uint64_t idle_seq = 0u;

    pthread_mutex_lock(&tr->mu);
    if (!tr->device_store) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_INVALID_ARG;
    }
    MdDeviceStore backup = *tr->device_store;
    MdStatus st = md_device_store_revoke(tr->device_store, x25519_pk);
    if (st != MD_OK) {
        pthread_mutex_unlock(&tr->mu);
        return st;
    }
    st = md_device_store_save(tr->device_store);
    if (st != MD_OK) {
        *tr->device_store = backup;
        pthread_mutex_unlock(&tr->mu);
        return st;
    }

    /* Invalidate any in-flight handshake cache for the revoked key. */
    if (tr->hs_cache_valid && md_ct_equal(tr->hs_cache_client_pk, x25519_pk, MD_KEY_LEN)) {
        tr->hs_cache_valid = false;
        atomic_store_explicit(&tr->hs_cache_active, false, memory_order_release);
    }

    /* Disconnect active peer ONLY if its authenticated key matches the revoked device.
     * Increment session_gen WHILE holding sess_mu so no in-progress decrypt sees a stale gen. */
    pthread_mutex_lock(&tr->tx_mu);
    pthread_mutex_lock(&tr->sess_mu);
    if (tr->sess.valid && md_ct_equal(tr->sess.peer_x25519_pk, x25519_pk, MD_KEY_LEN)) {
        md_crypto_session_wipe(&tr->sess);
        tr->has_peer_addr = false;
        tr->host_migration_gen = 0u;
        tr->migration_min_counter = 0u;
        tr->has_migration_floor = false;
        tr->last_path_meta_counter = 0u;
        tr->has_path_meta_counter = false;
        tr->last_telemetry_rx_counter = 0u;
        tr->has_telemetry_rx_counter = false;
        tr->last_resume_probe_nonce = 0u;
        atomic_fetch_add_explicit(&tr->session_gen, 1u, memory_order_acq_rel);
        disconnect_active = true;
    }
    pthread_mutex_unlock(&tr->sess_mu);
    if (disconnect_active) {
        md_fec_sender_reset(&tr->fec_sender);
    }
    pthread_mutex_unlock(&tr->tx_mu);

    if (disconnect_active) {
        md_reliable_reset(&tr->reliable);
        tr->last_idr_cb_us = 0u;
        atomic_store_explicit(&tr->t_video_active, false, memory_order_relaxed);
        atomic_store_explicit(&tr->t_reconnect_last_us, 0u, memory_order_release);
        idle_seq = md_publish_state_locked(tr, MD_STATE_IDLE);
    }
    pthread_mutex_unlock(&tr->mu);

    if (disconnect_active) {
        md_emit_state_cb(tr, MD_STATE_IDLE, idle_seq);
    }
    return MD_OK;
}

size_t md_transport_host_list_devices(const MdTransport *tr,
                                      MdPairedDevice *out_devices,
                                      size_t max_devices) {
    if (!tr || !tr->is_host || !tr->locks_init) {
        return 0u;
    }
    pthread_mutex_t *mu = (pthread_mutex_t *)&tr->mu;
    pthread_mutex_lock(mu);
    size_t count = tr->device_store ? tr->device_store->count : 0u;
    if (out_devices) {
        if (count > max_devices) {
            count = max_devices;
        }
        if (count > 0u) {
            memcpy(out_devices, tr->device_store->devices, count * sizeof(MdPairedDevice));
        }
    }
    pthread_mutex_unlock(mu);
    return count;
}

void md_transport_host_set_video_active(MdTransport *tr, bool active) {
    if (!tr || !tr->is_host) {
        return;
    }
    atomic_store_explicit(&tr->t_video_active, active, memory_order_relaxed);
    md_wake_io(tr);
}

void md_transport_host_set_active_codec(MdTransport *tr, MdVideoCodec codec) {
    if (!tr || !tr->is_host) {
        return;
    }
    if (codec != MD_CODEC_HEVC && codec != MD_CODEC_H264) {
        return;
    }
    atomic_store_explicit(&tr->host_active_codec, (uint32_t)codec, memory_order_release);
    atomic_store_explicit(&tr->t_codec, (uint32_t)codec, memory_order_relaxed);
    md_wake_io(tr);
}

void md_transport_set_host_max_kbps(MdTransport *tr, uint32_t max_kbps) {
    if (!tr || !tr->is_host) {
        return;
    }
    atomic_store_explicit(&tr->host_max_kbps, max_kbps, memory_order_release);
    if (max_kbps > 0u) {
        uint32_t cur = atomic_load_explicit(&tr->t_bitrate_kbps, memory_order_relaxed);
        while (cur > max_kbps &&
               !atomic_compare_exchange_weak_explicit(&tr->t_bitrate_kbps, &cur, max_kbps,
                                                      memory_order_relaxed,
                                                      memory_order_relaxed)) {
        }
    }
    if (tr->locks_init) {
        pthread_mutex_lock(&tr->mu);
        bool io_active = tr->io_thread_active;
        if (!io_active) {
            md_abr_set_host_max_kbps(&tr->abr, max_kbps);
            tr->abr.ceiling_clamped = false;
            tr->abr.last_notified_kbps = tr->abr.target_kbps;
            atomic_store_explicit(&tr->t_bitrate_kbps, tr->abr.target_kbps, memory_order_relaxed);
        }
        pthread_mutex_unlock(&tr->mu);
        if (io_active) {
            atomic_store_explicit(&tr->host_max_kbps_dirty, true, memory_order_release);
            md_wake_io(tr);
        }
    }
}

/* ---- Public Client API ---- */

MdStatus md_transport_client_create(const MdClientTransportConfig *cfg, MdTransport **out_tr) {
    if (!cfg || !cfg->client_identity || !out_tr) {
        return MD_ERR_INVALID_ARG;
    }
    MdTransport *tr = (MdTransport *)calloc(1u, sizeof(MdTransport));
    if (!tr) {
        return MD_ERR_NOMEM;
    }
    MdStatus st = md_transport_init_common(tr, false, cfg->client_identity,
                                           cfg->device_name, &cfg->callbacks, 0u);
    if (st != MD_OK) {
        md_transport_destroy(tr);
        return st;
    }
    memcpy(tr->host_x25519_pk, cfg->host_x25519_pk, MD_KEY_LEN);
    st = md_compute_static_dh(tr->local_id.x25519_sk, tr->host_x25519_pk, tr->client_static_dh);
    if (st != MD_OK) {
        md_transport_destroy(tr);
        return st;
    }
    tr->stream_cfg = cfg->initial_stream;
    atomic_store_explicit(&tr->handshake_seq, cfg->initial_handshake_seq, memory_order_release);

    st = md_video_reasm_init(&tr->reassembler);
    if (st != MD_OK) {
        md_transport_destroy(tr);
        return st;
    }
    if (cfg->path_count > 0u) {
        (void)md_transport_client_set_paths(tr, cfg->paths, cfg->path_count);
    }
    st = md_transport_start_thread(tr);
    if (st != MD_OK) {
        md_transport_destroy(tr);
        return st;
    }
    *out_tr = tr;
    return MD_OK;
}

MdStatus md_transport_client_set_paths(MdTransport *tr,
                                       const MdEndpoint *paths,
                                       size_t path_count) {
    if (!tr || tr->is_host || (!paths && path_count > 0u) || path_count > MD_MAX_PATHS) {
        return MD_ERR_INVALID_ARG;
    }
#if defined(_WIN32)
    (void)fc_win32_net_init();
#endif
    MdResolvedPath resolved[MD_MAX_PATHS];
    memset(resolved, 0, sizeof(resolved));
    size_t valid_count = 0u;
    /* Pass 1: Resolve numeric IPv4 endpoints immediately via inet_pton (0 ms, no DNS). */
    for (size_t i = 0u; i < path_count; ++i) {
        resolved[i].ep = paths[i];
        struct sockaddr_in num;
        memset(&num, 0, sizeof(num));
        num.sin_family = AF_INET;
        num.sin_port = htons(paths[i].port);
        if (paths[i].host[0] != '\0' && paths[i].port != 0u &&
            inet_pton(AF_INET, paths[i].host, &num.sin_addr) == 1) {
            resolved[i].addr = num;
            resolved[i].resolved = true;
            ++valid_count;
        }
    }
    /* Pass 2: Only invoke blocking getaddrinfo() when no numeric IPv4 endpoint exists.
     * Avoids 5-10s Android Bionic DNS/mDNS timeouts on .local/.ts.net names when LAN/Tailscale IPv4 is ready. */
    if (valid_count == 0u) {
        for (size_t i = 0u; i < path_count; ++i) {
            if (!resolved[i].resolved) {
                resolved[i].resolved = md_resolve_ipv4(&paths[i], &resolved[i].addr);
                if (resolved[i].resolved) {
                    ++valid_count;
                }
            }
        }
    }

    pthread_mutex_lock(&tr->mu);
    memcpy(tr->paths, resolved, path_count * sizeof(MdResolvedPath));
    tr->path_count = path_count;
    if (tr->active_path_idx >= path_count) {
        tr->active_path_idx = 0u;
    }
    pthread_mutex_unlock(&tr->mu);
    return (path_count == 0u || valid_count > 0u) ? MD_OK : MD_ERR_INVALID_ARG;
}

static MdStatus md_client_run_op(MdTransport *tr,
                                 MdClientOpKind op,
                                 const uint8_t *pair_token,
                                 bool rebind_socket) {
    if (!tr || tr->is_host || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    if (!atomic_load_explicit(&tr->running, memory_order_acquire)) {
        return MD_ERR_IO;
    }

    uint64_t probe_nonce = 0u;
    if (op == MD_OP_RESUME) {
        uint8_t nb[8];
        if (md_random_bytes(nb, sizeof(nb)) == MD_OK) {
            probe_nonce = md_get_u64_le(nb);
        }
        if (probe_nonce == 0u) {
            probe_nonce = 1u;
        }
    }

    MdSessionState st_state = (op == MD_OP_PAIR)
                                ? MD_STATE_PAIRING
                                : ((op == MD_OP_RESUME) ? MD_STATE_RESUMING : MD_STATE_HANDSHAKING);
    uint64_t trans_seq = 0u;

    pthread_mutex_lock(&tr->mu);
    if (tr->op_in_flight || tr->disconnect_in_flight || tr->pending_op != MD_OP_NONE) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    if (tr->path_count == 0u) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_INVALID_ARG;
    }

    tr->op_in_flight = true;
    tr->op_generation += 1u;
    uint32_t my_gen = tr->op_generation;
    tr->pending_op = op;
    tr->op_done = false;
    tr->op_result = MD_ERR_TIMEOUT;
    tr->op_rebind_socket = rebind_socket;
    tr->op_start_us = md_now_us();
    tr->op_last_tx_us = 0u;
    tr->op_probe_nonce = probe_nonce;
    if (op == MD_OP_RESUME) {
        tr->client_migration_gen += 1u;
        tr->op_migration_gen = tr->client_migration_gen;
    } else {
        tr->op_migration_gen = 0u;
    }
    tr->op_in_hs_phase = false;
    md_client_wipe_pending_hs_locked(tr);
    if (pair_token) {
        memcpy(tr->op_pair_token, pair_token, MD_TOKEN_LEN);
    } else {
        memset(tr->op_pair_token, 0, MD_TOKEN_LEN);
    }

    /* Publish transitional state atomically UNDER tr->mu BEFORE waking io_thread. */
    trans_seq = md_publish_state_locked(tr, st_state);
    pthread_mutex_unlock(&tr->mu);

    md_wake_io(tr);
    md_emit_state_cb(tr, st_state, trans_seq);

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 5;

    bool caller_timed_out = false;
    uint64_t disc_seq = 0u;

    pthread_mutex_lock(&tr->mu);
    while (!tr->op_done && tr->op_generation == my_gen &&
           atomic_load_explicit(&tr->running, memory_order_acquire)) {
        int rc = pthread_cond_timedwait(&tr->cond, &tr->mu, &deadline);
        if (rc == ETIMEDOUT) {
            break;
        }
    }
    MdStatus res = (tr->op_done && tr->op_generation == my_gen) ? tr->op_result : MD_ERR_TIMEOUT;
    if (!tr->op_done && tr->op_generation == my_gen) {
        caller_timed_out = true;
        md_client_invalidate_session_locked(tr, &disc_seq);
        md_client_finish_op_locked(tr, res);
    }
    tr->op_in_flight = false;
    pthread_cond_broadcast(&tr->cond);
    pthread_mutex_unlock(&tr->mu);

    if (caller_timed_out) {
        md_emit_state_cb(tr, MD_STATE_DISCONNECTED, disc_seq);
    }
    return res;
}

MdStatus md_transport_client_pair(MdTransport *tr, const uint8_t pair_token[MD_TOKEN_LEN]) {
    if (!pair_token) {
        return MD_ERR_INVALID_ARG;
    }
    return md_client_run_op(tr, MD_OP_PAIR, pair_token, false);
}

MdStatus md_transport_client_connect(MdTransport *tr) {
    return md_client_run_op(tr, MD_OP_CONNECT, NULL, false);
}

MdStatus md_transport_client_resume(MdTransport *tr, bool rebind_socket) {
    return md_client_run_op(tr, MD_OP_RESUME, NULL, rebind_socket);
}

MdStatus md_transport_client_send_ctrl(MdTransport *tr,
                                       MdCtrlKind kind,
                                       const uint8_t *payload,
                                       size_t payload_len) {
    if (!tr || tr->is_host || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    MdStreamConfig parsed_scfg;
    bool has_scfg = false;
    MdFocusWindowCmd parsed_focus;
    bool has_focus = false;
    if (kind == MD_CTRL_STREAM_CONFIG && payload) {
        has_scfg = (md_wire_decode_stream_config(payload, payload_len, &parsed_scfg) == MD_OK);
    } else if (kind == MD_CTRL_FOCUS_WINDOW && payload) {
        has_focus = (md_input_decode_focus_window(payload, payload_len, &parsed_focus) == MD_OK);
    }

    pthread_mutex_lock(&tr->mu);
    /* Reject non-stream-config controls while any connect/pair/resume/disconnect op is in flight
     * so we never return MD_OK and then silently wipe the queued control on cold fallback reset. */
    if (tr->disconnect_in_flight ||
        tr->pending_op != MD_OP_NONE ||
        tr->op_in_hs_phase) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    bool sess_valid = false;
    pthread_mutex_lock(&tr->sess_mu);
    sess_valid = tr->sess.valid;
    pthread_mutex_unlock(&tr->sess_mu);
    if (!sess_valid ||
        atomic_load_explicit(&tr->t_session_state, memory_order_acquire) !=
            (uint32_t)MD_STATE_CONNECTED) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_NOT_PAIRED;
    }
    MdStatus st = md_reliable_enqueue(&tr->reliable, kind, payload, payload_len);
    if (st == MD_OK) {
        if (has_scfg) {
            tr->stream_cfg = parsed_scfg;
        } else if (has_focus) {
            tr->stream_cfg.focus_window_id = parsed_focus.window_id;
            tr->stream_cfg.crop_to_window = parsed_focus.crop_to_window;
        }
    }
    pthread_mutex_unlock(&tr->mu);
    if (st == MD_OK) {
        md_wake_io(tr);
    }
    return st;
}

MdStatus md_transport_client_send_mouse_fast(MdTransport *tr,
                                             const uint8_t *mouse_wire,
                                             size_t len) {
    if (!tr || tr->is_host || !tr->locks_init || !mouse_wire || len == 0u || len > 32u) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&tr->mu);
    if (tr->disconnect_in_flight ||
        tr->pending_op != MD_OP_NONE ||
        tr->op_in_hs_phase) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) !=
        (uint32_t)MD_STATE_CONNECTED) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_NOT_PAIRED;
    }
    pthread_mutex_lock(&tr->sess_mu);
    bool valid = tr->sess.valid && tr->has_peer_addr;
    uint32_t seq = ++tr->fast_mouse_tx_seq;
    tr->last_fast_mouse_tx_us = md_now_us();
    pthread_mutex_unlock(&tr->sess_mu);
    pthread_mutex_unlock(&tr->mu);
    if (!valid) {
        return MD_ERR_NOT_PAIRED;
    }

    uint8_t pt[1u + 4u + 32u];
    pt[0u] = (uint8_t)MD_MSG_MOUSE_FAST;
    md_put_u32_le(pt + 1u, seq);
    memcpy(pt + 5u, mouse_wire, len);
    return md_send_encrypted_pkt(tr, MD_PKT_DATA, 0u, pt, 5u + len, NULL);
}

MdStatus md_transport_client_set_stream_config(MdTransport *tr,
                                               const MdStreamConfig *cfg) {
    if (!tr || tr->is_host || !cfg || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    if ((cfg->codec != MD_CODEC_HEVC && cfg->codec != MD_CODEC_H264) ||
        cfg->preset > MD_QUALITY_LOW_BANDWIDTH) {
        return MD_ERR_INVALID_ARG;
    }
    uint8_t wire[32];
    size_t wire_len = 0u;
    MdStatus st = md_wire_encode_stream_config(cfg, wire, sizeof(wire), &wire_len);
    if (st != MD_OK) {
        return st;
    }

    bool wake = false;
    pthread_mutex_lock(&tr->mu);
    if (tr->pending_op != MD_OP_NONE) {
        /* Handshake/resume in flight: store config and mark dirty so it flushes on completion. */
        tr->stream_cfg = *cfg;
        tr->stream_cfg_dirty = true;
        st = MD_OK;
    } else if (atomic_load_explicit(&tr->t_session_state, memory_order_acquire) ==
               (uint32_t)MD_STATE_CONNECTED) {
        /* Enqueue FIRST; update stream_cfg and clear stream_cfg_dirty ONLY if enqueue succeeds. */
        st = md_reliable_enqueue(&tr->reliable, MD_CTRL_STREAM_CONFIG, wire, wire_len);
        if (st == MD_OK) {
            tr->stream_cfg = *cfg;
            tr->stream_cfg_dirty = false;
            wake = true;
        }
    } else {
        tr->stream_cfg = *cfg;
        tr->stream_cfg_dirty = false;
        st = MD_OK;
    }
    pthread_mutex_unlock(&tr->mu);

    if (wake) {
        md_wake_io(tr);
    }
    return st;
}

MdStatus md_transport_client_request_idr(MdTransport *tr) {
    if (!tr || tr->is_host || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&tr->mu);
    if (tr->disconnect_in_flight) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    bool sess_valid = false;
    pthread_mutex_lock(&tr->sess_mu);
    sess_valid = tr->sess.valid;
    pthread_mutex_unlock(&tr->sess_mu);
    uint32_t cur_state = atomic_load_explicit(&tr->t_session_state, memory_order_acquire);
    if (!sess_valid || cur_state == (uint32_t)MD_STATE_DISCONNECTED ||
        cur_state == (uint32_t)MD_STATE_IDLE) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_NOT_PAIRED;
    }
    MdStatus st = MD_OK;
    if (tr->pending_op == MD_OP_NONE) {
        /* Explicit reliable MD_CTRL_REQUEST_IDR obeys the host RTT-aware IDR cooldown;
         * fall back to NACK hint if the reliable queue is saturated. */
        st = md_reliable_enqueue(&tr->reliable, MD_CTRL_REQUEST_IDR, NULL, 0u);
        if (st != MD_OK) {
            tr->force_idr_nack_pending = true;
        }
    } else {
        tr->force_idr_nack_pending = true;
    }
    pthread_mutex_unlock(&tr->mu);
    md_wake_io(tr);
    return st;
}

MdStatus md_transport_client_disconnect(MdTransport *tr) {
    if (!tr || tr->is_host || !tr->locks_init) {
        return MD_ERR_INVALID_ARG;
    }

    bool should_flush = false;
    bool on_io_thread = false;
    uint64_t my_gen = 0u;

    pthread_mutex_lock(&tr->mu);
    if (tr->disconnect_in_flight) {
        pthread_mutex_unlock(&tr->mu);
        return MD_ERR_BUSY;
    }
    tr->disconnect_in_flight = true;

    /* Cancel any active op immediately so disconnect owns the lifecycle slot cleanly. */
    if (tr->pending_op != MD_OP_NONE) {
        md_client_finish_op_locked(tr, MD_ERR_IO);
    }
    my_gen = atomic_load_explicit(&tr->session_gen, memory_order_acquire);
    on_io_thread = tr->io_thread_active && pthread_equal(pthread_self(), tr->io_thread);

    pthread_mutex_lock(&tr->sess_mu);
    should_flush = tr->sess.valid && tr->has_peer_addr;
    pthread_mutex_unlock(&tr->sess_mu);

    if (should_flush && !on_io_thread) {
        /* Priority out-of-band bypass preempts any saturated bulk clipboard queue. */
        tr->disconnect_bypass_pending = true;
    }
    pthread_mutex_unlock(&tr->mu);

    if (should_flush) {
        if (on_io_thread) {
            /* Called directly from io_thread: transmit inline instead of waiting on self. */
            md_client_send_disconnect_bypass(tr);
        } else if (atomic_load_explicit(&tr->running, memory_order_acquire)) {
            md_wake_io(tr);
            struct timespec dl;
            clock_gettime(CLOCK_REALTIME, &dl);
            dl.tv_nsec += 40000000L;
            if (dl.tv_nsec >= 1000000000L) {
                dl.tv_sec += 1;
                dl.tv_nsec -= 1000000000L;
            }
            pthread_mutex_lock(&tr->mu);
            while (tr->disconnect_bypass_pending &&
                   atomic_load_explicit(&tr->running, memory_order_acquire)) {
                if (pthread_cond_timedwait(&tr->cond, &tr->mu, &dl) == ETIMEDOUT) {
                    break;
                }
            }
            pthread_mutex_unlock(&tr->mu);
        }
    }

    uint64_t disc_seq = 0u;
    bool emit_disc = false;
    pthread_mutex_lock(&tr->mu);
    tr->disconnect_bypass_pending = false;
    if (atomic_load_explicit(&tr->session_gen, memory_order_acquire) == my_gen) {
        md_client_invalidate_session_locked(tr, &disc_seq);
        emit_disc = true;
    }
    tr->disconnect_in_flight = false;
    pthread_cond_broadcast(&tr->cond);
    pthread_mutex_unlock(&tr->mu);

    if (emit_disc) {
        md_emit_state_cb(tr, MD_STATE_DISCONNECTED, disc_seq);
    }
    return MD_OK;
}

uint64_t md_transport_client_get_handshake_seq(const MdTransport *tr) {
    if (!tr) {
        return 0u;
    }
    return atomic_load_explicit(&tr->handshake_seq, memory_order_acquire);
}

/* ---- Shared Stats & Teardown ---- */

void md_transport_update_host_perf(MdTransport *tr,
                                   uint32_t capture_encode_us,
                                   uint32_t fps_x10,
                                   uint32_t bitrate_kbps,
                                   uint16_t width,
                                   uint16_t height,
                                   uint32_t focused_window_id,
                                   uint32_t cropped_window_id) {
    if (!tr) {
        return;
    }
    atomic_store_explicit(&tr->t_capture_encode_us, capture_encode_us, memory_order_relaxed);
    atomic_store_explicit(&tr->t_fps_x10, fps_x10, memory_order_relaxed);
    /* Keep t_bitrate_kbps strictly as the authoritative ABR target for telemetry and pacing;
     * store host measured-window TX kbps separately so quiet frames never clobber ABR state. */
    atomic_store_explicit(&tr->t_measured_bitrate_kbps, bitrate_kbps, memory_order_relaxed);
    atomic_store_explicit(&tr->t_video_width, width, memory_order_relaxed);
    atomic_store_explicit(&tr->t_video_height, height, memory_order_relaxed);
    atomic_store_explicit(&tr->t_focused_window_id, focused_window_id, memory_order_relaxed);
    atomic_store_explicit(&tr->t_cropped_window_id, cropped_window_id, memory_order_relaxed);
}

void md_transport_update_client_decode_us(MdTransport *tr, uint32_t decode_us) {
    if (!tr) {
        return;
    }
    atomic_store_explicit(&tr->t_decode_us, decode_us, memory_order_relaxed);
}

void md_transport_get_telemetry(const MdTransport *tr, MdTelemetrySnapshot *out_snap) {
    if (!tr || !out_snap) {
        return;
    }
    memset(out_snap, 0, sizeof(*out_snap));
    out_snap->fps_x10 = atomic_load_explicit(&tr->t_fps_x10, memory_order_relaxed);
    out_snap->capture_encode_us = atomic_load_explicit(&tr->t_capture_encode_us, memory_order_relaxed);
    out_snap->decode_us = atomic_load_explicit(&tr->t_decode_us, memory_order_relaxed);
    out_snap->rtt_us = atomic_load_explicit(&tr->t_rtt_us, memory_order_relaxed);
    out_snap->reconnect_last_us = atomic_load_explicit(&tr->t_reconnect_last_us, memory_order_relaxed);
    out_snap->bitrate_kbps = atomic_load_explicit(&tr->t_bitrate_kbps, memory_order_relaxed);
    out_snap->packet_loss_permille = atomic_load_explicit(&tr->t_packet_loss_permille, memory_order_relaxed);
    out_snap->fec_recovered = atomic_load_explicit(&tr->t_fec_recovered, memory_order_relaxed);
    out_snap->frames_sent = atomic_load_explicit(&tr->t_frames_sent, memory_order_relaxed);
    out_snap->frames_received = atomic_load_explicit(&tr->t_frames_received, memory_order_relaxed);
    out_snap->frames_dropped = atomic_load_explicit(&tr->t_frames_dropped, memory_order_relaxed);
    out_snap->bytes_sent = atomic_load_explicit(&tr->t_bytes_sent, memory_order_relaxed);
    out_snap->bytes_received = atomic_load_explicit(&tr->t_bytes_received, memory_order_relaxed);
    out_snap->video_width = atomic_load_explicit(&tr->t_video_width, memory_order_relaxed);
    out_snap->video_height = atomic_load_explicit(&tr->t_video_height, memory_order_relaxed);
    out_snap->focused_window_id = atomic_load_explicit(&tr->t_focused_window_id, memory_order_relaxed);
    out_snap->cropped_window_id = atomic_load_explicit(&tr->t_cropped_window_id, memory_order_relaxed);
    out_snap->active_path = (MdPathKind)atomic_load_explicit(&tr->t_active_path, memory_order_relaxed);
    out_snap->codec = (MdVideoCodec)atomic_load_explicit(&tr->t_codec, memory_order_relaxed);
    out_snap->session_state = (MdSessionState)atomic_load_explicit(&tr->t_session_state, memory_order_acquire);
    out_snap->video_active = atomic_load_explicit(&tr->t_video_active, memory_order_relaxed);

    if (tr->locks_init) {
        pthread_mutex_t *mmu = (pthread_mutex_t *)&tr->meta_mu;
        pthread_mutex_lock(mmu);
        md_copy_cstr(out_snap->peer_ip, sizeof(out_snap->peer_ip), tr->peer_ip);
        md_copy_cstr(out_snap->peer_name, sizeof(out_snap->peer_name), tr->peer_name);
        pthread_mutex_unlock(mmu);
    }
}

void md_transport_stop(MdTransport *tr) {
    if (!tr) {
        return;
    }
    bool do_join = false;
    bool self_stop = false;
    pthread_t tid = 0;

    if (tr->locks_init) {
        pthread_mutex_lock(&tr->mu);
        tr->stopping = true;
        atomic_store_explicit(&tr->running, false, memory_order_release);
        if (tr->pending_op != MD_OP_NONE) {
            md_client_finish_op_locked(tr, MD_ERR_IO);
        }
        if (tr->thread_joinable) {
            tid = tr->io_thread;
            if (pthread_equal(pthread_self(), tid)) {
                (void)pthread_detach(tid);
                tr->thread_joinable = false;
                tr->thread_started = false;
                self_stop = true;
            } else {
                tr->thread_joinable = false;
                tr->stop_waiters += 1u;
                do_join = true;
            }
        } else if (tr->io_thread_active && pthread_equal(pthread_self(), tr->io_thread)) {
            self_stop = true;
        } else {
            tr->stop_waiters += 1u;
        }
        pthread_cond_broadcast(&tr->cond);
        pthread_cond_broadcast(&tr->state_cb_cv);
        pthread_mutex_unlock(&tr->mu);
    } else {
        atomic_store_explicit(&tr->running, false, memory_order_release);
    }
    md_wake_io(tr);

    if (do_join) {
        (void)pthread_join(tid, NULL);
    }
    if (!self_stop && tr->locks_init) {
        pthread_mutex_lock(&tr->mu);
        while (tr->io_thread_active) {
            pthread_cond_wait(&tr->cond, &tr->mu);
        }
        if (tr->stop_waiters > 0u) {
            tr->stop_waiters -= 1u;
        }
        if (tr->stop_waiters == 0u && !tr->io_thread_active) {
            tr->stopping = false;
        }
        pthread_cond_broadcast(&tr->cond);
        pthread_mutex_unlock(&tr->mu);
    }
}

void md_transport_destroy(MdTransport *tr) {
    if (!tr) {
        return;
    }
    md_transport_stop(tr);

    if (tr->locks_init) {
        pthread_rwlock_wrlock(&tr->sock_rwlock);
        if (tr->sock_fd >= 0) {
            close(tr->sock_fd);
            tr->sock_fd = -1;
        }
        pthread_rwlock_unlock(&tr->sock_rwlock);
    } else if (tr->sock_fd >= 0) {
        close(tr->sock_fd);
        tr->sock_fd = -1;
    }
    if (tr->wake_pipe[0] >= 0) {
        close(tr->wake_pipe[0]);
        tr->wake_pipe[0] = -1;
    }
    if (tr->wake_pipe[1] >= 0) {
        close(tr->wake_pipe[1]);
        tr->wake_pipe[1] = -1;
    }

    md_reliable_destroy(&tr->reliable);
    if (tr->is_host) {
        md_fec_sender_destroy(&tr->fec_sender);
    } else {
        md_video_reasm_destroy(&tr->reassembler);
    }

    md_pairing_offer_clear(&tr->pairing_offer);
    md_noise_handshake_wipe(&tr->pending_hs);
    md_crypto_session_wipe(&tr->sess);
    md_identity_wipe(&tr->local_id);
    md_secure_wipe(tr->client_static_dh, sizeof(tr->client_static_dh));
    md_secure_wipe(tr->op_pair_token, sizeof(tr->op_pair_token));

    if (tr->locks_init) {
        pthread_rwlock_destroy(&tr->sock_rwlock);
        pthread_mutex_destroy(&tr->meta_mu);
        pthread_mutex_destroy(&tr->sess_mu);
        pthread_mutex_destroy(&tr->tx_mu);
        pthread_cond_destroy(&tr->state_cb_cv);
        pthread_cond_destroy(&tr->cond);
        pthread_mutex_destroy(&tr->mu);
        pthread_mutex_destroy(&tr->video_send_mu);
        tr->locks_init = false;
    }
    free(tr);
}
