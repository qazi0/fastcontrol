/*
 * fastcontrol: Linux Compositor Session (screen cast, input and clipboard over D-Bus)
 *
 * Two backends share one implementation, because GNOME's portal is a thin layer over Mutter's
 * RemoteDesktop and ScreenCast API: the methods match, and only argument types and the way a
 * session is addressed differ.
 *
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#include "md_linux_internal.h"

#include "screen/md_wire.h"

#include <dbus/dbus.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MUTTER_RD         "org.gnome.Mutter.RemoteDesktop"
#define MUTTER_RD_PATH    "/org/gnome/Mutter/RemoteDesktop"
#define MUTTER_RD_SESSION "org.gnome.Mutter.RemoteDesktop.Session"
#define MUTTER_SC         "org.gnome.Mutter.ScreenCast"
#define MUTTER_SC_PATH    "/org/gnome/Mutter/ScreenCast"
#define MUTTER_SC_SESSION "org.gnome.Mutter.ScreenCast.Session"
#define MUTTER_SC_STREAM  "org.gnome.Mutter.ScreenCast.Stream"
#define PORTAL            "org.freedesktop.portal.Desktop"
#define PORTAL_PATH       "/org/freedesktop/portal/desktop"
#define PORTAL_RD         "org.freedesktop.portal.RemoteDesktop"
#define PORTAL_SC         "org.freedesktop.portal.ScreenCast"
#define PORTAL_CLIPBOARD  "org.freedesktop.portal.Clipboard"
#define PORTAL_SESSION    "org.freedesktop.portal.Session"
#define PORTAL_REQUEST    "org.freedesktop.portal.Request"

#define MUTTER_DISPLAYS   "org.gnome.Mutter.DisplayConfig"
/* GNOME Shell itself; org.gnome.ScreenSaver is a separate process that forwards to it. */
#define SHELL_SHIELD      "org.gnome.Shell.ScreenShield"
#define SHELL_SAVER       "org.gnome.ScreenSaver"
#define SHELL_SAVER_PATH  "/org/gnome/ScreenSaver"
#define LOGIND            "org.freedesktop.login1"
#define LOGIND_SELF       "/org/freedesktop/login1/user/self"
#define LOGIND_USER       "org.freedesktop.login1.User"
#define LOGIND_SESSION    "org.freedesktop.login1.Session"

#define MUTTER_CURSOR_EMBEDDED 1u
#define MUTTER_CURSOR_METADATA 2u
#define MUTTER_AXIS_CONTINUOUS 8u
#define PORTAL_CURSOR_EMBEDDED 2u
#define PORTAL_CURSOR_METADATA 4u
#define PORTAL_KEYBOARD_POINTER 3u
#define PORTAL_SOURCE_MONITOR   1u
#define PORTAL_PERSIST_UNTIL_REVOKED 2u
#define PORTAL_RESPONSE_CANCELLED    1u

#define CALL_TIMEOUT_MS 10000
#define ASK_TIMEOUT_MS  1000
#define NO_TIMEOUT      (-1)
/* A session the portal remembers starts well within this. */
#define DIALOG_NOTICE_MS 2000
#define PATH_CAP        256u
#define RESTORE_TOKEN_FILE "screen_portal_token"
#define RESTORE_TOKEN_CAP  512u

#define MAX_TRANSFERS     8u
#define TRANSFER_MAX      ((size_t)MD_MAX_CTRL_PAYLOAD)
#define MAX_OWN_MIMES     8u
#define MIME_CAP          64u
/* The compositor announces the clipboard's existing content when a session starts; only what
 * is copied after that is news. */
#define CLIPBOARD_SEED_US 700000u

typedef enum TransferKind { TRANSFER_IDLE = 0, TRANSFER_READ, TRANSFER_WRITE } TransferKind;

typedef struct Transfer {
    TransferKind kind;
    dbus_uint32_t call_serial; /* reply that brings the descriptor; 0 once it arrived */
    dbus_uint32_t selection_serial;
    int fd;
    uint8_t *data;
    size_t len;
    size_t done;
} Transfer;

struct MdLinuxSession {
    DBusConnection *conn;
    MdLinuxBackend backend;
    char session_path[PATH_CAP];
    char stream_path[PATH_CAP]; /* Mutter only */
    uint32_t node_id;
    bool closed;
    bool lost; /* with closed: nobody asked for it */
    bool displays_changed;
    bool clipboard;
    uint64_t seeded_us; /* clipboard offers before this are old content */
    uint16_t frame_w;
    uint16_t frame_h;
    Transfer transfers[MAX_TRANSFERS];
};

/* Guards the open session, its bus connection and the clipboard state. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static MdLinuxSession *g_session = NULL;

static struct {
    bool viewer;
    bool watching;
    bool own_pending; /* set before the session was up; offered once it is */
    char own_mimes[MAX_OWN_MIMES][MIME_CAP];
    size_t own_mime_count;
    uint8_t *own_data;
    size_t own_len;
    uint8_t *host_text;
    size_t host_len;
    int64_t host_gen;
    int64_t acked_gen;
} g_clip;

MdLinuxBackend md_linux_backend(void) {
    const char *name = getenv("FASTCONTROL_SCREEN_BACKEND");
    return (name != NULL && strcmp(name, "mutter") == 0) ? MD_LINUX_BACKEND_MUTTER
                                                         : MD_LINUX_BACKEND_PORTAL;
}

/* =========================================================================
 * D-Bus message helpers
 * ========================================================================= */

static DBusMessage *new_call(const char *service, const char *path, const char *iface,
                             const char *method) {
    return dbus_message_new_method_call(service, path, iface, method);
}

static void dict_open(DBusMessageIter *args, DBusMessageIter *dict) {
    (void)dbus_message_iter_open_container(args, DBUS_TYPE_ARRAY, "{sv}", dict);
}

static void dict_put(DBusMessageIter *dict, const char *key, int type, const void *value) {
    char signature[2] = {(char)type, '\0'};
    DBusMessageIter entry;
    DBusMessageIter variant;
    (void)dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    (void)dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    (void)dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, signature, &variant);
    (void)dbus_message_iter_append_basic(&variant, type, value);
    (void)dbus_message_iter_close_container(&entry, &variant);
    (void)dbus_message_iter_close_container(dict, &entry);
}

static void dict_put_u32(DBusMessageIter *dict, const char *key, uint32_t value) {
    dbus_uint32_t v = value;
    dict_put(dict, key, DBUS_TYPE_UINT32, &v);
}

static void dict_put_str(DBusMessageIter *dict, const char *key, const char *value) {
    dict_put(dict, key, DBUS_TYPE_STRING, &value);
}

static void append_empty_dict(DBusMessageIter *args) {
    DBusMessageIter dict;
    dict_open(args, &dict);
    (void)dbus_message_iter_close_container(args, &dict);
}

/* Position value on the variant stored under key in the a{sv} that iter points at. */
static bool dict_find(DBusMessageIter *iter, const char *key, DBusMessageIter *value) {
    if (dbus_message_iter_get_arg_type(iter) != DBUS_TYPE_ARRAY) return false;
    DBusMessageIter dict;
    dbus_message_iter_recurse(iter, &dict);
    while (dbus_message_iter_get_arg_type(&dict) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry;
        const char *name = NULL;
        dbus_message_iter_recurse(&dict, &entry);
        dbus_message_iter_get_basic(&entry, &name);
        if (strcmp(name, key) == 0 && dbus_message_iter_next(&entry) &&
            dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
            dbus_message_iter_recurse(&entry, value);
            return true;
        }
        (void)dbus_message_iter_next(&dict);
    }
    return false;
}

static bool read_string(DBusMessageIter *iter, char *out, size_t cap) {
    int type = dbus_message_iter_get_arg_type(iter);
    if (type != DBUS_TYPE_STRING && type != DBUS_TYPE_OBJECT_PATH) return false;
    const char *value = NULL;
    dbus_message_iter_get_basic(iter, &value);
    int n = snprintf(out, cap, "%s", value);
    return n >= 0 && (size_t)n < cap;
}

static bool add_match(DBusConnection *conn, const char *rule) {
    /* Without an error argument libdbus does not wait for the bus to answer. */
    dbus_bus_add_match(conn, rule, NULL);
    return dbus_connection_get_is_connected(conn) != FALSE;
}

/* =========================================================================
 * Blocking calls, used only while a session is being opened
 * ========================================================================= */

static void handle_message(MdLinuxSession *s, DBusMessage *msg);

/* Wait for one message that matches, handing every other message to the session. Exactly one
 * of reply_serial and signal_member is used. */
static MdStatus wait_message(MdLinuxSession *s, int cancel_fd, int timeout_ms,
                             dbus_uint32_t reply_serial, const char *signal_path,
                             const char *signal_member, DBusMessage **out) {
    uint64_t deadline = md_now_us() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000u;
    int fd = -1;
    if (!dbus_connection_get_unix_fd(s->conn, &fd)) return MD_ERR_IO;

    for (;;) {
        if (!dbus_connection_read_write(s->conn, 0)) return MD_ERR_IO;
        DBusMessage *msg = NULL;
        while ((msg = dbus_connection_pop_message(s->conn)) != NULL) {
            bool match = signal_member != NULL
                             ? (dbus_message_get_type(msg) == DBUS_MESSAGE_TYPE_SIGNAL &&
                                dbus_message_has_path(msg, signal_path) &&
                                dbus_message_has_member(msg, signal_member))
                             : dbus_message_get_reply_serial(msg) == reply_serial;
            if (match) {
                *out = msg;
                return MD_OK;
            }
            (void)pthread_mutex_lock(&g_lock);
            handle_message(s, msg);
            (void)pthread_mutex_unlock(&g_lock);
            dbus_message_unref(msg);
            if (s->closed) return MD_ERR_IO;
        }

        int wait_ms = -1;
        if (timeout_ms != NO_TIMEOUT) {
            uint64_t now = md_now_us();
            if (now >= deadline) return MD_ERR_TIMEOUT;
            wait_ms = (int)((deadline - now) / 1000u) + 1;
        }
        struct pollfd fds[2] = {{.fd = fd, .events = POLLIN}, {.fd = cancel_fd, .events = POLLIN}};
        if (dbus_connection_has_messages_to_send(s->conn)) fds[0].events |= POLLOUT;
        if (poll(fds, 2u, wait_ms) < 0 && errno != EINTR) return MD_ERR_IO;
        if ((fds[1].revents & POLLIN) != 0) return MD_ERR_BUSY;
    }
}

/* Send msg (consumed) and wait for its reply, which may be an error. */
static MdStatus exchange(MdLinuxSession *s, int cancel_fd, int timeout_ms, DBusMessage *msg,
                         DBusMessage **out_reply) {
    dbus_uint32_t serial = 0u;
    bool sent = dbus_connection_send(s->conn, msg, &serial) != FALSE;
    dbus_message_unref(msg);
    if (!sent) return MD_ERR_NOMEM;
    return wait_message(s, cancel_fd, timeout_ms, serial, NULL, NULL, out_reply);
}

/* Send msg (consumed) and wait for a successful reply. */
static MdStatus call(MdLinuxSession *s, int cancel_fd, DBusMessage *msg, DBusMessage **out_reply) {
    *out_reply = NULL;
    if (msg == NULL) return MD_ERR_NOMEM;
    char member[96];
    (void)snprintf(member, sizeof(member), "%s", dbus_message_get_member(msg));

    DBusMessage *reply = NULL;
    MdStatus st = exchange(s, cancel_fd, CALL_TIMEOUT_MS, msg, &reply);
    if (st == MD_ERR_TIMEOUT) fprintf(stderr, "screen: no answer to %s\n", member);
    if (st != MD_OK) return st;
    DBusError err;
    dbus_error_init(&err);
    if (dbus_set_error_from_message(&err, reply)) {
        fprintf(stderr, "screen: %s failed: %s\n", member, err.message);
        dbus_error_free(&err);
        dbus_message_unref(reply);
        return MD_ERR_IO;
    }
    *out_reply = reply;
    return MD_OK;
}

/* Same, for a call whose reply is one object path or nothing of interest. */
static MdStatus call_for_path(MdLinuxSession *s, int cancel_fd, DBusMessage *msg, char *out_path) {
    DBusMessage *reply = NULL;
    MdStatus st = call(s, cancel_fd, msg, &reply);
    if (st != MD_OK) return st;
    DBusMessageIter it;
    if (out_path != NULL &&
        (!dbus_message_iter_init(reply, &it) || !read_string(&it, out_path, PATH_CAP))) {
        st = MD_ERR_PROTOCOL;
    }
    dbus_message_unref(reply);
    return st;
}

/* *out_value stays valid until the caller drops *out_reply. */
static MdStatus get_property(MdLinuxSession *s, int cancel_fd, const char *service,
                             const char *path, const char *iface, const char *name,
                             DBusMessage **out_reply, DBusMessageIter *out_value) {
    DBusMessage *msg = new_call(service, path, DBUS_INTERFACE_PROPERTIES, "Get");
    if (msg == NULL) return MD_ERR_NOMEM;
    (void)dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &name,
                                   DBUS_TYPE_INVALID);
    MdStatus st = call(s, cancel_fd, msg, out_reply);
    if (st != MD_OK) return st;
    DBusMessageIter it;
    if (!dbus_message_iter_init(*out_reply, &it) ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_VARIANT) {
        dbus_message_unref(*out_reply);
        *out_reply = NULL;
        return MD_ERR_PROTOCOL;
    }
    dbus_message_iter_recurse(&it, out_value);
    return MD_OK;
}

/* Learn when the service behind the session goes away. Only once it has answered: starting it
 * changes its owner too. */
static bool watch_service(MdLinuxSession *s) {
    char rule[256];
    (void)snprintf(rule, sizeof(rule),
                   "type='signal',interface='" DBUS_INTERFACE_DBUS
                   "',member='NameOwnerChanged',arg0='%s'",
                   s->backend == MD_LINUX_BACKEND_MUTTER ? MUTTER_RD : PORTAL);
    return add_match(s->conn, rule);
}

/* =========================================================================
 * Waking a blank screen
 * ========================================================================= */

/* Ask (msg is consumed) something this desktop may have nobody to answer: failing is silent. */
static DBusMessage *ask(MdLinuxSession *s, int cancel_fd, DBusMessage *msg) {
    if (msg == NULL) return NULL;
    dbus_message_set_auto_start(msg, FALSE);
    DBusMessage *reply = NULL;
    if (exchange(s, cancel_fd, ASK_TIMEOUT_MS, msg, &reply) != MD_OK) return NULL;
    if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN) return reply;
    dbus_message_unref(reply);
    return NULL;
}

/* *out_value stays valid until the caller drops the reply. */
static DBusMessage *ask_property(MdLinuxSession *s, int cancel_fd, const char *path,
                                 const char *iface, const char *name, int type,
                                 DBusMessageIter *out_value) {
    DBusMessage *msg = new_call(LOGIND, path, DBUS_INTERFACE_PROPERTIES, "Get");
    if (msg == NULL) return NULL;
    (void)dbus_message_append_args(msg, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &name,
                                   DBUS_TYPE_INVALID);
    DBusMessage *reply = ask(s, cancel_fd, msg);
    if (reply == NULL) return NULL;
    DBusMessageIter it;
    if (dbus_message_iter_init(reply, &it) &&
        dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
        dbus_message_iter_recurse(&it, out_value);
        if (dbus_message_iter_get_arg_type(out_value) == type) return reply;
    }
    dbus_message_unref(reply);
    return NULL;
}

static bool session_unlocked(MdLinuxSession *logind, int cancel_fd, const char *path) {
    DBusMessageIter value;
    DBusMessage *reply = ask_property(logind, cancel_fd, path, LOGIND_SESSION, "LockedHint",
                                      DBUS_TYPE_BOOLEAN, &value);
    if (reply == NULL) return false;
    dbus_bool_t locked = TRUE;
    dbus_message_iter_get_basic(&value, &locked);
    dbus_message_unref(reply);
    return locked == FALSE;
}

/* True only when logind knows every session of this user to be unlocked. All of them, because the
 * relay may have been started from another one than the desktop, over SSH for example. */
static bool surely_unlocked(int cancel_fd) {
    DBusConnection *conn = dbus_bus_get_private(DBUS_BUS_SYSTEM, NULL);
    if (conn == NULL) return false;
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    MdLinuxSession logind = {.conn = conn}; /* only for waiting on this connection */
    DBusMessageIter value;
    DBusMessage *reply = ask_property(&logind, cancel_fd, LOGIND_SELF, LOGIND_USER, "Sessions",
                                      DBUS_TYPE_ARRAY, &value);
    bool unlocked = false;
    if (reply != NULL) {
        DBusMessageIter list;
        dbus_message_iter_recurse(&value, &list);
        unlocked = dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_STRUCT;
        while (unlocked && dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_STRUCT) {
            DBusMessageIter item; /* id, object path */
            char path[PATH_CAP];
            dbus_message_iter_recurse(&list, &item);
            unlocked = dbus_message_iter_next(&item) && read_string(&item, path, sizeof(path)) &&
                       session_unlocked(&logind, cancel_fd, path);
            (void)dbus_message_iter_next(&list);
        }
        dbus_message_unref(reply);
    }
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
    return unlocked;
}

/* GNOME refuses new sessions while the screen is blank, even when it is not locked, and only a
 * session can send the pointer motion that would wake it. SetActive(false) wakes it, but it also
 * unlocks a locked desktop without a password, so a desktop that may be locked is left alone. */
static void wake_blank_screen(MdLinuxSession *s, int cancel_fd) {
    DBusMessage *reply =
        ask(s, cancel_fd, new_call(SHELL_SHIELD, SHELL_SAVER_PATH, SHELL_SAVER, "GetActive"));
    if (reply == NULL) return;
    dbus_bool_t blank = FALSE;
    (void)dbus_message_get_args(reply, NULL, DBUS_TYPE_BOOLEAN, &blank, DBUS_TYPE_INVALID);
    dbus_message_unref(reply);
    if (!blank || !surely_unlocked(cancel_fd)) return;

    DBusMessage *msg = new_call(SHELL_SHIELD, SHELL_SAVER_PATH, SHELL_SAVER, "SetActive");
    if (msg == NULL) return;
    dbus_bool_t active = FALSE;
    (void)dbus_message_append_args(msg, DBUS_TYPE_BOOLEAN, &active, DBUS_TYPE_INVALID);
    reply = ask(s, cancel_fd, msg);
    if (reply != NULL) dbus_message_unref(reply);
}

/* =========================================================================
 * Opening a session through Mutter
 * ========================================================================= */

static MdStatus mutter_session_id(MdLinuxSession *s, int cancel_fd, char *out, size_t cap) {
    DBusMessage *reply = NULL;
    DBusMessageIter value;
    MdStatus st = get_property(s, cancel_fd, MUTTER_RD, s->session_path, MUTTER_RD_SESSION,
                               "SessionId", &reply, &value);
    if (st != MD_OK) return st;
    if (!read_string(&value, out, cap)) st = MD_ERR_PROTOCOL;
    dbus_message_unref(reply);
    return st;
}

static MdStatus mutter_open(MdLinuxSession *s, bool embed_cursor, int cancel_fd) {
    MdStatus st = call_for_path(
        s, cancel_fd, new_call(MUTTER_RD, MUTTER_RD_PATH, MUTTER_RD, "CreateSession"),
        s->session_path);
    if (st != MD_OK) return st;

    char id[128];
    st = watch_service(s) ? mutter_session_id(s, cancel_fd, id, sizeof(id)) : MD_ERR_IO;
    if (st != MD_OK) return st;

    char cast_path[PATH_CAP];
    DBusMessageIter args;
    DBusMessageIter dict;
    DBusMessage *msg = new_call(MUTTER_SC, MUTTER_SC_PATH, MUTTER_SC, "CreateSession");
    if (msg == NULL) return MD_ERR_NOMEM;
    dbus_message_iter_init_append(msg, &args);
    dict_open(&args, &dict);
    dict_put_str(&dict, "remote-desktop-session-id", id);
    (void)dbus_message_iter_close_container(&args, &dict);
    st = call_for_path(s, cancel_fd, msg, cast_path);
    if (st != MD_OK) return st;

    msg = new_call(MUTTER_SC, cast_path, MUTTER_SC_SESSION, "RecordMonitor");
    if (msg == NULL) return MD_ERR_NOMEM;
    const char *primary = "";
    dbus_message_iter_init_append(msg, &args);
    (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &primary);
    dict_open(&args, &dict);
    dict_put_u32(&dict, "cursor-mode", embed_cursor ? MUTTER_CURSOR_EMBEDDED : MUTTER_CURSOR_METADATA);
    (void)dbus_message_iter_close_container(&args, &dict);
    st = call_for_path(s, cancel_fd, msg, s->stream_path);
    if (st != MD_OK) return st;

    char rule[PATH_CAP + 64u];
    (void)snprintf(rule, sizeof(rule), "type='signal',path='%s'", s->stream_path);
    if (!add_match(s->conn, rule)) return MD_ERR_IO;
    (void)snprintf(rule, sizeof(rule), "type='signal',path='%s'", s->session_path);
    if (!add_match(s->conn, rule)) return MD_ERR_IO;

    /* The signal can arrive before the reply to Start, so ask for it without waiting. */
    msg = new_call(MUTTER_RD, s->session_path, MUTTER_RD_SESSION, "Start");
    if (msg == NULL) return MD_ERR_NOMEM;
    bool sent = dbus_connection_send(s->conn, msg, NULL) != FALSE;
    dbus_message_unref(msg);
    if (!sent) return MD_ERR_NOMEM;
    DBusMessage *added = NULL;
    st = wait_message(s, cancel_fd, CALL_TIMEOUT_MS, 0u, s->stream_path, "PipeWireStreamAdded",
                      &added);
    if (st != MD_OK) return st;
    dbus_uint32_t node = 0u;
    if (!dbus_message_get_args(added, NULL, DBUS_TYPE_UINT32, &node, DBUS_TYPE_INVALID)) {
        st = MD_ERR_PROTOCOL;
    }
    dbus_message_unref(added);
    if (st != MD_OK) return st;
    s->node_id = node;

    msg = new_call(MUTTER_RD, s->session_path, MUTTER_RD_SESSION, "EnableClipboard");
    if (msg == NULL) return MD_ERR_NOMEM;
    dbus_message_iter_init_append(msg, &args);
    append_empty_dict(&args);
    s->clipboard = call_for_path(s, cancel_fd, msg, NULL) == MD_OK;
    return MD_OK;
}

/* =========================================================================
 * Opening a session through xdg-desktop-portal
 * ========================================================================= */

static void restore_token_path(const char *data_dir, char *out, size_t cap) {
    (void)snprintf(out, cap, "%s/%s", data_dir, RESTORE_TOKEN_FILE);
}

static void load_restore_token(const char *data_dir, char out[RESTORE_TOKEN_CAP]) {
    out[0] = '\0';
    char path[1024];
    restore_token_path(data_dir, path, sizeof(path));
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = read(fd, out, RESTORE_TOKEN_CAP - 1u);
    close(fd);
    out[n > 0 ? n : 0] = '\0';
}

/* Tokens work once: every start returns the next one. */
static void save_restore_token(const char *data_dir, const char *token) {
    char path[1024];
    char tmp[1040];
    restore_token_path(data_dir, path, sizeof(path));
    (void)snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(token);
    bool ok = write(fd, token, len) == (ssize_t)len;
    ok = close(fd) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) (void)unlink(tmp);
}

/* Start a portal call that answers through a Request object. The caller adds its arguments
 * around the options dictionary, which must carry *token as handle_token. */
typedef struct PortalRequest {
    char token[32];
    char path[PATH_CAP];
} PortalRequest;

static void portal_request_init(const MdLinuxSession *s, unsigned index, PortalRequest *req) {
    char sender[64];
    /* ":1.42" becomes "1_42" in the request's object path. */
    (void)snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(s->conn) + 1);
    for (char *c = sender; *c != '\0'; ++c) {
        if (*c == '.') *c = '_';
    }
    (void)snprintf(req->token, sizeof(req->token), "fastcontrol%u", index);
    (void)snprintf(req->path, sizeof(req->path), "%s/request/%s/%s", PORTAL_PATH, sender, req->token);
}

/* Send msg (consumed) and wait for its request's answer. NO_TIMEOUT is for a request that may
 * show a dialog. *out_response's first argument has
 * been checked; iterate from the second. */
static MdStatus portal_request(MdLinuxSession *s, int cancel_fd, const PortalRequest *req,
                               DBusMessage *msg, int timeout_ms, DBusMessage **out_response) {
    DBusMessage *reply = NULL;
    dbus_uint32_t serial = 0u;
    bool sent = dbus_connection_send(s->conn, msg, &serial) != FALSE;
    dbus_message_unref(msg);
    if (!sent) return MD_ERR_NOMEM;
    MdStatus st = wait_message(s, cancel_fd, CALL_TIMEOUT_MS, serial, NULL, NULL, &reply);
    if (st != MD_OK) return st;
    DBusError err;
    dbus_error_init(&err);
    bool failed = dbus_set_error_from_message(&err, reply) != FALSE;
    dbus_message_unref(reply);
    if (failed) {
        fprintf(stderr, "screen: desktop portal: %s\n", err.message);
        dbus_error_free(&err);
        return MD_ERR_IO;
    }

    DBusMessage *response = NULL;
    if (timeout_ms == NO_TIMEOUT) {
        st = wait_message(s, cancel_fd, DIALOG_NOTICE_MS, 0u, req->path, "Response", &response);
        if (st == MD_ERR_TIMEOUT) {
            fprintf(stderr, "screen: waiting for permission to share the screen; answer the dialog "
                            "on this machine's display\n");
        }
    } else {
        st = MD_ERR_TIMEOUT;
    }
    if (st == MD_ERR_TIMEOUT) {
        st = wait_message(s, cancel_fd, timeout_ms, 0u, req->path, "Response", &response);
    }
    if (st != MD_OK) return st;
    dbus_uint32_t code = 2u;
    DBusMessageIter it;
    if (dbus_message_iter_init(response, &it) &&
        dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) {
        dbus_message_iter_get_basic(&it, &code);
    }
    if (code != 0u) {
        dbus_message_unref(response);
        return code == PORTAL_RESPONSE_CANCELLED ? MD_ERR_PERMISSION : MD_ERR_IO;
    }
    if (out_response != NULL) {
        *out_response = response;
    } else {
        dbus_message_unref(response);
    }
    return MD_OK;
}

static bool response_find(DBusMessage *response, const char *key, DBusMessageIter *value) {
    DBusMessageIter it;
    return dbus_message_iter_init(response, &it) && dbus_message_iter_next(&it) &&
           dict_find(&it, key, value);
}

static DBusMessage *new_portal_session_call(const MdLinuxSession *s, const char *iface,
                                            const char *method, DBusMessageIter *args) {
    DBusMessage *msg = new_call(PORTAL, PORTAL_PATH, iface, method);
    if (msg == NULL) return NULL;
    const char *path = s->session_path;
    dbus_message_iter_init_append(msg, args);
    (void)dbus_message_iter_append_basic(args, DBUS_TYPE_OBJECT_PATH, &path);
    return msg;
}

static MdStatus portal_create_session(MdLinuxSession *s, int cancel_fd) {
    PortalRequest req;
    portal_request_init(s, 1u, &req);
    DBusMessageIter args;
    DBusMessageIter dict;
    DBusMessage *msg = new_call(PORTAL, PORTAL_PATH, PORTAL_RD, "CreateSession");
    if (msg == NULL) return MD_ERR_NOMEM;
    dbus_message_iter_init_append(msg, &args);
    dict_open(&args, &dict);
    dict_put_str(&dict, "handle_token", req.token);
    dict_put_str(&dict, "session_handle_token", "fastcontrol");
    (void)dbus_message_iter_close_container(&args, &dict);
    DBusMessage *response = NULL;
    MdStatus st = portal_request(s, cancel_fd, &req, msg, CALL_TIMEOUT_MS, &response);
    if (st != MD_OK) return st;
    DBusMessageIter value;
    if (!response_find(response, "session_handle", &value) ||
        !read_string(&value, s->session_path, sizeof(s->session_path))) {
        st = MD_ERR_PROTOCOL;
    }
    dbus_message_unref(response);
    return st;
}

static MdStatus portal_select_devices(MdLinuxSession *s, int cancel_fd, const char *restore_token) {
    PortalRequest req;
    portal_request_init(s, 2u, &req);
    DBusMessageIter args;
    DBusMessageIter dict;
    DBusMessage *msg = new_portal_session_call(s, PORTAL_RD, "SelectDevices", &args);
    if (msg == NULL) return MD_ERR_NOMEM;
    dict_open(&args, &dict);
    dict_put_str(&dict, "handle_token", req.token);
    dict_put_u32(&dict, "types", PORTAL_KEYBOARD_POINTER);
    dict_put_u32(&dict, "persist_mode", PORTAL_PERSIST_UNTIL_REVOKED);
    if (restore_token[0] != '\0') dict_put_str(&dict, "restore_token", restore_token);
    (void)dbus_message_iter_close_container(&args, &dict);
    return portal_request(s, cancel_fd, &req, msg, CALL_TIMEOUT_MS, NULL);
}

/* The best way to get the cursor that this portal offers. It offers none while the desktop's
 * half of it is not running. */
static MdStatus portal_cursor_mode(MdLinuxSession *s, bool embed_cursor, int cancel_fd,
                                   dbus_uint32_t *out_mode) {
    DBusMessage *reply = NULL;
    DBusMessageIter value;
    MdStatus st = get_property(s, cancel_fd, PORTAL, PORTAL_PATH, PORTAL_SC, "AvailableCursorModes",
                               &reply, &value);
    if (st != MD_OK) return st;
    dbus_uint32_t modes = 0u;
    if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
        dbus_message_iter_get_basic(&value, &modes);
    }
    dbus_message_unref(reply);
    if (!embed_cursor && (modes & PORTAL_CURSOR_METADATA) != 0u) {
        *out_mode = PORTAL_CURSOR_METADATA;
    } else if ((modes & PORTAL_CURSOR_EMBEDDED) != 0u) {
        *out_mode = PORTAL_CURSOR_EMBEDDED;
    } else {
        fprintf(stderr, "screen: the desktop portal cannot share the screen right now\n");
        return MD_ERR_IO;
    }
    return MD_OK;
}

static MdStatus portal_select_sources(MdLinuxSession *s, dbus_uint32_t cursor_mode,
                                      int cancel_fd) {
    PortalRequest req;
    portal_request_init(s, 3u, &req);
    DBusMessageIter args;
    DBusMessageIter dict;
    DBusMessage *msg = new_portal_session_call(s, PORTAL_SC, "SelectSources", &args);
    if (msg == NULL) return MD_ERR_NOMEM;
    dict_open(&args, &dict);
    dict_put_str(&dict, "handle_token", req.token);
    dict_put_u32(&dict, "types", PORTAL_SOURCE_MONITOR);
    dict_put_u32(&dict, "cursor_mode", cursor_mode);
    (void)dbus_message_iter_close_container(&args, &dict);
    return portal_request(s, cancel_fd, &req, msg, CALL_TIMEOUT_MS, NULL);
}

/* The first (only) entry of the a(ua{sv}) stream list. */
static bool read_first_stream(DBusMessageIter *streams, uint32_t *out_node) {
    if (dbus_message_iter_get_arg_type(streams) != DBUS_TYPE_ARRAY) return false;
    DBusMessageIter array;
    DBusMessageIter entry;
    dbus_message_iter_recurse(streams, &array);
    if (dbus_message_iter_get_arg_type(&array) != DBUS_TYPE_STRUCT) return false;
    dbus_message_iter_recurse(&array, &entry);
    if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_UINT32) return false;
    dbus_uint32_t node = 0u;
    dbus_message_iter_get_basic(&entry, &node);
    *out_node = node;
    return true;
}

static MdStatus portal_start(MdLinuxSession *s, const char *data_dir, int cancel_fd) {
    PortalRequest req;
    portal_request_init(s, 4u, &req);
    DBusMessageIter args;
    DBusMessageIter dict;
    DBusMessage *msg = new_portal_session_call(s, PORTAL_RD, "Start", &args);
    if (msg == NULL) return MD_ERR_NOMEM;
    const char *no_parent = "";
    (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &no_parent);
    dict_open(&args, &dict);
    dict_put_str(&dict, "handle_token", req.token);
    (void)dbus_message_iter_close_container(&args, &dict);

    DBusMessage *response = NULL;
    MdStatus st = portal_request(s, cancel_fd, &req, msg, NO_TIMEOUT, &response);
    if (st != MD_OK) return st;

    DBusMessageIter value;
    dbus_uint32_t devices = 0u;
    if (response_find(response, "devices", &value) &&
        dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
        dbus_message_iter_get_basic(&value, &devices);
    }
    char token[RESTORE_TOKEN_CAP];
    if ((devices & PORTAL_KEYBOARD_POINTER) != PORTAL_KEYBOARD_POINTER) {
        /* GNOME's dialog has this off by default. Remembering the answer would make the session
         * view-only for good with no hint why, so ask again next time. */
        fprintf(stderr, "screen: view only, because remote interaction was not allowed\n");
        save_restore_token(data_dir, "");
    } else if (response_find(response, "restore_token", &value) &&
               read_string(&value, token, sizeof(token))) {
        save_restore_token(data_dir, token);
    }
    dbus_bool_t clipboard = FALSE;
    if (response_find(response, "clipboard_enabled", &value) &&
        dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN) {
        dbus_message_iter_get_basic(&value, &clipboard);
    }
    s->clipboard = clipboard != FALSE;
    if (!response_find(response, "streams", &value) || !read_first_stream(&value, &s->node_id)) {
        st = MD_ERR_PROTOCOL;
    }
    dbus_message_unref(response);
    return st;
}

static MdStatus portal_open_pipewire(MdLinuxSession *s, int cancel_fd, int *out_fd) {
    DBusMessageIter args;
    DBusMessage *msg = new_portal_session_call(s, PORTAL_SC, "OpenPipeWireRemote", &args);
    if (msg == NULL) return MD_ERR_NOMEM;
    append_empty_dict(&args);
    DBusMessage *reply = NULL;
    MdStatus st = call(s, cancel_fd, msg, &reply);
    if (st != MD_OK) return st;
    if (!dbus_message_get_args(reply, NULL, DBUS_TYPE_UNIX_FD, out_fd, DBUS_TYPE_INVALID)) {
        *out_fd = -1;
        st = MD_ERR_PROTOCOL;
    }
    dbus_message_unref(reply);
    return st;
}

static MdStatus portal_open(MdLinuxSession *s, const char *data_dir, bool embed_cursor,
                            int cancel_fd, int *out_pipewire_fd) {
    if (!add_match(s->conn, "type='signal',sender='" PORTAL "',path_namespace='" PORTAL_PATH "'")) {
        return MD_ERR_IO;
    }
    dbus_uint32_t cursor_mode = 0u;
    MdStatus st = portal_cursor_mode(s, embed_cursor, cancel_fd, &cursor_mode);
    if (st == MD_OK && !watch_service(s)) st = MD_ERR_IO;
    if (st == MD_OK) st = portal_create_session(s, cancel_fd);
    if (st == MD_OK) st = portal_select_sources(s, cursor_mode, cancel_fd);
    if (st != MD_OK) return st;

    /* Portals without the clipboard interface still share the screen. */
    DBusMessageIter args;
    DBusMessage *msg = new_portal_session_call(s, PORTAL_CLIPBOARD, "RequestClipboard", &args);
    if (msg == NULL) return MD_ERR_NOMEM;
    append_empty_dict(&args);
    st = call_for_path(s, cancel_fd, msg, NULL);
    if (st != MD_OK && st != MD_ERR_IO) return st;

    /* Last, because the portal forgets the token here and gives it back only once the session
     * has started. */
    char token[RESTORE_TOKEN_CAP];
    load_restore_token(data_dir, token);
    st = portal_select_devices(s, cancel_fd, token);
    if (st == MD_OK) st = portal_start(s, data_dir, cancel_fd);
    if (st != MD_OK) return st;
    return portal_open_pipewire(s, cancel_fd, out_pipewire_fd);
}

/* =========================================================================
 * Clipboard transfers. Everything below runs with g_lock held.
 * ========================================================================= */

static DBusMessage *new_clipboard_call(const MdLinuxSession *s, const char *method,
                                       DBusMessageIter *args) {
    if (s->backend == MD_LINUX_BACKEND_PORTAL) {
        return new_portal_session_call(s, PORTAL_CLIPBOARD, method, args);
    }
    DBusMessage *msg = new_call(MUTTER_RD, s->session_path, MUTTER_RD_SESSION, method);
    if (msg != NULL) dbus_message_iter_init_append(msg, args);
    return msg;
}

static MdStatus send_no_reply(MdLinuxSession *s, DBusMessage *msg) {
    if (msg == NULL) return MD_ERR_NOMEM;
    dbus_message_set_no_reply(msg, TRUE);
    bool sent = dbus_connection_send(s->conn, msg, NULL) != FALSE;
    dbus_message_unref(msg);
    return sent ? MD_OK : MD_ERR_NOMEM;
}

static void transfer_reset(Transfer *t) {
    if (t->fd >= 0) close(t->fd);
    free(t->data);
    *t = (Transfer){.fd = -1};
}

static Transfer *transfer_alloc(MdLinuxSession *s) {
    for (size_t i = 0u; i < MAX_TRANSFERS; ++i) {
        if (s->transfers[i].kind == TRANSFER_IDLE) return &s->transfers[i];
    }
    return NULL;
}

static void send_write_done(MdLinuxSession *s, dbus_uint32_t serial, bool success) {
    DBusMessageIter args;
    DBusMessage *msg = new_clipboard_call(s, "SelectionWriteDone", &args);
    if (msg == NULL) return;
    dbus_bool_t ok = success ? TRUE : FALSE;
    (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &serial);
    (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_BOOLEAN, &ok);
    (void)send_no_reply(s, msg);
}

/* Offered text type to read, or NULL when there is no text or a password manager marked it. */
static const char *choose_text_mime(DBusMessageIter *mimes) {
    static const char *const preferred[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain"};
    const char *best = NULL;
    size_t best_rank = sizeof(preferred) / sizeof(preferred[0]);
    /* Mutter wraps the list in a structure; the portal does not. */
    DBusMessageIter list = *mimes;
    if (dbus_message_iter_get_arg_type(&list) == DBUS_TYPE_STRUCT) {
        DBusMessageIter inner;
        dbus_message_iter_recurse(&list, &inner);
        list = inner;
    }
    if (dbus_message_iter_get_arg_type(&list) != DBUS_TYPE_ARRAY) return NULL;
    DBusMessageIter it;
    dbus_message_iter_recurse(&list, &it);
    while (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_STRING) {
        const char *mime = NULL;
        dbus_message_iter_get_basic(&it, &mime);
        if (strcmp(mime, "x-kde-passwordManagerHint") == 0) return NULL;
        for (size_t i = 0u; i < best_rank; ++i) {
            if (strcmp(mime, preferred[i]) == 0) {
                best = preferred[i];
                best_rank = i;
            }
        }
        (void)dbus_message_iter_next(&it);
    }
    return best;
}

static void on_selection_owner_changed(MdLinuxSession *s, DBusMessageIter *options) {
    bool mutter = s->backend == MD_LINUX_BACKEND_MUTTER;
    DBusMessageIter value;
    dbus_bool_t ours = FALSE;
    if (dict_find(options, mutter ? "session-is-owner" : "session_is_owner", &value)) {
        dbus_message_iter_get_basic(&value, &ours);
    }
    if (ours || !g_clip.watching || md_now_us() < s->seeded_us) return;
    if (!dict_find(options, mutter ? "mime-types" : "mime_types", &value)) return;
    const char *mime = choose_text_mime(&value);
    if (mime == NULL) return;

    /* Only the newest offer matters. */
    for (size_t i = 0u; i < MAX_TRANSFERS; ++i) {
        if (s->transfers[i].kind == TRANSFER_READ && s->transfers[i].call_serial == 0u) {
            transfer_reset(&s->transfers[i]);
        }
    }
    Transfer *t = transfer_alloc(s);
    DBusMessageIter args;
    DBusMessage *msg = t != NULL ? new_clipboard_call(s, "SelectionRead", &args) : NULL;
    if (msg == NULL) return;
    (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &mime);
    dbus_uint32_t serial = 0u;
    if (dbus_connection_send(s->conn, msg, &serial)) {
        *t = (Transfer){.kind = TRANSFER_READ, .call_serial = serial, .fd = -1};
    }
    dbus_message_unref(msg);
}

static bool own_mime(const char *mime) {
    for (size_t i = 0u; i < g_clip.own_mime_count; ++i) {
        if (strcmp(g_clip.own_mimes[i], mime) == 0) return true;
    }
    return false;
}

static void on_selection_transfer(MdLinuxSession *s, DBusMessageIter *it) {
    if (dbus_message_iter_get_arg_type(it) != DBUS_TYPE_STRING) return;
    const char *mime = NULL;
    dbus_uint32_t serial = 0u;
    dbus_message_iter_get_basic(it, &mime);
    if (!dbus_message_iter_next(it) || dbus_message_iter_get_arg_type(it) != DBUS_TYPE_UINT32) return;
    dbus_message_iter_get_basic(it, &serial);

    Transfer *t = own_mime(mime) ? transfer_alloc(s) : NULL;
    uint8_t *copy = t != NULL ? malloc(g_clip.own_len > 0u ? g_clip.own_len : 1u) : NULL;
    DBusMessageIter args;
    DBusMessage *msg = copy != NULL ? new_clipboard_call(s, "SelectionWrite", &args) : NULL;
    if (msg == NULL) {
        free(copy);
        send_write_done(s, serial, false);
        return;
    }
    memcpy(copy, g_clip.own_data, g_clip.own_len);
    (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &serial);
    dbus_uint32_t call_serial = 0u;
    if (dbus_connection_send(s->conn, msg, &call_serial)) {
        *t = (Transfer){.kind = TRANSFER_WRITE, .call_serial = call_serial,
                        .selection_serial = serial, .fd = -1, .data = copy, .len = g_clip.own_len};
    } else {
        free(copy);
    }
    dbus_message_unref(msg);
}

/* The reply to SelectionRead or SelectionWrite carries the pipe. */
static void on_transfer_reply(MdLinuxSession *s, DBusMessage *msg) {
    dbus_uint32_t serial = dbus_message_get_reply_serial(msg);
    for (size_t i = 0u; i < MAX_TRANSFERS; ++i) {
        Transfer *t = &s->transfers[i];
        if (t->kind == TRANSFER_IDLE || t->call_serial != serial) continue;
        int fd = -1;
        if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
            !dbus_message_get_args(msg, NULL, DBUS_TYPE_UNIX_FD, &fd, DBUS_TYPE_INVALID)) {
            transfer_reset(t);
            return;
        }
        t->fd = fd;
        t->call_serial = 0u;
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) transfer_reset(t);
        return;
    }
}

/* Move what the pipe takes or has without blocking. */
static void transfer_progress(MdLinuxSession *s, Transfer *t) {
    if (t->kind == TRANSFER_WRITE) {
        while (t->done < t->len) {
            ssize_t n = write(t->fd, t->data + t->done, t->len - t->done);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN) return;
            if (n <= 0) break;
            t->done += (size_t)n;
        }
        bool ok = t->done == t->len;
        dbus_uint32_t serial = t->selection_serial;
        transfer_reset(t); /* The reader needs end of file before it is told about it. */
        send_write_done(s, serial, ok);
        return;
    }

    for (;;) {
        if (t->done == t->len) {
            size_t cap = t->len == 0u ? 4096u : t->len * 2u;
            uint8_t *grown = t->len < TRANSFER_MAX ? realloc(t->data, cap) : NULL;
            if (grown == NULL) break;
            t->data = grown;
            t->len = cap;
        }
        ssize_t n = read(t->fd, t->data + t->done, t->len - t->done);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n < 0) break;
        if (n == 0) {
            if (t->done > 0u && t->done <= TRANSFER_MAX) {
                free(g_clip.host_text);
                g_clip.host_text = t->data;
                g_clip.host_len = t->done;
                g_clip.host_gen++;
                t->data = NULL;
            }
            break;
        }
        t->done += (size_t)n;
    }
    transfer_reset(t);
}

static MdStatus offer_own_clipboard(MdLinuxSession *s) {
    DBusMessageIter args;
    DBusMessageIter dict;
    DBusMessageIter entry;
    DBusMessageIter variant;
    DBusMessageIter array;
    DBusMessage *msg = new_clipboard_call(s, "SetSelection", &args);
    if (msg == NULL) return MD_ERR_NOMEM;
    const char *key = s->backend == MD_LINUX_BACKEND_MUTTER ? "mime-types" : "mime_types";
    dict_open(&args, &dict);
    (void)dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
    (void)dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    (void)dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "as", &variant);
    (void)dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "s", &array);
    for (size_t i = 0u; i < g_clip.own_mime_count; ++i) {
        const char *mime = g_clip.own_mimes[i];
        (void)dbus_message_iter_append_basic(&array, DBUS_TYPE_STRING, &mime);
    }
    (void)dbus_message_iter_close_container(&variant, &array);
    (void)dbus_message_iter_close_container(&entry, &variant);
    (void)dbus_message_iter_close_container(&dict, &entry);
    (void)dbus_message_iter_close_container(&args, &dict);
    return send_no_reply(s, msg);
}

/* =========================================================================
 * Session servicing
 * ========================================================================= */

static void handle_message(MdLinuxSession *s, DBusMessage *msg) {
    int type = dbus_message_get_type(msg);
    if (type == DBUS_MESSAGE_TYPE_METHOD_RETURN || type == DBUS_MESSAGE_TYPE_ERROR) {
        on_transfer_reply(s, msg);
        return;
    }
    if (type != DBUS_MESSAGE_TYPE_SIGNAL) return;
    if (dbus_message_is_signal(msg, DBUS_INTERFACE_LOCAL, "Disconnected")) {
        s->closed = s->lost = true;
        return;
    }
    if (dbus_message_is_signal(msg, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
        /* The match covers only the service behind this session; it cannot survive a restart. */
        s->closed = s->lost = true;
        return;
    }

    if (dbus_message_is_signal(msg, MUTTER_DISPLAYS, "MonitorsChanged")) {
        s->displays_changed = true;
        return;
    }

    DBusMessageIter it;
    bool has_args = dbus_message_iter_init(msg, &it) != FALSE;
    if (s->backend == MD_LINUX_BACKEND_MUTTER) {
        if (!dbus_message_has_path(msg, s->session_path)) {
            if (dbus_message_is_signal(msg, MUTTER_SC_STREAM, "Closed")) s->closed = true;
            return;
        }
    } else {
        if (dbus_message_is_signal(msg, PORTAL_SESSION, "Closed")) {
            if (dbus_message_has_path(msg, s->session_path)) s->closed = true;
            return;
        }
        /* Clipboard signals name their session first. */
        if (!dbus_message_has_interface(msg, PORTAL_CLIPBOARD) || !has_args) return;
        has_args = dbus_message_iter_next(&it) != FALSE;
    }
    if (dbus_message_has_member(msg, "Closed")) {
        s->closed = true;
    } else if (has_args && dbus_message_has_member(msg, "SelectionOwnerChanged")) {
        on_selection_owner_changed(s, &it);
    } else if (has_args && dbus_message_has_member(msg, "SelectionTransfer")) {
        on_selection_transfer(s, &it);
    }
}

size_t md_linux_session_poll_fds(MdLinuxSession *session, struct pollfd *fds, size_t cap) {
    size_t n = 0u;
    (void)pthread_mutex_lock(&g_lock);
    int fd = -1;
    if (cap > 0u && dbus_connection_get_unix_fd(session->conn, &fd)) {
        bool pending = dbus_connection_has_messages_to_send(session->conn) != FALSE;
        fds[n++] = (struct pollfd){.fd = fd, .events = (short)(pending ? POLLIN | POLLOUT : POLLIN)};
    }
    for (size_t i = 0u; i < MAX_TRANSFERS && n < cap; ++i) {
        const Transfer *t = &session->transfers[i];
        if (t->kind == TRANSFER_IDLE || t->fd < 0) continue;
        fds[n++] = (struct pollfd){.fd = t->fd,
                                   .events = (short)(t->kind == TRANSFER_READ ? POLLIN : POLLOUT)};
    }
    (void)pthread_mutex_unlock(&g_lock);
    return n;
}

MdLinuxSessionState md_linux_session_service(MdLinuxSession *session) {
    (void)pthread_mutex_lock(&g_lock);
    if (!dbus_connection_read_write(session->conn, 0)) session->closed = session->lost = true;
    DBusMessage *msg = NULL;
    while ((msg = dbus_connection_pop_message(session->conn)) != NULL) {
        handle_message(session, msg);
        dbus_message_unref(msg);
    }
    for (size_t i = 0u; i < MAX_TRANSFERS; ++i) {
        Transfer *t = &session->transfers[i];
        if (t->kind != TRANSFER_IDLE && t->fd >= 0) transfer_progress(session, t);
    }
    MdLinuxSessionState state = session->lost               ? MD_LINUX_SESSION_LOST
                                : session->closed           ? MD_LINUX_SESSION_CLOSED
                                : session->displays_changed ? MD_LINUX_SESSION_STALE
                                                            : MD_LINUX_SESSION_OPEN;
    (void)pthread_mutex_unlock(&g_lock);
    return state;
}

/* Keep the display awake while it is being watched. The bus drops this with the connection. */
static void inhibit_idle(MdLinuxSession *s) {
    DBusMessage *msg = new_call("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                                "org.freedesktop.ScreenSaver", "Inhibit");
    if (msg == NULL) return;
    const char *app = "FastControl";
    const char *reason = "The screen is being viewed remotely";
    (void)dbus_message_append_args(msg, DBUS_TYPE_STRING, &app, DBUS_TYPE_STRING, &reason,
                                   DBUS_TYPE_INVALID);
    (void)send_no_reply(s, msg);
}

MdStatus md_linux_session_open(const char *data_dir,
                               bool embed_cursor,
                               int cancel_fd,
                               MdLinuxSession **out_session,
                               MdLinuxStreamInfo *out_info) {
    if (data_dir == NULL || out_session == NULL || out_info == NULL) return MD_ERR_INVALID_ARG;
    *out_session = NULL;
    *out_info = (MdLinuxStreamInfo){.node_id = 0u, .pipewire_fd = -1};

    MdLinuxSession *s = calloc(1u, sizeof(*s));
    if (s == NULL) return MD_ERR_NOMEM;
    for (size_t i = 0u; i < MAX_TRANSFERS; ++i) s->transfers[i].fd = -1;
    s->backend = md_linux_backend();
    s->seeded_us = UINT64_MAX;

    DBusError err;
    dbus_error_init(&err);
    s->conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    if (s->conn == NULL) {
        fprintf(stderr, "screen: no session bus: %s\n", err.message);
        dbus_error_free(&err);
        free(s);
        return MD_ERR_IO;
    }
    dbus_connection_set_exit_on_disconnect(s->conn, FALSE);

    wake_blank_screen(s, cancel_fd);
    bool mutter = s->backend == MD_LINUX_BACKEND_MUTTER;
    MdStatus st = mutter ? mutter_open(s, embed_cursor, cancel_fd)
                         : portal_open(s, data_dir, embed_cursor, cancel_fd, &out_info->pipewire_fd);
    if (st == MD_OK) {
        /* After a change of resolution, scale or monitor, Mutter keeps an open session alive but
         * stops sending frames and ignores absolute pointer positions. */
        if (!add_match(s->conn, "type='signal',interface='" MUTTER_DISPLAYS
                                "',member='MonitorsChanged'")) {
            st = MD_ERR_IO;
        }
    }
    if (st != MD_OK) {
        md_linux_session_close(s);
        if (out_info->pipewire_fd >= 0) close(out_info->pipewire_fd);
        out_info->pipewire_fd = -1;
        return st;
    }
    inhibit_idle(s);

    out_info->node_id = s->node_id;
    s->seeded_us = md_now_us() + CLIPBOARD_SEED_US;
    (void)pthread_mutex_lock(&g_lock);
    g_session = s;
    if (g_clip.own_pending && s->clipboard) (void)offer_own_clipboard(s);
    g_clip.own_pending = false;
    (void)pthread_mutex_unlock(&g_lock);
    *out_session = s;

    /* The compositor adds the session's keyboard on its first key event. Without another
     * keyboard attached, no window has focus until then and that key would be lost, so use one
     * that does nothing. */
    if (md_linux_notify_keycode(KEY_UNKNOWN, true) == MD_OK) {
        (void)md_linux_notify_keycode(KEY_UNKNOWN, false);
    }
    return MD_OK;
}

void md_linux_session_close(MdLinuxSession *session) {
    if (session == NULL) return;
    (void)pthread_mutex_lock(&g_lock);
    if (g_session == session) g_session = NULL;
    for (size_t i = 0u; i < MAX_TRANSFERS; ++i) transfer_reset(&session->transfers[i]);
    if (!session->closed && session->session_path[0] != '\0') {
        bool mutter = session->backend == MD_LINUX_BACKEND_MUTTER;
        (void)send_no_reply(session, new_call(mutter ? MUTTER_RD : PORTAL, session->session_path,
                                              mutter ? MUTTER_RD_SESSION : PORTAL_SESSION,
                                              mutter ? "Stop" : "Close"));
        dbus_connection_flush(session->conn);
    }
    dbus_connection_close(session->conn);
    dbus_connection_unref(session->conn);
    (void)pthread_mutex_unlock(&g_lock);
    free(session);
}

void md_linux_session_set_frame_size(MdLinuxSession *session, uint16_t width, uint16_t height) {
    (void)pthread_mutex_lock(&g_lock);
    session->frame_w = width;
    session->frame_h = height;
    (void)pthread_mutex_unlock(&g_lock);
}

/* =========================================================================
 * Input
 * ========================================================================= */

/* An input call on the open session with the arguments both backends share already added, or
 * NULL. Returns with g_lock held; finish with send_input(). */
static DBusMessage *begin_input(const char *method, DBusMessageIter *args) {
    (void)pthread_mutex_lock(&g_lock);
    MdLinuxSession *s = g_session;
    if (s == NULL || s->closed) return NULL;
    if (s->backend == MD_LINUX_BACKEND_PORTAL) {
        DBusMessage *msg = new_portal_session_call(s, PORTAL_RD, method, args);
        if (msg != NULL) append_empty_dict(args);
        return msg;
    }
    DBusMessage *msg = new_call(MUTTER_RD, s->session_path, MUTTER_RD_SESSION, method);
    if (msg != NULL) dbus_message_iter_init_append(msg, args);
    return msg;
}

static MdStatus send_input(DBusMessage *msg) {
    MdStatus st = msg != NULL ? send_no_reply(g_session, msg) : MD_ERR_IO;
    (void)pthread_mutex_unlock(&g_lock);
    return st;
}

static void append_double(DBusMessageIter *args, double value) {
    (void)dbus_message_iter_append_basic(args, DBUS_TYPE_DOUBLE, &value);
}

static bool on_mutter(void) {
    return g_session != NULL && g_session->backend == MD_LINUX_BACKEND_MUTTER;
}

/* Mutter takes key and button states as booleans, the portal as 0 or 1. */
static void append_state(DBusMessageIter *args, bool down) {
    dbus_uint32_t state = down ? 1u : 0u;
    (void)dbus_message_iter_append_basic(args, on_mutter() ? DBUS_TYPE_BOOLEAN : DBUS_TYPE_UINT32,
                                         &state);
}

MdStatus md_linux_notify_pointer(double norm_x, double norm_y) {
    DBusMessageIter args;
    DBusMessage *msg = begin_input("NotifyPointerMotionAbsolute", &args);
    if (msg != NULL) {
        const MdLinuxSession *s = g_session;
        if (on_mutter()) {
            const char *stream = s->stream_path;
            (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &stream);
        } else {
            dbus_uint32_t node = s->node_id;
            (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &node);
        }
        append_double(&args, norm_x * (s->frame_w > 0u ? s->frame_w - 1 : 0));
        append_double(&args, norm_y * (s->frame_h > 0u ? s->frame_h - 1 : 0));
    }
    return send_input(msg);
}

MdStatus md_linux_notify_pointer_rel(double dx, double dy) {
    (void)pthread_mutex_lock(&g_lock);
    bool mutter = on_mutter();
    (void)pthread_mutex_unlock(&g_lock);
    DBusMessageIter args;
    DBusMessage *msg =
        begin_input(mutter ? "NotifyPointerMotionRelative" : "NotifyPointerMotion", &args);
    if (msg != NULL) {
        append_double(&args, dx);
        append_double(&args, dy);
    }
    return send_input(msg);
}

MdStatus md_linux_notify_button(uint32_t evdev_button, bool down) {
    DBusMessageIter args;
    DBusMessage *msg = begin_input("NotifyPointerButton", &args);
    if (msg != NULL) {
        dbus_int32_t button = (dbus_int32_t)evdev_button;
        (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_INT32, &button);
        append_state(&args, down);
    }
    return send_input(msg);
}

/* Viewers send their own momentum, so the end of a gesture is never announced: that would start
 * the toolkit's momentum on top of it. */
MdStatus md_linux_notify_axis(double dx, double dy) {
    DBusMessageIter args;
    DBusMessage *msg = begin_input("NotifyPointerAxis", &args);
    if (msg != NULL) {
        append_double(&args, dx);
        append_double(&args, dy);
        if (on_mutter()) {
            dbus_uint32_t flags = MUTTER_AXIS_CONTINUOUS;
            (void)dbus_message_iter_append_basic(&args, DBUS_TYPE_UINT32, &flags);
        }
    }
    return send_input(msg);
}

static MdStatus notify_key(const char *method, uint32_t code, bool down) {
    DBusMessageIter args;
    DBusMessage *msg = begin_input(method, &args);
    if (msg != NULL) {
        dbus_uint32_t value = code;
        (void)dbus_message_iter_append_basic(
            &args, on_mutter() ? DBUS_TYPE_UINT32 : DBUS_TYPE_INT32, &value);
        append_state(&args, down);
    }
    return send_input(msg);
}

MdStatus md_linux_notify_keycode(uint32_t evdev_key, bool down) {
    return notify_key("NotifyKeyboardKeycode", evdev_key, down);
}

MdStatus md_linux_notify_keysym(uint32_t keysym, bool down) {
    return notify_key("NotifyKeyboardKeysym", keysym, down);
}

/* =========================================================================
 * Clipboard
 * ========================================================================= */

MdStatus md_linux_clipboard_set(const char *const *mime_types, const uint8_t *data, size_t len) {
    if (mime_types == NULL || data == NULL || len > TRANSFER_MAX) return MD_ERR_INVALID_ARG;
    uint8_t *copy = malloc(len > 0u ? len : 1u);
    if (copy == NULL) return MD_ERR_NOMEM;
    memcpy(copy, data, len);

    MdStatus st = MD_ERR_IO;
    (void)pthread_mutex_lock(&g_lock);
    bool open = g_session != NULL && !g_session->closed;
    if (open ? g_session->clipboard : g_clip.viewer) {
        free(g_clip.own_data);
        g_clip.own_data = copy;
        g_clip.own_len = len;
        g_clip.own_mime_count = 0u;
        for (size_t i = 0u; mime_types[i] != NULL && i < MAX_OWN_MIMES; ++i) {
            (void)snprintf(g_clip.own_mimes[i], MIME_CAP, "%s", mime_types[i]);
            g_clip.own_mime_count = i + 1u;
        }
        g_clip.own_pending = !open;
        if (open) st = offer_own_clipboard(g_session);
    } else {
        free(copy);
    }
    (void)pthread_mutex_unlock(&g_lock);
    return st;
}

void md_linux_clipboard_set_viewer(bool connected) {
    (void)pthread_mutex_lock(&g_lock);
    g_clip.viewer = connected;
    if (!connected) g_clip.own_pending = false;
    (void)pthread_mutex_unlock(&g_lock);
}

void md_linux_clipboard_watch(bool enabled) {
    (void)pthread_mutex_lock(&g_lock);
    g_clip.watching = enabled;
    if (!enabled) g_clip.acked_gen = g_clip.host_gen;
    (void)pthread_mutex_unlock(&g_lock);
}

MdStatus md_linux_clipboard_peek_if_changed(int64_t *out_gen, char **out_utf8, size_t *out_len) {
    if (out_gen == NULL || out_utf8 == NULL || out_len == NULL) return MD_ERR_INVALID_ARG;
    *out_utf8 = NULL;
    *out_len = 0u;
    MdStatus st = MD_OK;
    (void)pthread_mutex_lock(&g_lock);
    *out_gen = g_clip.host_gen;
    if (g_clip.host_gen != g_clip.acked_gen && g_clip.host_len > 0u) {
        char *copy = malloc(g_clip.host_len + 1u);
        if (copy != NULL) {
            memcpy(copy, g_clip.host_text, g_clip.host_len);
            copy[g_clip.host_len] = '\0';
            *out_utf8 = copy;
            *out_len = g_clip.host_len;
        } else {
            st = MD_ERR_NOMEM;
        }
    }
    (void)pthread_mutex_unlock(&g_lock);
    return st;
}

void md_linux_clipboard_ack_gen(int64_t gen) {
    (void)pthread_mutex_lock(&g_lock);
    g_clip.acked_gen = gen;
    (void)pthread_mutex_unlock(&g_lock);
}
