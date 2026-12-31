#define _POSIX_C_SOURCE 200809L

#include <android/log.h>
#include <jni.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "screen/md_agent.h"
#include "screen/md_crypto.h"
#include "screen/md_input.h"
#include "screen/md_pairing.h"
#include "screen/md_transport.h"
#include "screen/md_types.h"
#include "screen/md_wire.h"

#define MD_LOG_TAG "FastControlScreenJNI"
#define MD_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, MD_LOG_TAG, __VA_ARGS__)

#define MD_JNI_MAX_SLOTS 16u
#define MD_JNI_VIDEO_SCRATCH_BASE_CAP 262144u
#define MD_JNI_VIDEO_SCRATCH_SHRINK_THRESHOLD 524288u
#define MD_JNI_VIDEO_SHRINK_STREAK 120u

typedef struct MdJniGlobals {
    JavaVM *jvm;
    pthread_key_t detach_key;
    bool detach_key_ready;
    pthread_key_t in_cb_key;
    bool in_cb_key_ready;

    jclass cls_string;
    jmethodID mid_string_ctor;
    jstring str_utf8;

    jclass cls_pairing_uri;
    jmethodID mid_pairing_uri_ctor;

    jclass cls_telemetry;
    jmethodID mid_telemetry_ctor;

    jclass cls_window_info;
    jmethodID mid_window_info_ctor;

    jclass cls_agent_session;
    jmethodID mid_agent_session_ctor;

    jclass cls_listener;
    jmethodID mid_on_video_frame;
    jmethodID mid_on_window_list;
    jmethodID mid_on_agent_list;
    jmethodID mid_on_clipboard_text;
    jmethodID mid_on_clipboard_image;
    jmethodID mid_on_freefall_event;
    jmethodID mid_on_session_state;
    jmethodID mid_on_device_paired;
    jmethodID mid_on_cursor_pos;
    jmethodID mid_on_audio_frame;

    jclass cls_host_listener;
    jmethodID mid_host_on_session_state;
    jmethodID mid_host_on_stream_config;
    jmethodID mid_host_on_idr_requested;
    jmethodID mid_host_on_bitrate_target;
    jmethodID mid_host_on_mouse_input;
    jmethodID mid_host_on_scroll_input;
    jmethodID mid_host_on_key_input;
    jmethodID mid_host_on_text_input;
    jmethodID mid_host_on_macro_input;
    jmethodID mid_host_on_clipboard_text;
    jmethodID mid_host_on_clipboard_image;
    jmethodID mid_host_on_wake_display;
    jmethodID mid_host_on_android_action;
    jmethodID mid_host_on_peer_disconnect;
} MdJniGlobals;

static MdJniGlobals g_jni;

typedef struct MdJniClientCtx {
    MdTransport *transport;
    jobject listener_ref;
    pthread_mutex_t video_lock;
    uint8_t *video_scratch;
    size_t video_scratch_cap;
    uint32_t small_frame_streak;
} MdJniClientCtx;

typedef struct MdJniHandleSlot {
    MdJniClientCtx *ctx;
    uint64_t generation;
    uint32_t active_calls;
    bool closing;
} MdJniHandleSlot;

static pthread_mutex_t g_table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_table_cv = PTHREAD_COND_INITIALIZER;
static MdJniHandleSlot g_slots[MD_JNI_MAX_SLOTS];
static uint64_t g_next_generation = 1u;

static size_t md_bounded_strlen(const char *s, size_t max_len) {
    if (s == NULL) {
        return 0u;
    }
    size_t n = 0u;
    while (n < max_len && s[n] != '\0') {
        n++;
    }
    return n;
}

static void md_jni_clear_exception(JNIEnv *env, const char *where) {
    if (env != NULL && (*env)->ExceptionCheck(env)) {
        MD_LOGE("JNI exception in %s", where);
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
}

static void md_copy_jstring_cstr(JNIEnv *env, jstring jstr, char *dst, size_t dst_cap) {
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    dst[0] = '\0';
    if (jstr == NULL) {
        return;
    }
    const char *utf = (*env)->GetStringUTFChars(env, jstr, NULL);
    if (utf == NULL) {
        md_jni_clear_exception(env, "GetStringUTFChars");
        return;
    }
    size_t len = strlen(utf);
    if (len >= dst_cap) {
        len = dst_cap - 1u;
    }
    if (len > 0u) {
        memcpy(dst, utf, len);
    }
    dst[len] = '\0';
    (*env)->ReleaseStringUTFChars(env, jstr, utf);
}

static void md_jni_detach_thread(void *val) {
    (void)val;
    if (g_jni.jvm != NULL) {
        (void)(*g_jni.jvm)->DetachCurrentThread(g_jni.jvm);
    }
}

static bool md_jni_in_callback(void) {
    if (!g_jni.in_cb_key_ready) {
        return false;
    }
    return pthread_getspecific(g_jni.in_cb_key) != NULL;
}

static void md_jni_set_in_callback(bool active) {
    if (g_jni.in_cb_key_ready) {
        (void)pthread_setspecific(g_jni.in_cb_key, active ? (void *)1 : NULL);
    }
}

static bool md_jni_acquire_env(JNIEnv **out_env, bool *out_detach_immediately) {
    *out_env = NULL;
    *out_detach_immediately = false;
    if (g_jni.jvm == NULL) {
        return false;
    }
    JNIEnv *env = NULL;
    jint rc = (*g_jni.jvm)->GetEnv(g_jni.jvm, (void **)&env, JNI_VERSION_1_6);
    if (rc == JNI_OK && env != NULL) {
        *out_env = env;
        return true;
    }
    if (rc == JNI_EDETACHED) {
        if ((*g_jni.jvm)->AttachCurrentThread(g_jni.jvm, &env, NULL) != JNI_OK || env == NULL) {
            return false;
        }
        if (g_jni.detach_key_ready && pthread_setspecific(g_jni.detach_key, env) == 0) {
            *out_env = env;
            *out_detach_immediately = false;
            return true;
        }
        *out_env = env;
        *out_detach_immediately = true;
        return true;
    }
    return false;
}

static void md_jni_release_env(bool detach_immediately) {
    if (detach_immediately && g_jni.jvm != NULL) {
        (void)(*g_jni.jvm)->DetachCurrentThread(g_jni.jvm);
    }
}

/* Handle slot + generation table (eliminates raw jlong pointer UAF/double-free). */
static jlong md_jni_register_ctx(MdJniClientCtx *ctx) {
    if (ctx == NULL) {
        return 0;
    }
    pthread_mutex_lock(&g_table_lock);
    for (uint32_t i = 0u; i < MD_JNI_MAX_SLOTS; i++) {
        if (g_slots[i].ctx == NULL && !g_slots[i].closing && g_slots[i].active_calls == 0u) {
            uint64_t gen = g_next_generation++;
            if (gen == 0u || gen >= (1ULL << 46u)) {
                g_next_generation = 1u;
                gen = g_next_generation++;
            }
            g_slots[i].ctx = ctx;
            g_slots[i].generation = gen;
            g_slots[i].active_calls = 0u;
            g_slots[i].closing = false;
            uint64_t encoded = (gen << 16u) | (uint64_t)(i + 1u);
            pthread_mutex_unlock(&g_table_lock);
            return (jlong)encoded;
        }
    }
    pthread_mutex_unlock(&g_table_lock);
    MD_LOGE("JNI client handle table exhausted");
    return 0;
}

static bool md_jni_decode_handle(jlong handle, uint32_t *out_idx, uint64_t *out_gen) {
    if (handle <= 0) {
        return false;
    }
    uint64_t raw = (uint64_t)handle;
    uint32_t slot_one = (uint32_t)(raw & 0xFFFFu);
    uint64_t gen = raw >> 16u;
    if (slot_one == 0u || slot_one > MD_JNI_MAX_SLOTS || gen == 0u) {
        return false;
    }
    *out_idx = slot_one - 1u;
    *out_gen = gen;
    return true;
}

static MdJniClientCtx *md_jni_acquire_ctx(jlong handle, uint32_t *out_idx) {
    uint32_t idx = 0u;
    uint64_t gen = 0u;
    if (!md_jni_decode_handle(handle, &idx, &gen)) {
        return NULL;
    }
    pthread_mutex_lock(&g_table_lock);
    MdJniHandleSlot *slot = &g_slots[idx];
    if (slot->ctx == NULL || slot->closing || slot->generation != gen || slot->ctx->transport == NULL) {
        pthread_mutex_unlock(&g_table_lock);
        return NULL;
    }
    slot->active_calls++;
    MdJniClientCtx *ctx = slot->ctx;
    pthread_mutex_unlock(&g_table_lock);
    *out_idx = idx;
    return ctx;
}

static void md_jni_release_ctx(uint32_t idx) {
    if (idx >= MD_JNI_MAX_SLOTS) {
        return;
    }
    pthread_mutex_lock(&g_table_lock);
    if (g_slots[idx].active_calls > 0u) {
        g_slots[idx].active_calls--;
    }
    if (g_slots[idx].active_calls == 0u && g_slots[idx].closing) {
        pthread_cond_broadcast(&g_table_cv);
    }
    pthread_mutex_unlock(&g_table_lock);
}

static jstring md_jni_new_utf8_string(JNIEnv *env, const char *cstr, size_t max_len) {
    size_t len = md_bounded_strlen(cstr, max_len);
    if (len > (size_t)INT32_MAX) {
        len = (size_t)INT32_MAX;
    }
    jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
    if (arr == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "NewByteArray(utf8)");
        if (arr != NULL) {
            (*env)->DeleteLocalRef(env, arr);
        }
        return NULL;
    }
    if (len > 0u) {
        (*env)->SetByteArrayRegion(env, arr, 0, (jsize)len, (const jbyte *)cstr);
        if ((*env)->ExceptionCheck(env)) {
            md_jni_clear_exception(env, "SetByteArrayRegion(utf8)");
            (*env)->DeleteLocalRef(env, arr);
            return NULL;
        }
    }
    jstring str = (jstring)(*env)->NewObject(
        env, g_jni.cls_string, g_jni.mid_string_ctor, arr, g_jni.str_utf8);
    (*env)->DeleteLocalRef(env, arr);
    if (str == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "String(byte[], UTF-8)");
        if (str != NULL) {
            (*env)->DeleteLocalRef(env, str);
        }
        return NULL;
    }
    return str;
}

static jbyteArray md_jni_new_byte_array(JNIEnv *env, const uint8_t *data, size_t len) {
    if (len > (size_t)INT32_MAX) {
        return NULL;
    }
    jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
    if (arr == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "NewByteArray");
        if (arr != NULL) {
            (*env)->DeleteLocalRef(env, arr);
        }
        return NULL;
    }
    if (len > 0u && data != NULL) {
        (*env)->SetByteArrayRegion(env, arr, 0, (jsize)len, (const jbyte *)data);
        if ((*env)->ExceptionCheck(env)) {
            md_jni_clear_exception(env, "SetByteArrayRegion");
            (*env)->DeleteLocalRef(env, arr);
            return NULL;
        }
    }
    return arr;
}

static jobject md_jni_build_telemetry(JNIEnv *env, const MdTelemetrySnapshot *snap) {
    if (snap == NULL) {
        return NULL;
    }
    jstring peer_ip = md_jni_new_utf8_string(env, snap->peer_ip, sizeof(snap->peer_ip));
    jstring peer_name = md_jni_new_utf8_string(env, snap->peer_name, sizeof(snap->peer_name));
    if (peer_ip == NULL || peer_name == NULL) {
        if (peer_ip != NULL) {
            (*env)->DeleteLocalRef(env, peer_ip);
        }
        if (peer_name != NULL) {
            (*env)->DeleteLocalRef(env, peer_name);
        }
        return NULL;
    }
    jobject obj = (*env)->NewObject(
        env,
        g_jni.cls_telemetry,
        g_jni.mid_telemetry_ctor,
        (jint)snap->fps_x10,
        (jint)snap->capture_encode_us,
        (jint)snap->decode_us,
        (jint)snap->rtt_us,
        (jint)snap->reconnect_last_us,
        (jint)snap->bitrate_kbps,
        (jint)snap->packet_loss_permille,
        (jlong)snap->fec_recovered,
        (jlong)snap->frames_sent,
        (jlong)snap->frames_received,
        (jlong)snap->frames_dropped,
        (jlong)snap->bytes_sent,
        (jlong)snap->bytes_received,
        (jint)snap->video_width,
        (jint)snap->video_height,
        (jint)snap->focused_window_id,
        (jint)snap->cropped_window_id,
        (jint)snap->active_path,
        (jint)snap->codec,
        (jint)snap->session_state,
        (jboolean)(snap->video_active ? JNI_TRUE : JNI_FALSE),
        peer_ip,
        peer_name);
    (*env)->DeleteLocalRef(env, peer_ip);
    (*env)->DeleteLocalRef(env, peer_name);
    if (obj == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "NewObject(NativeTelemetry)");
        if (obj != NULL) {
            (*env)->DeleteLocalRef(env, obj);
        }
        return NULL;
    }
    return obj;
}

static jclass md_jni_cache_class(JNIEnv *env, const char *name) {
    jclass local = (*env)->FindClass(env, name);
    if (local == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, name);
        if (local != NULL) {
            (*env)->DeleteLocalRef(env, local);
        }
        return NULL;
    }
    jclass global = (jclass)(*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);
    if (global == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "NewGlobalRef");
        if (global != NULL) {
            (*env)->DeleteGlobalRef(env, global);
        }
        return NULL;
    }
    return global;
}

static jmethodID md_jni_cache_method(JNIEnv *env, jclass cls, const char *name, const char *sig) {
    if (cls == NULL) {
        return NULL;
    }
    jmethodID mid = (*env)->GetMethodID(env, cls, name, sig);
    if (mid == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, name);
        return NULL;
    }
    return mid;
}

static void md_jni_cleanup_globals(JNIEnv *env) {
    if (env != NULL) {
        if (g_jni.str_utf8 != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.str_utf8);
        }
        if (g_jni.cls_string != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_string);
        }
        if (g_jni.cls_pairing_uri != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_pairing_uri);
        }
        if (g_jni.cls_telemetry != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_telemetry);
        }
        if (g_jni.cls_window_info != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_window_info);
        }
        if (g_jni.cls_agent_session != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_agent_session);
        }
        if (g_jni.cls_listener != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_listener);
        }
        if (g_jni.cls_host_listener != NULL) {
            (*env)->DeleteGlobalRef(env, g_jni.cls_host_listener);
        }
    }
    if (g_jni.detach_key_ready) {
        (void)pthread_key_delete(g_jni.detach_key);
    }
    if (g_jni.in_cb_key_ready) {
        (void)pthread_key_delete(g_jni.in_cb_key);
    }
    memset(&g_jni, 0, sizeof(g_jni));
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    memset(&g_jni, 0, sizeof(g_jni));
    g_jni.jvm = vm;

    if (pthread_key_create(&g_jni.detach_key, md_jni_detach_thread) == 0) {
        g_jni.detach_key_ready = true;
    }
    if (pthread_key_create(&g_jni.in_cb_key, NULL) == 0) {
        g_jni.in_cb_key_ready = true;
    }

    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || env == NULL) {
        md_jni_cleanup_globals(NULL);
        return JNI_ERR;
    }

    g_jni.cls_string = md_jni_cache_class(env, "java/lang/String");
    g_jni.cls_pairing_uri = md_jni_cache_class(env, "net/siraj/fastcontrol/bridge/NativePairingUri");
    g_jni.cls_telemetry = md_jni_cache_class(env, "net/siraj/fastcontrol/bridge/NativeTelemetry");
    g_jni.cls_window_info = md_jni_cache_class(env, "net/siraj/fastcontrol/bridge/NativeWindowInfo");
    g_jni.cls_agent_session = md_jni_cache_class(env, "net/siraj/fastcontrol/bridge/NativeAgentSession");
    g_jni.cls_listener = md_jni_cache_class(env, "net/siraj/fastcontrol/bridge/NativeSessionListener");
    g_jni.cls_host_listener = md_jni_cache_class(env, "net/siraj/fastcontrol/bridge/NativeHostListener");

    if (g_jni.cls_string == NULL ||
        g_jni.cls_pairing_uri == NULL ||
        g_jni.cls_telemetry == NULL ||
        g_jni.cls_window_info == NULL ||
        g_jni.cls_agent_session == NULL ||
        g_jni.cls_listener == NULL ||
        g_jni.cls_host_listener == NULL) {
        MD_LOGE("Failed to cache required JNI classes");
        md_jni_cleanup_globals(env);
        return JNI_ERR;
    }

    g_jni.mid_string_ctor = md_jni_cache_method(env, g_jni.cls_string, "<init>", "([BLjava/lang/String;)V");
    jstring local_utf8 = (*env)->NewStringUTF(env, "UTF-8");
    if (local_utf8 != NULL && !(*env)->ExceptionCheck(env)) {
        g_jni.str_utf8 = (jstring)(*env)->NewGlobalRef(env, local_utf8);
        (*env)->DeleteLocalRef(env, local_utf8);
        if ((*env)->ExceptionCheck(env)) {
            md_jni_clear_exception(env, "NewGlobalRef(UTF-8)");
            g_jni.str_utf8 = NULL;
        }
    } else {
        md_jni_clear_exception(env, "NewStringUTF(UTF-8)");
        if (local_utf8 != NULL) {
            (*env)->DeleteLocalRef(env, local_utf8);
        }
    }

    g_jni.mid_pairing_uri_ctor = md_jni_cache_method(
        env,
        g_jni.cls_pairing_uri,
        "<init>",
        "([B[B[BLjava/lang/String;IZLjava/lang/String;IZLjava/lang/String;)V");

    g_jni.mid_telemetry_ctor = md_jni_cache_method(
        env,
        g_jni.cls_telemetry,
        "<init>",
        "(IIIIIIIJJJJJJIIIIIIIZLjava/lang/String;Ljava/lang/String;)V");

    g_jni.mid_window_info_ctor = md_jni_cache_method(
        env,
        g_jni.cls_window_info,
        "<init>",
        "(IIIIIIZZZLjava/lang/String;Ljava/lang/String;)V");

    g_jni.mid_agent_session_ctor = md_jni_cache_method(
        env,
        g_jni.cls_agent_session,
        "<init>",
        "(IIIIJLjava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");

    g_jni.mid_on_video_frame = md_jni_cache_method(
        env, g_jni.cls_listener, "onVideoFrame", "(Ljava/nio/ByteBuffer;IJIIII)V");
    g_jni.mid_on_window_list = md_jni_cache_method(
        env,
        g_jni.cls_listener,
        "onWindowList",
        "(III[Lnet/siraj/fastcontrol/bridge/NativeWindowInfo;)V");
    g_jni.mid_on_agent_list = md_jni_cache_method(
        env,
        g_jni.cls_listener,
        "onAgentList",
        "(J[Lnet/siraj/fastcontrol/bridge/NativeAgentSession;)V");
    g_jni.mid_on_clipboard_text = md_jni_cache_method(
        env, g_jni.cls_listener, "onClipboardText", "([B)V");
    g_jni.mid_on_clipboard_image = md_jni_cache_method(
        env, g_jni.cls_listener, "onClipboardImage", "([B)V");
    g_jni.mid_on_freefall_event = md_jni_cache_method(
        env, g_jni.cls_listener, "onFreefallEvent", "([B)V");
    g_jni.mid_on_session_state = md_jni_cache_method(
        env,
        g_jni.cls_listener,
        "onSessionState",
        "(ILnet/siraj/fastcontrol/bridge/NativeTelemetry;)V");
    g_jni.mid_on_device_paired = md_jni_cache_method(
        env,
        g_jni.cls_listener,
        "onDevicePaired",
        "([B[BLjava/lang/String;J)V");
    g_jni.mid_on_cursor_pos = md_jni_cache_method(
        env,
        g_jni.cls_listener,
        "onCursorPos",
        "(IIII)V");
    g_jni.mid_on_audio_frame = md_jni_cache_method(
        env,
        g_jni.cls_listener,
        "onAudioFrame",
        "([BIII)V");

    g_jni.mid_host_on_session_state = md_jni_cache_method(
        env,
        g_jni.cls_host_listener,
        "onSessionState",
        "(ILnet/siraj/fastcontrol/bridge/NativeTelemetry;)V");
    g_jni.mid_host_on_stream_config = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onStreamConfig", "(IIIIIII)V");
    g_jni.mid_host_on_idr_requested = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onIdrRequested", "()V");
    g_jni.mid_host_on_bitrate_target = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onBitrateTarget", "(II)V");
    g_jni.mid_host_on_mouse_input = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onMouseInput", "(IIIIII)V");
    g_jni.mid_host_on_scroll_input = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onScrollInput", "(IIII)V");
    g_jni.mid_host_on_key_input = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onKeyInput", "(IZI)V");
    g_jni.mid_host_on_text_input = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onTextInput", "([B)V");
    g_jni.mid_host_on_macro_input = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onMacroInput", "(I)V");
    g_jni.mid_host_on_clipboard_text = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onClipboardText", "([B)V");
    g_jni.mid_host_on_clipboard_image = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onClipboardImage", "([BZ)V");
    g_jni.mid_host_on_wake_display = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onWakeDisplay", "()V");
    g_jni.mid_host_on_android_action = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onAndroidAction", "(II)V");
    g_jni.mid_host_on_peer_disconnect = md_jni_cache_method(
        env, g_jni.cls_host_listener, "onPeerDisconnect", "()V");

    if (g_jni.mid_string_ctor == NULL ||
        g_jni.str_utf8 == NULL ||
        g_jni.mid_pairing_uri_ctor == NULL ||
        g_jni.mid_telemetry_ctor == NULL ||
        g_jni.mid_window_info_ctor == NULL ||
        g_jni.mid_agent_session_ctor == NULL ||
        g_jni.mid_on_video_frame == NULL ||
        g_jni.mid_on_window_list == NULL ||
        g_jni.mid_on_agent_list == NULL ||
        g_jni.mid_on_clipboard_text == NULL ||
        g_jni.mid_on_clipboard_image == NULL ||
        g_jni.mid_on_freefall_event == NULL ||
        g_jni.mid_on_session_state == NULL ||
        g_jni.mid_on_device_paired == NULL ||
        g_jni.mid_on_cursor_pos == NULL ||
        g_jni.mid_on_audio_frame == NULL ||
        g_jni.mid_host_on_session_state == NULL ||
        g_jni.mid_host_on_stream_config == NULL ||
        g_jni.mid_host_on_idr_requested == NULL ||
        g_jni.mid_host_on_bitrate_target == NULL ||
        g_jni.mid_host_on_mouse_input == NULL ||
        g_jni.mid_host_on_scroll_input == NULL ||
        g_jni.mid_host_on_key_input == NULL ||
        g_jni.mid_host_on_text_input == NULL ||
        g_jni.mid_host_on_macro_input == NULL ||
        g_jni.mid_host_on_clipboard_text == NULL ||
        g_jni.mid_host_on_clipboard_image == NULL ||
        g_jni.mid_host_on_wake_display == NULL ||
        g_jni.mid_host_on_android_action == NULL ||
        g_jni.mid_host_on_peer_disconnect == NULL ||
        (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "JNI_OnLoad");
        MD_LOGE("Failed to cache required JNI method IDs");
        md_jni_cleanup_globals(env);
        return JNI_ERR;
    }

    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM *vm, void *reserved) {
    (void)reserved;
    JNIEnv *env = NULL;
    if (vm != NULL && (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
        md_jni_cleanup_globals(env);
    } else {
        md_jni_cleanup_globals(NULL);
    }
}

static void md_cb_on_video_frame(void *user_ctx,
                                 const uint8_t *frame_data,
                                 size_t frame_len,
                                 uint32_t frame_id,
                                 uint64_t pts_us,
                                 MdVideoCodec codec,
                                 uint16_t width,
                                 uint16_t height,
                                 uint8_t flags) {
    MdJniClientCtx *ctx = (MdJniClientCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL || frame_data == NULL || frame_len == 0u) {
        return;
    }
    if (frame_len > MD_MAX_VIDEO_FRAME_LEN) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }

    md_jni_set_in_callback(true);
    pthread_mutex_lock(&ctx->video_lock);
    if (frame_len > ctx->video_scratch_cap) {
        size_t new_cap = frame_len;
        if (new_cap < MD_JNI_VIDEO_SCRATCH_BASE_CAP) {
            new_cap = MD_JNI_VIDEO_SCRATCH_BASE_CAP;
        }
        uint8_t *resized = (uint8_t *)realloc(ctx->video_scratch, new_cap);
        if (resized == NULL) {
            pthread_mutex_unlock(&ctx->video_lock);
            md_jni_set_in_callback(false);
            md_jni_release_env(detach_now);
            return;
        }
        ctx->video_scratch = resized;
        ctx->video_scratch_cap = new_cap;
        ctx->small_frame_streak = 0u;
    } else if (ctx->video_scratch_cap > MD_JNI_VIDEO_SCRATCH_SHRINK_THRESHOLD &&
               frame_len <= MD_JNI_VIDEO_SCRATCH_BASE_CAP) {
        ctx->small_frame_streak++;
        if (ctx->small_frame_streak >= MD_JNI_VIDEO_SHRINK_STREAK) {
            uint8_t *shrunk = (uint8_t *)realloc(ctx->video_scratch, MD_JNI_VIDEO_SCRATCH_BASE_CAP);
            if (shrunk != NULL) {
                ctx->video_scratch = shrunk;
                ctx->video_scratch_cap = MD_JNI_VIDEO_SCRATCH_BASE_CAP;
            }
            ctx->small_frame_streak = 0u;
        }
    } else {
        ctx->small_frame_streak = 0u;
    }
    memcpy(ctx->video_scratch, frame_data, frame_len);

    if ((*env)->PushLocalFrame(env, 16) == 0) {
        jobject direct_buf = (*env)->NewDirectByteBuffer(env, ctx->video_scratch, (jlong)frame_len);
        if (direct_buf != NULL && !(*env)->ExceptionCheck(env)) {
            (*env)->CallVoidMethod(
                env,
                ctx->listener_ref,
                g_jni.mid_on_video_frame,
                direct_buf,
                (jint)frame_id,
                (jlong)pts_us,
                (jint)codec,
                (jint)width,
                (jint)height,
                (jint)flags);
            md_jni_clear_exception(env, "onVideoFrame");
        } else {
            md_jni_clear_exception(env, "NewDirectByteBuffer");
        }
        (*env)->PopLocalFrame(env, NULL);
    } else {
        md_jni_clear_exception(env, "PushLocalFrame(video)");
    }
    pthread_mutex_unlock(&ctx->video_lock);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_cb_on_ctrl_msg(void *user_ctx,
                              MdCtrlKind kind,
                              const uint8_t *payload,
                              size_t payload_len) {
    MdJniClientCtx *ctx = (MdJniClientCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }

    md_jni_set_in_callback(true);
    if ((*env)->PushLocalFrame(env, 64) != 0) {
        md_jni_clear_exception(env, "PushLocalFrame(ctrl)");
        md_jni_set_in_callback(false);
        md_jni_release_env(detach_now);
        return;
    }

    if (kind == MD_CTRL_WINDOW_LIST_RESP && payload != NULL) {
        MdWindowList *wlist = (MdWindowList *)calloc(1u, sizeof(MdWindowList));
        if (wlist != NULL) {
            if (md_agent_decode_window_list(payload, payload_len, wlist) == MD_OK) {
                uint16_t count = wlist->count;
                if (count > MD_MAX_WINDOWS) {
                    count = MD_MAX_WINDOWS;
                }
                jobjectArray arr = (*env)->NewObjectArray(env, (jsize)count, g_jni.cls_window_info, NULL);
                if (arr != NULL && !(*env)->ExceptionCheck(env)) {
                    bool arr_ok = true;
                    for (uint16_t i = 0u; i < count; i++) {
                        const MdWindowInfo *w = &wlist->items[i];
                        jstring app_name = md_jni_new_utf8_string(env, w->app_name, sizeof(w->app_name));
                        jstring title = md_jni_new_utf8_string(env, w->title, sizeof(w->title));
                        jobject item = NULL;
                        if (app_name != NULL && title != NULL) {
                            item = (*env)->NewObject(
                                env,
                                g_jni.cls_window_info,
                                g_jni.mid_window_info_ctor,
                                (jint)w->window_id,
                                (jint)w->pid,
                                (jint)w->x,
                                (jint)w->y,
                                (jint)w->width,
                                (jint)w->height,
                                (jboolean)(w->is_onscreen != 0u ? JNI_TRUE : JNI_FALSE),
                                (jboolean)(w->is_focused != 0u ? JNI_TRUE : JNI_FALSE),
                                (jboolean)(w->is_coding_app != 0u ? JNI_TRUE : JNI_FALSE),
                                app_name,
                                title);
                        }
                        if (app_name != NULL) {
                            (*env)->DeleteLocalRef(env, app_name);
                        }
                        if (title != NULL) {
                            (*env)->DeleteLocalRef(env, title);
                        }
                        if (item == NULL || (*env)->ExceptionCheck(env)) {
                            md_jni_clear_exception(env, "NewObject(NativeWindowInfo)");
                            if (item != NULL) {
                                (*env)->DeleteLocalRef(env, item);
                            }
                            arr_ok = false;
                            break;
                        }
                        (*env)->SetObjectArrayElement(env, arr, (jsize)i, item);
                        (*env)->DeleteLocalRef(env, item);
                        if ((*env)->ExceptionCheck(env)) {
                            md_jni_clear_exception(env, "SetObjectArrayElement(window)");
                            arr_ok = false;
                            break;
                        }
                    }
                    if (arr_ok) {
                        (*env)->CallVoidMethod(
                            env,
                            ctx->listener_ref,
                            g_jni.mid_on_window_list,
                            (jint)wlist->active_window_id,
                            (jint)wlist->display_width,
                            (jint)wlist->display_height,
                            arr);
                        md_jni_clear_exception(env, "onWindowList");
                    }
                } else {
                    md_jni_clear_exception(env, "NewObjectArray(window)");
                }
            }
            free(wlist);
        }
    } else if (kind == MD_CTRL_AGENT_LIST_RESP && payload != NULL) {
        MdAgentList *alist = (MdAgentList *)calloc(1u, sizeof(MdAgentList));
        if (alist != NULL) {
            if (md_agent_decode_agent_list(payload, payload_len, alist) == MD_OK) {
                uint16_t count = alist->count;
                if (count > MD_MAX_AGENTS) {
                    count = MD_MAX_AGENTS;
                }
                jobjectArray arr = (*env)->NewObjectArray(env, (jsize)count, g_jni.cls_agent_session, NULL);
                if (arr != NULL && !(*env)->ExceptionCheck(env)) {
                    bool arr_ok = true;
                    for (uint16_t i = 0u; i < count; i++) {
                        const MdAgentSession *a = &alist->items[i];
                        jstring sid = md_jni_new_utf8_string(env, a->session_id, sizeof(a->session_id));
                        jstring title = md_jni_new_utf8_string(env, a->title, sizeof(a->title));
                        jstring detail = md_jni_new_utf8_string(env, a->detail, sizeof(a->detail));
                        jobject item = NULL;
                        if (sid != NULL && title != NULL && detail != NULL) {
                            item = (*env)->NewObject(
                                env,
                                g_jni.cls_agent_session,
                                g_jni.mid_agent_session_ctor,
                                (jint)a->kind,
                                (jint)a->state,
                                (jint)a->window_id,
                                (jint)a->pid,
                                (jlong)a->updated_at_unix,
                                sid,
                                title,
                                detail);
                        }
                        if (sid != NULL) {
                            (*env)->DeleteLocalRef(env, sid);
                        }
                        if (title != NULL) {
                            (*env)->DeleteLocalRef(env, title);
                        }
                        if (detail != NULL) {
                            (*env)->DeleteLocalRef(env, detail);
                        }
                        if (item == NULL || (*env)->ExceptionCheck(env)) {
                            md_jni_clear_exception(env, "NewObject(NativeAgentSession)");
                            if (item != NULL) {
                                (*env)->DeleteLocalRef(env, item);
                            }
                            arr_ok = false;
                            break;
                        }
                        (*env)->SetObjectArrayElement(env, arr, (jsize)i, item);
                        (*env)->DeleteLocalRef(env, item);
                        if ((*env)->ExceptionCheck(env)) {
                            md_jni_clear_exception(env, "SetObjectArrayElement(agent)");
                            arr_ok = false;
                            break;
                        }
                    }
                    if (arr_ok) {
                        (*env)->CallVoidMethod(
                            env,
                            ctx->listener_ref,
                            g_jni.mid_on_agent_list,
                            (jlong)alist->sampled_at_unix,
                            arr);
                        md_jni_clear_exception(env, "onAgentList");
                    }
                } else {
                    md_jni_clear_exception(env, "NewObjectArray(agent)");
                }
            }
            free(alist);
        }
    } else if (kind == MD_CTRL_CLIPBOARD_TEXT && payload != NULL) {
        jbyteArray bytes = md_jni_new_byte_array(env, payload, payload_len);
        if (bytes != NULL) {
            (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_on_clipboard_text, bytes);
            md_jni_clear_exception(env, "onClipboardText");
        }
    } else if (kind == MD_CTRL_CLIPBOARD_IMAGE && payload != NULL) {
        jbyteArray bytes = md_jni_new_byte_array(env, payload, payload_len);
        if (bytes != NULL) {
            (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_on_clipboard_image, bytes);
            md_jni_clear_exception(env, "onClipboardImage");
        }
    } else if (kind == MD_CTRL_FREEFALL_EVENT && payload != NULL && g_jni.mid_on_freefall_event != NULL) {
        jbyteArray bytes = md_jni_new_byte_array(env, payload, payload_len);
        if (bytes != NULL) {
            (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_on_freefall_event, bytes);
            md_jni_clear_exception(env, "onFreefallEvent");
        }
    }

    (*env)->PopLocalFrame(env, NULL);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_cb_on_cursor_pos(void *user_ctx,
                                uint16_t norm_x,
                                uint16_t norm_y,
                                uint16_t disp_w,
                                uint16_t disp_h) {
    MdJniClientCtx *ctx = (MdJniClientCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    (*env)->CallVoidMethod(
        env,
        ctx->listener_ref,
        g_jni.mid_on_cursor_pos,
        (jint)norm_x,
        (jint)norm_y,
        (jint)disp_w,
        (jint)disp_h);
    md_jni_clear_exception(env, "onCursorPos");
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_cb_on_session_state(void *user_ctx,
                                   MdSessionState state,
                                   const MdTelemetrySnapshot *telemetry) {
    MdJniClientCtx *ctx = (MdJniClientCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    if ((*env)->PushLocalFrame(env, 16) != 0) {
        md_jni_clear_exception(env, "PushLocalFrame(state)");
        md_jni_set_in_callback(false);
        md_jni_release_env(detach_now);
        return;
    }
    MdTelemetrySnapshot empty_snap;
    memset(&empty_snap, 0, sizeof(empty_snap));
    empty_snap.session_state = state;
    const MdTelemetrySnapshot *use_snap = telemetry != NULL ? telemetry : &empty_snap;
    jobject tel_obj = md_jni_build_telemetry(env, use_snap);
    if (tel_obj != NULL) {
        (*env)->CallVoidMethod(
            env, ctx->listener_ref, g_jni.mid_on_session_state, (jint)state, tel_obj);
        md_jni_clear_exception(env, "onSessionState");
    }
    (*env)->PopLocalFrame(env, NULL);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_cb_on_device_paired(void *user_ctx, const MdPairedDevice *device) {
    MdJniClientCtx *ctx = (MdJniClientCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL || device == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    if ((*env)->PushLocalFrame(env, 16) != 0) {
        md_jni_clear_exception(env, "PushLocalFrame(paired)");
        md_jni_set_in_callback(false);
        md_jni_release_env(detach_now);
        return;
    }
    jbyteArray xpk = md_jni_new_byte_array(env, device->x25519_pk, MD_KEY_LEN);
    jbyteArray epk = md_jni_new_byte_array(env, device->ed25519_pk, MD_ED25519_PK_LEN);
    jstring name = md_jni_new_utf8_string(env, device->device_name, sizeof(device->device_name));
    if (xpk != NULL && epk != NULL && name != NULL) {
        (*env)->CallVoidMethod(
            env,
            ctx->listener_ref,
            g_jni.mid_on_device_paired,
            xpk,
            epk,
            name,
            (jlong)device->last_handshake_seq);
        md_jni_clear_exception(env, "onDevicePaired");
    }
    (*env)->PopLocalFrame(env, NULL);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_cb_on_audio_frame(void *user_ctx,
                                 const uint8_t *audio_data,
                                 size_t audio_len,
                                 uint32_t seq,
                                 uint64_t pts_us,
                                 uint32_t sample_rate,
                                 uint8_t channels,
                                 uint8_t format,
                                 uint16_t frame_samples) {
    (void)seq;
    (void)pts_us;
    (void)frame_samples;
    MdJniClientCtx *ctx = (MdJniClientCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL || audio_data == NULL || audio_len == 0u) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    if ((*env)->PushLocalFrame(env, 8) != 0) {
        md_jni_clear_exception(env, "PushLocalFrame(audio)");
        md_jni_set_in_callback(false);
        md_jni_release_env(detach_now);
        return;
    }
    jbyteArray arr = md_jni_new_byte_array(env, audio_data, audio_len);
    if (arr != NULL) {
        (*env)->CallVoidMethod(
            env,
            ctx->listener_ref,
            g_jni.mid_on_audio_frame,
            arr,
            (jint)sample_rate,
            (jint)channels,
            (jint)format);
        md_jni_clear_exception(env, "onAudioFrame");
    }
    (*env)->PopLocalFrame(env, NULL);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static size_t md_jni_extract_paths(JNIEnv *env,
                                   jobjectArray hosts,
                                   jintArray ports,
                                   jintArray kinds,
                                   MdEndpoint out_paths[MD_MAX_PATHS]) {
    memset(out_paths, 0, sizeof(MdEndpoint) * MD_MAX_PATHS);
    if (hosts == NULL || ports == NULL || kinds == NULL) {
        return 0u;
    }
    jsize h_len = (*env)->GetArrayLength(env, hosts);
    jsize p_len = (*env)->GetArrayLength(env, ports);
    jsize k_len = (*env)->GetArrayLength(env, kinds);
    jsize count = h_len;
    if (p_len < count) {
        count = p_len;
    }
    if (k_len < count) {
        count = k_len;
    }
    if (count <= 0) {
        return 0u;
    }
    if ((size_t)count > MD_MAX_PATHS) {
        count = (jsize)MD_MAX_PATHS;
    }

    jint port_buf[MD_MAX_PATHS];
    jint kind_buf[MD_MAX_PATHS];
    (*env)->GetIntArrayRegion(env, ports, 0, count, port_buf);
    (*env)->GetIntArrayRegion(env, kinds, 0, count, kind_buf);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetIntArrayRegion(paths)");
        return 0u;
    }

    size_t valid = 0u;
    for (jsize i = 0; i < count; i++) {
        jstring jhost = (jstring)(*env)->GetObjectArrayElement(env, hosts, i);
        if (jhost == NULL) {
            md_jni_clear_exception(env, "GetObjectArrayElement(host)");
            continue;
        }
        MdEndpoint ep;
        memset(&ep, 0, sizeof(ep));
        md_copy_jstring_cstr(env, jhost, ep.host, sizeof(ep.host));
        (*env)->DeleteLocalRef(env, jhost);
        if (ep.host[0] == '\0' || port_buf[i] <= 0 || port_buf[i] > 65535) {
            continue;
        }
        ep.port = (uint16_t)port_buf[i];
        ep.kind = (MdPathKind)kind_buf[i];
        out_paths[valid++] = ep;
    }
    return valid;
}

static jint md_jni_send_byte_ctrl_bounded(JNIEnv *env,
                                          jlong handle,
                                          MdCtrlKind kind,
                                          jbyteArray payload_arr,
                                          size_t min_len,
                                          size_t max_len) {
    if (payload_arr == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jsize len = (*env)->GetArrayLength(env, payload_arr);
    if (len < 0 || (size_t)len < min_len || (size_t)len > max_len || (size_t)len > MD_MAX_CTRL_PAYLOAD) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    if (len == 0) {
        MdStatus st_empty = md_transport_client_send_ctrl(ctx->transport, kind, NULL, 0u);
        md_jni_release_ctx(slot_idx);
        return (jint)st_empty;
    }
    jbyte *bytes = (*env)->GetByteArrayElements(env, payload_arr, NULL);
    if (bytes == NULL) {
        md_jni_clear_exception(env, "GetByteArrayElements");
        md_jni_release_ctx(slot_idx);
        return (jint)MD_ERR_NOMEM;
    }
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayElements(pending)");
        (*env)->ReleaseByteArrayElements(env, payload_arr, bytes, JNI_ABORT);
        md_jni_release_ctx(slot_idx);
        return (jint)MD_ERR_NOMEM;
    }
    MdStatus st = md_transport_client_send_ctrl(
        ctx->transport, kind, (const uint8_t *)bytes, (size_t)len);
    (*env)->ReleaseByteArrayElements(env, payload_arr, bytes, JNI_ABORT);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jbyteArray JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeGenerateIdentity(JNIEnv *env, jclass clazz) {
    (void)clazz;
    MdIdentity id;
    memset(&id, 0, sizeof(id));
    if (md_identity_generate(&id) != MD_OK) {
        md_identity_wipe(&id);
        return NULL;
    }
    uint8_t seeds[MD_KEY_LEN + MD_ED25519_SEED_LEN];
    memcpy(seeds, id.x25519_sk, MD_KEY_LEN);
    memcpy(seeds + MD_KEY_LEN, id.ed25519_seed, MD_ED25519_SEED_LEN);
    md_identity_wipe(&id);

    jbyteArray out = md_jni_new_byte_array(env, seeds, sizeof(seeds));
    md_secure_wipe(seeds, sizeof(seeds));
    return out;
}

JNIEXPORT jbyteArray JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeIdentityPublicKeys(JNIEnv *env,
                                                                        jclass clazz,
                                                                        jbyteArray seed64) {
    (void)clazz;
    if (seed64 == NULL || (*env)->GetArrayLength(env, seed64) != (jsize)(MD_KEY_LEN + MD_ED25519_SEED_LEN)) {
        return NULL;
    }
    uint8_t seeds[MD_KEY_LEN + MD_ED25519_SEED_LEN];
    (*env)->GetByteArrayRegion(env, seed64, 0, (jsize)sizeof(seeds), (jbyte *)seeds);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(seed64)");
        md_secure_wipe(seeds, sizeof(seeds));
        return NULL;
    }

    MdIdentity id;
    memset(&id, 0, sizeof(id));
    MdStatus st = md_identity_from_seeds(seeds, seeds + MD_KEY_LEN, &id);
    md_secure_wipe(seeds, sizeof(seeds));
    if (st != MD_OK) {
        md_identity_wipe(&id);
        return NULL;
    }

    uint8_t pub[MD_KEY_LEN + MD_ED25519_PK_LEN + MD_CLIENT_HINT_LEN];
    memcpy(pub, id.x25519_pk, MD_KEY_LEN);
    memcpy(pub + MD_KEY_LEN, id.ed25519_pk, MD_ED25519_PK_LEN);
    memcpy(pub + MD_KEY_LEN + MD_ED25519_PK_LEN, id.client_hint, MD_CLIENT_HINT_LEN);
    md_identity_wipe(&id);

    return md_jni_new_byte_array(env, pub, sizeof(pub));
}

JNIEXPORT jobject JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeParsePairingUri(JNIEnv *env,
                                                                     jclass clazz,
                                                                     jstring uri) {
    (void)clazz;
    if (uri == NULL) {
        return NULL;
    }
    jsize utf_len = (*env)->GetStringUTFLength(env, uri);
    if (utf_len <= 0 || (size_t)utf_len >= MD_PAIRING_URI_MAX) {
        return NULL;
    }
    char uri_buf[MD_PAIRING_URI_MAX];
    md_copy_jstring_cstr(env, uri, uri_buf, sizeof(uri_buf));
    if (uri_buf[0] == '\0') {
        md_secure_wipe(uri_buf, sizeof(uri_buf));
        return NULL;
    }

    MdPairingUriData parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (md_pairing_uri_decode(uri_buf, &parsed) != MD_OK) {
        md_secure_wipe(uri_buf, sizeof(uri_buf));
        md_secure_wipe(&parsed, sizeof(parsed));
        return NULL;
    }
    md_secure_wipe(uri_buf, sizeof(uri_buf));

    jbyteArray xpk = md_jni_new_byte_array(env, parsed.host_x25519_pk, MD_KEY_LEN);
    jbyteArray epk = md_jni_new_byte_array(env, parsed.host_ed25519_pk, MD_ED25519_PK_LEN);
    jbyteArray tok = md_jni_new_byte_array(env, parsed.token, MD_TOKEN_LEN);
    jstring lan_host = md_jni_new_utf8_string(env, parsed.lan_ep.host, sizeof(parsed.lan_ep.host));
    jstring ts_host = md_jni_new_utf8_string(env, parsed.tailscale_ep.host, sizeof(parsed.tailscale_ep.host));
    jstring host_name = md_jni_new_utf8_string(env, parsed.host_name, sizeof(parsed.host_name));

    jobject result = NULL;
    if (xpk != NULL && epk != NULL && tok != NULL &&
        lan_host != NULL && ts_host != NULL && host_name != NULL) {
        result = (*env)->NewObject(
            env,
            g_jni.cls_pairing_uri,
            g_jni.mid_pairing_uri_ctor,
            xpk,
            epk,
            tok,
            lan_host,
            (jint)parsed.lan_ep.port,
            (jboolean)(parsed.has_lan ? JNI_TRUE : JNI_FALSE),
            ts_host,
            (jint)parsed.tailscale_ep.port,
            (jboolean)(parsed.has_tailscale ? JNI_TRUE : JNI_FALSE),
            host_name);
        if (result == NULL || (*env)->ExceptionCheck(env)) {
            md_jni_clear_exception(env, "NewObject(NativePairingUri)");
            result = NULL;
        }
    }
    md_secure_wipe(&parsed, sizeof(parsed));
    return result;
}

JNIEXPORT jstring JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeB64UrlEncode(JNIEnv *env,
                                                                  jclass clazz,
                                                                  jbyteArray data) {
    (void)clazz;
    if (data == NULL) {
        return NULL;
    }
    jsize len = (*env)->GetArrayLength(env, data);
    if (len < 0 || len > 4096) {
        return NULL;
    }
    uint8_t *in_buf = NULL;
    if (len > 0) {
        in_buf = (uint8_t *)malloc((size_t)len);
        if (in_buf == NULL) {
            return NULL;
        }
        (*env)->GetByteArrayRegion(env, data, 0, len, (jbyte *)in_buf);
        if ((*env)->ExceptionCheck(env)) {
            md_jni_clear_exception(env, "GetByteArrayRegion(b64enc)");
            md_secure_wipe(in_buf, (size_t)len);
            free(in_buf);
            return NULL;
        }
    }
    size_t out_cap = ((size_t)len * 4u) / 3u + 16u;
    char *out_buf = (char *)calloc(1u, out_cap);
    jstring res = NULL;
    if (out_buf != NULL) {
        if (md_b64url_encode(in_buf, (size_t)len, out_buf, out_cap) == MD_OK) {
            res = md_jni_new_utf8_string(env, out_buf, out_cap);
        }
        md_secure_wipe(out_buf, out_cap);
        free(out_buf);
    }
    if (in_buf != NULL) {
        md_secure_wipe(in_buf, (size_t)len);
        free(in_buf);
    }
    return res;
}

JNIEXPORT jbyteArray JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeB64UrlDecode(JNIEnv *env,
                                                                  jclass clazz,
                                                                  jstring text) {
    (void)clazz;
    if (text == NULL) {
        return NULL;
    }
    jsize utf_len = (*env)->GetStringUTFLength(env, text);
    if (utf_len <= 0 || utf_len >= 1024) {
        return NULL;
    }
    char in_buf[1024];
    uint8_t out_buf[768];
    memset(in_buf, 0, sizeof(in_buf));
    memset(out_buf, 0, sizeof(out_buf));
    md_copy_jstring_cstr(env, text, in_buf, sizeof(in_buf));
    size_t out_len = 0u;
    jbyteArray arr = NULL;
    if (md_b64url_decode(in_buf, out_buf, sizeof(out_buf), &out_len) == MD_OK) {
        arr = md_jni_new_byte_array(env, out_buf, out_len);
    }
    md_secure_wipe(in_buf, sizeof(in_buf));
    md_secure_wipe(out_buf, sizeof(out_buf));
    return arr;
}

JNIEXPORT jlong JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientCreate(JNIEnv *env,
                                                                  jclass clazz,
                                                                  jbyteArray seed64,
                                                                  jbyteArray host_x25519_pk,
                                                                  jstring device_name,
                                                                  jobjectArray hosts,
                                                                  jintArray ports,
                                                                  jintArray path_kinds,
                                                                  jint target_width,
                                                                  jint target_height,
                                                                  jint target_fps,
                                                                  jint max_bitrate_kbps,
                                                                  jint codec,
                                                                  jint preset,
                                                                  jint focus_window_id,
                                                                  jboolean crop_to_window,
                                                                  jboolean hi_dpi,
                                                                  jboolean stream_audio,
                                                                  jlong initial_handshake_seq,
                                                                  jobject listener) {
    (void)clazz;
    if (seed64 == NULL || host_x25519_pk == NULL || listener == NULL) {
        return 0;
    }
    if ((*env)->GetArrayLength(env, seed64) != (jsize)(MD_KEY_LEN + MD_ED25519_SEED_LEN) ||
        (*env)->GetArrayLength(env, host_x25519_pk) != (jsize)MD_KEY_LEN) {
        return 0;
    }

    uint8_t seeds[MD_KEY_LEN + MD_ED25519_SEED_LEN];
    (*env)->GetByteArrayRegion(env, seed64, 0, (jsize)sizeof(seeds), (jbyte *)seeds);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(create_seeds)");
        md_secure_wipe(seeds, sizeof(seeds));
        return 0;
    }

    MdIdentity client_id;
    memset(&client_id, 0, sizeof(client_id));
    MdStatus id_st = md_identity_from_seeds(seeds, seeds + MD_KEY_LEN, &client_id);
    md_secure_wipe(seeds, sizeof(seeds));
    if (id_st != MD_OK) {
        md_identity_wipe(&client_id);
        return 0;
    }

    MdJniClientCtx *ctx = (MdJniClientCtx *)calloc(1u, sizeof(MdJniClientCtx));
    if (ctx == NULL) {
        md_identity_wipe(&client_id);
        return 0;
    }
    pthread_mutex_init(&ctx->video_lock, NULL);
    ctx->listener_ref = (*env)->NewGlobalRef(env, listener);
    if (ctx->listener_ref == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "NewGlobalRef(listener)");
        if (ctx->listener_ref != NULL) {
            (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        }
        pthread_mutex_destroy(&ctx->video_lock);
        free(ctx);
        md_identity_wipe(&client_id);
        return 0;
    }

    MdClientTransportConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.client_identity = &client_id;
    (*env)->GetByteArrayRegion(env, host_x25519_pk, 0, (jsize)MD_KEY_LEN, (jbyte *)cfg.host_x25519_pk);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(host_pk)");
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        pthread_mutex_destroy(&ctx->video_lock);
        free(ctx);
        md_identity_wipe(&client_id);
        return 0;
    }
    md_copy_jstring_cstr(env, device_name, cfg.device_name, sizeof(cfg.device_name));
    cfg.path_count = md_jni_extract_paths(env, hosts, ports, path_kinds, cfg.paths);

    cfg.initial_stream.target_width = target_width >= 0 && target_width <= 65535 ? (uint16_t)target_width : 0u;
    cfg.initial_stream.target_height = target_height >= 0 && target_height <= 65535 ? (uint16_t)target_height : 0u;
    cfg.initial_stream.target_fps = target_fps > 0 && target_fps <= 240 ? (uint16_t)target_fps : 60u;
    cfg.initial_stream.max_bitrate_kbps =
        max_bitrate_kbps > 0 && max_bitrate_kbps <= 65535 ? (uint16_t)max_bitrate_kbps : 40000u;
    cfg.initial_stream.codec = (MdVideoCodec)codec;
    cfg.initial_stream.preset = (MdQualityPreset)preset;
    cfg.initial_stream.focus_window_id = (uint32_t)focus_window_id;
    cfg.initial_stream.crop_to_window = crop_to_window ? 1u : 0u;
    cfg.initial_stream.hi_dpi = (uint8_t)((hi_dpi ? MD_STREAM_FLAG_HIDPI : 0u) |
                                          (stream_audio ? MD_STREAM_FLAG_AUDIO : 0u));
    cfg.initial_handshake_seq = initial_handshake_seq > 0 ? (uint64_t)initial_handshake_seq : 0u;

    cfg.callbacks.user_ctx = ctx;
    cfg.callbacks.on_video_frame = md_cb_on_video_frame;
    cfg.callbacks.on_ctrl_msg = md_cb_on_ctrl_msg;
    cfg.callbacks.on_session_state = md_cb_on_session_state;
    cfg.callbacks.on_device_paired = md_cb_on_device_paired;
    cfg.callbacks.on_cursor_pos = md_cb_on_cursor_pos;
    cfg.callbacks.on_audio_frame = md_cb_on_audio_frame;

    MdStatus st = md_transport_client_create(&cfg, &ctx->transport);
    md_identity_wipe(&client_id);
    if (st != MD_OK || ctx->transport == NULL) {
        MD_LOGE("md_transport_client_create failed: %d (%s)", (int)st, md_status_str(st));
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        pthread_mutex_destroy(&ctx->video_lock);
        free(ctx);
        return 0;
    }

    jlong handle = md_jni_register_ctx(ctx);
    if (handle == 0) {
        md_transport_stop(ctx->transport);
        md_transport_destroy(ctx->transport);
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        pthread_mutex_destroy(&ctx->video_lock);
        free(ctx);
        return 0;
    }
    return handle;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSetPaths(JNIEnv *env,
                                                                    jclass clazz,
                                                                    jlong handle,
                                                                    jobjectArray hosts,
                                                                    jintArray ports,
                                                                    jintArray path_kinds) {
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdEndpoint paths[MD_MAX_PATHS];
    size_t count = md_jni_extract_paths(env, hosts, ports, path_kinds, paths);
    MdStatus st = md_transport_client_set_paths(ctx->transport, paths, count);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientPair(JNIEnv *env,
                                                                jclass clazz,
                                                                jlong handle,
                                                                jbyteArray pair_token) {
    (void)clazz;
    if (pair_token == NULL || (*env)->GetArrayLength(env, pair_token) != (jsize)MD_TOKEN_LEN) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t tok[MD_TOKEN_LEN];
    (*env)->GetByteArrayRegion(env, pair_token, 0, (jsize)MD_TOKEN_LEN, (jbyte *)tok);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(pair_token)");
        md_secure_wipe(tok, sizeof(tok));
        md_jni_release_ctx(slot_idx);
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_client_pair(ctx->transport, tok);
    md_secure_wipe(tok, sizeof(tok));
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientConnect(JNIEnv *env,
                                                                   jclass clazz,
                                                                   jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_client_connect(ctx->transport);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientResume(JNIEnv *env,
                                                                  jclass clazz,
                                                                  jlong handle,
                                                                  jboolean rebind_socket) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_client_resume(ctx->transport, rebind_socket != JNI_FALSE);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientRequestIdr(JNIEnv *env,
                                                                      jclass clazz,
                                                                      jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_client_request_idr(ctx->transport);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientDisconnect(JNIEnv *env,
                                                                      jclass clazz,
                                                                      jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_client_disconnect(ctx->transport);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jlong JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientGetHandshakeSeq(JNIEnv *env,
                                                                           jclass clazz,
                                                                           jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return 0;
    }
    jlong seq = (jlong)md_transport_client_get_handshake_seq(ctx->transport);
    md_jni_release_ctx(slot_idx);
    return seq;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendMouse(JNIEnv *env,
                                                                     jclass clazz,
                                                                     jlong handle,
                                                                     jint action,
                                                                     jint button,
                                                                     jint click_count,
                                                                     jint modifiers,
                                                                     jint x,
                                                                     jint y) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdMouseEvent ev;
    ev.action = (uint8_t)(action & 0xFF);
    ev.button = (uint8_t)(button & 0xFF);
    ev.click_count = (uint8_t)(click_count & 0xFF);
    ev.modifiers = (uint8_t)(modifiers & 0xFF);
    ev.x = (int32_t)x;
    ev.y = (int32_t)y;

    uint8_t buf[32];
    size_t out_len = 0u;
    MdStatus st = md_input_encode_mouse(&ev, buf, sizeof(buf), &out_len);
    if (st == MD_OK) {
        st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_INPUT_MOUSE, buf, out_len);
    }
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendMouseFast(JNIEnv *env,
                                                                         jclass clazz,
                                                                         jlong handle,
                                                                         jint action,
                                                                         jint button,
                                                                         jint click_count,
                                                                         jint modifiers,
                                                                         jint x,
                                                                         jint y) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdMouseEvent ev;
    ev.action = (uint8_t)(action & 0xFF);
    ev.button = (uint8_t)(button & 0xFF);
    ev.click_count = (uint8_t)(click_count & 0xFF);
    ev.modifiers = (uint8_t)(modifiers & 0xFF);
    ev.x = (int32_t)x;
    ev.y = (int32_t)y;

    uint8_t buf[32];
    size_t out_len = 0u;
    MdStatus st = md_input_encode_mouse(&ev, buf, sizeof(buf), &out_len);
    if (st == MD_OK) {
        st = md_transport_client_send_mouse_fast(ctx->transport, buf, out_len);
    }
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendScroll(JNIEnv *env,
                                                                      jclass clazz,
                                                                      jlong handle,
                                                                      jint dx_px,
                                                                      jint dy_px,
                                                                      jint modifiers,
                                                                      jint phase) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdScrollEvent ev;
    ev.dx_px = (int32_t)dx_px;
    ev.dy_px = (int32_t)dy_px;
    ev.modifiers = (uint8_t)(modifiers & 0xFF);
    ev.phase = (uint8_t)(phase & 0xFF);

    uint8_t buf[32];
    size_t out_len = 0u;
    MdStatus st = md_input_encode_scroll(&ev, buf, sizeof(buf), &out_len);
    if (st == MD_OK) {
        st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_INPUT_SCROLL, buf, out_len);
    }
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendKey(JNIEnv *env,
                                                                   jclass clazz,
                                                                   jlong handle,
                                                                   jint mac_keycode,
                                                                   jboolean is_down,
                                                                   jint modifiers) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdKeyEvent ev;
    ev.mac_keycode = (uint16_t)(mac_keycode & 0xFFFF);
    ev.is_down = is_down != JNI_FALSE ? 1u : 0u;
    ev.modifiers = (uint8_t)(modifiers & 0xFF);

    uint8_t buf[16];
    size_t out_len = 0u;
    MdStatus st = md_input_encode_key(&ev, buf, sizeof(buf), &out_len);
    if (st == MD_OK) {
        st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_INPUT_KEY, buf, out_len);
    }
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendText(JNIEnv *env,
                                                                    jclass clazz,
                                                                    jlong handle,
                                                                    jbyteArray utf8_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(env, handle, MD_CTRL_INPUT_TEXT, utf8_bytes, 0u, MD_MAX_CTRL_PAYLOAD);
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendMacro(JNIEnv *env,
                                                                     jclass clazz,
                                                                     jlong handle,
                                                                     jint macro_kind) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t buf[16];
    size_t out_len = 0u;
    MdStatus st = md_input_encode_macro((MdMacroKind)macro_kind, buf, sizeof(buf), &out_len);
    if (st == MD_OK) {
        st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_INPUT_MACRO, buf, out_len);
    }
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendClipboardText(JNIEnv *env,
                                                                             jclass clazz,
                                                                             jlong handle,
                                                                             jbyteArray utf8_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(env, handle, MD_CTRL_CLIPBOARD_TEXT, utf8_bytes, 0u, MD_MAX_CTRL_PAYLOAD);
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendClipboardImage(JNIEnv *env,
                                                                              jclass clazz,
                                                                              jlong handle,
                                                                              jbyteArray image_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(env, handle, MD_CTRL_CLIPBOARD_IMAGE, image_bytes, 1u, MD_MAX_CTRL_PAYLOAD);
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendClipboardImageAndPaste(JNIEnv *env,
                                                                                      jclass clazz,
                                                                                      jlong handle,
                                                                                      jbyteArray image_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(
        env, handle, MD_CTRL_CLIPBOARD_IMAGE_PASTE, image_bytes, 1u, MD_MAX_CTRL_PAYLOAD);
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendFocusWindow(JNIEnv *env,
                                                                           jclass clazz,
                                                                           jlong handle,
                                                                           jint window_id,
                                                                           jboolean crop_to_window,
                                                                           jboolean raise_window) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdFocusWindowCmd cmd;
    cmd.window_id = (uint32_t)window_id;
    cmd.crop_to_window = crop_to_window != JNI_FALSE ? 1u : 0u;
    cmd.raise_window = raise_window != JNI_FALSE ? 1u : 0u;

    uint8_t buf[16];
    size_t out_len = 0u;
    MdStatus st = md_input_encode_focus_window(&cmd, buf, sizeof(buf), &out_len);
    if (st == MD_OK) {
        st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_FOCUS_WINDOW, buf, out_len);
    }
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientRequestWindowList(JNIEnv *env,
                                                                             jclass clazz,
                                                                             jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t marker = 1u;
    MdStatus st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_WINDOW_LIST_REQ, &marker, 1u);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientRequestAgentList(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t marker = 1u;
    MdStatus st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_AGENT_LIST_REQ, &marker, 1u);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSetStreamConfig(JNIEnv *env,
                                                                           jclass clazz,
                                                                           jlong handle,
                                                                           jint target_width,
                                                                           jint target_height,
                                                                           jint target_fps,
                                                                           jint max_bitrate_kbps,
                                                                           jint codec,
                                                                           jint preset,
                                                                           jint focus_window_id,
                                                                           jboolean crop_to_window,
                                                                           jboolean hi_dpi,
                                                                           jboolean stream_audio) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStreamConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.target_width = target_width >= 0 && target_width <= 65535 ? (uint16_t)target_width : 0u;
    cfg.target_height = target_height >= 0 && target_height <= 65535 ? (uint16_t)target_height : 0u;
    cfg.target_fps = target_fps > 0 && target_fps <= 240 ? (uint16_t)target_fps : 60u;
    cfg.max_bitrate_kbps =
        max_bitrate_kbps > 0 && max_bitrate_kbps <= 65535 ? (uint16_t)max_bitrate_kbps : 40000u;
    cfg.codec = (MdVideoCodec)codec;
    cfg.preset = (MdQualityPreset)preset;
    cfg.focus_window_id = (uint32_t)focus_window_id;
    cfg.crop_to_window = crop_to_window != JNI_FALSE ? 1u : 0u;
    cfg.hi_dpi = (uint8_t)((hi_dpi ? MD_STREAM_FLAG_HIDPI : 0u) |
                           (stream_audio ? MD_STREAM_FLAG_AUDIO : 0u));

    MdStatus st = md_transport_client_set_stream_config(ctx->transport, &cfg);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendWakeDisplay(JNIEnv *env,
                                                                           jclass clazz,
                                                                           jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t marker = 1u;
    MdStatus st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_WAKE_DISPLAY, &marker, 1u);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendFreefallTask(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle,
                                                                            jbyteArray utf8_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(env, handle, MD_CTRL_FREEFALL_TASK, utf8_bytes, 1u, 4096u);
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendFreefallStop(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t marker = 1u;
    MdStatus st = md_transport_client_send_ctrl(ctx->transport, MD_CTRL_FREEFALL_STOP, &marker, 1u);
    md_jni_release_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendFreefallConfig(JNIEnv *env,
                                                                              jclass clazz,
                                                                              jlong handle,
                                                                              jbyteArray utf8_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(env, handle, MD_CTRL_FREEFALL_CONFIG, utf8_bytes, 1u, 96u);
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientSendVoiceAudio(JNIEnv *env,
                                                                          jclass clazz,
                                                                          jlong handle,
                                                                          jbyteArray payload_bytes) {
    (void)clazz;
    return md_jni_send_byte_ctrl_bounded(
        env, handle, MD_CTRL_VOICE_AUDIO, payload_bytes, 4u, MD_MAX_CTRL_PAYLOAD);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientUpdateDecodeUs(JNIEnv *env,
                                                                          jclass clazz,
                                                                          jlong handle,
                                                                          jint decode_us) {
    (void)env;
    (void)clazz;
    if (decode_us < 0) {
        return;
    }
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_update_client_decode_us(ctx->transport, (uint32_t)decode_us);
    md_jni_release_ctx(slot_idx);
}

JNIEXPORT jobject JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientGetTelemetry(JNIEnv *env,
                                                                        jclass clazz,
                                                                        jlong handle) {
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return NULL;
    }
    MdTelemetrySnapshot snap;
    memset(&snap, 0, sizeof(snap));
    md_transport_get_telemetry(ctx->transport, &snap);
    md_jni_release_ctx(slot_idx);
    return md_jni_build_telemetry(env, &snap);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientStop(JNIEnv *env,
                                                                jclass clazz,
                                                                jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniClientCtx *ctx = md_jni_acquire_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_stop(ctx->transport);
    md_jni_release_ctx(slot_idx);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenNative_nativeClientDestroy(JNIEnv *env,
                                                                   jclass clazz,
                                                                   jlong handle) {
    (void)clazz;
    if (md_jni_in_callback()) {
        MD_LOGE("Refusing re-entrant nativeClientDestroy from native callback thread");
        return;
    }
    uint32_t idx = 0u;
    uint64_t gen = 0u;
    if (!md_jni_decode_handle(handle, &idx, &gen)) {
        return;
    }

    pthread_mutex_lock(&g_table_lock);
    MdJniHandleSlot *slot = &g_slots[idx];
    if (slot->ctx == NULL || slot->closing || slot->generation != gen) {
        pthread_mutex_unlock(&g_table_lock);
        return;
    }
    slot->closing = true;
    MdJniClientCtx *ctx = slot->ctx;
    MdTransport *tr = ctx->transport;
    /* Wake any blocked connect/resume call immediately before draining active_calls. */
    slot->active_calls++;
    pthread_mutex_unlock(&g_table_lock);

    if (tr != NULL) {
        md_transport_stop(tr);
    }

    pthread_mutex_lock(&g_table_lock);
    if (slot->active_calls > 0u) {
        slot->active_calls--;
    }
    while (slot->active_calls > 0u) {
        pthread_cond_wait(&g_table_cv, &g_table_lock);
    }
    slot->ctx = NULL;
    slot->closing = false;
    pthread_mutex_unlock(&g_table_lock);

    if (ctx->transport != NULL) {
        md_transport_stop(ctx->transport);
        md_transport_destroy(ctx->transport);
        ctx->transport = NULL;
    }
    pthread_mutex_lock(&ctx->video_lock);
    free(ctx->video_scratch);
    ctx->video_scratch = NULL;
    ctx->video_scratch_cap = 0u;
    ctx->small_frame_streak = 0u;
    pthread_mutex_unlock(&ctx->video_lock);
    pthread_mutex_destroy(&ctx->video_lock);

    if (ctx->listener_ref != NULL) {
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        ctx->listener_ref = NULL;
    }
    free(ctx);
}

/* ============================================================================
 * Android Duplex Host Transport JNI Bindings (ScreenHostNative)
 * ============================================================================ */

#define MD_JNI_MAX_HOST_SLOTS 4u
#define MD_JNI_HOST_HANDLE_TAG (1ULL << 61u)

typedef struct MdJniHostCtx {
    MdTransport *transport;
    MdDeviceStore device_store;
    jobject listener_ref;
} MdJniHostCtx;

typedef struct MdJniHostSlot {
    MdJniHostCtx *ctx;
    uint64_t generation;
    uint32_t active_calls;
    bool closing;
} MdJniHostSlot;

static pthread_mutex_t g_host_table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_host_table_cv = PTHREAD_COND_INITIALIZER;
static MdJniHostSlot g_host_slots[MD_JNI_MAX_HOST_SLOTS];
static uint64_t g_host_next_generation = 1u;

static jlong md_jni_register_host_ctx(MdJniHostCtx *ctx) {
    if (ctx == NULL) {
        return 0;
    }
    pthread_mutex_lock(&g_host_table_lock);
    for (uint32_t i = 0u; i < MD_JNI_MAX_HOST_SLOTS; i++) {
        if (g_host_slots[i].ctx == NULL &&
            !g_host_slots[i].closing &&
            g_host_slots[i].active_calls == 0u) {
            uint64_t gen = g_host_next_generation++;
            if (gen == 0u || gen >= (1ULL << 44u)) {
                g_host_next_generation = 1u;
                gen = g_host_next_generation++;
            }
            g_host_slots[i].ctx = ctx;
            g_host_slots[i].generation = gen;
            g_host_slots[i].active_calls = 0u;
            g_host_slots[i].closing = false;
            uint64_t encoded = MD_JNI_HOST_HANDLE_TAG | (gen << 16u) | (uint64_t)(i + 1u);
            pthread_mutex_unlock(&g_host_table_lock);
            return (jlong)encoded;
        }
    }
    pthread_mutex_unlock(&g_host_table_lock);
    MD_LOGE("JNI host handle table exhausted");
    return 0;
}

static bool md_jni_decode_host_handle(jlong handle, uint32_t *out_idx, uint64_t *out_gen) {
    if (handle <= 0) {
        return false;
    }
    uint64_t raw = (uint64_t)handle;
    if ((raw & MD_JNI_HOST_HANDLE_TAG) == 0u) {
        return false;
    }
    uint64_t untagged = raw & ~MD_JNI_HOST_HANDLE_TAG;
    uint32_t slot_one = (uint32_t)(untagged & 0xFFFFu);
    uint64_t gen = untagged >> 16u;
    if (slot_one == 0u || slot_one > MD_JNI_MAX_HOST_SLOTS || gen == 0u) {
        return false;
    }
    *out_idx = slot_one - 1u;
    *out_gen = gen;
    return true;
}

static MdJniHostCtx *md_jni_acquire_host_ctx(jlong handle, uint32_t *out_idx) {
    uint32_t idx = 0u;
    uint64_t gen = 0u;
    if (!md_jni_decode_host_handle(handle, &idx, &gen)) {
        return NULL;
    }
    pthread_mutex_lock(&g_host_table_lock);
    MdJniHostSlot *slot = &g_host_slots[idx];
    if (slot->ctx == NULL || slot->closing || slot->generation != gen || slot->ctx->transport == NULL) {
        pthread_mutex_unlock(&g_host_table_lock);
        return NULL;
    }
    slot->active_calls++;
    MdJniHostCtx *ctx = slot->ctx;
    pthread_mutex_unlock(&g_host_table_lock);
    *out_idx = idx;
    return ctx;
}

static void md_jni_release_host_ctx(uint32_t idx) {
    if (idx >= MD_JNI_MAX_HOST_SLOTS) {
        return;
    }
    pthread_mutex_lock(&g_host_table_lock);
    if (g_host_slots[idx].active_calls > 0u) {
        g_host_slots[idx].active_calls--;
    }
    if (g_host_slots[idx].active_calls == 0u && g_host_slots[idx].closing) {
        pthread_cond_broadcast(&g_host_table_cv);
    }
    pthread_mutex_unlock(&g_host_table_lock);
}

static void md_host_cb_on_session_state(void *user_ctx,
                                        MdSessionState state,
                                        const MdTelemetrySnapshot *telemetry) {
    MdJniHostCtx *ctx = (MdJniHostCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    if ((*env)->PushLocalFrame(env, 16) != 0) {
        md_jni_clear_exception(env, "PushLocalFrame(host_state)");
        md_jni_set_in_callback(false);
        md_jni_release_env(detach_now);
        return;
    }
    MdTelemetrySnapshot empty_snap;
    memset(&empty_snap, 0, sizeof(empty_snap));
    empty_snap.session_state = state;
    const MdTelemetrySnapshot *use_snap = telemetry != NULL ? telemetry : &empty_snap;
    jobject tel_obj = md_jni_build_telemetry(env, use_snap);
    if (tel_obj != NULL) {
        (*env)->CallVoidMethod(
            env, ctx->listener_ref, g_jni.mid_host_on_session_state, (jint)state, tel_obj);
        md_jni_clear_exception(env, "host.onSessionState");
    }
    (*env)->PopLocalFrame(env, NULL);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_host_cb_on_idr_requested(void *user_ctx) {
    MdJniHostCtx *ctx = (MdJniHostCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_host_on_idr_requested);
    md_jni_clear_exception(env, "host.onIdrRequested");
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_host_cb_on_bitrate_target(void *user_ctx,
                                         uint32_t target_kbps,
                                         uint32_t target_fps) {
    MdJniHostCtx *ctx = (MdJniHostCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    (*env)->CallVoidMethod(
        env,
        ctx->listener_ref,
        g_jni.mid_host_on_bitrate_target,
        (jint)target_kbps,
        (jint)target_fps);
    md_jni_clear_exception(env, "host.onBitrateTarget");
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

static void md_host_cb_on_ctrl_msg(void *user_ctx,
                                   MdCtrlKind kind,
                                   const uint8_t *payload,
                                   size_t payload_len) {
    MdJniHostCtx *ctx = (MdJniHostCtx *)user_ctx;
    if (ctx == NULL || ctx->listener_ref == NULL) {
        return;
    }
    JNIEnv *env = NULL;
    bool detach_now = false;
    if (!md_jni_acquire_env(&env, &detach_now)) {
        return;
    }
    md_jni_set_in_callback(true);
    if ((*env)->PushLocalFrame(env, 16) != 0) {
        md_jni_clear_exception(env, "PushLocalFrame(host_ctrl)");
        md_jni_set_in_callback(false);
        md_jni_release_env(detach_now);
        return;
    }

    switch (kind) {
        case MD_CTRL_STREAM_CONFIG: {
            MdStreamConfig cfg;
            if (payload != NULL && md_wire_decode_stream_config(payload, payload_len, &cfg) == MD_OK) {
                (*env)->CallVoidMethod(
                    env,
                    ctx->listener_ref,
                    g_jni.mid_host_on_stream_config,
                    (jint)cfg.target_width,
                    (jint)cfg.target_height,
                    (jint)cfg.target_fps,
                    (jint)cfg.max_bitrate_kbps,
                    (jint)cfg.codec,
                    (jint)cfg.preset,
                    (jint)cfg.hi_dpi);
                md_jni_clear_exception(env, "host.onStreamConfig");
            }
            break;
        }
        case MD_CTRL_INPUT_MOUSE: {
            MdMouseEvent ev;
            if (payload != NULL && md_input_decode_mouse(payload, payload_len, &ev) == MD_OK) {
                (*env)->CallVoidMethod(
                    env,
                    ctx->listener_ref,
                    g_jni.mid_host_on_mouse_input,
                    (jint)ev.action,
                    (jint)ev.button,
                    (jint)ev.click_count,
                    (jint)ev.modifiers,
                    (jint)ev.x,
                    (jint)ev.y);
                md_jni_clear_exception(env, "host.onMouseInput");
            }
            break;
        }
        case MD_CTRL_INPUT_SCROLL: {
            MdScrollEvent ev;
            if (payload != NULL && md_input_decode_scroll(payload, payload_len, &ev) == MD_OK) {
                (*env)->CallVoidMethod(
                    env,
                    ctx->listener_ref,
                    g_jni.mid_host_on_scroll_input,
                    (jint)ev.dx_px,
                    (jint)ev.dy_px,
                    (jint)ev.modifiers,
                    (jint)ev.phase);
                md_jni_clear_exception(env, "host.onScrollInput");
            }
            break;
        }
        case MD_CTRL_INPUT_KEY: {
            MdKeyEvent ev;
            if (payload != NULL && md_input_decode_key(payload, payload_len, &ev) == MD_OK) {
                (*env)->CallVoidMethod(
                    env,
                    ctx->listener_ref,
                    g_jni.mid_host_on_key_input,
                    (jint)ev.mac_keycode,
                    (jboolean)(ev.is_down != 0u ? JNI_TRUE : JNI_FALSE),
                    (jint)ev.modifiers);
                md_jni_clear_exception(env, "host.onKeyInput");
            }
            break;
        }
        case MD_CTRL_INPUT_TEXT: {
            if (payload != NULL && payload_len > 0u && payload_len <= 65536u) {
                jbyteArray arr = md_jni_new_byte_array(env, payload, payload_len);
                if (arr != NULL) {
                    (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_host_on_text_input, arr);
                    md_jni_clear_exception(env, "host.onTextInput");
                }
            }
            break;
        }
        case MD_CTRL_INPUT_MACRO: {
            MdMacroKind macro = (MdMacroKind)0;
            if (payload != NULL && md_input_decode_macro(payload, payload_len, &macro) == MD_OK) {
                (*env)->CallVoidMethod(
                    env, ctx->listener_ref, g_jni.mid_host_on_macro_input, (jint)macro);
                md_jni_clear_exception(env, "host.onMacroInput");
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_TEXT: {
            if (payload != NULL && payload_len > 0u && payload_len <= 262144u) {
                jbyteArray arr = md_jni_new_byte_array(env, payload, payload_len);
                if (arr != NULL) {
                    (*env)->CallVoidMethod(
                        env, ctx->listener_ref, g_jni.mid_host_on_clipboard_text, arr);
                    md_jni_clear_exception(env, "host.onClipboardText");
                }
            }
            break;
        }
        case MD_CTRL_CLIPBOARD_IMAGE:
        case MD_CTRL_CLIPBOARD_IMAGE_PASTE: {
            if (payload != NULL && payload_len > 0u && payload_len <= MD_MAX_CTRL_PAYLOAD) {
                jbyteArray arr = md_jni_new_byte_array(env, payload, payload_len);
                if (arr != NULL) {
                    jboolean do_paste =
                        (kind == MD_CTRL_CLIPBOARD_IMAGE_PASTE) ? JNI_TRUE : JNI_FALSE;
                    (*env)->CallVoidMethod(
                        env, ctx->listener_ref, g_jni.mid_host_on_clipboard_image, arr, do_paste);
                    md_jni_clear_exception(env, "host.onClipboardImage");
                }
            }
            break;
        }
        case MD_CTRL_WAKE_DISPLAY: {
            (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_host_on_wake_display);
            md_jni_clear_exception(env, "host.onWakeDisplay");
            break;
        }
        case MD_CTRL_ANDROID_ACTION: {
            MdAndroidActionCmd cmd;
            if (payload != NULL && md_input_decode_android_action(payload, payload_len, &cmd) == MD_OK) {
                (*env)->CallVoidMethod(
                    env,
                    ctx->listener_ref,
                    g_jni.mid_host_on_android_action,
                    (jint)cmd.action_id,
                    (jint)cmd.arg);
                md_jni_clear_exception(env, "host.onAndroidAction");
            }
            break;
        }
        case MD_CTRL_DISCONNECT: {
            (*env)->CallVoidMethod(env, ctx->listener_ref, g_jni.mid_host_on_peer_disconnect);
            md_jni_clear_exception(env, "host.onPeerDisconnect");
            break;
        }
        default:
            break;
    }

    (*env)->PopLocalFrame(env, NULL);
    md_jni_set_in_callback(false);
    md_jni_release_env(detach_now);
}

JNIEXPORT jlong JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostCreate(JNIEnv *env,
                                                                    jclass clazz,
                                                                    jbyteArray seed64,
                                                                    jint listen_port,
                                                                    jstring host_name,
                                                                    jobject listener) {
    (void)clazz;
    if (seed64 == NULL || listener == NULL ||
        listen_port < 0 || listen_port > 65535 ||
        (*env)->GetArrayLength(env, seed64) != (jsize)(MD_KEY_LEN + MD_ED25519_SEED_LEN)) {
        return 0;
    }

    uint8_t seeds[MD_KEY_LEN + MD_ED25519_SEED_LEN];
    (*env)->GetByteArrayRegion(env, seed64, 0, (jsize)sizeof(seeds), (jbyte *)seeds);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(host_seed64)");
        md_secure_wipe(seeds, sizeof(seeds));
        return 0;
    }

    MdIdentity host_id;
    memset(&host_id, 0, sizeof(host_id));
    MdStatus id_st = md_identity_from_seeds(seeds, seeds + MD_KEY_LEN, &host_id);
    md_secure_wipe(seeds, sizeof(seeds));
    if (id_st != MD_OK) {
        md_identity_wipe(&host_id);
        return 0;
    }

    MdJniHostCtx *ctx = (MdJniHostCtx *)calloc(1u, sizeof(*ctx));
    if (ctx == NULL) {
        md_identity_wipe(&host_id);
        return 0;
    }
    md_device_store_init(&ctx->device_store, NULL);
    ctx->listener_ref = (*env)->NewGlobalRef(env, listener);
    if (ctx->listener_ref == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "NewGlobalRef(host_listener)");
        if (ctx->listener_ref != NULL) {
            (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        }
        md_identity_wipe(&host_id);
        free(ctx);
        return 0;
    }

    MdHostTransportConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.listen_port = (uint16_t)listen_port;
    cfg.host_identity = &host_id;
    cfg.device_store = &ctx->device_store;
    md_copy_jstring_cstr(env, host_name, cfg.host_name, sizeof(cfg.host_name));
    if (cfg.host_name[0] == '\0') {
        memcpy(cfg.host_name, "Android", 8u);
    }
    cfg.callbacks.user_ctx = ctx;
    cfg.callbacks.on_ctrl_msg = md_host_cb_on_ctrl_msg;
    cfg.callbacks.on_idr_requested = md_host_cb_on_idr_requested;
    cfg.callbacks.on_bitrate_target = md_host_cb_on_bitrate_target;
    cfg.callbacks.on_session_state = md_host_cb_on_session_state;

    MdStatus tr_st = md_transport_host_create(&cfg, &ctx->transport);
    md_identity_wipe(&host_id);
    if (tr_st != MD_OK || ctx->transport == NULL) {
        MD_LOGE("md_transport_host_create failed: %d", (int)tr_st);
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        free(ctx);
        return 0;
    }

    jlong handle = md_jni_register_host_ctx(ctx);
    if (handle == 0) {
        md_transport_destroy(ctx->transport);
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        free(ctx);
        return 0;
    }
    return handle;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostStart(JNIEnv *env,
                                                                   jclass clazz,
                                                                   jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_host_start(ctx->transport);
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostGetBoundPort(JNIEnv *env,
                                                                          jclass clazz,
                                                                          jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return 0;
    }
    uint16_t port = md_transport_get_bound_port(ctx->transport);
    md_jni_release_host_ctx(slot_idx);
    return (jint)port;
}

JNIEXPORT jlong JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostRegisterDevice(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle,
                                                                            jbyteArray x25519_pk,
                                                                            jbyteArray ed25519_pk,
                                                                            jstring device_name) {
    (void)clazz;
    if (x25519_pk == NULL || ed25519_pk == NULL ||
        (*env)->GetArrayLength(env, x25519_pk) != (jsize)MD_KEY_LEN ||
        (*env)->GetArrayLength(env, ed25519_pk) != (jsize)MD_ED25519_PK_LEN) {
        return (jlong)MD_ERR_INVALID_ARG;
    }
    uint8_t xpk[MD_KEY_LEN];
    uint8_t epk[MD_ED25519_PK_LEN];
    (*env)->GetByteArrayRegion(env, x25519_pk, 0, (jsize)MD_KEY_LEN, (jbyte *)xpk);
    (*env)->GetByteArrayRegion(env, ed25519_pk, 0, (jsize)MD_ED25519_PK_LEN, (jbyte *)epk);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(register_device)");
        return (jlong)MD_ERR_INVALID_ARG;
    }
    char name_buf[MD_MAX_NAME_LEN];
    md_copy_jstring_cstr(env, device_name, name_buf, sizeof(name_buf));
    if (name_buf[0] == '\0') {
        memcpy(name_buf, "Mac", 4u);
    }

    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jlong)MD_ERR_INVALID_ARG;
    }
    uint64_t seq_floor = 0u;
    MdStatus st = md_transport_host_register_device(
        ctx->transport, xpk, epk, name_buf, &seq_floor);
    md_jni_release_host_ctx(slot_idx);
    if (st != MD_OK) {
        return (jlong)st;
    }
    if (seq_floor > (uint64_t)INT64_MAX) {
        seq_floor = (uint64_t)INT64_MAX;
    }
    return (jlong)seq_floor;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostRevokeDevice(JNIEnv *env,
                                                                          jclass clazz,
                                                                          jlong handle,
                                                                          jbyteArray x25519_pk) {
    (void)clazz;
    if (x25519_pk == NULL || (*env)->GetArrayLength(env, x25519_pk) != (jsize)MD_KEY_LEN) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t xpk[MD_KEY_LEN];
    (*env)->GetByteArrayRegion(env, x25519_pk, 0, (jsize)MD_KEY_LEN, (jbyte *)xpk);
    if ((*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayRegion(revoke_device)");
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_host_revoke_device(ctx->transport, xpk);
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSendVideo(JNIEnv *env,
                                                                       jclass clazz,
                                                                       jlong handle,
                                                                       jbyteArray bitstream,
                                                                       jint length,
                                                                       jint frame_id,
                                                                       jlong pts_us,
                                                                       jint codec,
                                                                       jint width,
                                                                       jint height,
                                                                       jint flags) {
    (void)clazz;
    if (bitstream == NULL || length <= 0 || width <= 0 || width > 65535 ||
        height <= 0 || height > 65535 || pts_us < 0) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jsize arr_len = (*env)->GetArrayLength(env, bitstream);
    if (length > arr_len || (size_t)length > MD_MAX_VIDEO_FRAME_LEN) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jbyte *bytes = (*env)->GetByteArrayElements(env, bitstream, NULL);
    if (bytes == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayElements(host_video)");
        if (bytes != NULL) {
            (*env)->ReleaseByteArrayElements(env, bitstream, bytes, JNI_ABORT);
        }
        md_jni_release_host_ctx(slot_idx);
        return (jint)MD_ERR_NOMEM;
    }
    MdStatus st = md_transport_host_send_video(
        ctx->transport,
        (const uint8_t *)bytes,
        (size_t)length,
        (uint32_t)frame_id,
        (uint64_t)pts_us,
        (MdVideoCodec)codec,
        (uint16_t)width,
        (uint16_t)height,
        (uint8_t)(flags & 0xFF));
    (*env)->ReleaseByteArrayElements(env, bitstream, bytes, JNI_ABORT);
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSendVideoDirect(JNIEnv *env,
                                                                             jclass clazz,
                                                                             jlong handle,
                                                                             jobject direct_buf,
                                                                             jint offset,
                                                                             jint length,
                                                                             jint frame_id,
                                                                             jlong pts_us,
                                                                             jint codec,
                                                                             jint width,
                                                                             jint height,
                                                                             jint flags) {
    (void)clazz;
    if (direct_buf == NULL || offset < 0 || length <= 0 || width <= 0 || width > 65535 ||
        height <= 0 || height > 65535 || pts_us < 0 || (size_t)length > MD_MAX_VIDEO_FRAME_LEN) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint8_t *base = (uint8_t *)(*env)->GetDirectBufferAddress(env, direct_buf);
    jlong cap = (*env)->GetDirectBufferCapacity(env, direct_buf);
    if (base == NULL || cap <= 0 ||
        ((uint64_t)offset + (uint64_t)length) > (uint64_t)cap) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdStatus st = md_transport_host_send_video(
        ctx->transport,
        base + (size_t)offset,
        (size_t)length,
        (uint32_t)frame_id,
        (uint64_t)pts_us,
        (MdVideoCodec)codec,
        (uint16_t)width,
        (uint16_t)height,
        (uint8_t)(flags & 0xFF));
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSendAudio(JNIEnv *env,
                                                                       jclass clazz,
                                                                       jlong handle,
                                                                       jbyteArray pcm_bytes,
                                                                       jint length,
                                                                       jint seq,
                                                                       jlong pts_us,
                                                                       jint sample_rate,
                                                                       jint channels,
                                                                       jint format,
                                                                       jint frame_samples) {
    (void)clazz;
    if (pcm_bytes == NULL || length <= 0 || pts_us < 0 ||
        sample_rate <= 0 || channels <= 0 || channels > 8 ||
        format <= 0 || format > 255 || frame_samples <= 0 || frame_samples > 65535) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jsize arr_len = (*env)->GetArrayLength(env, pcm_bytes);
    if (length > arr_len || (size_t)length > MD_MAX_AUDIO_PAYLOAD) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jbyte *bytes = (*env)->GetByteArrayElements(env, pcm_bytes, NULL);
    if (bytes == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayElements(host_audio)");
        if (bytes != NULL) {
            (*env)->ReleaseByteArrayElements(env, pcm_bytes, bytes, JNI_ABORT);
        }
        md_jni_release_host_ctx(slot_idx);
        return (jint)MD_ERR_NOMEM;
    }
    MdStatus st = md_transport_host_send_audio(
        ctx->transport,
        (const uint8_t *)bytes,
        (size_t)length,
        (uint32_t)seq,
        (uint64_t)pts_us,
        (uint32_t)sample_rate,
        (uint8_t)channels,
        (uint8_t)format,
        (uint16_t)frame_samples);
    (*env)->ReleaseByteArrayElements(env, pcm_bytes, bytes, JNI_ABORT);
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSendClipboardText(JNIEnv *env,
                                                                               jclass clazz,
                                                                               jlong handle,
                                                                               jbyteArray utf8_bytes) {
    (void)clazz;
    if (utf8_bytes == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jsize len = (*env)->GetArrayLength(env, utf8_bytes);
    if (len <= 0 || (size_t)len > 262144u) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    jbyte *bytes = (*env)->GetByteArrayElements(env, utf8_bytes, NULL);
    if (bytes == NULL || (*env)->ExceptionCheck(env)) {
        md_jni_clear_exception(env, "GetByteArrayElements(host_clip)");
        if (bytes != NULL) {
            (*env)->ReleaseByteArrayElements(env, utf8_bytes, bytes, JNI_ABORT);
        }
        md_jni_release_host_ctx(slot_idx);
        return (jint)MD_ERR_NOMEM;
    }
    MdStatus st = md_transport_host_send_ctrl(
        ctx->transport, MD_CTRL_CLIPBOARD_TEXT, (const uint8_t *)bytes, (size_t)len);
    (*env)->ReleaseByteArrayElements(env, utf8_bytes, bytes, JNI_ABORT);
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT jint JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSendAndroidState(JNIEnv *env,
                                                                              jclass clazz,
                                                                              jlong handle,
                                                                              jboolean screen_off,
                                                                              jint capture_mode,
                                                                              jboolean locked) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return (jint)MD_ERR_INVALID_ARG;
    }
    MdAndroidStateMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.screen_off = screen_off != JNI_FALSE ? 1u : 0u;
    msg.capture_mode = (capture_mode >= 0 && capture_mode <= 255) ? (uint8_t)capture_mode : 0u;
    msg.locked = locked != JNI_FALSE ? 1u : 0u;
    msg.reserved = 0u;

    uint8_t wire[MD_ANDROID_STATE_WIRE_LEN];
    size_t wire_len = 0u;
    MdStatus st = md_input_encode_android_state(&msg, wire, sizeof(wire), &wire_len);
    if (st == MD_OK) {
        st = md_transport_host_send_ctrl(ctx->transport, MD_CTRL_ANDROID_STATE, wire, wire_len);
    }
    md_jni_release_host_ctx(slot_idx);
    return (jint)st;
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostDisconnectPeer(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_host_disconnect_peer(ctx->transport);
    md_jni_release_host_ctx(slot_idx);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSetVideoActive(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle,
                                                                            jboolean active) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_host_set_video_active(ctx->transport, active != JNI_FALSE);
    md_jni_release_host_ctx(slot_idx);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSetActiveCodec(JNIEnv *env,
                                                                            jclass clazz,
                                                                            jlong handle,
                                                                            jint codec) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_host_set_active_codec(ctx->transport, (MdVideoCodec)codec);
    md_jni_release_host_ctx(slot_idx);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostSetMaxBitrateKbps(JNIEnv *env,
                                                                               jclass clazz,
                                                                               jlong handle,
                                                                               jint max_bitrate_kbps) {
    (void)env;
    (void)clazz;
    if (max_bitrate_kbps < 0) {
        return;
    }
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_set_host_max_kbps(ctx->transport, (uint32_t)max_bitrate_kbps);
    md_jni_release_host_ctx(slot_idx);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostUpdatePerf(JNIEnv *env,
                                                                        jclass clazz,
                                                                        jlong handle,
                                                                        jint capture_encode_us,
                                                                        jint fps_x10,
                                                                        jint bitrate_kbps,
                                                                        jint width,
                                                                        jint height) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_update_host_perf(
        ctx->transport,
        capture_encode_us > 0 ? (uint32_t)capture_encode_us : 0u,
        fps_x10 > 0 ? (uint32_t)fps_x10 : 0u,
        bitrate_kbps > 0 ? (uint32_t)bitrate_kbps : 0u,
        (width > 0 && width <= 65535) ? (uint16_t)width : 0u,
        (height > 0 && height <= 65535) ? (uint16_t)height : 0u,
        0u,
        0u);
    md_jni_release_host_ctx(slot_idx);
}

JNIEXPORT jobject JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostGetTelemetry(JNIEnv *env,
                                                                          jclass clazz,
                                                                          jlong handle) {
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return NULL;
    }
    MdTelemetrySnapshot snap;
    memset(&snap, 0, sizeof(snap));
    md_transport_get_telemetry(ctx->transport, &snap);
    md_jni_release_host_ctx(slot_idx);
    return md_jni_build_telemetry(env, &snap);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostStop(JNIEnv *env,
                                                                  jclass clazz,
                                                                  jlong handle) {
    (void)env;
    (void)clazz;
    uint32_t slot_idx = 0u;
    MdJniHostCtx *ctx = md_jni_acquire_host_ctx(handle, &slot_idx);
    if (ctx == NULL) {
        return;
    }
    md_transport_stop(ctx->transport);
    md_jni_release_host_ctx(slot_idx);
}

JNIEXPORT void JNICALL
Java_net_siraj_fastcontrol_bridge_ScreenHostNative_nativeHostDestroy(JNIEnv *env,
                                                                     jclass clazz,
                                                                     jlong handle) {
    (void)clazz;
    if (md_jni_in_callback()) {
        MD_LOGE("Refusing re-entrant nativeHostDestroy from native callback thread");
        return;
    }
    uint32_t idx = 0u;
    uint64_t gen = 0u;
    if (!md_jni_decode_host_handle(handle, &idx, &gen)) {
        return;
    }

    pthread_mutex_lock(&g_host_table_lock);
    MdJniHostSlot *slot = &g_host_slots[idx];
    if (slot->ctx == NULL || slot->closing || slot->generation != gen) {
        pthread_mutex_unlock(&g_host_table_lock);
        return;
    }
    slot->closing = true;
    MdJniHostCtx *ctx = slot->ctx;
    MdTransport *tr = ctx->transport;
    slot->active_calls++;
    pthread_mutex_unlock(&g_host_table_lock);

    if (tr != NULL) {
        md_transport_stop(tr);
    }

    pthread_mutex_lock(&g_host_table_lock);
    if (slot->active_calls > 0u) {
        slot->active_calls--;
    }
    while (slot->active_calls > 0u) {
        pthread_cond_wait(&g_host_table_cv, &g_host_table_lock);
    }
    slot->ctx = NULL;
    slot->closing = false;
    pthread_mutex_unlock(&g_host_table_lock);

    if (ctx->transport != NULL) {
        md_transport_stop(ctx->transport);
        md_transport_destroy(ctx->transport);
        ctx->transport = NULL;
    }
    md_secure_wipe(&ctx->device_store, sizeof(ctx->device_store));
    if (ctx->listener_ref != NULL) {
        (*env)->DeleteGlobalRef(env, ctx->listener_ref);
        ctx->listener_ref = NULL;
    }
    free(ctx);
}
