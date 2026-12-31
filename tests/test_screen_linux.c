/*
 * Native Linux PipeWire + VAAPI Screen Host Test Suite
 *
 * The encoder tests use the machine's real hardware encoder and are skipped without one. No test
 * opens a screen sharing session: main() points the process at D-Bus addresses of its own, where
 * only the stand-in below ever answers, so running this on a desktop never shows a dialog, wakes or
 * captures the screen or sends input.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include <dbus/dbus.h>
#include <dirent.h>
#include <drm_fourcc.h>
#include <linux/input-event-codes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "md_linux_internal.h"
#include "screen/md_crypto.h"
#include "screen/md_input.h"
#include "screen/md_transport.h"
#include "types.h"

static int g_pass = 0;
static int g_fail = 0;
static int g_skip = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "  [FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
            g_fail++;                                                         \
            return;                                                           \
        }                                                                     \
    } while (0)

#define SKIP_UNLESS(cond, why)                   \
    do {                                         \
        if (!(cond)) {                           \
            printf("  [SKIP] %s\n", why);        \
            g_skip++;                            \
            return;                              \
        }                                        \
    } while (0)

#define RUN_TEST(fn)                                                        \
    do {                                                                    \
        int before_fail = g_fail;                                           \
        int before_skip = g_skip;                                           \
        fn();                                                               \
        if (g_fail != before_fail) {                                        \
            printf("[FAIL] %s\n", #fn);                                     \
        } else if (g_skip == before_skip) {                                 \
            g_pass++;                                                       \
            printf("[PASS] %s\n", #fn);                                     \
        }                                                                   \
    } while (0)

static void sleep_ms(long ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    (void)nanosleep(&ts, NULL);
}

/* =========================================================================
 * Input translation
 * ========================================================================= */

static void test_keycodes(void) {
    static const struct {
        uint16_t mac;
        uint32_t evdev;
    } known[] = {
        {0x00, KEY_A},        {0x06, KEY_Z},        {0x12, KEY_1},       {0x17, KEY_5},
        {0x16, KEY_6},        {0x24, KEY_ENTER},    {0x33, KEY_BACKSPACE}, {0x75, KEY_DELETE},
        {0x35, KEY_ESC},      {0x37, KEY_LEFTMETA}, {0x3A, KEY_LEFTALT}, {0x3B, KEY_LEFTCTRL},
        {0x7B, KEY_LEFT},     {0x7C, KEY_RIGHT},    {0x7D, KEY_DOWN},    {0x7E, KEY_UP},
        {0x7A, KEY_F1},       {0x6F, KEY_F12},      {0x52, KEY_KP0},     {0x5C, KEY_KP9},
        {0x0A, KEY_102ND},
    };
    for (size_t i = 0u; i < sizeof(known) / sizeof(known[0]); ++i) {
        CHECK(md_linux_evdev_from_mac_keycode(known[i].mac) == known[i].evdev, "wrong evdev key");
    }
    CHECK(md_linux_evdev_from_mac_keycode(0x3Fu) == 0u, "the fn key has no equivalent");
    CHECK(md_linux_evdev_from_mac_keycode(0x80u) == 0u, "out of range");
    CHECK(md_linux_evdev_from_mac_keycode(UINT16_MAX) == 0u, "out of range");

    /* Two Mac keys on one Linux key would make one of them release the other. */
    bool used[256] = {false};
    size_t mapped = 0u;
    for (uint16_t code = 0u; code < 0x80u; ++code) {
        uint32_t key = md_linux_evdev_from_mac_keycode(code);
        if (key == 0u) continue;
        CHECK(key < 256u && !used[key], "evdev key used twice");
        used[key] = true;
        mapped++;
    }
    CHECK(mapped >= 110u, "a full keyboard must be mapped");
}

static void test_keysyms(void) {
    CHECK(md_linux_keysym_from_codepoint('a') == 'a', "ASCII maps to itself");
    CHECK(md_linux_keysym_from_codepoint('~') == '~', "ASCII maps to itself");
    CHECK(md_linux_keysym_from_codepoint('\n') == 0xFF0Du, "newline is Return");
    CHECK(md_linux_keysym_from_codepoint('\t') == 0xFF09u, "tab is Tab");
    CHECK(md_linux_keysym_from_codepoint(0x7Fu) == 0xFF08u, "delete is BackSpace");
    CHECK(md_linux_keysym_from_codepoint(0x01u) == 0u, "control characters have no key");
    CHECK(md_linux_keysym_from_codepoint(0xE9u) == 0xE9u, "Latin-1 maps to itself");
    CHECK(md_linux_keysym_from_codepoint(0x20ACu) == 0x010020ACu, "Unicode keysym");
}

static void test_input_without_session(void) {
    MdKeyEvent key = {.mac_keycode = 0x00u, .is_down = 1u, .modifiers = 0u};
    CHECK(md_linux_inject_key(&key) != MD_OK, "a key has nowhere to go");
    CHECK(md_linux_inject_text("abc", 3u) != MD_OK, "text has nowhere to go");
    MdMouseEvent move = {.action = MD_MOUSE_MOVE_ABS, .x = 100, .y = 100};
    CHECK(md_linux_inject_mouse(&move) != MD_OK, "a move has nowhere to go");
    md_linux_release_held_inputs();
    md_linux_forget_held_inputs();
}

/* =========================================================================
 * Encoder
 * ========================================================================= */

typedef struct NalSummary {
    unsigned vps;
    unsigned sps;
    unsigned pps;
    unsigned idr_slices;
    unsigned other_slices;
    unsigned unknown;
    const uint8_t *sps_data; /* after the NAL header */
    size_t sps_len;
} NalSummary;

static size_t next_start_code(const uint8_t *data, size_t len, size_t from) {
    for (size_t i = from; i + 3u <= len; ++i) {
        if (data[i] == 0u && data[i + 1u] == 0u && data[i + 2u] == 1u) return i;
    }
    return len;
}

static NalSummary scan_annex_b(MdVideoCodec codec, const uint8_t *data, size_t len) {
    NalSummary out = {0};
    size_t at = next_start_code(data, len, 0u);
    while (at + 5u < len) {
        size_t nal = at + 3u;
        size_t end = next_start_code(data, len, nal);
        if (codec == MD_CODEC_H264) {
            unsigned type = data[nal] & 0x1Fu;
            if (type == 7u) {
                out.sps++;
                out.sps_data = data + nal + 1u;
                out.sps_len = end - nal - 1u;
            } else if (type == 8u) {
                out.pps++;
            } else if (type == 5u) {
                out.idr_slices++;
            } else if (type == 1u) {
                out.other_slices++;
            } else if (type != 6u && type != 9u) {
                out.unknown++;
            }
        } else {
            unsigned type = (data[nal] >> 1u) & 0x3Fu;
            if (type == 32u) {
                out.vps++;
            } else if (type == 33u) {
                out.sps++;
                out.sps_data = data + nal + 2u;
                out.sps_len = end - nal - 2u;
            } else if (type == 34u) {
                out.pps++;
            } else if (type == 19u || type == 20u) {
                out.idr_slices++;
            } else if (type <= 9u) {
                out.other_slices++;
            } else if (type != 35u && type != 39u && type != 40u) {
                out.unknown++;
            }
        }
        at = end;
    }
    return out;
}

typedef struct BitReader {
    uint8_t data[256];
    size_t bits;
    size_t pos;
} BitReader;

/* Copy a NAL payload without its emulation prevention bytes. */
static void bit_reader_init(BitReader *r, const uint8_t *data, size_t len) {
    size_t n = 0u;
    unsigned zeros = 0u;
    for (size_t i = 0u; i < len && n < sizeof(r->data); ++i) {
        if (zeros >= 2u && data[i] == 3u) {
            zeros = 0u;
            continue;
        }
        zeros = data[i] == 0u ? zeros + 1u : 0u;
        r->data[n++] = data[i];
    }
    r->bits = n * 8u;
    r->pos = 0u;
}

static uint32_t read_bits(BitReader *r, unsigned count) {
    uint32_t v = 0u;
    for (unsigned i = 0u; i < count; ++i, ++r->pos) {
        uint32_t bit = r->pos < r->bits ? (r->data[r->pos / 8u] >> (7u - r->pos % 8u)) & 1u : 0u;
        v = (v << 1u) | bit;
    }
    return v;
}

static uint32_t read_ue(BitReader *r) {
    unsigned zeros = 0u;
    while (zeros < 31u && r->pos < r->bits && read_bits(r, 1u) == 0u) zeros++;
    return (1u << zeros) - 1u + read_bits(r, zeros);
}

/* The picture size a decoder shows, after cropping. */
static void sps_picture_size(MdVideoCodec codec, const NalSummary *nal, uint32_t *w, uint32_t *h) {
    BitReader r;
    bit_reader_init(&r, nal->sps_data, nal->sps_len);
    uint32_t left = 0u;
    uint32_t right = 0u;
    uint32_t top = 0u;
    uint32_t bottom = 0u;
    if (codec == MD_CODEC_H264) {
        uint32_t profile = read_bits(&r, 8u);
        (void)read_bits(&r, 16u); /* constraints and level */
        (void)read_ue(&r);        /* id */
        if (profile == 100u) {
            (void)read_ue(&r); /* chroma format */
            (void)read_ue(&r); /* luma depth */
            (void)read_ue(&r); /* chroma depth */
            (void)read_bits(&r, 2u);
        }
        (void)read_ue(&r); /* log2_max_frame_num */
        if (read_ue(&r) == 0u) (void)read_ue(&r);
        (void)read_ue(&r); /* reference frames */
        (void)read_bits(&r, 1u);
        *w = (read_ue(&r) + 1u) * 16u;
        *h = (read_ue(&r) + 1u) * 16u;
        (void)read_bits(&r, 2u); /* frame_mbs_only, direct_8x8 */
    } else {
        (void)read_bits(&r, 8u);                                  /* ids and sub-layers */
        for (unsigned i = 0u; i < 12u; ++i) (void)read_bits(&r, 8u); /* profile, tier and level */
        (void)read_ue(&r);                                        /* id */
        (void)read_ue(&r);                                        /* chroma format */
        *w = read_ue(&r);
        *h = read_ue(&r);
    }
    if (read_bits(&r, 1u) != 0u) {
        left = read_ue(&r);
        right = read_ue(&r);
        top = read_ue(&r);
        bottom = read_ue(&r);
    }
    *w -= (left + right) * 2u;
    *h -= (top + bottom) * 2u;
}

/* A gradient that scrolls, so later frames carry real changes. */
static void paint(uint8_t *px, uint16_t w, uint16_t h, unsigned step) {
    for (size_t y = 0u; y < h; ++y) {
        for (size_t x = 0u; x < w; ++x) {
            uint8_t *p = px + (y * w + x) * 4u;
            p[0] = (uint8_t)(x + step * 7u);
            p[1] = (uint8_t)(y + step * 3u);
            p[2] = (uint8_t)((x ^ y) + step);
            p[3] = 0xFFu;
        }
    }
}

static void check_stream(MdVideoCodec codec, uint16_t src_w, uint16_t src_h, uint16_t w, uint16_t h) {
    enum { FRAMES = 12, FORCED = 7 };
    MdLinuxEncoder *enc = NULL;
    CHECK(md_linux_encoder_create(codec, w, h, 60u, 8000u, &enc) == MD_OK, "encoder create");
    uint8_t *px = malloc((size_t)src_w * src_h * 4u);
    if (px == NULL) md_linux_encoder_destroy(enc);
    CHECK(px != NULL, "out of memory");
    MdLinuxImage img = {.drm_format = DRM_FORMAT_XRGB8888, .width = src_w, .height = src_h,
                        .stride = (uint32_t)src_w * 4u, .dmabuf_fd = -1, .data = px};

    const char *problem = NULL;
    if (md_linux_encoder_codec(enc) != codec) problem = "encoder chose another codec";
    for (unsigned i = 0u; i < FRAMES && problem == NULL; ++i) {
        paint(px, src_w, src_h, i);
        if (i == 5u) md_linux_encoder_set_rate(enc, 3000u, 30u);
        const uint8_t *data = NULL;
        size_t len = 0u;
        bool key = false;
        if (md_linux_encoder_load(enc, &img) != MD_OK) {
            problem = "load";
            break;
        }
        if (md_linux_encoder_encode(enc, i == FORCED, &data, &len, &key) != MD_OK) {
            problem = "encode";
            break;
        }
        NalSummary nal = scan_annex_b(codec, data, len);
        bool want_key = i == 0u || i == FORCED;
        if (len < 6u || next_start_code(data, len, 0u) > 1u) {
            problem = "a frame must start with a start code";
        } else if (nal.unknown != 0u) {
            problem = "unexpected NAL unit";
        } else if (key != want_key) {
            problem = "only the first and the forced frame are keyframes";
        } else if (want_key) {
            /* A viewer that joins or lost data starts decoding here. */
            if (nal.sps != 1u || nal.pps != 1u || nal.vps != (codec == MD_CODEC_HEVC ? 1u : 0u)) {
                problem = "a keyframe must carry its parameter sets";
            } else if (nal.idr_slices == 0u || nal.other_slices != 0u) {
                problem = "a keyframe must be an IDR picture";
            } else {
                uint32_t got_w = 0u;
                uint32_t got_h = 0u;
                sps_picture_size(codec, &nal, &got_w, &got_h);
                if (got_w != w || got_h != h) problem = "wrong picture size in the SPS";
            }
        } else if (nal.idr_slices != 0u || nal.other_slices == 0u) {
            problem = "a delta frame must not be an IDR picture";
        }
    }
    free(px);
    md_linux_encoder_destroy(enc);
    if (problem != NULL) fprintf(stderr, "  %ux%u to %ux%u\n", src_w, src_h, w, h);
    CHECK(problem == NULL, problem);
}

static void check_codec(MdVideoCodec codec) {
    check_stream(codec, 1280u, 720u, 1280u, 720u);
    check_stream(codec, 1920u, 1080u, 1920u, 1080u); /* 1080 needs cropping */
    check_stream(codec, 1920u, 1200u, 1366u, 854u);  /* scaled, on no block boundary */
    uint16_t max_w = 0u;
    uint16_t max_h = 0u;
    CHECK(md_linux_encoder_supports(codec, &max_w, &max_h), "encoder went away");
    CHECK(max_w > 0u && max_h > 0u && max_w <= MD_LINUX_MAX_DIM && max_h <= MD_LINUX_MAX_DIM,
          "largest picture");
    if (max_w >= 3840u && max_h >= 2160u) check_stream(codec, 3840u, 2160u, 3840u, 2160u);
}

static void test_encoder_h264(void) {
    SKIP_UNLESS(md_linux_encoder_supports(MD_CODEC_H264, NULL, NULL), "no H.264 hardware encoder");
    check_codec(MD_CODEC_H264);
}

static void test_encoder_hevc(void) {
    SKIP_UNLESS(md_linux_encoder_supports(MD_CODEC_HEVC, NULL, NULL), "no HEVC hardware encoder");
    check_codec(MD_CODEC_HEVC);
}

/* =========================================================================
 * Waking a blank screen, against a stand-in for the bus, GNOME Shell and logind
 * ========================================================================= */

#define DESKTOP_SESSION "/org/freedesktop/login1/session/_32"
#define SSH_SESSION     "/org/freedesktop/login1/session/_35"
#define MAX_BUS_PEERS   4u

typedef enum FakeLogind { LOGIND_ANSWERS, LOGIND_MISSING, LOGIND_SILENT } FakeLogind;

static char g_bus_address[128];

typedef struct FakeDesktop {
    bool blank;
    bool desktop_locked;
    bool ssh_locked;
    FakeLogind logind;

    unsigned woken; /* SetActive(false) calls */
    unsigned opened; /* CreateSession calls */
    _Atomic bool stop;
    DBusServer *server;
    DBusWatch *watch;
    DBusConnection *peers[MAX_BUS_PEERS];
    size_t peer_count;
    pthread_t thread;
} FakeDesktop;

static dbus_bool_t fake_add_watch(DBusWatch *watch, void *data) {
    ((FakeDesktop *)data)->watch = watch;
    return TRUE;
}

static void fake_remove_watch(DBusWatch *watch, void *data) {
    (void)watch;
    ((FakeDesktop *)data)->watch = NULL;
}

static void fake_new_peer(DBusServer *server, DBusConnection *conn, void *data) {
    (void)server;
    FakeDesktop *d = data;
    if (d->peer_count < MAX_BUS_PEERS) d->peers[d->peer_count++] = dbus_connection_ref(conn);
}

static void put_session(DBusMessageIter *list, const char *id, const char *path) {
    DBusMessageIter item;
    (void)dbus_message_iter_open_container(list, DBUS_TYPE_STRUCT, NULL, &item);
    (void)dbus_message_iter_append_basic(&item, DBUS_TYPE_STRING, &id);
    (void)dbus_message_iter_append_basic(&item, DBUS_TYPE_OBJECT_PATH, &path);
    (void)dbus_message_iter_close_container(list, &item);
}

static void put_property(const FakeDesktop *d, DBusMessage *msg, DBusMessage *reply) {
    DBusMessageIter it;
    DBusMessageIter variant;
    dbus_message_iter_init_append(reply, &it);
    if (dbus_message_has_path(msg, "/org/freedesktop/login1/user/self")) {
        DBusMessageIter list;
        (void)dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "a(so)", &variant);
        (void)dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "(so)", &list);
        put_session(&list, "5", SSH_SESSION);
        put_session(&list, "2", DESKTOP_SESSION);
        (void)dbus_message_iter_close_container(&variant, &list);
    } else {
        dbus_bool_t locked = dbus_message_has_path(msg, DESKTOP_SESSION) ? d->desktop_locked
                                                                         : d->ssh_locked;
        (void)dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "b", &variant);
        (void)dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &locked);
    }
    (void)dbus_message_iter_close_container(&it, &variant);
}

static void fake_answer(FakeDesktop *d, DBusConnection *conn, DBusMessage *msg) {
    if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL ||
        dbus_message_get_no_reply(msg)) {
        return;
    }
    bool property = dbus_message_is_method_call(msg, DBUS_INTERFACE_PROPERTIES, "Get") != FALSE;
    if (property && d->logind == LOGIND_SILENT) return;
    DBusMessage *reply = dbus_message_new_method_return(msg);
    if (dbus_message_has_member(msg, "Hello")) {
        const char *name = ":1.1";
        (void)dbus_message_append_args(reply, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
    } else if (dbus_message_has_member(msg, "GetActive")) {
        dbus_bool_t active = d->blank ? TRUE : FALSE;
        (void)dbus_message_append_args(reply, DBUS_TYPE_BOOLEAN, &active, DBUS_TYPE_INVALID);
    } else if (dbus_message_has_member(msg, "SetActive")) {
        dbus_bool_t active = TRUE;
        (void)dbus_message_get_args(msg, NULL, DBUS_TYPE_BOOLEAN, &active, DBUS_TYPE_INVALID);
        if (!active) d->woken++;
    } else if (property && d->logind == LOGIND_ANSWERS) {
        put_property(d, msg, reply);
    } else {
        if (dbus_message_has_member(msg, "CreateSession")) d->opened++;
        dbus_message_unref(reply);
        reply = dbus_message_new_error(msg, DBUS_ERROR_SERVICE_UNKNOWN, "not on this desktop");
    }
    (void)dbus_connection_send(conn, reply, NULL);
    dbus_message_unref(reply);
    dbus_connection_flush(conn);
}

static void *fake_desktop_thread(void *arg) {
    FakeDesktop *d = arg;
    while (!atomic_load(&d->stop)) {
        if (d->watch != NULL) (void)dbus_watch_handle(d->watch, DBUS_WATCH_READABLE);
        for (size_t i = 0u; i < d->peer_count; ++i) {
            (void)dbus_connection_read_write(d->peers[i], 0);
            DBusMessage *msg = NULL;
            while ((msg = dbus_connection_pop_message(d->peers[i])) != NULL) {
                fake_answer(d, d->peers[i], msg);
                dbus_message_unref(msg);
            }
        }
        sleep_ms(1);
    }
    return NULL;
}

/* Try to open a session on the stand-in desktop, which never grants one. */
static bool open_on(FakeDesktop *d) {
    d->server = dbus_server_listen(g_bus_address, NULL);
    if (d->server == NULL) return false;
    dbus_server_set_new_connection_function(d->server, fake_new_peer, d, NULL);
    bool ok = dbus_server_set_watch_functions(d->server, fake_add_watch, fake_remove_watch, NULL, d,
                                              NULL) != FALSE &&
              pthread_create(&d->thread, NULL, fake_desktop_thread, d) == 0;
    if (ok) {
        MdLinuxSession *session = NULL;
        MdLinuxStreamInfo info;
        ok = md_linux_session_open("/nonexistent", false, -1, &session, &info) != MD_OK;
        atomic_store(&d->stop, true);
        (void)pthread_join(d->thread, NULL);
    }
    for (size_t i = 0u; i < d->peer_count; ++i) {
        dbus_connection_close(d->peers[i]);
        dbus_connection_unref(d->peers[i]);
    }
    dbus_server_disconnect(d->server);
    dbus_server_unref(d->server);
    return ok && d->opened == 1u;
}

/* SetActive(false) also unlocks a locked GNOME desktop, so it may be sent only when nothing is
 * locked, whichever session the relay was started from. */
static void test_blank_screen(void) {
    (void)setenv("FASTCONTROL_SCREEN_BACKEND", "mutter", 1);
    (void)dbus_threads_init_default();
    FakeDesktop awake = {.blank = false};
    CHECK(open_on(&awake) && awake.woken == 0u, "a lit screen is left alone");
    FakeDesktop blank = {.blank = true};
    CHECK(open_on(&blank) && blank.woken == 1u, "a blank screen is woken before the session opens");
    FakeDesktop locked = {.blank = true, .desktop_locked = true};
    CHECK(open_on(&locked) && locked.woken == 0u, "a locked desktop must stay locked");
    FakeDesktop other = {.blank = true, .ssh_locked = true};
    CHECK(open_on(&other) && other.woken == 0u, "any locked session counts");
    FakeDesktop unknown = {.blank = true, .logind = LOGIND_MISSING};
    CHECK(open_on(&unknown) && unknown.woken == 0u, "without logind it may be locked");
    FakeDesktop silent = {.blank = true, .logind = LOGIND_SILENT};
    uint64_t t0 = md_now_us();
    CHECK(open_on(&silent) && silent.woken == 0u, "a silent logind may hide a lock");
    CHECK(md_now_us() - t0 < 3000000u, "opening must not hang on logind");
    (void)unsetenv("FASTCONTROL_SCREEN_BACKEND");
}

/* =========================================================================
 * Host lifecycle
 * ========================================================================= */

static void remove_dir(const char *path) {
    DIR *dir = opendir(path);
    if (dir == NULL) return;
    const struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char child[1024];
        int n = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        if (n > 0 && (size_t)n < sizeof(child) && unlink(child) != 0) remove_dir(child);
    }
    (void)closedir(dir);
    (void)rmdir(path);
}

static bool connect_viewer(ScreenHost *sh, const MdIdentity *id, uint64_t seq, MdTransport **out) {
    char x[64];
    char e[64];
    char host_x[64] = {0};
    char host_e[64] = {0};
    uint64_t seq_floor = 0u;
    size_t len = 0u;
    MdClientTransportConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (md_b64url_encode(id->x25519_pk, MD_KEY_LEN, x, sizeof(x)) != MD_OK ||
        md_b64url_encode(id->ed25519_pk, MD_ED25519_PK_LEN, e, sizeof(e)) != MD_OK ||
        screen_host_bootstrap_client(sh, x, e, "Test viewer", host_x, host_e, &seq_floor) !=
            STATUS_OK ||
        md_b64url_decode(host_x, cfg.host_x25519_pk, MD_KEY_LEN, &len) != MD_OK) {
        return false;
    }
    cfg.client_identity = id;
    (void)snprintf(cfg.device_name, sizeof(cfg.device_name), "Test viewer");
    (void)snprintf(cfg.paths[0].host, sizeof(cfg.paths[0].host), "127.0.0.1");
    cfg.paths[0].port = screen_host_udp_port(sh);
    cfg.paths[0].kind = MD_PATH_LAN;
    cfg.path_count = 1u;
    cfg.initial_stream.target_width = 1280u;
    cfg.initial_stream.target_height = 720u;
    cfg.initial_stream.target_fps = 60u;
    cfg.initial_stream.max_bitrate_kbps = 8000u;
    cfg.initial_stream.codec = MD_CODEC_HEVC;
    cfg.initial_handshake_seq = seq_floor + seq;
    if (md_transport_client_create(&cfg, out) != MD_OK) return false;
    if (md_transport_client_connect(*out) == MD_OK) return true;
    md_transport_destroy(*out);
    *out = NULL;
    return false;
}

/* A viewer on a machine with no desktop session: the host keeps retrying in the background, takes
 * the viewer's input without harm, and still stops at once. */
static void test_host_without_desktop(void) {
    SKIP_UNLESS(md_linux_capture_supported(), "no hardware encoder");
    char home[] = "/tmp/fc_screen_linux_XXXXXX";
    CHECK(mkdtemp(home) != NULL, "mkdtemp");
    MdIdentity viewer;
    CHECK(md_identity_generate(&viewer) == MD_OK, "viewer identity");

    ScreenHost *sh = screen_host_create(NULL, 0u, home, "linux-test", "0123456789ab");
    CHECK(sh != NULL, "host create");
    CHECK(screen_host_start(sh) == STATUS_OK, "host start");
    CHECK(screen_host_available(sh), "host available");
    CHECK(screen_host_udp_port(sh) != 0u, "host port");

    for (uint64_t round = 1u; round <= 3u; ++round) {
        MdTransport *tr = NULL;
        CHECK(connect_viewer(sh, &viewer, round, &tr), "viewer connect");
        uint8_t msg[32];
        size_t len = 0u;
        MdKeyEvent key = {.mac_keycode = 0x00u, .is_down = 1u, .modifiers = 0u};
        CHECK(md_input_encode_key(&key, msg, sizeof(msg), &len) == MD_OK, "encode key");
        (void)md_transport_client_send_ctrl(tr, MD_CTRL_INPUT_KEY, msg, len);
        (void)md_transport_client_send_ctrl(tr, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)"hi", 2u);
        sleep_ms(200);
        ScreenHostMetrics m;
        memset(&m, 0, sizeof(m));
        screen_host_get_metrics(sh, &m);
        CHECK(m.available, "host stays available");
        if (round == 2u) screen_host_disconnect_session(sh);
        md_transport_client_disconnect(tr);
        md_transport_destroy(tr);
        sleep_ms(100);
    }

    uint64_t t0 = md_now_us();
    screen_host_stop(sh);
    CHECK(md_now_us() - t0 < 2000000u, "host must stop at once");
    screen_host_destroy(sh);
    md_identity_wipe(&viewer);
    remove_dir(home);
}

int main(void) {
    char bus_dir[] = "/tmp/fc_screen_bus_XXXXXX";
    if (mkdtemp(bus_dir) == NULL) return 1;
    (void)snprintf(g_bus_address, sizeof(g_bus_address), "unix:path=%s/bus", bus_dir);
    (void)setenv("DBUS_SESSION_BUS_ADDRESS", g_bus_address, 1);
    (void)setenv("DBUS_SYSTEM_BUS_ADDRESS", g_bus_address, 1);
    (void)unsetenv("FASTCONTROL_SCREEN_BACKEND");
    RUN_TEST(test_keycodes);
    RUN_TEST(test_keysyms);
    RUN_TEST(test_input_without_session);
    RUN_TEST(test_encoder_h264);
    RUN_TEST(test_encoder_hevc);
    RUN_TEST(test_blank_screen);
    RUN_TEST(test_host_without_desktop);
    remove_dir(bus_dir);
    printf("\n%d passed, %d failed, %d skipped\n", g_pass, g_fail, g_skip);
    return g_fail == 0 ? 0 : 1;
}
