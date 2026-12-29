/*
 * Real Cross-Machine LAN E2E Screen Streaming Benchmark Client (macOS).
 *
 * Exercises the full production FastControl remote desktop stack over real LAN:
 *   1. HTTPS/HTTP Bearer-authenticated POST /api/screen/bootstrap with ephemeral X25519/Ed25519 keys
 *   2. GET /api/control-panel pre-check and GET /api/screen/windows
 *   3. Real UDP (47910) Noise IK handshake via md_transport_client_connect()
 *   4. Live HEVC / H.264 stream reception and Apple VideoToolbox hardware decode of EVERY frame
 *   5. Real input round-trip test (20x md_transport_client_send_mouse_fast -> on_cursor_pos confirmation)
 *   6. Real UDP window list + HTTP/UDP clipboard round-trip check
 *   7. Instant md_transport_client_disconnect() + /api/control-panel teardown latency poll
 *   8. Ephemeral device key revocation via POST /api/screen/devices/revoke
 *   9. Structured JSON output with exact p50/p95/min/max/n distributions
 */

#import <Foundation/Foundation.h>

#include "md_platform_internal.h"
#include "screen/md_agent.h"
#include "screen/md_crypto.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_wire.h"
#include "yyjson.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace {

struct BenchConfig {
    std::string host = "127.0.0.1";
    uint16_t http_port = 8787u;
    uint16_t udp_port_override = 0u;
    std::string token_file;
    std::string scheme = "auto"; /* auto, https, http */
    std::string codec_str = "hevc";
    MdVideoCodec codec = MD_CODEC_HEVC;
    uint16_t width = 1920u;
    uint16_t height = 1080u;
    uint16_t fps = 120u;
    uint16_t bitrate_kbps = 20000u;
    double duration_s = 10.0;
    double warmup_s = -1.0; /* auto if < 0 */
    std::string device_name = "LanBenchMac";
    MdPathKind path_kind = MD_PATH_LAN;
    std::string path_kind_str = "lan";
    std::string out_path;
    bool skip_input = false;
    bool skip_clipboard = false;
    bool skip_windows = false;
    uint32_t resume_cycles = 0u;
};

struct DistStats {
    size_t n = 0u;
    double min = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double max = 0.0;
    double mean = 0.0;
};

static DistStats compute_dist(std::vector<double> vals) {
    DistStats st;
    st.n = vals.size();
    if (vals.empty()) {
        return st;
    }
    std::sort(vals.begin(), vals.end());
    double sum = 0.0;
    for (double v : vals) {
        sum += v;
    }
    st.min = vals.front();
    st.max = vals.back();
    st.mean = sum / (double)vals.size();
    auto pct = [&](double p) -> double {
        double pos = p * (double)(vals.size() - 1u);
        size_t lo = (size_t)std::floor(pos);
        size_t hi = (size_t)std::ceil(pos);
        if (hi >= vals.size()) hi = vals.size() - 1u;
        if (lo == hi) return vals[lo];
        double frac = pos - (double)lo;
        return vals[lo] * (1.0 - frac) + vals[hi] * frac;
    };
    st.p50 = pct(0.50);
    st.p95 = pct(0.95);
    return st;
}

static void add_dist_obj(yyjson_mut_doc *doc, yyjson_mut_val *parent, const char *key, const DistStats &st) {
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "n", (uint64_t)st.n);
    yyjson_mut_obj_add_real(doc, o, "min", std::round(st.min * 1000.0) / 1000.0);
    yyjson_mut_obj_add_real(doc, o, "p50", std::round(st.p50 * 1000.0) / 1000.0);
    yyjson_mut_obj_add_real(doc, o, "p95", std::round(st.p95 * 1000.0) / 1000.0);
    yyjson_mut_obj_add_real(doc, o, "max", std::round(st.max * 1000.0) / 1000.0);
    yyjson_mut_obj_add_real(doc, o, "mean", std::round(st.mean * 1000.0) / 1000.0);
    yyjson_mut_obj_add_val(doc, parent, key, o);
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

static bool read_token_file(const std::string &path, std::string &out_token) {
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        return false;
    }
    char buf[1024];
    size_t n = std::fread(buf, 1u, sizeof(buf) - 1u, fp);
    std::fclose(fp);
    buf[n] = '\0';
    std::string raw(buf, n);
    size_t start = 0u;
    while (start < raw.size() && std::isspace((unsigned char)raw[start])) {
        start++;
    }
    size_t end = raw.size();
    while (end > start && std::isspace((unsigned char)raw[end - 1u])) {
        end--;
    }
    out_token = raw.substr(start, end - start);
    return !out_token.empty();
}

/* ---- Minimal Keep-Alive HTTP/1.1 + OpenSSL Client ---- */

struct HttpResult {
    bool ok = false;
    int status = 0;
    double elapsed_ms = 0.0;
    std::string body;
    std::string error;
};

class HttpClient {
public:
    HttpClient(std::string host, uint16_t port, bool use_tls, std::string bearer_token)
        : host_(std::move(host)),
          port_(port),
          use_tls_(use_tls),
          token_(std::move(bearer_token)) {
        if (use_tls_) {
            ctx_ = SSL_CTX_new(TLS_client_method());
            if (ctx_) {
                SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, NULL);
            }
        }
    }

    ~HttpClient() {
        close_conn();
        if (ctx_) {
            SSL_CTX_free(ctx_);
            ctx_ = NULL;
        }
    }

    bool is_tls() const { return use_tls_; }

    void set_tls(bool use_tls) {
        if (use_tls_ == use_tls) return;
        close_conn();
        use_tls_ = use_tls;
        if (use_tls_ && !ctx_) {
            ctx_ = SSL_CTX_new(TLS_client_method());
            if (ctx_) {
                SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, NULL);
            }
        }
    }

    HttpResult request(const std::string &method,
                       const std::string &path,
                       const std::string &content_type,
                       const std::string &req_body,
                       bool keep_alive = true) {
        uint64_t t0 = md_now_us();
        HttpResult res = request_once(method, path, content_type, req_body, keep_alive);
        if (!res.ok && reused_conn_) {
            close_conn();
            res = request_once(method, path, content_type, req_body, keep_alive);
        }
        res.elapsed_ms = (double)(md_now_us() - t0) / 1000.0;
        return res;
    }

private:
    std::string host_;
    uint16_t port_;
    bool use_tls_;
    std::string token_;
    SSL_CTX *ctx_ = NULL;
    SSL *ssl_ = NULL;
    int fd_ = -1;
    bool reused_conn_ = false;
    std::string rx_buf_;

    void close_conn() {
        if (ssl_) {
            SSL_shutdown(ssl_);
            SSL_free(ssl_);
            ssl_ = NULL;
        }
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
        rx_buf_.clear();
        reused_conn_ = false;
    }

    bool ensure_connected(std::string &err_out) {
        if (fd_ >= 0) {
            reused_conn_ = true;
            return true;
        }
        reused_conn_ = false;
        rx_buf_.clear();

        struct addrinfo hints;
        std::memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;

        char port_str[16];
        std::snprintf(port_str, sizeof(port_str), "%u", (unsigned)port_);
        struct addrinfo *ai = NULL;
        int gai = getaddrinfo(host_.c_str(), port_str, &hints, &ai);
        if (gai != 0 || !ai) {
            err_out = "getaddrinfo failed";
            return false;
        }

        int sock = -1;
        for (struct addrinfo *p = ai; p != NULL; p = p->ai_next) {
            sock = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (sock < 0) continue;

            int one = 1;
            (void)setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
            (void)setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            struct timeval tv;
            tv.tv_sec = 5;
            tv.tv_usec = 0;
            (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

            if (connect(sock, p->ai_addr, p->ai_addrlen) == 0) {
                break;
            }
            close(sock);
            sock = -1;
        }
        freeaddrinfo(ai);

        if (sock < 0) {
            err_out = "tcp connect failed";
            return false;
        }
        fd_ = sock;

        if (use_tls_) {
            if (!ctx_) {
                err_out = "ssl ctx missing";
                close_conn();
                return false;
            }
            ssl_ = SSL_new(ctx_);
            if (!ssl_) {
                err_out = "SSL_new failed";
                close_conn();
                return false;
            }
            SSL_set_fd(ssl_, fd_);
            if (SSL_connect(ssl_) != 1) {
                err_out = "SSL_connect failed";
                close_conn();
                return false;
            }
        }
        return true;
    }

    bool write_all(const char *data, size_t len) {
        size_t sent = 0u;
        while (sent < len) {
            ssize_t n = 0;
            if (use_tls_) {
                n = SSL_write(ssl_, data + sent, (int)(len - sent));
            } else {
                n = send(fd_, data + sent, len - sent, 0);
            }
            if (n <= 0) {
                if (!use_tls_ && errno == EINTR) continue;
                return false;
            }
            sent += (size_t)n;
        }
        return true;
    }

    ssize_t read_more() {
        char tmp[16384];
        ssize_t n = 0;
        if (use_tls_) {
            n = SSL_read(ssl_, tmp, (int)sizeof(tmp));
        } else {
            do {
                n = recv(fd_, tmp, sizeof(tmp), 0);
            } while (n < 0 && errno == EINTR);
        }
        if (n > 0) {
            rx_buf_.append(tmp, (size_t)n);
        }
        return n;
    }

    HttpResult request_once(const std::string &method,
                            const std::string &path,
                            const std::string &content_type,
                            const std::string &req_body,
                            bool keep_alive) {
        HttpResult res;
        if (!ensure_connected(res.error)) {
            return res;
        }

        std::string req;
        req.reserve(512u + req_body.size());
        req += method + " " + path + " HTTP/1.1\r\n";
        req += "Host: " + host_ + ":" + std::to_string(port_) + "\r\n";
        if (!token_.empty()) {
            req += "Authorization: Bearer " + token_ + "\r\n";
        }
        if (!content_type.empty()) {
            req += "Content-Type: " + content_type + "\r\n";
        }
        req += "Content-Length: " + std::to_string(req_body.size()) + "\r\n";
        req += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
        req += "\r\n";
        req += req_body;

        if (!write_all(req.data(), req.size())) {
            res.error = "write failed";
            close_conn();
            return res;
        }

        size_t hdr_end = std::string::npos;
        while ((hdr_end = rx_buf_.find("\r\n\r\n")) == std::string::npos) {
            if (rx_buf_.size() > 256u * 1024u) {
                res.error = "response header too large";
                close_conn();
                return res;
            }
            if (read_more() <= 0) {
                res.error = "eof reading headers";
                close_conn();
                return res;
            }
        }

        std::string hdrs = rx_buf_.substr(0u, hdr_end);
        rx_buf_.erase(0u, hdr_end + 4u);

        size_t sp1 = hdrs.find(' ');
        if (sp1 == std::string::npos) {
            res.error = "malformed status line";
            close_conn();
            return res;
        }
        res.status = std::atoi(hdrs.c_str() + sp1 + 1u);

        bool chunked = false;
        bool has_cl = false;
        size_t content_len = 0u;
        bool server_close = !keep_alive;

        size_t pos = hdrs.find("\r\n");
        while (pos != std::string::npos) {
            size_t line_start = pos + 2u;
            size_t next = hdrs.find("\r\n", line_start);
            std::string line = (next == std::string::npos)
                                   ? hdrs.substr(line_start)
                                   : hdrs.substr(line_start, next - line_start);
            size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string k = line.substr(0u, colon);
                std::string v = line.substr(colon + 1u);
                for (char &c : k) c = (char)std::tolower((unsigned char)c);
                size_t vs = 0u;
                while (vs < v.size() && (v[vs] == ' ' || v[vs] == '\t')) vs++;
                v = v.substr(vs);
                std::string vl = v;
                for (char &c : vl) c = (char)std::tolower((unsigned char)c);

                if (k == "content-length") {
                    has_cl = true;
                    content_len = (size_t)std::strtoull(v.c_str(), NULL, 10);
                } else if (k == "transfer-encoding" && vl.find("chunked") != std::string::npos) {
                    chunked = true;
                } else if (k == "connection" && vl.find("close") != std::string::npos) {
                    server_close = true;
                }
            }
            pos = next;
        }

        if (res.status == 204 || res.status == 304) {
            has_cl = true;
            content_len = 0u;
        }

        if (chunked) {
            std::string decoded;
            for (;;) {
                size_t crlf = std::string::npos;
                while ((crlf = rx_buf_.find("\r\n")) == std::string::npos) {
                    if (read_more() <= 0) {
                        res.error = "eof in chunk size";
                        close_conn();
                        return res;
                    }
                }
                std::string sz_line = rx_buf_.substr(0u, crlf);
                rx_buf_.erase(0u, crlf + 2u);
                size_t chunk_sz = (size_t)std::strtoull(sz_line.c_str(), NULL, 16);
                if (chunk_sz == 0u) {
                    while (rx_buf_.size() < 2u) {
                        if (read_more() <= 0) break;
                    }
                    if (rx_buf_.size() >= 2u && rx_buf_[0] == '\r' && rx_buf_[1] == '\n') {
                        rx_buf_.erase(0u, 2u);
                    }
                    break;
                }
                while (rx_buf_.size() < chunk_sz + 2u) {
                    if (read_more() <= 0) {
                        res.error = "eof in chunk body";
                        close_conn();
                        return res;
                    }
                }
                decoded.append(rx_buf_.data(), chunk_sz);
                rx_buf_.erase(0u, chunk_sz + 2u);
            }
            res.body = std::move(decoded);
        } else if (has_cl) {
            while (rx_buf_.size() < content_len) {
                if (read_more() <= 0) {
                    res.error = "eof reading body";
                    close_conn();
                    return res;
                }
            }
            res.body.assign(rx_buf_.data(), content_len);
            rx_buf_.erase(0u, content_len);
        } else {
            while (read_more() > 0) {
            }
            res.body = std::move(rx_buf_);
            rx_buf_.clear();
            server_close = true;
        }

        if (server_close) {
            close_conn();
        }
        res.ok = true;
        return res;
    }
};

/* ---- Asynchronous VideoToolbox Hardware Decode Worker ---- */

struct QueuedFrame {
    std::vector<uint8_t> data;
    uint32_t frame_id = 0u;
    uint64_t pts_us = 0u;
    uint64_t rx_us = 0u;
    MdVideoCodec codec = MD_CODEC_HEVC;
    uint16_t width = 0u;
    uint16_t height = 0u;
    uint8_t flags = 0u;
    bool is_resume = false;
};

struct ResumeCycleResult {
    bool ok = false;
    int status = 0;
    double reconnect_ms = 0.0;
    double first_frame_ms = -1.0;
    double first_keyframe_ms = -1.0;
    uint64_t post_frames = 0u;
};

struct BenchState {
    MdTransport *tr = NULL;
    MdHardwareDecoder *decoder = NULL;

    uint64_t connect_start_us = 0u;
    uint64_t connect_done_us = 0u;
    uint64_t steady_start_us = 0u;
    std::atomic<bool> video_window_active{false};
    std::atomic<bool> resume_window_active{false};

    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t dec_cond = PTHREAD_COND_INITIALIZER;
    pthread_cond_t resume_cond = PTHREAD_COND_INITIALIZER;
    std::deque<QueuedFrame> decode_queue;
    bool dec_stop = false;

    /* Seamless resume probe tracking (updated under mu in on_video_frame) */
    uint64_t resume_gate_us = 0u;
    uint64_t resume_first_frame_us = 0u;
    uint64_t resume_first_kf_us = 0u;
    uint64_t resume_rx_frames = 0u;
    uint64_t resume_pre_idr_skipped = 0u;
    bool resume_awaiting_idr = false;
    uint64_t resume_decoded_frames = 0u;
    uint64_t resume_decode_errors = 0u;

    /* Frame receive metrics (updated under mu in on_video_frame) */
    uint64_t first_frame_us = 0u;
    uint64_t total_frames = 0u;
    uint64_t steady_frames = 0u;
    uint64_t keyframes = 0u;
    uint64_t gaps = 0u;
    uint64_t total_video_bytes = 0u;
    uint64_t steady_video_bytes = 0u;
    uint64_t steady_first_frame_us = 0u;
    uint64_t steady_last_frame_us = 0u;
    uint32_t last_frame_id = 0u;
    bool has_last_frame_id = false;
    uint64_t decoder_queue_drops = 0u;
    std::vector<double> steady_interval_ms_samples;

    /* Hardware decode metrics (updated by decoder thread, joined before readout) */
    uint64_t decoded_frames = 0u;
    uint64_t decode_errors = 0u;
    bool decoder_hw_accel = false;
    uint32_t decoded_width = 0u;
    uint32_t decoded_height = 0u;
    std::vector<double> decode_ms_samples;

    /* Cursor tracking (updated under cursor_mu in on_cursor_pos) */
    pthread_mutex_t cursor_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cursor_cond = PTHREAD_COND_INITIALIZER;
    uint64_t cursor_updates = 0u;
    uint16_t cursor_nx = 0u;
    uint16_t cursor_ny = 0u;
    uint16_t cursor_disp_w = 0u;
    uint16_t cursor_disp_h = 0u;
    uint64_t last_cursor_us = 0u;

    /* Control channel responses (updated under ctrl_mu in on_ctrl_msg) */
    pthread_mutex_t ctrl_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t ctrl_cond = PTHREAD_COND_INITIALIZER;
    bool udp_windows_received = false;
    uint16_t udp_windows_count = 0u;
    uint64_t udp_windows_rx_us = 0u;
    uint32_t clipboard_rx_count = 0u;
    std::string clipboard_last_rx;
};

static void *decoder_thread_main(void *arg) {
    BenchState *st = (BenchState *)arg;
    uint32_t logged_errs = 0u;
    for (;;) {
        QueuedFrame qf;
        pthread_mutex_lock(&st->mu);
        while (st->decode_queue.empty() && !st->dec_stop) {
            pthread_cond_wait(&st->dec_cond, &st->mu);
        }
        if (st->decode_queue.empty() && st->dec_stop) {
            pthread_mutex_unlock(&st->mu);
            break;
        }
        qf = std::move(st->decode_queue.front());
        st->decode_queue.pop_front();
        pthread_mutex_unlock(&st->mu);

        MdDecodedFrameInfo info;
        std::memset(&info, 0, sizeof(info));
        MdStatus dst = md_hw_decoder_decode_annexb(st->decoder, qf.data.data(), qf.data.size(), &info);
        if (dst == MD_OK && info.decoded && info.width > 0u && info.height > 0u) {
            if (qf.is_resume) {
                st->resume_decoded_frames++;
            } else {
                st->decoded_frames++;
                st->decoded_width = info.width;
                st->decoded_height = info.height;
                if (info.hardware_accelerated) {
                    st->decoder_hw_accel = true;
                }
                st->decode_ms_samples.push_back((double)info.decode_us / 1000.0);
            }
            if (st->tr) {
                md_transport_update_client_decode_us(st->tr, info.decode_us);
            }
        } else {
            if (qf.is_resume) {
                st->resume_decode_errors++;
            } else {
                st->decode_errors++;
            }
            if (logged_errs < 5u) {
                logged_errs++;
                std::fprintf(stderr,
                             "[lan_e2e_bench] decode error #%u (resume=%d) frame_id=%u flags=0x%02x len=%zu status=%s\n",
                             logged_errs,
                             (int)qf.is_resume,
                             qf.frame_id,
                             (unsigned)qf.flags,
                             qf.data.size(),
                             md_status_str(dst));
            }
        }
    }
    return NULL;
}

static void on_video_frame_cb(void *user_ctx,
                              const uint8_t *frame_data,
                              size_t frame_len,
                              uint32_t frame_id,
                              uint64_t pts_us,
                              MdVideoCodec codec,
                              uint16_t width,
                              uint16_t height,
                              uint8_t flags) {
    BenchState *st = (BenchState *)user_ctx;
    if (!st || !frame_data || frame_len == 0u) {
        return;
    }
    uint64_t now_us = md_now_us();

    pthread_mutex_lock(&st->mu);
    if (st->first_frame_us == 0u) {
        st->first_frame_us = now_us;
    }
    if (st->video_window_active.load(std::memory_order_acquire)) {
        st->total_frames++;
        st->total_video_bytes += frame_len;
        if ((flags & MD_VIDEO_FLAG_KEYFRAME) != 0u) {
            st->keyframes++;
        }
        if (st->has_last_frame_id && frame_id > st->last_frame_id + 1u) {
            st->gaps += (uint64_t)(frame_id - st->last_frame_id - 1u);
        }
        st->last_frame_id = frame_id;
        st->has_last_frame_id = true;

        if (st->steady_start_us > 0u && now_us >= st->steady_start_us) {
            if (st->steady_last_frame_us > 0u && now_us >= st->steady_last_frame_us) {
                st->steady_interval_ms_samples.push_back((double)(now_us - st->steady_last_frame_us) / 1000.0);
            }
            st->steady_frames++;
            st->steady_video_bytes += frame_len;
            if (st->steady_first_frame_us == 0u) {
                st->steady_first_frame_us = now_us;
            }
            st->steady_last_frame_us = now_us;
        }

        if (st->decode_queue.size() < 256u) {
            QueuedFrame qf;
            qf.data.assign(frame_data, frame_data + frame_len);
            qf.frame_id = frame_id;
            qf.pts_us = pts_us;
            qf.rx_us = now_us;
            qf.codec = codec;
            qf.width = width;
            qf.height = height;
            qf.flags = flags;
            st->decode_queue.push_back(std::move(qf));
            pthread_cond_signal(&st->dec_cond);
        } else {
            st->decoder_queue_drops++;
        }
    } else if (st->resume_window_active.load(std::memory_order_acquire) &&
               st->resume_gate_us > 0u && now_us >= st->resume_gate_us) {
        bool is_kf = ((flags & MD_VIDEO_FLAG_KEYFRAME) != 0u);
        if (st->resume_first_frame_us == 0u) {
            st->resume_first_frame_us = now_us;
        }
        if (is_kf) {
            if (st->resume_first_kf_us == 0u) {
                st->resume_first_kf_us = now_us;
            }
            st->resume_awaiting_idr = false;
        }
        if (st->resume_awaiting_idr) {
            st->resume_pre_idr_skipped++;
        } else {
            st->resume_rx_frames++;
            pthread_cond_broadcast(&st->resume_cond);

            if (st->decode_queue.size() < 256u) {
                QueuedFrame qf;
                qf.data.assign(frame_data, frame_data + frame_len);
                qf.frame_id = frame_id;
                qf.pts_us = pts_us;
                qf.rx_us = now_us;
                qf.codec = codec;
                qf.width = width;
                qf.height = height;
                qf.flags = flags;
                qf.is_resume = true;
                st->decode_queue.push_back(std::move(qf));
                pthread_cond_signal(&st->dec_cond);
            }
        }
    }
    pthread_mutex_unlock(&st->mu);
}

static void on_cursor_pos_cb(void *user_ctx,
                             uint16_t norm_x,
                             uint16_t norm_y,
                             uint16_t disp_w,
                             uint16_t disp_h) {
    BenchState *st = (BenchState *)user_ctx;
    if (!st) return;
    uint64_t now_us = md_now_us();
    pthread_mutex_lock(&st->cursor_mu);
    st->cursor_nx = norm_x;
    st->cursor_ny = norm_y;
    if (disp_w > 0u) st->cursor_disp_w = disp_w;
    if (disp_h > 0u) st->cursor_disp_h = disp_h;
    st->cursor_updates++;
    st->last_cursor_us = now_us;
    pthread_cond_broadcast(&st->cursor_cond);
    pthread_mutex_unlock(&st->cursor_mu);
}

static void on_ctrl_msg_cb(void *user_ctx,
                           MdCtrlKind kind,
                           const uint8_t *payload,
                           size_t payload_len) {
    BenchState *st = (BenchState *)user_ctx;
    if (!st) return;
    uint64_t now_us = md_now_us();
    if (kind == MD_CTRL_WINDOW_LIST_RESP && payload && payload_len > 0u) {
        MdWindowList *wlist = (MdWindowList *)std::calloc(1u, sizeof(MdWindowList));
        if (wlist) {
            if (md_agent_decode_window_list(payload, payload_len, wlist) == MD_OK) {
                pthread_mutex_lock(&st->ctrl_mu);
                st->udp_windows_received = true;
                st->udp_windows_count = wlist->count;
                st->udp_windows_rx_us = now_us;
                pthread_cond_broadcast(&st->ctrl_cond);
                pthread_mutex_unlock(&st->ctrl_mu);
            }
            std::free(wlist);
        }
    } else if (kind == MD_CTRL_CLIPBOARD_TEXT && payload && payload_len > 0u) {
        pthread_mutex_lock(&st->ctrl_mu);
        st->clipboard_rx_count++;
        st->clipboard_last_rx.assign((const char *)payload, payload_len);
        pthread_cond_broadcast(&st->ctrl_cond);
        pthread_mutex_unlock(&st->ctrl_mu);
    }
}

static void print_usage(const char *prog) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  --host <ip>            Target host IP (default 127.0.0.1)\n"
                 "  --http-port <port>     Relay HTTP/HTTPS port (default 8787)\n"
                 "  --udp-port <port>      Override UDP screen port (default from bootstrap)\n"
                 "  --token-file <path>    File containing auth token\n"
                 "  --tls | --no-tls       Force HTTPS or HTTP (default auto: try HTTPS then HTTP)\n"
                 "  --codec hevc|h264      Video codec (default hevc)\n"
                 "  --width <px>           Target width (default 1920)\n"
                 "  --height <px>          Target height (default 1080)\n"
                 "  --fps <fps>            Target FPS (default 120)\n"
                 "  --bitrate <kbps>       Target max bitrate kbps (default 20000)\n"
                 "  --duration <sec>       Stream benchmark duration seconds (default 10)\n"
                 "  --warmup <sec>         Warmup seconds excluded from steady-state (default auto)\n"
                 "  --device-name <name>   Ephemeral device name (default LanBenchMac)\n"
                 "  --path-kind lan|tailscale|direct (default lan)\n"
                 "  --skip-input           Skip 20x mouse input round-trip test\n"
                 "  --skip-clipboard       Skip clipboard round-trip check\n"
                 "  --skip-windows         Skip window list checks\n"
                 "  --resume-cycles <N>    Run N mid-stream md_transport_client_resume(true) checks\n"
                 "  --out <path>           Write JSON report to path\n",
                 prog);
}

static bool parse_args(int argc, char **argv, BenchConfig &cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_val = [&](const char *flag) -> const char * {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %s\n", flag);
                return NULL;
            }
            return argv[++i];
        };
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            std::exit(0);
        } else if (arg == "--host") {
            const char *v = need_val("--host");
            if (!v) return false;
            cfg.host = v;
        } else if (arg == "--http-port") {
            const char *v = need_val("--http-port");
            if (!v) return false;
            cfg.http_port = (uint16_t)std::strtoul(v, NULL, 10);
        } else if (arg == "--udp-port") {
            const char *v = need_val("--udp-port");
            if (!v) return false;
            cfg.udp_port_override = (uint16_t)std::strtoul(v, NULL, 10);
        } else if (arg == "--token-file") {
            const char *v = need_val("--token-file");
            if (!v) return false;
            cfg.token_file = v;
        } else if (arg == "--tls") {
            cfg.scheme = "https";
        } else if (arg == "--no-tls") {
            cfg.scheme = "http";
        } else if (arg == "--codec") {
            const char *v = need_val("--codec");
            if (!v) return false;
            cfg.codec_str = v;
            if (cfg.codec_str == "hevc" || cfg.codec_str == "h265") {
                cfg.codec_str = "hevc";
                cfg.codec = MD_CODEC_HEVC;
            } else if (cfg.codec_str == "h264" || cfg.codec_str == "avc") {
                cfg.codec_str = "h264";
                cfg.codec = MD_CODEC_H264;
            } else {
                std::fprintf(stderr, "Unsupported codec: %s\n", v);
                return false;
            }
        } else if (arg == "--width") {
            const char *v = need_val("--width");
            if (!v) return false;
            cfg.width = (uint16_t)std::strtoul(v, NULL, 10);
        } else if (arg == "--height") {
            const char *v = need_val("--height");
            if (!v) return false;
            cfg.height = (uint16_t)std::strtoul(v, NULL, 10);
        } else if (arg == "--fps") {
            const char *v = need_val("--fps");
            if (!v) return false;
            cfg.fps = (uint16_t)std::strtoul(v, NULL, 10);
        } else if (arg == "--bitrate") {
            const char *v = need_val("--bitrate");
            if (!v) return false;
            unsigned long br = std::strtoul(v, NULL, 10);
            if (br > 65000ul) br = 65000ul;
            cfg.bitrate_kbps = (uint16_t)br;
        } else if (arg == "--duration") {
            const char *v = need_val("--duration");
            if (!v) return false;
            cfg.duration_s = std::strtod(v, NULL);
        } else if (arg == "--warmup") {
            const char *v = need_val("--warmup");
            if (!v) return false;
            cfg.warmup_s = std::strtod(v, NULL);
        } else if (arg == "--device-name") {
            const char *v = need_val("--device-name");
            if (!v) return false;
            cfg.device_name = v;
        } else if (arg == "--path-kind") {
            const char *v = need_val("--path-kind");
            if (!v) return false;
            cfg.path_kind_str = v;
            if (cfg.path_kind_str == "lan") cfg.path_kind = MD_PATH_LAN;
            else if (cfg.path_kind_str == "tailscale") cfg.path_kind = MD_PATH_TAILSCALE;
            else if (cfg.path_kind_str == "direct") cfg.path_kind = MD_PATH_DIRECT;
            else {
                std::fprintf(stderr, "Unsupported path-kind: %s\n", v);
                return false;
            }
        } else if (arg == "--skip-input") {
            cfg.skip_input = true;
        } else if (arg == "--skip-clipboard") {
            cfg.skip_clipboard = true;
        } else if (arg == "--skip-windows") {
            cfg.skip_windows = true;
        } else if (arg == "--resume-cycles") {
            const char *v = need_val("--resume-cycles");
            if (!v) return false;
            cfg.resume_cycles = (uint32_t)std::strtoul(v, NULL, 10);
        } else if (arg == "--out") {
            const char *v = need_val("--out");
            if (!v) return false;
            cfg.out_path = v;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", arg.c_str());
            return false;
        }
    }
    if (cfg.duration_s < 0.5) cfg.duration_s = 0.5;
    if (cfg.warmup_s < 0.0) {
        cfg.warmup_s = (cfg.duration_s >= 4.0) ? 1.0 : (cfg.duration_s * 0.25);
    }
    if (cfg.warmup_s >= cfg.duration_s) {
        cfg.warmup_s = 0.0;
    }
    return true;
}

struct ControlPanelSample {
    bool ok = false;
    bool streaming = false;
    bool metrics_null = true;
    double fps = 0.0;
    double rtt_ms = 0.0;
    double capture_encode_ms = 0.0;
    uint32_t bitrate_kbps = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    std::string codec;
    std::string path;
    std::string platform;
    bool cap_screen = false;
    bool cap_clipboard = false;
};

static ControlPanelSample parse_control_panel(const std::string &body) {
    ControlPanelSample s;
    yyjson_doc *doc = yyjson_read(body.data(), body.size(), 0);
    if (!doc) return s;
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return s;
    }
    s.ok = true;
    yyjson_val *plat = yyjson_obj_get(root, "platform");
    if (plat && yyjson_is_str(plat)) s.platform = yyjson_get_str(plat);
    yyjson_val *caps = yyjson_obj_get(root, "capabilities");
    if (caps && yyjson_is_obj(caps)) {
        yyjson_val *cs = yyjson_obj_get(caps, "screen");
        yyjson_val *cc = yyjson_obj_get(caps, "clipboard");
        if (cs && yyjson_is_bool(cs)) s.cap_screen = yyjson_get_bool(cs);
        if (cc && yyjson_is_bool(cc)) s.cap_clipboard = yyjson_get_bool(cc);
    }
    yyjson_val *scr = yyjson_obj_get(root, "screen");
    if (scr && yyjson_is_obj(scr)) {
        yyjson_val *st = yyjson_obj_get(scr, "streaming");
        if (st && yyjson_is_bool(st)) s.streaming = yyjson_get_bool(st);
        yyjson_val *met = yyjson_obj_get(scr, "metrics");
        if (met && yyjson_is_obj(met)) {
            s.metrics_null = false;
            auto get_num = [](yyjson_val *v) -> double {
                if (!v) return 0.0;
                if (yyjson_is_real(v)) return yyjson_get_real(v);
                if (yyjson_is_sint(v)) return (double)yyjson_get_sint(v);
                if (yyjson_is_uint(v)) return (double)yyjson_get_uint(v);
                return 0.0;
            };
            s.fps = get_num(yyjson_obj_get(met, "fps"));
            s.rtt_ms = get_num(yyjson_obj_get(met, "rttMs"));
            s.capture_encode_ms = get_num(yyjson_obj_get(met, "captureEncodeMs"));
            s.bitrate_kbps = (uint32_t)get_num(yyjson_obj_get(met, "bitrateKbps"));
            s.width = (uint32_t)get_num(yyjson_obj_get(met, "width"));
            s.height = (uint32_t)get_num(yyjson_obj_get(met, "height"));
            yyjson_val *vc = yyjson_obj_get(met, "codec");
            yyjson_val *vp = yyjson_obj_get(met, "path");
            if (vc && yyjson_is_str(vc)) s.codec = yyjson_get_str(vc);
            if (vp && yyjson_is_str(vp)) s.path = yyjson_get_str(vp);
        } else {
            s.metrics_null = (met == NULL || yyjson_is_null(met));
        }
    }
    yyjson_doc_free(doc);
    return s;
}

} /* namespace */

int main(int argc, char **argv) {
    @autoreleasepool {
        std::signal(SIGPIPE, SIG_IGN);
        BenchConfig cfg;
        if (!parse_args(argc, argv, cfg)) {
            print_usage(argv[0]);
            return 2;
        }

        std::string token;
        if (!cfg.token_file.empty()) {
            if (!read_token_file(cfg.token_file, token)) {
                std::fprintf(stderr, "Failed to read token file: %s\n", cfg.token_file.c_str());
                return 2;
            }
        }

        bool start_tls = (cfg.scheme != "http");
        HttpClient http(cfg.host, cfg.http_port, start_tls, token);

        /* 1. Generate ephemeral X25519 + Ed25519 client identity */
        MdIdentity client_id;
        std::memset(&client_id, 0, sizeof(client_id));
        if (md_identity_generate(&client_id) != MD_OK) {
            std::fprintf(stderr, "md_identity_generate failed\n");
            return 1;
        }
        char cx_b64[64] = {0};
        char ce_b64[64] = {0};
        if (md_b64url_encode(client_id.x25519_pk, MD_KEY_LEN, cx_b64, sizeof(cx_b64)) != MD_OK ||
            md_b64url_encode(client_id.ed25519_pk, MD_ED25519_PK_LEN, ce_b64, sizeof(ce_b64)) != MD_OK) {
            md_identity_wipe(&client_id);
            std::fprintf(stderr, "base64url encode failed\n");
            return 1;
        }

        /* Build bootstrap JSON body */
        std::string bs_req_body;
        {
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "clientX25519Pk", cx_b64);
            yyjson_mut_obj_add_str(doc, root, "clientEd25519Pk", ce_b64);
            yyjson_mut_obj_add_str(doc, root, "deviceName", cfg.device_name.c_str());
            size_t len = 0u;
            char *s = yyjson_mut_write(doc, 0, &len);
            if (s) {
                bs_req_body.assign(s, len);
                std::free(s);
            }
            yyjson_mut_doc_free(doc);
        }

        HttpResult bs_res = http.request("POST", "/api/screen/bootstrap", "application/json", bs_req_body);
        if (!bs_res.ok && cfg.scheme == "auto" && http.is_tls()) {
            http.set_tls(false);
            bs_res = http.request("POST", "/api/screen/bootstrap", "application/json", bs_req_body);
        }
        std::string active_scheme = http.is_tls() ? "https" : "http";

        if (!bs_res.ok || bs_res.status != 200) {
            std::fprintf(stderr,
                         "POST /api/screen/bootstrap failed (scheme=%s ok=%d status=%d err=%s body=%s)\n",
                         active_scheme.c_str(),
                         (int)bs_res.ok,
                         bs_res.status,
                         bs_res.error.c_str(),
                         bs_res.body.substr(0u, 200u).c_str());
            md_identity_wipe(&client_id);
            return 1;
        }

        bool bs_available = false;
        bool bs_registered = false;
        uint16_t udp_port = 47910u;
        std::string host_x_b64;
        std::string host_name;
        uint32_t display_w = 0u;
        uint32_t display_h = 0u;
        uint32_t max_fps = 0u;
        uint64_t seq_floor = 0u;
        bool perm_sr = false;
        bool perm_ax = false;

        {
            yyjson_doc *doc = yyjson_read(bs_res.body.data(), bs_res.body.size(), 0);
            if (!doc) {
                std::fprintf(stderr, "Invalid bootstrap JSON response\n");
                md_identity_wipe(&client_id);
                return 1;
            }
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *v = NULL;
            if ((v = yyjson_obj_get(root, "available")) && yyjson_is_bool(v)) bs_available = yyjson_get_bool(v);
            if ((v = yyjson_obj_get(root, "registered")) && yyjson_is_bool(v)) bs_registered = yyjson_get_bool(v);
            if ((v = yyjson_obj_get(root, "udpPort")) && yyjson_is_uint(v)) udp_port = (uint16_t)yyjson_get_uint(v);
            if ((v = yyjson_obj_get(root, "hostX25519Pk")) && yyjson_is_str(v)) host_x_b64 = yyjson_get_str(v);
            if ((v = yyjson_obj_get(root, "hostName")) && yyjson_is_str(v)) host_name = yyjson_get_str(v);
            if ((v = yyjson_obj_get(root, "displayWidth")) && yyjson_is_uint(v)) display_w = (uint32_t)yyjson_get_uint(v);
            if ((v = yyjson_obj_get(root, "displayHeight")) && yyjson_is_uint(v)) display_h = (uint32_t)yyjson_get_uint(v);
            if ((v = yyjson_obj_get(root, "maxFps")) && yyjson_is_uint(v)) max_fps = (uint32_t)yyjson_get_uint(v);
            if ((v = yyjson_obj_get(root, "handshakeSeqFloor")) && yyjson_is_uint(v)) seq_floor = yyjson_get_uint(v);
            yyjson_val *perms = yyjson_obj_get(root, "permissions");
            if (perms && yyjson_is_obj(perms)) {
                if ((v = yyjson_obj_get(perms, "screenRecording")) && yyjson_is_bool(v)) perm_sr = yyjson_get_bool(v);
                if ((v = yyjson_obj_get(perms, "accessibility")) && yyjson_is_bool(v)) perm_ax = yyjson_get_bool(v);
            }
            yyjson_doc_free(doc);
        }

        if (cfg.udp_port_override > 0u) {
            udp_port = cfg.udp_port_override;
        }

        auto revoke_ephemeral = [&](bool &revoke_ok, int &revoke_status, double &revoke_ms) {
            std::string rv_body;
            yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
            yyjson_mut_val *root = yyjson_mut_obj(doc);
            yyjson_mut_doc_set_root(doc, root);
            yyjson_mut_obj_add_str(doc, root, "clientX25519Pk", cx_b64);
            size_t len = 0u;
            char *s = yyjson_mut_write(doc, 0, &len);
            if (s) {
                rv_body.assign(s, len);
                std::free(s);
            }
            yyjson_mut_doc_free(doc);

            HttpResult rv = http.request("POST", "/api/screen/devices/revoke", "application/json", rv_body);
            revoke_status = rv.status;
            revoke_ms = rv.elapsed_ms;
            revoke_ok = (rv.ok && rv.status == 200);
        };

        uint8_t host_x25519_pk[MD_KEY_LEN];
        size_t decoded_pk_len = 0u;
        if (!bs_available || !bs_registered ||
            md_b64url_decode(host_x_b64.c_str(), host_x25519_pk, sizeof(host_x25519_pk), &decoded_pk_len) != MD_OK ||
            decoded_pk_len != MD_KEY_LEN) {
            std::fprintf(stderr, "Bootstrap did not return valid host X25519 key (available=%d reg=%d)\n",
                         (int)bs_available, (int)bs_registered);
            bool rok = false;
            int rstatus = 0;
            double rms = 0.0;
            revoke_ephemeral(rok, rstatus, rms);
            md_identity_wipe(&client_id);
            return 1;
        }

        /* 2. Pre-connect GET /api/control-panel */
        HttpResult cp_pre_res = http.request("GET", "/api/control-panel", "", "");
        ControlPanelSample cp_pre = cp_pre_res.ok ? parse_control_panel(cp_pre_res.body) : ControlPanelSample{};

        /* 3. Create VideoToolbox hardware decoder and decoder thread */
        BenchState state;
        if (md_hw_decoder_create(cfg.codec, &state.decoder) != MD_OK || !state.decoder) {
            std::fprintf(stderr, "md_hw_decoder_create failed\n");
            bool rok = false;
            int rstatus = 0;
            double rms = 0.0;
            revoke_ephemeral(rok, rstatus, rms);
            md_identity_wipe(&client_id);
            return 1;
        }

        pthread_t dec_thread;
        bool dec_thread_started = (pthread_create(&dec_thread, NULL, decoder_thread_main, &state) == 0);
        if (!dec_thread_started) {
            md_hw_decoder_destroy(state.decoder);
            bool rok = false;
            int rstatus = 0;
            double rms = 0.0;
            revoke_ephemeral(rok, rstatus, rms);
            md_identity_wipe(&client_id);
            return 1;
        }

        /* 4. Create client transport and connect over real UDP */
        MdClientTransportConfig ccfg;
        std::memset(&ccfg, 0, sizeof(ccfg));
        ccfg.client_identity = &client_id;
        std::memcpy(ccfg.host_x25519_pk, host_x25519_pk, MD_KEY_LEN);
        std::snprintf(ccfg.device_name, sizeof(ccfg.device_name), "%s", cfg.device_name.c_str());
        ccfg.path_count = 1u;
        std::snprintf(ccfg.paths[0].host, sizeof(ccfg.paths[0].host), "%s", cfg.host.c_str());
        ccfg.paths[0].port = udp_port;
        ccfg.paths[0].kind = cfg.path_kind;
        ccfg.initial_stream.target_width = cfg.width;
        ccfg.initial_stream.target_height = cfg.height;
        ccfg.initial_stream.target_fps = cfg.fps;
        ccfg.initial_stream.max_bitrate_kbps = cfg.bitrate_kbps;
        ccfg.initial_stream.codec = cfg.codec;
        ccfg.initial_stream.preset = MD_QUALITY_CRISP_TEXT;
        ccfg.initial_handshake_seq = seq_floor + 1u;
        ccfg.callbacks.user_ctx = &state;
        ccfg.callbacks.on_video_frame = on_video_frame_cb;
        ccfg.callbacks.on_cursor_pos = on_cursor_pos_cb;
        ccfg.callbacks.on_ctrl_msg = on_ctrl_msg_cb;

        MdTransport *tr = NULL;
        MdStatus st = md_transport_client_create(&ccfg, &tr);
        if (st != MD_OK || !tr) {
            std::fprintf(stderr, "md_transport_client_create failed: %s\n", md_status_str(st));
            pthread_mutex_lock(&state.mu);
            state.dec_stop = true;
            pthread_cond_broadcast(&state.dec_cond);
            pthread_mutex_unlock(&state.mu);
            pthread_join(dec_thread, NULL);
            md_hw_decoder_destroy(state.decoder);
            bool rok = false;
            int rstatus = 0;
            double rms = 0.0;
            revoke_ephemeral(rok, rstatus, rms);
            md_identity_wipe(&client_id);
            return 1;
        }
        state.tr = tr;

        state.video_window_active.store(true, std::memory_order_release);
        state.connect_start_us = md_now_us();
        st = md_transport_client_connect(tr);
        state.connect_done_us = md_now_us();

        if (st != MD_OK) {
            std::fprintf(stderr, "md_transport_client_connect failed: %s\n", md_status_str(st));
            md_transport_stop(tr);
            md_transport_destroy(tr);
            pthread_mutex_lock(&state.mu);
            state.dec_stop = true;
            pthread_cond_broadcast(&state.dec_cond);
            pthread_mutex_unlock(&state.mu);
            pthread_join(dec_thread, NULL);
            md_hw_decoder_destroy(state.decoder);
            bool rok = false;
            int rstatus = 0;
            double rms = 0.0;
            revoke_ephemeral(rok, rstatus, rms);
            md_identity_wipe(&client_id);
            return 1;
        }

        double connect_ms = (double)(state.connect_done_us - state.connect_start_us) / 1000.0;

        /* 5. Stream for duration_s while sampling telemetry + /api/control-panel */
        uint64_t stream_start_us = md_now_us();
        uint64_t steady_start_us = stream_start_us + (uint64_t)(cfg.warmup_s * 1000000.0);
        uint64_t stream_end_target_us = stream_start_us + (uint64_t)(cfg.duration_s * 1000000.0);

        pthread_mutex_lock(&state.mu);
        state.steady_start_us = steady_start_us;
        pthread_mutex_unlock(&state.mu);

        std::vector<double> rtt_ms_samples;
        std::vector<double> host_fps_samples;
        std::vector<double> host_cap_enc_ms_samples;
        std::vector<double> cp_fps_samples;
        std::vector<double> cp_cap_enc_ms_samples;
        std::vector<double> cp_rtt_ms_samples;
        uint32_t cp_streaming_true_samples = 0u;
        uint32_t cp_total_samples = 0u;

        uint64_t next_telem_us = stream_start_us + 200000ULL;
        uint64_t next_cp_us = stream_start_us + 1000000ULL;

        while (true) {
            uint64_t now_us = md_now_us();
            if (now_us >= stream_end_target_us) {
                break;
            }
            if (now_us >= next_telem_us) {
                MdTelemetrySnapshot snap;
                md_transport_get_telemetry(tr, &snap);
                if (now_us >= steady_start_us) {
                    if (snap.rtt_us > 0u) {
                        rtt_ms_samples.push_back((double)snap.rtt_us / 1000.0);
                    }
                    if (snap.fps_x10 > 0u) {
                        host_fps_samples.push_back((double)snap.fps_x10 / 10.0);
                    }
                    if (snap.capture_encode_us > 0u) {
                        host_cap_enc_ms_samples.push_back((double)snap.capture_encode_us / 1000.0);
                    }
                }
                next_telem_us = now_us + 200000ULL;
            }
            if (now_us >= next_cp_us) {
                HttpResult cp_res = http.request("GET", "/api/control-panel", "", "");
                if (cp_res.ok && cp_res.status == 200) {
                    ControlPanelSample cs = parse_control_panel(cp_res.body);
                    cp_total_samples++;
                    if (cs.streaming) {
                        cp_streaming_true_samples++;
                        if (!cs.metrics_null) {
                            if (cs.fps > 0.0) cp_fps_samples.push_back(cs.fps);
                            if (cs.capture_encode_ms > 0.0) cp_cap_enc_ms_samples.push_back(cs.capture_encode_ms);
                            if (cs.rtt_ms > 0.0) cp_rtt_ms_samples.push_back(cs.rtt_ms);
                        }
                    }
                }
                next_cp_us = now_us + 1000000ULL;
            }
            uint64_t rem_us = (stream_end_target_us > now_us) ? (stream_end_target_us - now_us) : 0u;
            uint32_t slp = (rem_us > 20000u) ? 20u : (uint32_t)((rem_us + 999u) / 1000u);
            if (slp > 0u) sleep_ms(slp);
        }

        uint64_t stream_end_us = md_now_us();
        /* Freeze video benchmark counters right at the end of the duration window. */
        state.video_window_active.store(false, std::memory_order_release);

        MdTelemetrySnapshot final_snap;
        md_transport_get_telemetry(tr, &final_snap);
        if (rtt_ms_samples.empty() && final_snap.rtt_us > 0u) {
            rtt_ms_samples.push_back((double)final_snap.rtt_us / 1000.0);
        }
        if (host_fps_samples.empty() && final_snap.fps_x10 > 0u) {
            host_fps_samples.push_back((double)final_snap.fps_x10 / 10.0);
        }
        if (host_cap_enc_ms_samples.empty() && final_snap.capture_encode_us > 0u) {
            host_cap_enc_ms_samples.push_back((double)final_snap.capture_encode_us / 1000.0);
        }

        /* 5b. Optional N-cycle mid-stream seamless resume (rebind_socket=true) test */
        std::vector<ResumeCycleResult> resume_results;
        std::vector<double> resume_reconnect_ms_samples;
        std::vector<double> resume_first_frame_ms_samples;
        std::vector<double> resume_first_kf_ms_samples;
        uint32_t resume_passed = 0u;

        if (cfg.resume_cycles > 0u) {
            for (uint32_t c = 0u; c < cfg.resume_cycles; ++c) {
                ResumeCycleResult rr;
                uint64_t t_res0 = md_now_us();

                pthread_mutex_lock(&state.mu);
                state.resume_gate_us = t_res0;
                state.resume_first_frame_us = 0u;
                state.resume_first_kf_us = 0u;
                state.resume_rx_frames = 0u;
                state.resume_awaiting_idr = true;
                pthread_mutex_unlock(&state.mu);
                state.resume_window_active.store(true, std::memory_order_release);

                MdStatus rst = md_transport_client_resume(tr, true);
                uint64_t t_res_done = md_now_us();
                rr.status = (int)rst;
                rr.reconnect_ms = (double)(t_res_done - t_res0) / 1000.0;

                if (rst == MD_OK) {
                    /* Gate frame timing strictly from post-rebind start (t_res0), wait up to 2s for IDR/frame */
                    struct timespec rdl;
                    clock_gettime(CLOCK_REALTIME, &rdl);
                    rdl.tv_sec += 2;
                    pthread_mutex_lock(&state.mu);
                    while (state.resume_first_kf_us == 0u) {
                        if (pthread_cond_timedwait(&state.resume_cond, &state.mu, &rdl) == ETIMEDOUT) {
                            break;
                        }
                    }
                    uint64_t f_us = state.resume_first_frame_us;
                    uint64_t kf_us = state.resume_first_kf_us;
                    pthread_mutex_unlock(&state.mu);

                    /* Let stream run 350ms post-resume to confirm smooth continued frames */
                    sleep_ms(350u);

                    pthread_mutex_lock(&state.mu);
                    if (f_us == 0u) f_us = state.resume_first_frame_us;
                    if (kf_us == 0u) kf_us = state.resume_first_kf_us;
                    rr.post_frames = state.resume_rx_frames;
                    pthread_mutex_unlock(&state.mu);

                    if (f_us > 0u) {
                        rr.first_frame_ms = (f_us >= t_res_done)
                                                ? ((double)(f_us - t_res_done) / 1000.0)
                                                : 0.0;
                    }
                    if (kf_us > 0u) {
                        rr.first_keyframe_ms = (kf_us >= t_res_done)
                                                   ? ((double)(kf_us - t_res_done) / 1000.0)
                                                   : 0.0;
                    }
                    rr.ok = (rr.post_frames > 0u && kf_us > 0u);
                    if (rr.ok) {
                        resume_passed++;
                        resume_reconnect_ms_samples.push_back(rr.reconnect_ms);
                        resume_first_frame_ms_samples.push_back(rr.first_frame_ms);
                        if (rr.first_keyframe_ms >= 0.0) {
                            resume_first_kf_ms_samples.push_back(rr.first_keyframe_ms);
                        }
                    }
                }

                state.resume_window_active.store(false, std::memory_order_release);
                resume_results.push_back(rr);
                sleep_ms(150u);
            }
        }

        /* 6. Real Input Round-Trip Test: 20x md_transport_client_send_mouse_fast -> on_cursor_pos */
        uint32_t input_sent = 0u;
        uint32_t input_confirmed = 0u;
        uint32_t input_timeouts = 0u;
        uint32_t input_stale_echoes = 0u;
        std::vector<double> input_rtt_ms_samples;
        uint16_t last_disp_w = 0u;
        uint16_t last_disp_h = 0u;
        int max_err_norm_x = 0;
        int max_err_norm_y = 0;
        double max_err_px_x = 0.0;
        double max_err_px_y = 0.0;
        uint32_t rel_sent = 0u;
        uint32_t rel_confirmed = 0u;
        uint32_t rel_backward_jumps = 0u;
        double rel_expected_dx_px = 0.0;
        double rel_actual_dx_px = 0.0;
        double rel_expected_dy_px = 0.0;
        double rel_actual_dy_px = 0.0;

        if (!cfg.skip_input) {
            const uint32_t kMoves = 20u;
            for (uint32_t i = 0u; i < kMoves; ++i) {
                uint16_t target_nx = (uint16_t)(18000u + i * 1400u);
                uint16_t target_ny = (uint16_t)(22000u + (i % 5u) * 2400u);

                pthread_mutex_lock(&state.cursor_mu);
                uint64_t prev_updates = state.cursor_updates;
                if (i == 0u && state.cursor_updates > 0u &&
                    std::abs((int)state.cursor_nx - (int)target_nx) < 1000 &&
                    std::abs((int)state.cursor_ny - (int)target_ny) < 1000) {
                    target_nx = (uint16_t)(target_nx + 3000u);
                }
                pthread_mutex_unlock(&state.cursor_mu);

                MdMouseEvent mev;
                std::memset(&mev, 0, sizeof(mev));
                mev.action = MD_MOUSE_MOVE_ABS;
                mev.button = MD_BTN_NONE;
                mev.x = (int32_t)target_nx;
                mev.y = (int32_t)target_ny;

                uint8_t mwire[32];
                size_t mlen = 0u;
                if (md_input_encode_mouse(&mev, mwire, sizeof(mwire), &mlen) != MD_OK) {
                    continue;
                }

                uint64_t t_send = md_now_us();
                if (md_transport_client_send_mouse_fast(tr, mwire, mlen) != MD_OK) {
                    input_timeouts++;
                    continue;
                }
                input_sent++;

                struct timespec dl;
                clock_gettime(CLOCK_REALTIME, &dl);
                dl.tv_nsec += 250000000L; /* 250 ms */
                if (dl.tv_nsec >= 1000000000L) {
                    dl.tv_sec += 1;
                    dl.tv_nsec -= 1000000000L;
                }

                bool matched = false;
                bool first_update_checked = false;
                uint64_t matched_us = 0u;
                int matched_dx = 0;
                int matched_dy = 0;
                pthread_mutex_lock(&state.cursor_mu);
                while (!matched) {
                    if (state.cursor_updates > prev_updates) {
                        int dx = std::abs((int)state.cursor_nx - (int)target_nx);
                        int dy = std::abs((int)state.cursor_ny - (int)target_ny);
                        if (!first_update_checked) {
                            first_update_checked = true;
                            if (dx > 128 || dy > 128) {
                                input_stale_echoes++;
                            }
                        }
                        if (dx <= 768 && dy <= 768) {
                            matched = true;
                            matched_us = state.last_cursor_us;
                            matched_dx = dx;
                            matched_dy = dy;
                            last_disp_w = state.cursor_disp_w;
                            last_disp_h = state.cursor_disp_h;
                            break;
                        }
                        prev_updates = state.cursor_updates;
                    }
                    if (pthread_cond_timedwait(&state.cursor_cond, &state.cursor_mu, &dl) == ETIMEDOUT) {
                        break;
                    }
                }
                pthread_mutex_unlock(&state.cursor_mu);

                if (matched) {
                    input_confirmed++;
                    uint64_t dt = (matched_us >= t_send) ? (matched_us - t_send) : 0u;
                    input_rtt_ms_samples.push_back((double)dt / 1000.0);
                    if (matched_dx > max_err_norm_x) max_err_norm_x = matched_dx;
                    if (matched_dy > max_err_norm_y) max_err_norm_y = matched_dy;
                    if (last_disp_w > 1u) {
                        double ex = ((double)matched_dx * (double)(last_disp_w - 1u)) / 65535.0;
                        if (ex > max_err_px_x) max_err_px_x = ex;
                    }
                    if (last_disp_h > 1u) {
                        double ey = ((double)matched_dy * (double)(last_disp_h - 1u)) / 65535.0;
                        if (ey > max_err_px_y) max_err_px_y = ey;
                    }
                } else {
                    input_timeouts++;
                }
                sleep_ms(15u);
            }

            /* 6b. Rapid MD_MOUSE_MOVE_REL trackpad swipe burst (20x +15px X, +8px Y at 8ms spacing).
             * Proves monotonic forward movement with ZERO backward phys_moved jumps! */
            if (last_disp_w > 1u && last_disp_h > 1u) {
                /* Anchor at clean starting point (16000, 16000) */
                MdMouseEvent anchor{};
                anchor.action = MD_MOUSE_MOVE_ABS;
                anchor.button = MD_BTN_NONE;
                anchor.x = 16000;
                anchor.y = 16000;
                uint8_t awire[32];
                size_t alen = 0u;
                if (md_input_encode_mouse(&anchor, awire, sizeof(awire), &alen) == MD_OK) {
                    (void)md_transport_client_send_mouse_fast(tr, awire, alen);
                    sleep_ms(40u);
                }

                pthread_mutex_lock(&state.cursor_mu);
                uint16_t start_nx = state.cursor_nx;
                uint16_t start_ny = state.cursor_ny;
                uint16_t prev_nx = start_nx;
                uint16_t prev_ny = start_ny;
                pthread_mutex_unlock(&state.cursor_mu);

                const int32_t step_dx_px = 15;
                const int32_t step_dy_px = 8;
                for (uint32_t i = 0u; i < 20u; ++i) {
                    MdMouseEvent rev{};
                    rev.action = MD_MOUSE_MOVE_REL;
                    rev.button = MD_BTN_NONE;
                    rev.x = step_dx_px * 16; /* delta * 16 fixed-point */
                    rev.y = step_dy_px * 16;
                    uint8_t rwire[32];
                    size_t rlen = 0u;
                    if (md_input_encode_mouse(&rev, rwire, sizeof(rwire), &rlen) != MD_OK) {
                        continue;
                    }
                    pthread_mutex_lock(&state.cursor_mu);
                    uint64_t rprev = state.cursor_updates;
                    pthread_mutex_unlock(&state.cursor_mu);

                    if (md_transport_client_send_mouse_fast(tr, rwire, rlen) != MD_OK) {
                        continue;
                    }
                    rel_sent++;
                    rel_expected_dx_px += (double)step_dx_px;
                    rel_expected_dy_px += (double)step_dy_px;

                    struct timespec rdl;
                    clock_gettime(CLOCK_REALTIME, &rdl);
                    rdl.tv_nsec += 120000000L;
                    if (rdl.tv_nsec >= 1000000000L) {
                        rdl.tv_sec += 1;
                        rdl.tv_nsec -= 1000000000L;
                    }
                    pthread_mutex_lock(&state.cursor_mu);
                    while (state.cursor_updates == rprev) {
                        if (pthread_cond_timedwait(&state.cursor_cond, &state.cursor_mu, &rdl) == ETIMEDOUT) {
                            break;
                        }
                    }
                    if (state.cursor_updates > rprev) {
                        rel_confirmed++;
                        if (state.cursor_nx < prev_nx || state.cursor_ny < prev_ny) {
                            rel_backward_jumps++;
                        }
                        prev_nx = state.cursor_nx;
                        prev_ny = state.cursor_ny;
                    }
                    pthread_mutex_unlock(&state.cursor_mu);
                    sleep_ms(8u);
                }

                rel_actual_dx_px = ((double)((int)prev_nx - (int)start_nx) * (double)(last_disp_w - 1u)) / 65535.0;
                rel_actual_dy_px = ((double)((int)prev_ny - (int)start_ny) * (double)(last_disp_h - 1u)) / 65535.0;
            }
        }

        /* 7. Real Window List (HTTP + UDP) and Clipboard Round-Trip Checks */
        bool http_win_ok = false;
        int http_win_status = 0;
        double http_win_ms = 0.0;
        uint32_t http_win_count = 0u;
        bool udp_win_ok = false;
        double udp_win_ms = 0.0;
        uint32_t udp_win_count = 0u;

        if (!cfg.skip_windows) {
            HttpResult wres = http.request("GET", "/api/screen/windows", "", "");
            http_win_status = wres.status;
            http_win_ms = wres.elapsed_ms;
            if (wres.ok && wres.status == 200) {
                yyjson_doc *wdoc = yyjson_read(wres.body.data(), wres.body.size(), 0);
                if (wdoc) {
                    yyjson_val *wroot = yyjson_doc_get_root(wdoc);
                    yyjson_val *arr = wroot ? yyjson_obj_get(wroot, "windows") : NULL;
                    if (arr && yyjson_is_arr(arr)) {
                        http_win_ok = true;
                        http_win_count = (uint32_t)yyjson_arr_size(arr);
                    }
                    yyjson_doc_free(wdoc);
                }
            }

            uint64_t t_wreq = md_now_us();
            if (md_transport_client_send_ctrl(tr, MD_CTRL_WINDOW_LIST_REQ, NULL, 0u) == MD_OK) {
                struct timespec wdl;
                clock_gettime(CLOCK_REALTIME, &wdl);
                wdl.tv_sec += 1;
                pthread_mutex_lock(&state.ctrl_mu);
                while (!state.udp_windows_received) {
                    if (pthread_cond_timedwait(&state.ctrl_cond, &state.ctrl_mu, &wdl) == ETIMEDOUT) {
                        break;
                    }
                }
                if (state.udp_windows_received) {
                    udp_win_ok = true;
                    udp_win_count = state.udp_windows_count;
                    udp_win_ms = (double)(state.udp_windows_rx_us >= t_wreq
                                              ? (state.udp_windows_rx_us - t_wreq)
                                              : 0u) / 1000.0;
                }
                pthread_mutex_unlock(&state.ctrl_mu);
            }
        }

        bool clip_http_ok = false;
        int clip_http_status = 0;
        double clip_http_ms = 0.0;
        bool clip_udp_send_ok = false;
        std::string clip_sentinel;

        if (!cfg.skip_clipboard) {
            char sentinel_buf[96];
            std::snprintf(sentinel_buf, sizeof(sentinel_buf), "fc-lan-bench-%llu",
                          (unsigned long long)md_now_us());
            clip_sentinel = sentinel_buf;

            HttpResult cres = http.request("POST", "/api/clipboard", "text/plain; charset=utf-8", clip_sentinel);
            clip_http_status = cres.status;
            clip_http_ms = cres.elapsed_ms;
            if (cres.ok && cres.status == 200) {
                yyjson_doc *cdoc = yyjson_read(cres.body.data(), cres.body.size(), 0);
                if (cdoc) {
                    yyjson_val *croot = yyjson_doc_get_root(cdoc);
                    yyjson_val *vp = croot ? yyjson_obj_get(croot, "pasted") : NULL;
                    clip_http_ok = (vp == NULL || !yyjson_is_bool(vp) || !yyjson_get_bool(vp));
                    yyjson_doc_free(cdoc);
                } else {
                    clip_http_ok = true;
                }
            }

            std::string udp_clip = clip_sentinel + "-udp";
            clip_udp_send_ok =
                (md_transport_client_send_ctrl(tr,
                                               MD_CTRL_CLIPBOARD_TEXT,
                                               (const uint8_t *)udp_clip.data(),
                                               udp_clip.size()) == MD_OK);
            sleep_ms(30u);
        }

        /* 8. Instant Disconnect + Teardown Poll via GET /api/control-panel */
        uint64_t t_disc0 = md_now_us();
        (void)md_transport_client_disconnect(tr);
        double client_disconnect_ms = (double)(md_now_us() - t_disc0) / 1000.0;

        bool teardown_ok = false;
        bool post_streaming = true;
        bool post_metrics_null = false;
        uint32_t teardown_polls = 0u;
        double teardown_ms = -1.0;

        while (md_now_us() - t_disc0 <= 3000000ULL) {
            teardown_polls++;
            HttpResult cp_post_res = http.request("GET", "/api/control-panel", "", "");
            if (cp_post_res.ok && cp_post_res.status == 200) {
                ControlPanelSample post_s = parse_control_panel(cp_post_res.body);
                if (post_s.ok) {
                    post_streaming = post_s.streaming;
                    post_metrics_null = post_s.metrics_null;
                    if (!post_s.streaming && post_s.metrics_null) {
                        teardown_ms = (double)(md_now_us() - t_disc0) / 1000.0;
                        teardown_ok = true;
                        break;
                    }
                }
            }
            sleep_ms(5u);
        }
        if (!teardown_ok) {
            teardown_ms = (double)(md_now_us() - t_disc0) / 1000.0;
        }

        /* Cleanly stop transport and join decoder thread so all frames are accounted for */
        md_transport_stop(tr);
        md_transport_destroy(tr);
        state.tr = NULL;

        pthread_mutex_lock(&state.mu);
        state.dec_stop = true;
        pthread_cond_broadcast(&state.dec_cond);
        pthread_mutex_unlock(&state.mu);
        pthread_join(dec_thread, NULL);

        bool decoder_hw = state.decoder_hw_accel || md_hw_decoder_is_hardware_accelerated(state.decoder);
        md_hw_decoder_destroy(state.decoder);
        state.decoder = NULL;

        /* 9. Revoke ephemeral key */
        bool revoke_ok = false;
        int revoke_status = 0;
        double revoke_ms = 0.0;
        revoke_ephemeral(revoke_ok, revoke_status, revoke_ms);
        md_identity_wipe(&client_id);

        /* 10. Compute final exact metrics on consistent denominators */
        double actual_stream_s = (double)(stream_end_us - stream_start_us) / 1000000.0;
        double steady_window_s = (stream_end_us > steady_start_us)
                                     ? ((double)(stream_end_us - steady_start_us) / 1000000.0)
                                     : actual_stream_s;

        double first_frame_ms = -1.0;
        double connect_to_first_frame_ms = -1.0;
        if (state.first_frame_us > 0u) {
            first_frame_ms = (state.first_frame_us >= state.connect_done_us)
                                 ? ((double)(state.first_frame_us - state.connect_done_us) / 1000.0)
                                 : 0.0;
            connect_to_first_frame_ms = (state.first_frame_us >= state.connect_start_us)
                                            ? ((double)(state.first_frame_us - state.connect_start_us) / 1000.0)
                                            : 0.0;
        }

        double overall_rx_fps = (actual_stream_s > 0.0) ? ((double)state.total_frames / actual_stream_s) : 0.0;
        double steady_rx_fps = (steady_window_s > 0.0) ? ((double)state.steady_frames / steady_window_s) : 0.0;
        double overall_bitrate_kbps = (actual_stream_s > 0.0)
                                          ? (((double)state.total_video_bytes * 8.0) / (actual_stream_s * 1000.0))
                                          : 0.0;
        double steady_bitrate_kbps = (steady_window_s > 0.0)
                                         ? (((double)state.steady_video_bytes * 8.0) / (steady_window_s * 1000.0))
                                         : 0.0;

        DistStats rtt_dist = compute_dist(rtt_ms_samples);
        DistStats decode_dist = compute_dist(state.decode_ms_samples);
        DistStats interval_dist = compute_dist(state.steady_interval_ms_samples);
        DistStats host_fps_dist = compute_dist(host_fps_samples);
        DistStats host_cap_enc_dist = compute_dist(host_cap_enc_ms_samples);
        DistStats cp_fps_dist = compute_dist(cp_fps_samples);
        DistStats cp_cap_enc_dist = compute_dist(cp_cap_enc_ms_samples);
        DistStats cp_rtt_dist = compute_dist(cp_rtt_ms_samples);
        DistStats input_rtt_dist = compute_dist(input_rtt_ms_samples);
        DistStats resume_reconn_dist = compute_dist(resume_reconnect_ms_samples);
        DistStats resume_ff_dist = compute_dist(resume_first_frame_ms_samples);
        DistStats resume_kf_dist = compute_dist(resume_first_kf_ms_samples);

        /* 11. Build JSON output */
        yyjson_mut_doc *out_doc = yyjson_mut_doc_new(NULL);
        yyjson_mut_val *root = yyjson_mut_obj(out_doc);
        yyjson_mut_doc_set_root(out_doc, root);

        yyjson_mut_val *jcfg = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_str(out_doc, jcfg, "host", cfg.host.c_str());
        yyjson_mut_obj_add_uint(out_doc, jcfg, "http_port", cfg.http_port);
        yyjson_mut_obj_add_uint(out_doc, jcfg, "udp_port", udp_port);
        yyjson_mut_obj_add_str(out_doc, jcfg, "scheme", active_scheme.c_str());
        yyjson_mut_obj_add_str(out_doc, jcfg, "codec", cfg.codec_str.c_str());
        yyjson_mut_obj_add_uint(out_doc, jcfg, "width", cfg.width);
        yyjson_mut_obj_add_uint(out_doc, jcfg, "height", cfg.height);
        yyjson_mut_obj_add_uint(out_doc, jcfg, "target_fps", cfg.fps);
        yyjson_mut_obj_add_uint(out_doc, jcfg, "target_bitrate_kbps", cfg.bitrate_kbps);
        yyjson_mut_obj_add_real(out_doc, jcfg, "duration_s", cfg.duration_s);
        yyjson_mut_obj_add_real(out_doc, jcfg, "warmup_s", cfg.warmup_s);
        yyjson_mut_obj_add_str(out_doc, jcfg, "path_kind", cfg.path_kind_str.c_str());
        yyjson_mut_obj_add_val(out_doc, root, "config", jcfg);

        yyjson_mut_val *jbs = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_bool(out_doc, jbs, "ok", true);
        yyjson_mut_obj_add_real(out_doc, jbs, "ms", std::round(bs_res.elapsed_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_str(out_doc, jbs, "host_name", host_name.c_str());
        yyjson_mut_obj_add_str(out_doc, jbs, "platform", cp_pre.platform.c_str());
        yyjson_mut_obj_add_uint(out_doc, jbs, "display_width", display_w);
        yyjson_mut_obj_add_uint(out_doc, jbs, "display_height", display_h);
        yyjson_mut_obj_add_uint(out_doc, jbs, "max_fps", max_fps);
        yyjson_mut_obj_add_bool(out_doc, jbs, "perm_screen_recording", perm_sr);
        yyjson_mut_obj_add_bool(out_doc, jbs, "perm_accessibility", perm_ax);
        yyjson_mut_obj_add_bool(out_doc, jbs, "cap_screen", cp_pre.cap_screen);
        yyjson_mut_obj_add_bool(out_doc, jbs, "cap_clipboard", cp_pre.cap_clipboard);
        yyjson_mut_obj_add_val(out_doc, root, "bootstrap", jbs);

        yyjson_mut_val *jsess = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_real(out_doc, jsess, "connect_ms", std::round(connect_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_real(out_doc, jsess, "first_frame_ms", std::round(first_frame_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_real(out_doc, jsess, "connect_to_first_frame_ms",
                                std::round(connect_to_first_frame_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_real(out_doc, jsess, "actual_stream_s", std::round(actual_stream_s * 1000.0) / 1000.0);
        yyjson_mut_obj_add_real(out_doc, jsess, "steady_window_s", std::round(steady_window_s * 1000.0) / 1000.0);
        yyjson_mut_obj_add_val(out_doc, root, "session", jsess);

        yyjson_mut_val *jvid = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_uint(out_doc, jvid, "keyframes", state.keyframes);
        yyjson_mut_obj_add_uint(out_doc, jvid, "total_frames", state.total_frames);
        yyjson_mut_obj_add_uint(out_doc, jvid, "steady_frames", state.steady_frames);
        yyjson_mut_obj_add_uint(out_doc, jvid, "decoded_frames", state.decoded_frames);
        yyjson_mut_obj_add_uint(out_doc, jvid, "decode_errors", state.decode_errors);
        yyjson_mut_obj_add_uint(out_doc, jvid, "decoder_queue_drops", state.decoder_queue_drops);
        yyjson_mut_obj_add_bool(out_doc, jvid, "decoder_hw_accelerated", decoder_hw);
        yyjson_mut_obj_add_uint(out_doc, jvid, "decoded_width", state.decoded_width);
        yyjson_mut_obj_add_uint(out_doc, jvid, "decoded_height", state.decoded_height);
        yyjson_mut_obj_add_uint(out_doc, jvid, "frames_dropped", final_snap.frames_dropped);
        yyjson_mut_obj_add_uint(out_doc, jvid, "fec_recovered", final_snap.fec_recovered);
        yyjson_mut_obj_add_uint(out_doc, jvid, "gaps", state.gaps);
        yyjson_mut_obj_add_uint(out_doc, jvid, "loss_pm", final_snap.packet_loss_permille);
        yyjson_mut_obj_add_uint(out_doc, jvid, "total_bytes", state.total_video_bytes);
        yyjson_mut_obj_add_uint(out_doc, jvid, "steady_bytes", state.steady_video_bytes);
        yyjson_mut_obj_add_real(out_doc, jvid, "rx_fps", std::round(steady_rx_fps * 100.0) / 100.0);
        yyjson_mut_obj_add_real(out_doc, jvid, "overall_rx_fps", std::round(overall_rx_fps * 100.0) / 100.0);
        yyjson_mut_obj_add_real(out_doc, jvid, "bitrate_kbps", std::round(steady_bitrate_kbps * 10.0) / 10.0);
        yyjson_mut_obj_add_real(out_doc, jvid, "overall_bitrate_kbps",
                                std::round(overall_bitrate_kbps * 10.0) / 10.0);
        yyjson_mut_obj_add_uint(out_doc, jvid, "host_reported_bitrate_kbps", final_snap.bitrate_kbps);
        add_dist_obj(out_doc, jvid, "host_fps", host_fps_dist);
        add_dist_obj(out_doc, jvid, "host_capture_encode_ms", host_cap_enc_dist);
        add_dist_obj(out_doc, jvid, "rtt_ms", rtt_dist);
        add_dist_obj(out_doc, jvid, "decode_ms", decode_dist);
        add_dist_obj(out_doc, jvid, "rx_interval_ms", interval_dist);
        double g2g_p50_ms = host_cap_enc_dist.p50 + (rtt_dist.p50 * 0.5) + decode_dist.p50;
        double g2g_p95_ms = host_cap_enc_dist.p95 + (rtt_dist.p95 * 0.5) + decode_dist.p95;
        yyjson_mut_obj_add_real(out_doc, jvid, "estimated_g2g_p50_ms",
                                std::round(g2g_p50_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_real(out_doc, jvid, "estimated_g2g_p95_ms",
                                std::round(g2g_p95_ms * 1000.0) / 1000.0);

        yyjson_mut_val *jcp = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_uint(out_doc, jcp, "samples", cp_total_samples);
        yyjson_mut_obj_add_uint(out_doc, jcp, "streaming_true", cp_streaming_true_samples);
        add_dist_obj(out_doc, jcp, "fps", cp_fps_dist);
        add_dist_obj(out_doc, jcp, "capture_encode_ms", cp_cap_enc_dist);
        add_dist_obj(out_doc, jcp, "rtt_ms", cp_rtt_dist);
        yyjson_mut_obj_add_val(out_doc, jvid, "control_panel", jcp);
        yyjson_mut_obj_add_val(out_doc, root, "video", jvid);

        yyjson_mut_val *jinp = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_bool(out_doc, jinp, "skipped", cfg.skip_input);
        yyjson_mut_obj_add_uint(out_doc, jinp, "sent", input_sent);
        yyjson_mut_obj_add_uint(out_doc, jinp, "confirmed", input_confirmed);
        yyjson_mut_obj_add_uint(out_doc, jinp, "timeouts", input_timeouts);
        yyjson_mut_obj_add_uint(out_doc, jinp, "stale_echoes", input_stale_echoes);
        yyjson_mut_obj_add_uint(out_doc, jinp, "last_disp_w", last_disp_w);
        yyjson_mut_obj_add_uint(out_doc, jinp, "last_disp_h", last_disp_h);
        yyjson_mut_obj_add_int(out_doc, jinp, "max_err_norm_x", max_err_norm_x);
        yyjson_mut_obj_add_int(out_doc, jinp, "max_err_norm_y", max_err_norm_y);
        yyjson_mut_obj_add_real(out_doc, jinp, "max_err_px_x", std::round(max_err_px_x * 100.0) / 100.0);
        yyjson_mut_obj_add_real(out_doc, jinp, "max_err_px_y", std::round(max_err_px_y * 100.0) / 100.0);
        add_dist_obj(out_doc, jinp, "rtt_ms", input_rtt_dist);
        yyjson_mut_val *jrel = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_uint(out_doc, jrel, "sent", rel_sent);
        yyjson_mut_obj_add_uint(out_doc, jrel, "confirmed", rel_confirmed);
        yyjson_mut_obj_add_uint(out_doc, jrel, "backward_jumps", rel_backward_jumps);
        yyjson_mut_obj_add_real(out_doc, jrel, "expected_dx_px", std::round(rel_expected_dx_px * 100.0) / 100.0);
        yyjson_mut_obj_add_real(out_doc, jrel, "actual_dx_px", std::round(rel_actual_dx_px * 100.0) / 100.0);
        yyjson_mut_obj_add_real(out_doc, jrel, "expected_dy_px", std::round(rel_expected_dy_px * 100.0) / 100.0);
        yyjson_mut_obj_add_real(out_doc, jrel, "actual_dy_px", std::round(rel_actual_dy_px * 100.0) / 100.0);
        yyjson_mut_obj_add_val(out_doc, jinp, "relative_swipe", jrel);
        yyjson_mut_obj_add_val(out_doc, root, "input", jinp);

        yyjson_mut_val *jwin = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_bool(out_doc, jwin, "skipped", cfg.skip_windows);
        yyjson_mut_obj_add_bool(out_doc, jwin, "http_ok", http_win_ok);
        yyjson_mut_obj_add_int(out_doc, jwin, "http_status", http_win_status);
        yyjson_mut_obj_add_real(out_doc, jwin, "http_ms", std::round(http_win_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_uint(out_doc, jwin, "http_count", http_win_count);
        yyjson_mut_obj_add_bool(out_doc, jwin, "udp_ok", udp_win_ok);
        yyjson_mut_obj_add_real(out_doc, jwin, "udp_ms", std::round(udp_win_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_uint(out_doc, jwin, "udp_count", udp_win_count);
        yyjson_mut_obj_add_val(out_doc, root, "windows", jwin);

        yyjson_mut_val *jclip = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_bool(out_doc, jclip, "skipped", cfg.skip_clipboard);
        yyjson_mut_obj_add_bool(out_doc, jclip, "http_ok", clip_http_ok);
        yyjson_mut_obj_add_int(out_doc, jclip, "http_status", clip_http_status);
        yyjson_mut_obj_add_real(out_doc, jclip, "http_ms", std::round(clip_http_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_bool(out_doc, jclip, "udp_send_ok", clip_udp_send_ok);
        yyjson_mut_obj_add_uint(out_doc, jclip, "rx_count", state.clipboard_rx_count);
        yyjson_mut_obj_add_str(out_doc, jclip, "sentinel", clip_sentinel.c_str());
        yyjson_mut_obj_add_val(out_doc, root, "clipboard", jclip);

        yyjson_mut_val *jtd = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_real(out_doc, jtd, "client_disconnect_ms",
                                std::round(client_disconnect_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_real(out_doc, jtd, "teardown_ms", std::round(teardown_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_uint(out_doc, jtd, "polls", teardown_polls);
        yyjson_mut_obj_add_bool(out_doc, jtd, "ok", teardown_ok);
        yyjson_mut_obj_add_bool(out_doc, jtd, "post_streaming", post_streaming);
        yyjson_mut_obj_add_bool(out_doc, jtd, "post_metrics_null", post_metrics_null);
        yyjson_mut_obj_add_val(out_doc, root, "teardown", jtd);

        yyjson_mut_val *jrv = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_bool(out_doc, jrv, "ok", revoke_ok);
        yyjson_mut_obj_add_int(out_doc, jrv, "status", revoke_status);
        yyjson_mut_obj_add_real(out_doc, jrv, "ms", std::round(revoke_ms * 1000.0) / 1000.0);
        yyjson_mut_obj_add_val(out_doc, root, "revoke", jrv);

        yyjson_mut_val *jres = yyjson_mut_obj(out_doc);
        yyjson_mut_obj_add_uint(out_doc, jres, "cycles_requested", cfg.resume_cycles);
        yyjson_mut_obj_add_uint(out_doc, jres, "cycles_passed", resume_passed);
        yyjson_mut_obj_add_uint(out_doc, jres, "decoded_frames", state.resume_decoded_frames);
        yyjson_mut_obj_add_uint(out_doc, jres, "decode_errors", state.resume_decode_errors);
        yyjson_mut_obj_add_uint(out_doc, jres, "pre_idr_skipped", state.resume_pre_idr_skipped);
        add_dist_obj(out_doc, jres, "reconnect_ms", resume_reconn_dist);
        add_dist_obj(out_doc, jres, "first_frame_ms", resume_ff_dist);
        add_dist_obj(out_doc, jres, "first_keyframe_ms", resume_kf_dist);
        yyjson_mut_val *jres_arr = yyjson_mut_arr(out_doc);
        for (const auto &rr : resume_results) {
            yyjson_mut_val *item = yyjson_mut_obj(out_doc);
            yyjson_mut_obj_add_bool(out_doc, item, "ok", rr.ok);
            yyjson_mut_obj_add_int(out_doc, item, "status", rr.status);
            yyjson_mut_obj_add_real(out_doc, item, "reconnect_ms", std::round(rr.reconnect_ms * 1000.0) / 1000.0);
            yyjson_mut_obj_add_real(out_doc, item, "first_frame_ms", std::round(rr.first_frame_ms * 1000.0) / 1000.0);
            yyjson_mut_obj_add_real(out_doc, item, "first_keyframe_ms",
                                    std::round(rr.first_keyframe_ms * 1000.0) / 1000.0);
            yyjson_mut_obj_add_uint(out_doc, item, "post_frames", rr.post_frames);
            yyjson_mut_arr_add_val(jres_arr, item);
        }
        yyjson_mut_obj_add_val(out_doc, jres, "runs", jres_arr);
        yyjson_mut_obj_add_val(out_doc, root, "resume", jres);

        size_t json_len = 0u;
        char *json_str = yyjson_mut_write(out_doc, YYJSON_WRITE_PRETTY, &json_len);
        yyjson_mut_doc_free(out_doc);

        if (!json_str) {
            std::fprintf(stderr, "Failed to serialize JSON\n");
            return 1;
        }

        if (!cfg.out_path.empty()) {
            FILE *fp = std::fopen(cfg.out_path.c_str(), "wb");
            if (!fp) {
                std::fprintf(stderr, "Failed to open output file: %s\n", cfg.out_path.c_str());
                std::free(json_str);
                return 1;
            }
            std::fwrite(json_str, 1u, json_len, fp);
            std::fputc('\n', fp);
            std::fclose(fp);
        } else {
            std::fwrite(json_str, 1u, json_len, stdout);
            std::fputc('\n', stdout);
        }
        std::free(json_str);

        std::printf(
            "[lan_e2e_bench] %s %ux%u@%ufps (%s): connect=%.2fms first=%.2fms "
            "rx_fps=%.2f frames=%llu/%llu dec_err=%llu drops=%llu gaps=%llu loss_pm=%u "
            "enc_p50=%.2fms dec_p50=%.2fms rtt_p50=%.2fms input=%u/%u(p50=%.2fms) "
            "teardown=%.2fms(ok=%d) revoke=%d\n",
            cfg.codec_str.c_str(),
            (unsigned)cfg.width,
            (unsigned)cfg.height,
            (unsigned)cfg.fps,
            active_scheme.c_str(),
            connect_ms,
            first_frame_ms,
            steady_rx_fps,
            (unsigned long long)state.decoded_frames,
            (unsigned long long)state.total_frames,
            (unsigned long long)state.decode_errors,
            (unsigned long long)final_snap.frames_dropped,
            (unsigned long long)state.gaps,
            final_snap.packet_loss_permille,
            host_cap_enc_dist.p50,
            decode_dist.p50,
            rtt_dist.p50,
            input_confirmed,
            input_sent,
            input_rtt_dist.p50,
            teardown_ms,
            (int)teardown_ok,
            (int)revoke_ok
        );

        bool pass = (state.total_frames > 0u &&
                     state.decoded_frames > 0u &&
                     state.decode_errors == 0u &&
                     state.resume_decode_errors == 0u &&
                     resume_passed == cfg.resume_cycles &&
                     teardown_ok &&
                     revoke_ok);
        return pass ? 0 : 1;
    }
}
