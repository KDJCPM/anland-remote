/*
 * native_remote.c - native Android client for the anland-remote bridge.
 *
 * Replaces the local Anland v3 display consumer with a thin remote client that
 * implements exactly the JNI surface declared by
 * android/app/src/main/java/com/anland/consumer/Native.java (and the two
 * CameraServices lifecycle stubs).
 *
 * Transports (see docs/PROTOCOL.md and common/anland_remote_protocol.h):
 *
 *   QUIC (MsQuic, ALPN "anland-remote/1")
 *     - client-initiated bidirectional control stream  (HELLO_REQ/HELLO_RESP,
 *       KEYFRAME_REQ, PING/PONG, STATUS, CONSUMER_VAR, DISCONNECT)
 *     - client-initiated bidirectional keyboard stream  (KEY_EVENT, TEXT_INPUT,
 *       CLIPBOARD_SET; CLIPBOARD_DATA in the reverse direction)
 *     - server-initiated unidirectional video stream    (VIDEO_CONFIG /
 *       HDR_METADATA / keyframe VIDEO_FRAME), requested on stream start
 *     - QUIC datagrams                                  (non-key video frames,
 *       fragmented, reassembled by seq)
 *   bare UDP
 *     - touch / pointer / tablet alr_input_event batches only
 *
 * Video is decoded with the NDK AMediaCodec straight onto the ANativeWindow
 * obtained from the Java Surface handed to nativeStart(); audio, camera and the
 * local root helpers are removed from this product revision.
 *
 * Threading model (per native handle):
 *   - quic thread   : owns the MsQuic registration/configuration/connection and
 *                     reconnects with a bounded exponential backoff.
 *   - decode thread : sole owner of AMediaCodec; consumes the decode queue and
 *                     drains decoded output buffers onto the Surface.
 *   - input thread  : resolves/binds the bridge UDP endpoint and transmits the
 *                     queued input batches (JNI callers never block on sendto).
 *   - event thread  : the only thread that enters Java; clipboard callbacks,
 *                     onFallback/onDisplayError/nativeSetConsumerVar are queued
 *                     to it so MsQuic worker threads never call JNI.
 *
 * The native library is loaded once per process (MainActivity's static
 * initializer), so JavaVM is process-global while all mutable session state
 * lives in the per-window remote_state returned by nativeCreate().
 */

#define _GNU_SOURCE 1

#include <jni.h>

#include <android/data_space.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "anland_remote_protocol.h"
#include "msquic.h"

#define LOG_TAG "AnlandRemote"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* Hard bounds.  Every network-facing allocation is capped by one of   */
/* these so a hostile or corrupt peer cannot exhaust the process.      */
/* ------------------------------------------------------------------ */

#define REMOTE_MAX_HOST            255u
#define REMOTE_MAX_URL             511u
#define REMOTE_DEFAULT_PORT        8080
#define REMOTE_DEFAULT_REFRESH_MHZ 60000u

/* QUIC reliable video stream: largest single framed message we accept. */
#define MAX_RELIABLE_FRAME         ALR_MAX_VIDEO_FRAME
#define MAX_VIDEO_EXTRADATA        (1024u * 1024u)
#define MAX_CONTROL_MESSAGE        ALR_MAX_CONTROL_PAYLOAD
#define MAX_KEYBOARD_MESSAGE       (ALR_MAX_CLIPBOARD_PAYLOAD + 4096u)
#define MAX_CLIPBOARD_TEXT         ALR_MAX_CLIPBOARD_PAYLOAD
#define MAX_TEXT_INPUT             (1024u * 1024u)

/* QUIC datagram reassembly caps. */
#define DGRAM_MAX_FRAMES           8
#define DGRAM_MAX_FRAGS            4096
#define DGRAM_MAX_FRAG_COUNT       4096
#define DGRAM_MAX_FRAME_BYTES      ALR_MAX_DATAGRAM_FRAME

/* Decode queue caps. */
#define DEC_QUEUE_MAX_ITEMS        32
#define DEC_QUEUE_MAX_BYTES        (24u * 1024u * 1024u)

/* Input batching (UI thread -> input thread). */
#define INPUT_QUEUE_CAP            256

/* Keyboard/text input is a fire-and-forget TCP stream on the bridge's ALR1
 * control port (newline "KB <action> <code>" / "TX <utf8-hex>"). */
#define TCP_LINE_MAX               512
#define TCP_QUEUE_CAP              256

/* Event queue (network/decode threads -> JNI thread). */
#define EVENT_QUEUE_CAP            64
#define EVENT_QUEUE_MAX_BYTES      (4u * 1024u * 1024u)

/* Reconnect backoff. */
#define RECONNECT_MIN_MS           250u
#define RECONNECT_MAX_MS           5000u
#define CONNECT_ATTEMPT_MS         15000u
#define KEYFRAME_REQ_MIN_INTERVAL  250u

/* Tablet sample flags as produced by com.anland.consumer.TabletInput. */
#define ALR_TABLET_FLAG_PROXIMITY  1u
#define ALR_TABLET_FLAG_CANCELED   4u

/* ------------------------------------------------------------------ */
/* Types.                                                              */
/* ------------------------------------------------------------------ */

struct remote_state;

enum remote_stream_kind {
    RSTREAM_CONTROL = 1,
    RSTREAM_KEYBOARD,
    RSTREAM_VIDEO,
};

struct stream_ref {
    struct remote_state *s;
    int kind;
};

struct rx_buffer {
    uint8_t *data;
    size_t len;
    size_t cap;
};

struct dgram_slot {
    bool used;
    bool complete;
    uint32_t seq;
    uint64_t pts_us;
    uint32_t frame_size;
    uint16_t frag_count;
    uint16_t got_count;
    uint32_t got_bytes;
    uint8_t flags;
    uint8_t **frags;
    uint16_t *frag_lens;
};

enum dec_item_type {
    DEC_ITEM_FRAME = 1,
    DEC_ITEM_CONFIG,
};

struct dec_item {
    struct dec_item *next;
    int type;
    bool key;
    uint8_t *data;
    size_t len;
    int64_t pts_us;
    uint64_t seq;
};

struct input_batch {
    uint16_t count;
    struct alr_input_event events[ALR_INPUT_MAX_EVENTS];
};

enum remote_event_kind {
    REV_FALLBACK = 1,
    REV_DISPLAY_ERROR,
    REV_CLIPBOARD_TEXT,
    REV_CLIP_SYNC,
    REV_CONSUMER_VAR,
};

struct remote_event {
    int kind;
    int arg0;
    int arg1;
    uint8_t *text;
    size_t text_len;
};

struct remote_state {
    /* lifecycle; running is read from every thread without the lock */
    pthread_mutex_t lock;
    atomic_bool running;
    bool started;
    pthread_t th_quic;
    pthread_t th_decode;
    pthread_t th_input;
    pthread_t th_event;
    pthread_t th_tcp;
    bool th_quic_started;
    bool th_decode_started;
    bool th_input_started;
    bool th_event_started;
    bool th_tcp_started;

    /* configuration, set by nativeConfigure / setters before nativeStart */
    pthread_mutex_t cfg_lock;
    char host[REMOTE_MAX_HOST + 1];
    uint16_t port;
    bool cfg_hdr;
    bool cfg_hdr10;
    bool cfg_focused;
    uint32_t cfg_refresh_mhz;
    uint32_t last_hello_refresh_mhz;
    uint64_t last_hello_ms;
    int cfg_custom_w;
    int cfg_custom_h;
    int cfg_screen_w;
    int cfg_screen_h;
    int cfg_hdr_white_nits;
    int cfg_hdr_gain_percent;
    bool cfg_mic;
    int cfg_audio_speaker_ms;
    int cfg_audio_mic_ms;
    bool cfg_audio_keepalive;

    /* Java callback targets (global refs) and cached method ids */
    jobject clipboard_obj;
    jobject activity_obj;
    jmethodID mid_clip_set_text;
    jmethodID mid_clip_listen;
    jmethodID mid_clip_sync;
    jmethodID mid_act_fallback;
    jmethodID mid_act_display_error;
    jmethodID mid_act_consumer_var;

    /* output surface and negotiated video format */
    pthread_mutex_t media_lock;
    ANativeWindow *window;
    bool video_config_valid;
    uint32_t video_codec;
    int video_w;
    int video_h;
    uint8_t *video_extradata;
    size_t video_extradata_size;
    bool hdr_stream;
    struct alr_hdr_metadata hdr_meta;
    bool hdr_meta_valid;
    /* Last HELLO_RESP (informational cache; VIDEO_CONFIG is authoritative for
     * the decoder geometry and codec). */
    bool hello_valid;
    uint32_t hello_codec;
    uint32_t hello_width;
    uint32_t hello_height;
    uint32_t hello_refresh_mhz;
    uint32_t hello_flags;
    uint32_t hello_udp_port;

    /* QUIC connection lifecycle */
    pthread_mutex_t quic_lock;
    pthread_cond_t quic_cond;
    bool q_connected;
    bool q_shutdown_complete;
    bool q_shutdown_requested;
    HQUIC connection;
    const QUIC_API_TABLE *api;

    /* outbound stream handles (send_lock serialises every send) */
    pthread_mutex_t send_lock;
    HQUIC control_stream;
    HQUIC keyboard_stream;
    HQUIC video_stream;
    uint64_t control_seq;
    uint64_t keyboard_seq;
    uint64_t last_keyframe_req_ms;
    struct stream_ref ctrl_ref;
    struct stream_ref key_ref;
    struct stream_ref vid_ref;

    /* keyboard/text TCP transport */
    pthread_mutex_t tcp_lock;
    int tcp_fd;
    char tcp_q[TCP_QUEUE_CAP][TCP_LINE_MAX];
    int tcp_head;
    int tcp_tail;
    int tcp_count;

    /* input UDP: address resolution state and queued event batches */
    pthread_mutex_t input_lock;
    pthread_cond_t input_cond;
    int udp_fd;
    bool udp_ready;
    bool udp_dirty;
    char udp_host[REMOTE_MAX_HOST + 1];
    uint16_t udp_port;
    /* Numeric IPv4 address of the QUIC peer, captured from the connection so
     * the bare-UDP input comes from exactly the source address the bridge
     * pinned when the session started. */
    char udp_peer_ip[INET_ADDRSTRLEN];
    bool udp_peer_ip_valid;
    struct sockaddr_in udp_addr;
    uint32_t input_seq;
    struct input_batch input_q[INPUT_QUEUE_CAP];
    int input_head;
    int input_tail;
    int input_count;

    /* video datagram reassembly (guarded by dgram_lock) */
    pthread_mutex_t dgram_lock;
    struct dgram_slot dgram[DGRAM_MAX_FRAMES];
    int dgram_frag_total;
    uint32_t dg_next_seq;
    bool dg_started;
    bool dg_discard;

    /* reliable stream reassembly: each buffer belongs to one stream callback,
     * which MsQuic serialises per stream, so no extra lock is needed. */
    struct rx_buffer ctrl_rx;
    struct rx_buffer key_rx;
    struct rx_buffer vid_rx;

    /* decode queue (guarded by decode_lock) */
    pthread_mutex_t decode_lock;
    pthread_cond_t decode_cond;
    struct dec_item *dec_head;
    struct dec_item *dec_tail;
    size_t dec_bytes;
    int dec_count;
    bool dec_need_flush;

    /* event queue / one-shot notification state */
    pthread_mutex_t event_lock;
    pthread_cond_t event_cond;
    struct remote_event events[EVENT_QUEUE_CAP];
    int ev_head;
    int ev_tail;
    int ev_count;
    size_t ev_bytes;
    bool fallback_notified;

    atomic_bool session_ready;
    atomic_bool display_error_reported;
};

/* Process-global JVM (the .so is loaded once). */
static JavaVM *g_jvm = NULL;

/* ------------------------------------------------------------------ */
/* Forward declarations.                                               */
/* ------------------------------------------------------------------ */

static void event_post(struct remote_state *s, int kind, int arg0, int arg1,
                       const void *text, size_t text_len);
static void post_fallback_once(struct remote_state *s);
static void post_display_error_once(struct remote_state *s, int error);
static void request_keyframe(struct remote_state *s, bool force);
static void request_disconnect(struct remote_state *s, const char *reason);
static bool decode_enqueue_frame(struct remote_state *s, const uint8_t *data,
                                 size_t len, int64_t pts_us, uint64_t seq, bool key);
static void decode_enqueue_config(struct remote_state *s);
static void decode_reset_queue(struct remote_state *s);
static void dgram_reset_locked(struct remote_state *s);
static void stream_rx_reset_all(struct remote_state *s);
static void control_send(struct remote_state *s, uint16_t type, const void *payload,
                         size_t len);
static void keyboard_send(struct remote_state *s, uint16_t type, const void *payload,
                          size_t len);
static void input_set_endpoint(struct remote_state *s, const char *host, uint16_t port);
static void input_clear_endpoint(struct remote_state *s);
static void input_set_peer_ip(struct remote_state *s, const char *numeric_ip);
static void session_on_disconnected(struct remote_state *s);
static void set_surface_dataspace(struct remote_state *s);

/* ------------------------------------------------------------------ */
/* Small utilities.                                                    */
/* ------------------------------------------------------------------ */

static uint64_t mono_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void deadline_from_now(struct timespec *ts, uint32_t ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += (time_t)(ms / 1000u);
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

static int clamp_int(int value, int lo, int hi)
{
    if (value < lo)
        return lo;
    if (value > hi)
        return hi;
    return value;
}

static bool finite_float(float v)
{
    return isfinite((double)v);
}

static void copy_jstring(JNIEnv *env, jstring js, char *dst, size_t dstsz)
{
    dst[0] = '\0';
    if (!js || dstsz == 0)
        return;
    const char *src = (*env)->GetStringUTFChars(env, js, NULL);
    if (!src)
        return;
    size_t n = strlen(src);
    if (n >= dstsz)
        n = dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    (*env)->ReleaseStringUTFChars(env, js, src);
}

/*
 * Convert UTF-8 (as carried by TEXT_INPUT / CLIPBOARD_DATA) to a Java String.
 * NewStringUTF() would reject 4-byte sequences, so decode to UTF-16 by hand.
 */
static jstring new_jstring_utf8(JNIEnv *env, const uint8_t *data, size_t len)
{
    if (!env)
        return NULL;
    if (!data || len == 0)
        return (*env)->NewString(env, NULL, 0);

    size_t cap = len + 1;
    jchar *out = (jchar *)malloc(cap * sizeof(jchar));
    if (!out)
        return NULL;

    size_t i = 0;
    size_t o = 0;
    while (i < len) {
        uint32_t cp;
        uint8_t b0 = data[i];
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < len) {
            cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)(data[i + 1] & 0x3Fu);
            i += 2;
            if (cp < 0x80)
                cp = 0xFFFDu;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < len) {
            cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                 ((uint32_t)(data[i + 1] & 0x3Fu) << 6) |
                 (uint32_t)(data[i + 2] & 0x3Fu);
            i += 3;
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))
                cp = 0xFFFDu;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < len) {
            cp = ((uint32_t)(b0 & 0x07u) << 18) |
                 ((uint32_t)(data[i + 1] & 0x3Fu) << 12) |
                 ((uint32_t)(data[i + 2] & 0x3Fu) << 6) |
                 (uint32_t)(data[i + 3] & 0x3Fu);
            i += 4;
            if (cp < 0x10000 || cp > 0x10FFFF)
                cp = 0xFFFDu;
        } else {
            cp = 0xFFFDu;
            i += 1;
        }

        if (cp <= 0xFFFF) {
            out[o++] = (jchar)cp;
        } else {
            cp -= 0x10000;
            out[o++] = (jchar)(0xD800 + (cp >> 10));
            out[o++] = (jchar)(0xDC00 + (cp & 0x3FF));
        }
    }

    jstring result = (*env)->NewString(env, out, (jsize)o);
    free(out);
    return result;
}

/*
 * Parse the QUIC endpoint. The Java side passes the connection URL in the
 * historical `socketPath` argument. Accepted forms:
 *   quic://host:port   https://host:port   http://host:port   host:port
 * A missing port defaults to 8080 (443 for https/http, as those are aliases for
 * the same bridge). Bracketed IPv6 literals are understood for the QUIC leg;
 * the bare-UDP input leg is IPv4-only by protocol design.
 */
static bool parse_remote_url(const char *raw, char *host, size_t hostsz,
                             uint16_t *port)
{
    if (!raw || !hostsz)
        return false;

    char tmp[REMOTE_MAX_URL + 1];
    size_t n = strlen(raw);
    while (n > 0 && (raw[0] == ' ' || raw[0] == '\t' || raw[0] == '\r' ||
                     raw[0] == '\n')) {
        raw++;
        n--;
    }
    while (n > 0 && (raw[n - 1] == ' ' || raw[n - 1] == '\t' ||
                     raw[n - 1] == '\r' || raw[n - 1] == '\n'))
        n--;
    if (n == 0 || n > REMOTE_MAX_URL)
        return false;
    memcpy(tmp, raw, n);
    tmp[n] = '\0';

    char *p = tmp;
    int default_port = REMOTE_DEFAULT_PORT;
    if (strncasecmp(p, "quic://", 7) == 0) {
        p += 7;
    } else if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
        default_port = 443;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        p += 7;
        default_port = 443;
    }

    /* Drop any path/query/fragment after the authority. */
    p[strcspn(p, "/?#")] = '\0';
    if (*p == '\0')
        return false;

    char hostbuf[REMOTE_MAX_HOST + 1];
    hostbuf[0] = '\0';
    long portval = default_port;

    if (*p == '[') {
        char *close = strchr(p, ']');
        if (!close)
            return false;
        size_t hlen = (size_t)(close - p - 1);
        if (hlen == 0 || hlen > REMOTE_MAX_HOST)
            return false;
        memcpy(hostbuf, p + 1, hlen);
        hostbuf[hlen] = '\0';
        char *rest = close + 1;
        if (*rest == ':') {
            rest++;
            if (*rest == '\0')
                return false;
            char *endp = NULL;
            portval = strtol(rest, &endp, 10);
            if (!endp || *endp != '\0')
                return false;
        } else if (*rest != '\0') {
            return false;
        }
    } else {
        char *colon = strrchr(p, ':');
        if (colon && strchr(p, ':') == colon) {
            *colon = '\0';
            if (*p == '\0')
                return false;
            if (strlen(p) > REMOTE_MAX_HOST)
                return false;
            strcpy(hostbuf, p);
            char *endp = NULL;
            portval = strtol(colon + 1, &endp, 10);
            if (!endp || *endp != '\0' || *(colon + 1) == '\0')
                return false;
        } else {
            /* Multiple colons without brackets means an unbracketed IPv6
             * literal: we cannot tell where the port starts, so reject it. */
            if (strchr(p, ':'))
                return false;
            if (strlen(p) > REMOTE_MAX_HOST)
                return false;
            strcpy(hostbuf, p);
        }
    }

    if (hostbuf[0] == '\0' || portval < 1 || portval > 65535)
        return false;
    for (const char *c = hostbuf; *c; c++) {
        if ((unsigned char)*c <= 0x20 || (unsigned char)*c == 0x7f)
            return false;
    }

    strncpy(host, hostbuf, hostsz - 1);
    host[hostsz - 1] = '\0';
    *port = (uint16_t)portval;
    return true;
}

/* ------------------------------------------------------------------ */
/* Outbound QUIC framing.                                              */
/* ------------------------------------------------------------------ */

/* Frees the per-send context.  MsQuic invokes this from SEND_COMPLETE (or from
 * an inline completion); the buffer is owned by us until then. */
static QUIC_STATUS stream_send_frame(const QUIC_API_TABLE *api, HQUIC stream,
                                     uint16_t type, uint32_t flags, uint64_t seq,
                                     int64_t pts_us, const void *payload, size_t len)
{
    if (!api || !stream || len > ALR_MAX_FRAME_PAYLOAD)
        return QUIC_STATUS_INVALID_PARAMETER;

    size_t total = sizeof(struct alr_frame_hdr) + len;
    /* MsQuic does NOT copy the QUIC_BUFFER descriptor array; it must stay valid
     * until SEND_COMPLETE.  Keep the descriptor and the bytes in one heap
     * allocation instead of passing a stack QUIC_BUFFER (which caused the
     * worker thread to read a stale/freed descriptor). */
    uint8_t *allocation =
        (uint8_t *)malloc(sizeof(QUIC_BUFFER) + total);
    if (!allocation)
        return QUIC_STATUS_OUT_OF_MEMORY;
    QUIC_BUFFER *qbuf = (QUIC_BUFFER *)allocation;
    uint8_t *buf = allocation + sizeof(QUIC_BUFFER);

    struct alr_frame_hdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = ALR_FRAME_MAGIC;
    hdr.version = (uint16_t)ALR_PROTOCOL_VERSION;
    hdr.type = type;
    hdr.flags = flags;
    hdr.size = (uint32_t)len;
    hdr.seq = seq;
    hdr.pts_us = pts_us;
    memcpy(buf, &hdr, sizeof(hdr));
    if (len && payload)
        memcpy(buf + sizeof(hdr), payload, len);

    qbuf->Length = (uint32_t)total;
    qbuf->Buffer = buf;
    QUIC_STATUS status =
        api->StreamSend(stream, qbuf, 1, QUIC_SEND_FLAG_NONE, qbuf);
    if (QUIC_FAILED(status))
        free(qbuf); /* no SEND_COMPLETE will follow */
    return status;
}

static void control_send(struct remote_state *s, uint16_t type, const void *payload,
                         size_t len)
{
    if (!atomic_load(&s->session_ready))
        return;
    pthread_mutex_lock(&s->send_lock);
    if (s->api && s->control_stream) {
        uint64_t seq = s->control_seq++;
        (void)stream_send_frame(s->api, s->control_stream, type, 0, seq, 0,
                                payload, len);
    }
    pthread_mutex_unlock(&s->send_lock);
}

static void keyboard_send(struct remote_state *s, uint16_t type, const void *payload,
                          size_t len)
{
    if (!atomic_load(&s->session_ready))
        return;
    pthread_mutex_lock(&s->send_lock);
    if (s->api && s->keyboard_stream) {
        uint64_t seq = s->keyboard_seq++;
        (void)stream_send_frame(s->api, s->keyboard_stream, type, 0, seq, 0,
                                payload, len);
    }
    pthread_mutex_unlock(&s->send_lock);
}

/* Request an IDR, rate-limited to one request per 250 ms. */
static void request_keyframe(struct remote_state *s, bool force)
{
    if (!atomic_load(&s->session_ready))
        return;
    pthread_mutex_lock(&s->send_lock);
    if (s->api && s->control_stream) {
        uint64_t now = mono_ms();
        uint64_t last = s->last_keyframe_req_ms;
        (void)force; /* even a forced request must not burst-restart the bridge */
        if (last == 0 || now - last >= (uint64_t)KEYFRAME_REQ_MIN_INTERVAL) {
            s->last_keyframe_req_ms = now;
            uint64_t seq = s->control_seq++;
            (void)stream_send_frame(s->api, s->control_stream,
                                    ALR_MSG_KEYFRAME_REQ, 0, seq, 0, NULL, 0);
        }
    }
    pthread_mutex_unlock(&s->send_lock);
}

static void request_disconnect(struct remote_state *s, const char *reason)
{
    pthread_mutex_lock(&s->quic_lock);
    if (!s->q_shutdown_requested) {
        s->q_shutdown_requested = true;
        if (reason)
            LOGW("requesting disconnect: %s", reason);
        pthread_cond_broadcast(&s->quic_cond);
    }
    pthread_mutex_unlock(&s->quic_lock);
}

/* ------------------------------------------------------------------ */
/* Event queue: the only path into Java.                               */
/* ------------------------------------------------------------------ */

static void event_post(struct remote_state *s, int kind, int arg0, int arg1,
                       const void *text, size_t text_len)
{
    if (!atomic_load(&s->running))
        return;

    uint8_t *copy = NULL;
    if (text && text_len) {
        copy = (uint8_t *)malloc(text_len);
        if (!copy)
            return;
        memcpy(copy, text, text_len);
    }

    pthread_mutex_lock(&s->event_lock);
    if (!atomic_load(&s->running) || s->ev_count >= EVENT_QUEUE_CAP ||
        (copy && s->ev_bytes + text_len > EVENT_QUEUE_MAX_BYTES)) {
        pthread_mutex_unlock(&s->event_lock);
        free(copy);
        return;
    }
    int idx = s->ev_tail;
    s->events[idx].kind = kind;
    s->events[idx].arg0 = arg0;
    s->events[idx].arg1 = arg1;
    s->events[idx].text = copy;
    s->events[idx].text_len = copy ? text_len : 0;
    s->ev_tail = (idx + 1) % EVENT_QUEUE_CAP;
    s->ev_count++;
    s->ev_bytes += copy ? text_len : 0;
    pthread_cond_signal(&s->event_cond);
    pthread_mutex_unlock(&s->event_lock);
}

static void post_fallback_once(struct remote_state *s)
{
    bool post = false;
    pthread_mutex_lock(&s->event_lock);
    if (!s->fallback_notified) {
        s->fallback_notified = true;
        post = true;
    }
    pthread_mutex_unlock(&s->event_lock);
    if (post)
        event_post(s, REV_FALLBACK, 0, 0, NULL, 0);
}

static void post_display_error_once(struct remote_state *s, int error)
{
    bool expected = false;
    if (atomic_compare_exchange_strong(&s->display_error_reported, &expected,
                                       true))
        event_post(s, REV_DISPLAY_ERROR, error, 0, NULL, 0);
}

static void clear_java_exception(JNIEnv *env)
{
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
}

static jmethodID find_java_method(JNIEnv *env, jobject obj, const char *name,
                                  const char *sig)
{
    if (!obj)
        return NULL;
    jclass cls = (*env)->GetObjectClass(env, obj);
    if (!cls)
        return NULL;
    jmethodID mid = (*env)->GetMethodID(env, cls, name, sig);
    if (!mid) {
        (*env)->ExceptionClear(env);
        LOGW("callback method %s%s not found", name, sig);
    }
    (*env)->DeleteLocalRef(env, cls);
    return mid;
}

static void dispatch_event(struct remote_state *s, JNIEnv *env,
                           const struct remote_event *ev)
{
    switch (ev->kind) {
    case REV_FALLBACK:
        if (s->activity_obj && s->mid_act_fallback)
            (*env)->CallVoidMethod(env, s->activity_obj, s->mid_act_fallback);
        break;
    case REV_DISPLAY_ERROR:
        if (s->activity_obj && s->mid_act_display_error)
            (*env)->CallVoidMethod(env, s->activity_obj,
                                   s->mid_act_display_error, (jint)ev->arg0);
        break;
    case REV_CLIPBOARD_TEXT:
        if (s->clipboard_obj && s->mid_clip_set_text) {
            jstring text = new_jstring_utf8(env, ev->text, ev->text_len);
            if (text) {
                (*env)->CallVoidMethod(env, s->clipboard_obj,
                                       s->mid_clip_set_text, text);
                (*env)->DeleteLocalRef(env, text);
            }
        }
        break;
    case REV_CLIP_SYNC:
        if (s->clipboard_obj) {
            if (s->mid_clip_listen)
                (*env)->CallVoidMethod(env, s->clipboard_obj, s->mid_clip_listen,
                                       JNI_TRUE);
            if (s->mid_clip_sync)
                (*env)->CallVoidMethod(env, s->clipboard_obj, s->mid_clip_sync);
        }
        break;
    case REV_CONSUMER_VAR:
        if (s->activity_obj && s->mid_act_consumer_var)
            (*env)->CallVoidMethod(env, s->activity_obj,
                                   s->mid_act_consumer_var, (jint)ev->arg0,
                                   (jint)ev->arg1);
        break;
    default:
        break;
    }
    clear_java_exception(env);
}

static void free_event_queue_locked(struct remote_state *s)
{
    for (int i = 0; i < s->ev_count; i++) {
        int idx = (s->ev_head + i) % EVENT_QUEUE_CAP;
        free(s->events[idx].text);
        memset(&s->events[idx], 0, sizeof(s->events[idx]));
    }
    s->ev_head = 0;
    s->ev_tail = 0;
    s->ev_count = 0;
    s->ev_bytes = 0;
}

/* ------------------------------------------------------------------ */
/* Decode queue.                                                       */
/* ------------------------------------------------------------------ */

static void dec_item_free(struct dec_item *it)
{
    if (!it)
        return;
    free(it->data);
    free(it);
}

static void free_dec_queue_locked(struct remote_state *s)
{
    struct dec_item *it = s->dec_head;
    while (it) {
        struct dec_item *next = it->next;
        dec_item_free(it);
        it = next;
    }
    s->dec_head = NULL;
    s->dec_tail = NULL;
    s->dec_bytes = 0;
    s->dec_count = 0;
}

/* Takes ownership of `it`; call with decode_lock held. */
static bool decode_enqueue_item_locked(struct remote_state *s, struct dec_item *it)
{
    bool over_limit = s->dec_bytes + it->len > DEC_QUEUE_MAX_BYTES ||
                      s->dec_count >= DEC_QUEUE_MAX_ITEMS;
    if (over_limit) {
        if (it->type == DEC_ITEM_CONFIG || it->key) {
            LOGW("decode queue full (%zu bytes, %d items); dropping backlog",
                 s->dec_bytes, s->dec_count);
            free_dec_queue_locked(s);
        } else {
            dec_item_free(it);
            return false;
        }
    }

    it->next = NULL;
    if (s->dec_tail)
        s->dec_tail->next = it;
    else
        s->dec_head = it;
    s->dec_tail = it;
    s->dec_bytes += it->len;
    s->dec_count++;
    pthread_cond_signal(&s->decode_cond);
    return true;
}

static bool decode_enqueue_frame(struct remote_state *s, const uint8_t *data,
                                 size_t len, int64_t pts_us, uint64_t seq, bool key)
{
    if (!data || len == 0 || len > MAX_RELIABLE_FRAME)
        return false;
    struct dec_item *it = (struct dec_item *)calloc(1, sizeof(*it));
    if (!it)
        return false;
    it->data = (uint8_t *)malloc(len);
    if (!it->data) {
        free(it);
        return false;
    }
    memcpy(it->data, data, len);
    it->type = DEC_ITEM_FRAME;
    it->key = key;
    it->len = len;
    it->pts_us = pts_us;
    it->seq = seq;

    pthread_mutex_lock(&s->decode_lock);
    bool ok = decode_enqueue_item_locked(s, it);
    pthread_mutex_unlock(&s->decode_lock);
    return ok;
}

static void decode_enqueue_config(struct remote_state *s)
{
    struct dec_item *it = (struct dec_item *)calloc(1, sizeof(*it));
    if (!it)
        return;
    it->type = DEC_ITEM_CONFIG;
    pthread_mutex_lock(&s->decode_lock);
    (void)decode_enqueue_item_locked(s, it);
    pthread_mutex_unlock(&s->decode_lock);
}

/* Drop all pending access units and make the decoder wait for a keyframe. */
static void decode_reset_queue(struct remote_state *s)
{
    pthread_mutex_lock(&s->decode_lock);
    free_dec_queue_locked(s);
    s->dec_need_flush = true;
    pthread_cond_signal(&s->decode_cond);
    pthread_mutex_unlock(&s->decode_lock);
}

/* ------------------------------------------------------------------ */
/* Video datagram reassembly.                                          */
/* ------------------------------------------------------------------ */

static void dgram_slot_free(struct remote_state *s, struct dgram_slot *slot)
{
    if (slot->used && slot->frag_count <= s->dgram_frag_total)
        s->dgram_frag_total -= (int)slot->frag_count;
    if (slot->frags) {
        for (uint16_t i = 0; i < slot->frag_count; i++)
            free(slot->frags[i]);
        free(slot->frags);
    }
    free(slot->frag_lens);
    memset(slot, 0, sizeof(*slot));
}

static void dgram_free_all_locked(struct remote_state *s)
{
    for (int i = 0; i < DGRAM_MAX_FRAMES; i++)
        dgram_slot_free(s, &s->dgram[i]);
    s->dgram_frag_total = 0;
}

static void dgram_reset_locked(struct remote_state *s)
{
    dgram_free_all_locked(s);
    s->dg_next_seq = 0;
    s->dg_started = false;
    s->dg_discard = true; /* wait for the next reliable keyframe */
}

static struct dgram_slot *dgram_find_slot_locked(struct remote_state *s,
                                                 uint32_t seq)
{
    for (int i = 0; i < DGRAM_MAX_FRAMES; i++) {
        if (s->dgram[i].used && s->dgram[i].seq == seq)
            return &s->dgram[i];
    }
    return NULL;
}

static struct dgram_slot *dgram_alloc_slot_locked(struct remote_state *s,
                                                  uint32_t seq, uint16_t frag_count,
                                                  uint32_t frame_size, uint64_t pts_us,
                                                  uint8_t flags)
{
    int free_idx = -1;
    for (int i = 0; i < DGRAM_MAX_FRAMES; i++) {
        if (!s->dgram[i].used) {
            free_idx = i;
            break;
        }
    }
    if (free_idx < 0)
        return NULL;
    if (s->dgram_frag_total + (int)frag_count > DGRAM_MAX_FRAGS)
        return NULL;

    struct dgram_slot *slot = &s->dgram[free_idx];
    memset(slot, 0, sizeof(*slot));
    slot->frags = (uint8_t **)calloc(frag_count, sizeof(uint8_t *));
    slot->frag_lens = (uint16_t *)calloc(frag_count, sizeof(uint16_t));
    if (!slot->frags || !slot->frag_lens) {
        dgram_slot_free(s, slot);
        return NULL;
    }
    slot->used = true;
    slot->seq = seq;
    slot->pts_us = pts_us;
    slot->frame_size = frame_size;
    slot->frag_count = frag_count;
    slot->flags = flags;
    s->dgram_frag_total += (int)frag_count;
    return slot;
}

/* Copy a completed slot's fragments into one access unit and hand it to the
 * decoder.  Returns false if allocation failed. */
static bool dgram_deliver_locked(struct remote_state *s, struct dgram_slot *slot)
{
    uint8_t *au = (uint8_t *)malloc(slot->frame_size ? slot->frame_size : 1);
    if (!au)
        return false;
    size_t off = 0;
    for (uint16_t i = 0; i < slot->frag_count; i++) {
        if (!slot->frags[i] || off + slot->frag_lens[i] > slot->frame_size) {
            free(au);
            return false;
        }
        memcpy(au + off, slot->frags[i], slot->frag_lens[i]);
        off += slot->frag_lens[i];
    }
    if (off != slot->frame_size) {
        free(au);
        return false;
    }
    bool ok = decode_enqueue_frame(s, au, off, (int64_t)slot->pts_us, slot->seq,
                                   false);
    free(au);
    return ok;
}

/* Deliver every complete access unit that is next in sequence.  Returns false
 * if allocating the access unit failed (the caller then resyncs on a keyframe). */
static bool dgram_drain_locked(struct remote_state *s)
{
    for (;;) {
        struct dgram_slot *next = dgram_find_slot_locked(s, s->dg_next_seq);
        if (!next || !next->complete)
            return true;
        bool ok = dgram_deliver_locked(s, next);
        dgram_slot_free(s, next);
        s->dg_next_seq++;
        if (!ok)
            return false;
    }
}

/*
 * Handle one QUIC datagram.  Runs on an MsQuic worker thread: it copies the
 * datagram immediately (the QUIC_BUFFER lifetime ends with the callback) and
 * never blocks on the decoder beyond the queue mutex.
 */
static void dgram_handle(struct remote_state *s, const uint8_t *data, size_t len)
{
    if (!data || len < sizeof(struct alr_datagram_hdr))
        return;
    if (!atomic_load(&s->session_ready))
        return;

    struct alr_datagram_hdr h;
    memcpy(&h, data, sizeof(h));
    if (h.magic != ALR_DGRAM_MAGIC || h.version != ALR_PROTOCOL_VERSION)
        return;
    if (h.payload_size > len - sizeof(h) ||
        h.payload_size != len - sizeof(h)) {
        request_keyframe(s, false);
        return;
    }
    /* QUIC datagrams are single-packet by definition; keep the fragment size
     * inside the 16-bit lens storage and well below any MTU. */
    if (h.payload_size == 0 || h.payload_size > 8192) {
        request_keyframe(s, false);
        return;
    }
    if (h.frag_count == 0 || h.frag_index >= h.frag_count ||
        h.frag_count > DGRAM_MAX_FRAG_COUNT) {
        request_keyframe(s, false);
        return;
    }
    if (h.frame_size == 0 || h.frame_size > DGRAM_MAX_FRAME_BYTES) {
        request_keyframe(s, false);
        return;
    }
    /* Keyframes are never carried as datagrams. */
    if (h.flags & ALR_DGRAM_FLAG_KEYFRAME)
        return;

    const uint8_t *payload = data + sizeof(h);
    bool need_keyframe = false;

    pthread_mutex_lock(&s->dgram_lock);
    /* While waiting for the reliable keyframe we still buffer datagrams: the
     * bridge may send K+1 before the keyframe K finishes on the reliable
     * stream.  Throwing them away here used to turn the unavoidable keyframe
     * delivery race into a permanent "gap" and a keyframe-request storm. */
    if (!s->dg_started && !s->dg_discard) {
        s->dg_started = true;
        s->dg_next_seq = h.seq;
    }
    if ((int32_t)(h.seq - s->dg_next_seq) < 0) {
        /* Older than the next expected access unit: stale. */
        pthread_mutex_unlock(&s->dgram_lock);
        return;
    }

    struct dgram_slot *slot = dgram_find_slot_locked(s, h.seq);
    if (!slot) {
        slot = dgram_alloc_slot_locked(s, h.seq, h.frag_count, h.frame_size,
                                       h.pts_us, h.flags);
        if (!slot) {
            LOGW("datagram reassembly full; requesting keyframe");
            dgram_free_all_locked(s);
            s->dg_started = false;
            s->dg_discard = true;
            need_keyframe = true;
            goto out;
        }
    } else if (slot->frame_size != h.frame_size ||
               slot->frag_count != h.frag_count) {
        dgram_slot_free(s, slot);
        need_keyframe = true;
        goto out;
    }

    if (slot->frags[h.frag_index]) {
        /* Duplicate fragment. */
        goto out;
    }
    uint16_t plen = (uint16_t)h.payload_size;
    uint8_t *frag = (uint8_t *)malloc(plen ? plen : 1);
    if (!frag) {
        need_keyframe = true;
        goto out;
    }
    memcpy(frag, payload, plen);
    slot->frags[h.frag_index] = frag;
    slot->frag_lens[h.frag_index] = plen;
    slot->got_count++;
    slot->got_bytes += plen;
    if (slot->got_count == slot->frag_count) {
        if (slot->got_bytes != slot->frame_size) {
            dgram_slot_free(s, slot);
            need_keyframe = true;
            goto out;
        }
        slot->complete = true;
    }

    if (s->dg_discard) {
        /* Keyframe not seen yet.  Keep the reassembled future frames bounded;
         * the keyframe handler anchors the stream and drains them in order. */
        goto out;
    }

    if (!dgram_drain_locked(s)) {
        need_keyframe = true;
    } else {
        /* A frame newer than the next expected seq completed while the next
         * expected one is missing: non-key frames are lost, ask for an IDR. */
        for (int i = 0; i < DGRAM_MAX_FRAMES; i++) {
            struct dgram_slot *candidate = &s->dgram[i];
            if (candidate->used && candidate->complete &&
                (int32_t)(candidate->seq - s->dg_next_seq) > 0) {
                LOGW("video datagram gap at seq %u (have %u); requesting keyframe",
                     s->dg_next_seq, candidate->seq);
                need_keyframe = true;
                break;
            }
        }
    }

out:
    /* Any inconsistent/partial state is recovered by the next reliable
     * keyframe; until then datagrams are discarded instead of decoded out of
     * order. */
    if (need_keyframe) {
        dgram_free_all_locked(s);
        s->dg_started = false;
        s->dg_discard = true;
    }
    pthread_mutex_unlock(&s->dgram_lock);
    /* Do not turn a lost datagram into an encoder restart.  The bridge emits a
     * natural IDR every 30 frames; wait for that anchor instead.  (KEYFRAME_REQ
     * is reserved for reliable-stream/decoder failures, where a restart is the
     * only recovery.) */
    (void)need_keyframe;
}

/* Reset the datagram state from the reliable keyframe: it is the new anchor.
 * Frames received ahead of the keyframe are kept only when they are newer than
 * it, then delivered in order.  Returns false when the stream cannot be
 * anchored without another keyframe. */
static bool dgram_anchor_keyframe_locked(struct remote_state *s, uint64_t seq)
{
    const uint32_t key_seq = (uint32_t)seq;
    for (int i = 0; i < DGRAM_MAX_FRAMES; i++) {
        struct dgram_slot *slot = &s->dgram[i];
        if (!slot->used) continue;
        if ((int32_t)(slot->seq - key_seq) <= 0)
            dgram_slot_free(s, slot);
    }
    s->dg_started = true;
    s->dg_discard = false;
    s->dg_next_seq = key_seq + 1u;
    if ((uint64_t)s->dg_next_seq < seq) { /* 32-bit wrap: restart from scratch */
        dgram_free_all_locked(s);
        s->dg_started = false;
        s->dg_discard = true;
        return false;
    }
    if (!dgram_drain_locked(s)) {
        dgram_free_all_locked(s);
        s->dg_started = false;
        s->dg_discard = true;
        return false;
    }
    for (int i = 0; i < DGRAM_MAX_FRAMES; i++) {
        struct dgram_slot *slot = &s->dgram[i];
        if (slot->used && slot->complete &&
            (int32_t)(slot->seq - s->dg_next_seq) > 0) {
            dgram_free_all_locked(s);
            s->dg_started = false;
            s->dg_discard = true;
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Reliable stream reassembly + message dispatch.                      */
/* ------------------------------------------------------------------ */

static void rx_buffer_reset(struct rx_buffer *rx)
{
    free(rx->data);
    rx->data = NULL;
    rx->len = 0;
    rx->cap = 0;
}

static bool rx_buffer_append(struct rx_buffer *rx, const uint8_t *data, size_t len,
                             size_t max)
{
    if (len == 0)
        return true;
    if (len > max || rx->len > max - len)
        return false;
    size_t need = rx->len + len;
    if (need > rx->cap) {
        size_t cap = rx->cap ? rx->cap : 4096;
        while (cap < need) {
            if (cap > max / 2) {
                cap = max;
                break;
            }
            cap *= 2;
        }
        if (cap < need)
            return false;
        uint8_t *grown = (uint8_t *)realloc(rx->data, cap);
        if (!grown)
            return false;
        rx->data = grown;
        rx->cap = cap;
    }
    memcpy(rx->data + rx->len, data, len);
    rx->len += len;
    return true;
}

static void stream_rx_reset_all(struct remote_state *s)
{
    rx_buffer_reset(&s->ctrl_rx);
    rx_buffer_reset(&s->key_rx);
    rx_buffer_reset(&s->vid_rx);
}

static size_t stream_buffer_max(int kind)
{
    switch (kind) {
    case RSTREAM_VIDEO:
        return MAX_RELIABLE_FRAME + sizeof(struct alr_frame_hdr);
    case RSTREAM_KEYBOARD:
        return MAX_KEYBOARD_MESSAGE;
    case RSTREAM_CONTROL:
    default:
        return MAX_CONTROL_MESSAGE;
    }
}

static size_t stream_max_payload(int kind)
{
    return stream_buffer_max(kind) - sizeof(struct alr_frame_hdr);
}

enum frame_parse_result {
    FRAME_MORE = 0,
    FRAME_READY = 1,
    FRAME_ERROR = -1,
};

static int frame_parse(struct rx_buffer *rx, int kind, struct alr_frame_hdr *hdr,
                       uint8_t **payload)
{
    if (rx->len < sizeof(struct alr_frame_hdr))
        return FRAME_MORE;
    memcpy(hdr, rx->data, sizeof(*hdr));
    if (hdr->magic != ALR_FRAME_MAGIC || hdr->version != ALR_PROTOCOL_VERSION)
        return FRAME_ERROR;
    if (hdr->size > stream_max_payload(kind))
        return FRAME_ERROR;
    if (rx->len < sizeof(*hdr) + (size_t)hdr->size)
        return FRAME_MORE;
    *payload = rx->data + sizeof(*hdr);
    return FRAME_READY;
}

static void rx_buffer_consume(struct rx_buffer *rx, size_t consumed)
{
    if (consumed >= rx->len) {
        rx->len = 0;
        return;
    }
    memmove(rx->data, rx->data + consumed, rx->len - consumed);
    rx->len -= consumed;
}

static void input_set_endpoint(struct remote_state *s, const char *host,
                               uint16_t port)
{
    if (!host || !host[0] || port == 0)
        return;
    pthread_mutex_lock(&s->input_lock);
    if (!atomic_load(&s->running)) {
        pthread_mutex_unlock(&s->input_lock);
        return;
    }
    strncpy(s->udp_host, host, sizeof(s->udp_host) - 1);
    s->udp_host[sizeof(s->udp_host) - 1] = '\0';
    s->udp_port = port;
    s->udp_dirty = true;
    s->udp_ready = false;
    pthread_cond_broadcast(&s->input_cond);
    pthread_mutex_unlock(&s->input_lock);
    LOGI("bridge UDP input endpoint %s:%u", host, (unsigned)port);
}

static void input_clear_endpoint(struct remote_state *s)
{
    pthread_mutex_lock(&s->input_lock);
    s->udp_ready = false;
    s->udp_dirty = false;
    /* Never replay touches from the previous session against the new one. */
    s->input_head = 0;
    s->input_tail = 0;
    s->input_count = 0;
    pthread_mutex_unlock(&s->input_lock);
}

static void input_set_peer_ip(struct remote_state *s, const char *numeric_ip)
{
    pthread_mutex_lock(&s->input_lock);
    if (numeric_ip && numeric_ip[0]) {
        strncpy(s->udp_peer_ip, numeric_ip, sizeof(s->udp_peer_ip) - 1);
        s->udp_peer_ip[sizeof(s->udp_peer_ip) - 1] = '\0';
        s->udp_peer_ip_valid = true;
    } else {
        s->udp_peer_ip[0] = '\0';
        s->udp_peer_ip_valid = false;
    }
    pthread_mutex_unlock(&s->input_lock);
}

/* --- control stream messages ------------------------------------- */

static void control_on_hello_resp(struct remote_state *s,
                                  const struct alr_frame_hdr *h,
                                  const uint8_t *payload)
{
    if (h->size < sizeof(struct alr_hello_resp)) {
        request_disconnect(s, "short HELLO_RESP");
        return;
    }
    struct alr_hello_resp resp;
    memcpy(&resp, payload, sizeof(resp));
    if (resp.codec > ALR_CODEC_HEVC) {
        request_disconnect(s, "invalid codec in HELLO_RESP");
        return;
    }
    LOGI("HELLO_RESP codec=%u %ux%u @%umHz udp=%u fps=%u bitrate=%ukbps flags=0x%x",
         (unsigned)resp.codec, (unsigned)resp.width, (unsigned)resp.height,
         (unsigned)resp.refresh_mhz, (unsigned)resp.udp_port, (unsigned)resp.fps,
         (unsigned)resp.bitrate_kbps, (unsigned)resp.flags);

    pthread_mutex_lock(&s->media_lock);
    s->hello_valid = true;
    s->hello_codec = resp.codec;
    s->hello_width = resp.width;
    s->hello_height = resp.height;
    s->hello_refresh_mhz = resp.refresh_mhz;
    s->hello_flags = resp.flags;
    s->hello_udp_port = resp.udp_port;
    if (resp.flags & ALR_HELLO_FLAG_HDR)
        s->hdr_stream = true;
    pthread_mutex_unlock(&s->media_lock);

    /* The bridge picks the bare-UDP port; touch must wait for it.  Prefer the
     * numeric QUIC peer address so the bridge's source-address pin matches even
     * when the configured host name resolves to several addresses. */
    if (resp.udp_port >= 1 && resp.udp_port <= 65535) {
        char host[REMOTE_MAX_HOST + 1];
        pthread_mutex_lock(&s->input_lock);
        bool have_peer = s->udp_peer_ip_valid && s->udp_peer_ip[0];
        strncpy(host, have_peer ? s->udp_peer_ip : "", sizeof(host) - 1);
        host[sizeof(host) - 1] = '\0';
        pthread_mutex_unlock(&s->input_lock);
        if (!have_peer || !host[0]) {
            pthread_mutex_lock(&s->cfg_lock);
            strncpy(host, s->host, sizeof(host) - 1);
            host[sizeof(host) - 1] = '\0';
            pthread_mutex_unlock(&s->cfg_lock);
        }
        input_set_endpoint(s, host, (uint16_t)resp.udp_port);
    } else {
        LOGW("HELLO_RESP carried invalid udp_port %u", (unsigned)resp.udp_port);
    }

    /* Register the clipboard listener and push the initial local clipboard. */
    event_post(s, REV_CLIP_SYNC, 0, 0, NULL, 0);
    request_keyframe(s, true);
}

static void control_on_message(struct remote_state *s,
                               const struct alr_frame_hdr *h, const uint8_t *payload)
{
    switch (h->type) {
    case ALR_MSG_HELLO_RESP:
        control_on_hello_resp(s, h, payload);
        break;
    case ALR_MSG_CONSUMER_VAR: {
        if (h->size < sizeof(struct alr_consumer_var))
            break;
        struct alr_consumer_var var;
        memcpy(&var, payload, sizeof(var));
        if (var.var == 1) /* consumer var 1: pointer capture */
            event_post(s, REV_CONSUMER_VAR, (int)var.var, (int)var.value, NULL, 0);
        break;
    }
    case ALR_MSG_STATUS:
        if (h->size >= sizeof(struct alr_status)) {
            struct alr_status st;
            memcpy(&st, payload, sizeof(st));
            LOGI("STATUS %ux%u codec=%u hdr=%u fps=%u bitrate=%ukbps "
                 "frames=%u dropped=%u clients=%u uptime=%llums",
                 (unsigned)st.width, (unsigned)st.height, (unsigned)st.codec,
                 (unsigned)st.hdr, (unsigned)st.fps, (unsigned)st.bitrate_kbps,
                 (unsigned)st.frames_sent, (unsigned)st.frames_dropped,
                 (unsigned)st.clients, (unsigned long long)st.uptime_ms);
        }
        break;
    case ALR_MSG_DISCONNECT:
        request_disconnect(s, "bridge sent DISCONNECT");
        break;
    case ALR_MSG_PING:
        control_send(s, ALR_MSG_PONG, NULL, 0);
        break;
    case ALR_MSG_PONG:
        break;
    default:
        LOGW("unhandled control message type %u", (unsigned)h->type);
        break;
    }
}

static void keyboard_on_message(struct remote_state *s,
                                const struct alr_frame_hdr *h, const uint8_t *payload)
{
    if (h->type != ALR_MSG_CLIPBOARD_DATA)
        return;
    if (h->size == 0 || h->size > MAX_CLIPBOARD_TEXT)
        return;
    event_post(s, REV_CLIPBOARD_TEXT, 0, 0, payload, h->size);
}

static void video_on_config(struct remote_state *s, const struct alr_frame_hdr *h,
                            const uint8_t *payload)
{
    if (h->size < sizeof(struct alr_video_config)) {
        request_disconnect(s, "short VIDEO_CONFIG");
        return;
    }
    struct alr_video_config cfg;
    memcpy(&cfg, payload, sizeof(cfg));
    if (cfg.codec > ALR_CODEC_HEVC ||
        cfg.width == 0 || cfg.width > 16384 ||
        cfg.height == 0 || cfg.height > 16384 ||
        cfg.extradata_size > MAX_VIDEO_EXTRADATA ||
        cfg.extradata_size > h->size - sizeof(cfg)) {
        request_disconnect(s, "invalid VIDEO_CONFIG");
        return;
    }

    pthread_mutex_lock(&s->media_lock);
    s->video_codec = cfg.codec;
    s->video_w = (int)cfg.width;
    s->video_h = (int)cfg.height;
    free(s->video_extradata);
    s->video_extradata = NULL;
    s->video_extradata_size = 0;
    if (cfg.extradata_size) {
        s->video_extradata = (uint8_t *)malloc(cfg.extradata_size);
        if (s->video_extradata) {
            memcpy(s->video_extradata, payload + sizeof(cfg), cfg.extradata_size);
            s->video_extradata_size = cfg.extradata_size;
        }
    }
    s->hdr_stream = (cfg.flags & ALR_VIDEO_FLAG_HDR) != 0;
    s->video_config_valid = true;
    pthread_mutex_unlock(&s->media_lock);

    LOGI("VIDEO_CONFIG codec=%u %ux%u extradata=%u flags=0x%x",
         (unsigned)cfg.codec, (unsigned)cfg.width, (unsigned)cfg.height,
         (unsigned)cfg.extradata_size, (unsigned)cfg.flags);
    decode_enqueue_config(s);
}

static void video_on_hdr_metadata(struct remote_state *s,
                                  const struct alr_frame_hdr *h,
                                  const uint8_t *payload)
{
    if (h->size < sizeof(struct alr_hdr_metadata)) {
        request_disconnect(s, "short HDR_METADATA");
        return;
    }
    struct alr_hdr_metadata meta;
    memcpy(&meta, payload, sizeof(meta));
    pthread_mutex_lock(&s->media_lock);
    s->hdr_meta = meta;
    s->hdr_meta_valid = true;
    s->hdr_stream = true;
    pthread_mutex_unlock(&s->media_lock);
    /* Apply the transfer function (PQ vs HLG) to the output surface as soon as
     * it is known; the bridge currently always sends PQ. */
    set_surface_dataspace(s);
    LOGI("HDR_METADATA primaries=%u transfer=%u matrix=%u range=%u "
         "max_cll=%u max_fall=%u",
         (unsigned)meta.primaries, (unsigned)meta.transfer, (unsigned)meta.matrix,
         (unsigned)meta.full_range, (unsigned)meta.max_cll,
         (unsigned)meta.max_fall);
}

static void video_on_message(struct remote_state *s,
                             const struct alr_frame_hdr *h, const uint8_t *payload)
{
    if (!atomic_load(&s->session_ready))
        return;

    switch (h->type) {
    case ALR_MSG_VIDEO_CONFIG:
        video_on_config(s, h, payload);
        break;
    case ALR_MSG_HDR_METADATA:
        video_on_hdr_metadata(s, h, payload);
        break;
    case ALR_MSG_VIDEO_FRAME: {
        if (h->size == 0 || h->size > MAX_RELIABLE_FRAME)
            break;
        bool key = (h->flags & ALR_VIDEO_FLAG_KEYFRAME) != 0;
        bool queued;
        if (key) {
            /* The reliable keyframe is the datagram ordering anchor.  Holding
             * dgram_lock here keeps the keyframe ahead of any concurrently
             * arriving datagram in the decode queue. */
            pthread_mutex_lock(&s->dgram_lock);
            /* Queue the keyframe before the buffered deltas so MediaCodec sees
             * the IDR first. */
            queued = decode_enqueue_frame(s, payload, h->size, h->pts_us, h->seq,
                                          true);
            if (queued)
                queued = dgram_anchor_keyframe_locked(s, h->seq);
            if (!queued) {
                dgram_free_all_locked(s);
                s->dg_started = false;
                s->dg_discard = true;
            }
            pthread_mutex_unlock(&s->dgram_lock);
        } else {
            queued = decode_enqueue_frame(s, payload, h->size, h->pts_us, h->seq,
                                          false);
        }
        if (!queued)
            request_keyframe(s, true);
        break;
    }
    default:
        LOGW("unhandled reliable video message type %u", (unsigned)h->type);
        break;
    }
}

static void stream_dispatch(struct remote_state *s, int kind,
                            const struct alr_frame_hdr *h, const uint8_t *payload)
{
    switch (kind) {
    case RSTREAM_CONTROL:
        control_on_message(s, h, payload);
        break;
    case RSTREAM_KEYBOARD:
        keyboard_on_message(s, h, payload);
        break;
    case RSTREAM_VIDEO:
        video_on_message(s, h, payload);
        break;
    default:
        break;
    }
}

static struct rx_buffer *stream_rx_buffer(struct remote_state *s, int kind)
{
    switch (kind) {
    case RSTREAM_CONTROL:
        return &s->ctrl_rx;
    case RSTREAM_KEYBOARD:
        return &s->key_rx;
    case RSTREAM_VIDEO:
        return &s->vid_rx;
    default:
        return NULL;
    }
}

static void stream_append(struct remote_state *s, int kind, const uint8_t *data,
                          size_t len)
{
    struct rx_buffer *rx = stream_rx_buffer(s, kind);
    if (!rx)
        return;
    size_t max = stream_buffer_max(kind);
    if (!rx_buffer_append(rx, data, len, max)) {
        LOGE("stream %d reassembly exceeded %zu bytes", kind, max);
        request_disconnect(s, "stream reassembly overflow");
        rx_buffer_reset(rx);
        return;
    }

    for (;;) {
        struct alr_frame_hdr h;
        uint8_t *payload = NULL;
        int result = frame_parse(rx, kind, &h, &payload);
        if (result == FRAME_MORE)
            return;
        if (result == FRAME_ERROR) {
            LOGE("stream %d protocol framing error", kind);
            request_disconnect(s, "stream framing error");
            rx_buffer_reset(rx);
            return;
        }
        stream_dispatch(s, kind, &h, payload);
        rx_buffer_consume(rx, sizeof(h) + (size_t)h.size);
    }
}

/* ------------------------------------------------------------------ */
/* MediaCodec decoder (decode thread only).                            */
/* ------------------------------------------------------------------ */

#define RENDER_QUEUE_CAP 4
#define RENDER_JITTER_US 25000
#define RENDER_LATE_DROP_US 200000

struct render_item {
    size_t idx;
    int64_t pts_us;
};

struct decoder {
    struct remote_state *s;
    AMediaCodec *codec;
    bool started;
    uint32_t codec_id;
    int width;
    int height;
    uint64_t csd_hash;
    bool await_key;
    bool have_pts;
    int64_t next_pts;
    uint8_t *pending_extradata;
    size_t pending_extradata_size;

    /* Output buffers are handed to a dedicated render/pacing thread instead of
     * being released inline by the decode thread.  The render thread releases
     * them in PTS order at a small, adaptive delay, smoothing network jitter. */
    pthread_mutex_t render_lock;
    pthread_cond_t render_cond;
    pthread_t render_thread;
    bool render_thread_started;
    bool render_stop;
    struct render_item render_q[RENDER_QUEUE_CAP];
    int render_head;
    int render_tail;
    int render_count;
    bool render_anchor_valid;
    bool render_failed;
    int64_t render_anchor_wall_us;
    int64_t render_anchor_pts_us;
    uint64_t render_frames;
    uint64_t render_dropped;
};

static uint64_t hash_bytes(const uint8_t *data, size_t len)
{
    uint64_t h = 1469598103934665603ULL; /* FNV-1a 64 */
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void decoder_clear_pending(struct decoder *d)
{
    free(d->pending_extradata);
    d->pending_extradata = NULL;
    d->pending_extradata_size = 0;
}

static void decoder_render_stop(struct decoder *d);

static void render_release_items(struct decoder *d, struct render_item *items,
                                 int count, bool render)
{
    if (!d->codec)
        return;
    for (int i = 0; i < count; i++) {
        if (AMediaCodec_releaseOutputBuffer(d->codec, items[i].idx, render) !=
            AMEDIA_OK) {
            LOGW("render: releaseOutputBuffer(%zu) failed", items[i].idx);
        }
    }
}

static void *render_thread_func(void *arg)
{
    struct decoder *d = (struct decoder *)arg;
    pthread_setname_np(pthread_self(), "alr-render");

    for (;;) {
        pthread_mutex_lock(&d->render_lock);
        while (!d->render_stop && d->render_count == 0)
            pthread_cond_wait(&d->render_cond, &d->render_lock);
        if (d->render_stop)
            break;

        struct render_item item = d->render_q[d->render_head];
        const int64_t now = (int64_t)mono_us();
        if ((!d->render_anchor_valid) ||
            llabs(item.pts_us - d->render_anchor_pts_us) > 2000000) {
            d->render_anchor_valid = true;
            d->render_anchor_wall_us = now + RENDER_JITTER_US;
            d->render_anchor_pts_us = item.pts_us;
        }
        int64_t target = d->render_anchor_wall_us +
                         (item.pts_us - d->render_anchor_pts_us);
        if (target > now + 200000)
            target = now + 200000;
        if (target > now) {
            struct timespec ts;
            int64_t wait_us = target - now;
            if (wait_us > 50000) wait_us = 50000;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int64_t deadline_us = (int64_t)ts.tv_sec * 1000000 +
                                  ts.tv_nsec / 1000 + wait_us;
            ts.tv_sec = deadline_us / 1000000;
            ts.tv_nsec = (deadline_us % 1000000) * 1000;
            pthread_cond_timedwait(&d->render_cond, &d->render_lock, &ts);
            pthread_mutex_unlock(&d->render_lock);
            continue;
        }

        d->render_head = (d->render_head + 1) % RENDER_QUEUE_CAP;
        d->render_count--;
        pthread_cond_broadcast(&d->render_cond);
        pthread_mutex_unlock(&d->render_lock);

        if (AMediaCodec_releaseOutputBuffer(d->codec, item.idx, true) !=
            AMEDIA_OK) {
            LOGE("render: releaseOutputBuffer(render) failed");
            pthread_mutex_lock(&d->render_lock);
            d->render_failed = true;
            pthread_cond_broadcast(&d->render_cond);
            pthread_mutex_unlock(&d->render_lock);
            return NULL;
        }
        d->render_frames++;
    }
    pthread_mutex_unlock(&d->render_lock);
    return NULL;
}

static bool decoder_render_start(struct decoder *d)
{
    pthread_mutex_lock(&d->render_lock);
    d->render_stop = false;
    d->render_failed = false;
    d->render_head = 0;
    d->render_tail = 0;
    d->render_count = 0;
    d->render_anchor_valid = false;
    pthread_mutex_unlock(&d->render_lock);
    if (pthread_create(&d->render_thread, NULL, render_thread_func, d) != 0) {
        LOGE("render: failed to create thread");
        return false;
    }
    d->render_thread_started = true;
    return true;
}

static void decoder_render_stop(struct decoder *d)
{
    if (!d->render_thread_started)
        return;
    pthread_mutex_lock(&d->render_lock);
    d->render_stop = true;
    pthread_cond_broadcast(&d->render_cond);
    pthread_mutex_unlock(&d->render_lock);
    pthread_join(d->render_thread, NULL);
    d->render_thread_started = false;

    struct render_item leftovers[RENDER_QUEUE_CAP];
    int count = 0;
    pthread_mutex_lock(&d->render_lock);
    while (d->render_count > 0) {
        leftovers[count++] = d->render_q[d->render_head];
        d->render_head = (d->render_head + 1) % RENDER_QUEUE_CAP;
        d->render_count--;
    }
    pthread_mutex_unlock(&d->render_lock);
    render_release_items(d, leftovers, count, false);
}

static bool decoder_render_enqueue(struct decoder *d, size_t idx, int64_t pts_us)
{
    if (!d->render_thread_started)
        return false;
    pthread_mutex_lock(&d->render_lock);
    while (d->render_count == RENDER_QUEUE_CAP && !d->render_stop &&
           !d->render_failed)
        pthread_cond_wait(&d->render_cond, &d->render_lock);
    if (d->render_stop || d->render_failed) {
        pthread_mutex_unlock(&d->render_lock);
        return false;
    }
    d->render_q[d->render_tail].idx = idx;
    d->render_q[d->render_tail].pts_us = pts_us;
    d->render_tail = (d->render_tail + 1) % RENDER_QUEUE_CAP;
    d->render_count++;
    pthread_cond_broadcast(&d->render_cond);
    pthread_mutex_unlock(&d->render_lock);
    return true;
}

static void decoder_teardown(struct decoder *d)
{
    decoder_render_stop(d);
    if (d->codec) {
        if (d->started)
            AMediaCodec_stop(d->codec);
        AMediaCodec_delete(d->codec);
        d->codec = NULL;
        d->started = false;
    }
    decoder_clear_pending(d);
    d->codec_id = 0;
    d->width = 0;
    d->height = 0;
    d->csd_hash = 0;
    d->await_key = true;
    d->have_pts = false;
    d->next_pts = 0;
}

/*
 * Find the next Annex-B start code at or after `pos`.
 * Returns the offset of the start code (including a leading zero of a 4-byte
 * code) or SIZE_MAX when none remains; *sc_len is set to 3 or 4.
 */
static size_t annexb_next_start(const uint8_t *data, size_t len, size_t pos,
                                size_t *sc_len)
{
    if (pos + 3 > len)
        return SIZE_MAX;
    for (size_t i = pos; i + 3 <= len; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            if (i > pos && i > 0 && data[i - 1] == 0) {
                *sc_len = 4;
                return i - 1;
            }
            *sc_len = 3;
            return i;
        }
    }
    return SIZE_MAX;
}

/* Extract the first SPS/PPS NAL units for csd-0/csd-1 (H.264). */
static bool h264_split_csd(const uint8_t *extra, size_t extra_len,
                           const uint8_t **sps, size_t *sps_len,
                           const uint8_t **pps, size_t *pps_len)
{
    *sps = NULL;
    *pps = NULL;
    *sps_len = 0;
    *pps_len = 0;

    size_t pos = 0;
    while (pos < extra_len) {
        size_t sc_len = 0;
        size_t start = annexb_next_start(extra, extra_len, pos, &sc_len);
        if (start == SIZE_MAX)
            break;
        size_t nal_hdr = start + sc_len;
        if (nal_hdr >= extra_len)
            break;
        size_t next_sc_len = 0;
        size_t next = annexb_next_start(extra, extra_len, nal_hdr, &next_sc_len);
        size_t end = (next == SIZE_MAX) ? extra_len : next;
        if (end <= start)
            break;

        uint8_t nal_type = extra[nal_hdr] & 0x1Fu;
        if (nal_type == 7 && !*sps) {
            *sps = extra + start;
            *sps_len = end - start;
        } else if (nal_type == 8 && !*pps) {
            *pps = extra + start;
            *pps_len = end - start;
        }
        pos = end;
    }
    return *sps != NULL && *pps != NULL;
}

static void set_hdr_format(struct remote_state *s, AMediaFormat *format)
{
    struct alr_hdr_metadata meta;
    bool meta_valid;
    pthread_mutex_lock(&s->media_lock);
    meta = s->hdr_meta;
    meta_valid = s->hdr_meta_valid;
    pthread_mutex_unlock(&s->media_lock);

    /* MediaFormat colour keys (android.media.MediaFormat): BT.2020 primaries,
     * ST2084 (PQ) / HLG transfer, limited range by default. */
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_STANDARD, 6 /* BT2020 */);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_TRANSFER,
                          (meta_valid && meta.transfer == 18) ? 7 /* HLG */
                                                             : 6 /* ST2084 */);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_RANGE,
                          (meta_valid && meta.full_range) ? 1 /* full */
                                                          : 2 /* limited */);
}

static void set_surface_dataspace(struct remote_state *s)
{
    ANativeWindow *window = NULL;
    bool hdr = false;
    bool hlg = false;
    pthread_mutex_lock(&s->media_lock);
    window = s->window;
    hdr = s->hdr_stream;
    hlg = s->hdr_meta_valid && s->hdr_meta.transfer == 18;
    pthread_mutex_unlock(&s->media_lock);

    if (!window)
        return;
    /* PQ for HDR10, HLG when the bridge says so.  Reset to the surface default
     * (ADATASPACE_UNKNOWN) for an SDR stream so a bridge-side HDR -> SDR
     * fallback does not leave PQ-converted pixels on screen. */
    int32_t dataspace = 0;
    if (hdr) {
        dataspace = hlg ? 168165376 /* ADATASPACE_BT2020_HLG */
                        : 163971072 /* ADATASPACE_BT2020_PQ */;
    }
    int rc = ANativeWindow_setBuffersDataSpace(window, dataspace);
    if (rc != 0)
        LOGW("ANativeWindow_setBuffersDataSpace(%d) failed: %d", dataspace, rc);
}

static bool decoder_configure(struct decoder *d)
{
    struct remote_state *s = d->s;
    uint32_t codec_id;
    int width;
    int height;
    bool hdr;
    uint8_t *extra = NULL;
    size_t extra_len = 0;
    bool config_valid;

    pthread_mutex_lock(&s->media_lock);
    config_valid = s->video_config_valid;
    codec_id = s->video_codec;
    width = s->video_w;
    height = s->video_h;
    hdr = s->hdr_stream;
    if (s->video_extradata && s->video_extradata_size) {
        extra = (uint8_t *)malloc(s->video_extradata_size);
        if (extra) {
            memcpy(extra, s->video_extradata, s->video_extradata_size);
            extra_len = s->video_extradata_size;
        }
    }
    ANativeWindow *window = s->window;
    pthread_mutex_unlock(&s->media_lock);

    if (!config_valid || width <= 0 || height <= 0 || !window) {
        free(extra);
        return false;
    }

    uint64_t csd_hash = hash_bytes(extra, extra_len);
    if (d->codec && d->codec_id == codec_id && d->width == width &&
        d->height == height && d->csd_hash == csd_hash) {
        /* Same encoder configuration: flush stale access units.  Queued output
         * buffer indices become invalid across flush, so drain/stop the render
         * thread first and start it again afterwards. */
        decoder_render_stop(d);
        AMediaCodec_flush(d->codec);
        if (!decoder_render_start(d)) {
            free(extra);
            return false;
        }
        d->await_key = true;
        d->have_pts = false;
        free(extra);
        return true;
    }

    decoder_teardown(d);

    const char *mime = (codec_id == ALR_CODEC_HEVC) ? "video/hevc" : "video/avc";
    d->codec = AMediaCodec_createDecoderByType(mime);
    if (!d->codec) {
        LOGE("AMediaCodec_createDecoderByType(%s) failed", mime);
        free(extra);
        return false;
    }

    AMediaFormat *format = AMediaFormat_new();
    if (!format) {
        decoder_teardown(d);
        free(extra);
        return false;
    }
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, height);

    bool csd_set = false;
    if (extra && extra_len) {
        if (codec_id == ALR_CODEC_H264) {
            const uint8_t *sps = NULL;
            const uint8_t *pps = NULL;
            size_t sps_len = 0;
            size_t pps_len = 0;
            if (h264_split_csd(extra, extra_len, &sps, &sps_len, &pps, &pps_len)) {
                AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_0, sps, sps_len);
                AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_1, pps, pps_len);
                csd_set = true;
            }
        } else {
            /* HEVC: VPS+SPS+PPS concatenated as a single csd-0 blob. */
            AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_0, extra, extra_len);
            csd_set = true;
        }
    }
    if (hdr)
        set_hdr_format(s, format);

    media_status_t status = AMediaCodec_configure(d->codec, format, window, NULL, 0);
    AMediaFormat_delete(format);
    if (status != AMEDIA_OK) {
        LOGE("AMediaCodec_configure failed: %d", (int)status);
        decoder_teardown(d);
        free(extra);
        return false;
    }
    status = AMediaCodec_start(d->codec);
    if (status != AMEDIA_OK) {
        LOGE("AMediaCodec_start failed: %d", (int)status);
        decoder_teardown(d);
        free(extra);
        return false;
    }
    d->started = true;
    d->codec_id = codec_id;
    d->width = width;
    d->height = height;
    d->csd_hash = csd_hash;
    d->await_key = true;
    d->have_pts = false;
    d->next_pts = 0;

    if (!csd_set && extra && extra_len) {
        /* No parseable CSD: prepend the extradata to the first keyframe and let
         * the decoder parse it. */
        d->pending_extradata = extra;
        d->pending_extradata_size = extra_len;
        extra = NULL;
    }

    if (!decoder_render_start(d)) {
        decoder_teardown(d);
        free(extra);
        return false;
    }

    set_surface_dataspace(s);

    LOGI("decoder configured: %s %dx%d csd=%d hdr=%d extradata=%zu", mime, width,
         height, csd_set ? 1 : 0, hdr ? 1 : 0, d->pending_extradata_size);
    free(extra);
    return true;
}

static int decoder_drain(struct decoder *d, int64_t timeout_us)
{
    if (!d->codec)
        return 0;
    for (int i = 0; i < 32; i++) {
        AMediaCodecBufferInfo info;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(d->codec, &info, timeout_us);
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER)
            return 0;
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
            idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
            continue;
        if (idx < 0)
            return -1;
        if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM)
            LOGI("decoder reported end of stream");
        if (!decoder_render_enqueue(d, (size_t)idx, info.presentationTimeUs)) {
            if (AMediaCodec_releaseOutputBuffer(d->codec, (size_t)idx, false) !=
                AMEDIA_OK)
                return -1;
        }
        timeout_us = 0;
    }
    return 0;
}

enum decode_feed_result {
    DEC_FEED_DROP = 0,
    DEC_FEED_OK = 1,
    DEC_FEED_ERROR = -1,
};

static int decoder_feed(struct decoder *d, const uint8_t *data, size_t len,
                        int64_t pts_us, bool key)
{
    if (!d->codec || !data || len == 0)
        return DEC_FEED_DROP;
    if (d->await_key && !key)
        return DEC_FEED_DROP;

    const uint8_t *feed = data;
    size_t feed_len = len;
    uint8_t *combined = NULL;
    if (key && d->pending_extradata && d->pending_extradata_size) {
        combined = (uint8_t *)malloc(d->pending_extradata_size + len);
        if (!combined)
            return DEC_FEED_ERROR;
        memcpy(combined, d->pending_extradata, d->pending_extradata_size);
        memcpy(combined + d->pending_extradata_size, data, len);
        feed = combined;
        feed_len = d->pending_extradata_size + len;
    }

    ssize_t idx = AMEDIACODEC_INFO_TRY_AGAIN_LATER;
    for (int attempt = 0; attempt < 20; attempt++) {
        idx = AMediaCodec_dequeueInputBuffer(d->codec, 2000);
        if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER)
            break;
    }
    if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        free(combined);
        /* No input buffer is a transient overload, not a fatal decoder error. */
        return DEC_FEED_DROP;
    }
    if (idx < 0) {
        free(combined);
        return DEC_FEED_ERROR;
    }

    size_t buf_size = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(d->codec, (size_t)idx, &buf_size);
    if (!buf || buf_size < feed_len) {
        /* Return the buffer so the codec does not leak it. */
        (void)AMediaCodec_queueInputBuffer(d->codec, (size_t)idx, 0, 0, 0, 0);
        free(combined);
        return DEC_FEED_DROP;
    }

    memcpy(buf, feed, feed_len);
    int64_t use_pts = pts_us;
    if (d->have_pts && use_pts <= d->next_pts)
        use_pts = d->next_pts + 1;
    d->next_pts = use_pts;
    d->have_pts = true;

    media_status_t status = AMediaCodec_queueInputBuffer(
        d->codec, (size_t)idx, 0, feed_len, (uint64_t)use_pts, 0);
    free(combined);
    if (status != AMEDIA_OK)
        return DEC_FEED_ERROR;

    if (key) {
        d->await_key = false;
        decoder_clear_pending(d);
    }
    return DEC_FEED_OK;
}

/* ------------------------------------------------------------------ */
/* MsQuic callbacks.                                                   */
/* ------------------------------------------------------------------ */

static QUIC_STATUS QUIC_API remote_reject_stream_callback(HQUIC stream,
                                                          void *context,
                                                          QUIC_STREAM_EVENT *ev)
{
    struct remote_state *s = (struct remote_state *)context;
    if (ev->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE && s && s->api)
        s->api->StreamClose(stream);
    return QUIC_STATUS_SUCCESS;
}

static QUIC_STATUS QUIC_API remote_stream_callback(HQUIC stream, void *context,
                                                   QUIC_STREAM_EVENT *ev)
{
    struct stream_ref *ref = (struct stream_ref *)context;
    struct remote_state *s = ref ? ref->s : NULL;
    if (!s)
        return QUIC_STATUS_SUCCESS;

    switch (ev->Type) {
    case QUIC_STREAM_EVENT_START_COMPLETE:
        if (QUIC_FAILED(ev->START_COMPLETE.Status)) {
            LOGE("stream start failed: 0x%x", ev->START_COMPLETE.Status);
            request_disconnect(s, "stream start failed");
        }
        break;

    case QUIC_STREAM_EVENT_RECEIVE: {
        if (!ev->RECEIVE.BufferCount || !ev->RECEIVE.Buffers)
            break;
        for (uint32_t i = 0; i < ev->RECEIVE.BufferCount; i++) {
            const QUIC_BUFFER *buf = &ev->RECEIVE.Buffers[i];
            if (buf->Length && buf->Buffer)
                stream_append(s, ref->kind, buf->Buffer, buf->Length);
        }
        break;
    }

    case QUIC_STREAM_EVENT_SEND_COMPLETE:
        /* The send context is the frame buffer allocated in stream_send_frame. */
        free(ev->SEND_COMPLETE.ClientContext);
        break;

    case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
        request_disconnect(s, "peer closed stream");
        break;

    case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        request_disconnect(s, "peer aborted stream");
        break;

    case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
        break;

    case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE:
        if (ref->kind == RSTREAM_VIDEO) {
            bool owned = false;
            pthread_mutex_lock(&s->send_lock);
            if (s->video_stream == stream) {
                s->video_stream = NULL;
                owned = true;
            }
            pthread_mutex_unlock(&s->send_lock);
            if (owned && s->api)
                s->api->StreamClose(stream);
        }
        break;

    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

static void remote_open_streams(struct remote_state *s, HQUIC connection);

static void capture_peer_address(struct remote_state *s, HQUIC connection)
{
    if (!s->api || !connection)
        return;
    QUIC_ADDR address;
    memset(&address, 0, sizeof(address));
    uint32_t length = (uint32_t)sizeof(address);
    QUIC_STATUS status = s->api->GetParam(connection,
                                          QUIC_PARAM_CONN_REMOTE_ADDRESS, &length,
                                          &address);
    if (QUIC_FAILED(status) || length < sizeof(struct sockaddr))
        return;
    if (address.Ip.sa_family != AF_INET ||
        length < sizeof(struct sockaddr_in))
        return; /* the bare-UDP input leg is IPv4 only */
    char ip[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &address.Ipv4.sin_addr, ip, sizeof(ip)))
        return;
    input_set_peer_ip(s, ip);
    LOGI("QUIC peer IPv4 %s (input UDP target)", ip);
}

static void send_hello(struct remote_state *s)
{
    struct alr_hello_req req;
    memset(&req, 0, sizeof(req));

    pthread_mutex_lock(&s->cfg_lock);
    int width = s->cfg_custom_w > 0 ? s->cfg_custom_w : s->cfg_screen_w;
    int height = s->cfg_custom_h > 0 ? s->cfg_custom_h : s->cfg_screen_h;
    uint32_t refresh = s->cfg_refresh_mhz;
    bool hdr = s->cfg_hdr && s->cfg_hdr10;
    if (refresh == 0)
        refresh = REMOTE_DEFAULT_REFRESH_MHZ;
    s->last_hello_refresh_mhz = refresh;
    s->last_hello_ms = mono_ms();
    pthread_mutex_unlock(&s->cfg_lock);

    if (width < 0 || width > 16384)
        width = 0;
    if (height < 0 || height > 16384)
        height = 0;

    req.width = (uint32_t)width;
    req.height = (uint32_t)height;
    req.refresh_mhz = refresh;
    req.flags = hdr ? (ALR_HELLO_FLAG_HDR | ALR_HELLO_FLAG_PREFER_HEVC) : 0;
    strncpy(req.client, "anland-android/1", sizeof(req.client) - 1);

    LOGI("HELLO_REQ %ux%u refresh=%umHz flags=0x%x", (unsigned)req.width,
         (unsigned)req.height, (unsigned)req.refresh_mhz, (unsigned)req.flags);
    control_send(s, ALR_MSG_HELLO_REQ, &req, sizeof(req));
}

static QUIC_STATUS QUIC_API remote_connection_callback(HQUIC connection,
                                                       void *context,
                                                       QUIC_CONNECTION_EVENT *ev)
{
    struct remote_state *s = (struct remote_state *)context;
    if (!s)
        return QUIC_STATUS_SUCCESS;

    switch (ev->Type) {
    case QUIC_CONNECTION_EVENT_CONNECTED:
        LOGI("QUIC connected");
        pthread_mutex_lock(&s->event_lock);
        s->fallback_notified = false;
        pthread_mutex_unlock(&s->event_lock);
        atomic_store(&s->session_ready, true);
        pthread_mutex_lock(&s->quic_lock);
        s->q_connected = true;
        pthread_cond_broadcast(&s->quic_cond);
        pthread_mutex_unlock(&s->quic_lock);
        capture_peer_address(s, connection);
        remote_open_streams(s, connection);
        break;

    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT:
        LOGE("QUIC transport shutdown: 0x%x (code 0x%llx)",
             ev->SHUTDOWN_INITIATED_BY_TRANSPORT.Status,
             (unsigned long long)ev->SHUTDOWN_INITIATED_BY_TRANSPORT.ErrorCode);
        atomic_store(&s->session_ready, false);
        session_on_disconnected(s);
        post_fallback_once(s);
        break;

    case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER:
        LOGI("QUIC peer shutdown (code 0x%llx)",
             (unsigned long long)ev->SHUTDOWN_INITIATED_BY_PEER.ErrorCode);
        atomic_store(&s->session_ready, false);
        session_on_disconnected(s);
        post_fallback_once(s);
        break;

    case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE:
        LOGI("QUIC shutdown complete");
        atomic_store(&s->session_ready, false);
        session_on_disconnected(s);
        post_fallback_once(s);
        pthread_mutex_lock(&s->quic_lock);
        s->q_shutdown_complete = true;
        pthread_cond_broadcast(&s->quic_cond);
        pthread_mutex_unlock(&s->quic_lock);
        break;

    case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
        HQUIC stream = ev->PEER_STREAM_STARTED.Stream;
        if (!stream)
            break;
        if (ev->PEER_STREAM_STARTED.Flags & QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) {
            bool duplicate = false;
            pthread_mutex_lock(&s->send_lock);
            if (s->video_stream && s->video_stream != stream)
                duplicate = true;
            else
                s->video_stream = stream;
            pthread_mutex_unlock(&s->send_lock);

            if (duplicate) {
                s->api->SetCallbackHandler(
                    stream, (void *)(QUIC_STREAM_CALLBACK_HANDLER)remote_reject_stream_callback,
                    s);
                s->api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
                break;
            }
            s->api->SetCallbackHandler(
                stream, (void *)(QUIC_STREAM_CALLBACK_HANDLER)remote_stream_callback,
                &s->vid_ref);
            LOGI("reliable video stream started");
            request_keyframe(s, true);
        } else {
            /* The protocol only defines a server->client unidirectional video
             * stream; reject anything else. */
            s->api->SetCallbackHandler(
                stream, (void *)(QUIC_STREAM_CALLBACK_HANDLER)remote_reject_stream_callback,
                s);
            s->api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
        }
        break;
    }

    case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED:
        if (ev->DATAGRAM_RECEIVED.Buffer && ev->DATAGRAM_RECEIVED.Buffer->Buffer)
            dgram_handle(s, ev->DATAGRAM_RECEIVED.Buffer->Buffer,
                         ev->DATAGRAM_RECEIVED.Buffer->Length);
        break;

    case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED:
        LOGI("QUIC datagram send %s (max %u bytes)",
             ev->DATAGRAM_STATE_CHANGED.SendEnabled ? "enabled" : "disabled",
             (unsigned)ev->DATAGRAM_STATE_CHANGED.MaxSendLength);
        break;

    default:
        break;
    }
    return QUIC_STATUS_SUCCESS;
}

static void remote_open_streams(struct remote_state *s, HQUIC connection)
{
    const QUIC_API_TABLE *api = s->api;
    if (!api)
        return;

    HQUIC control = NULL;
    QUIC_STATUS status = api->StreamOpen(connection, QUIC_STREAM_OPEN_FLAG_NONE,
                                         remote_stream_callback, &s->ctrl_ref,
                                         &control);
    if (QUIC_FAILED(status) || !control) {
        request_disconnect(s, "control stream open failed");
        return;
    }
    status = api->StreamStart(control, QUIC_STREAM_START_FLAG_IMMEDIATE);
    if (QUIC_FAILED(status)) {
        api->StreamClose(control);
        request_disconnect(s, "control stream start failed");
        return;
    }
    pthread_mutex_lock(&s->send_lock);
    s->control_stream = control;
    s->control_seq = 0;
    s->last_keyframe_req_ms = 0;
    pthread_mutex_unlock(&s->send_lock);

    /* HELLO goes out before anything else on the client streams: the bridge
     * classifies a client stream by the first message it carries. */
    send_hello(s);

    HQUIC keyboard = NULL;
    status = api->StreamOpen(connection, QUIC_STREAM_OPEN_FLAG_NONE,
                             remote_stream_callback, &s->key_ref, &keyboard);
    if (QUIC_FAILED(status) || !keyboard) {
        request_disconnect(s, "keyboard stream open failed");
        return;
    }
    status = api->StreamStart(keyboard, QUIC_STREAM_START_FLAG_IMMEDIATE);
    if (QUIC_FAILED(status)) {
        api->StreamClose(keyboard);
        request_disconnect(s, "keyboard stream start failed");
        return;
    }
    pthread_mutex_lock(&s->send_lock);
    s->keyboard_stream = keyboard;
    s->keyboard_seq = 0;
    pthread_mutex_unlock(&s->send_lock);

    bool have_video;
    pthread_mutex_lock(&s->send_lock);
    have_video = s->video_stream != NULL;
    pthread_mutex_unlock(&s->send_lock);
    if (have_video)
        request_keyframe(s, true);
}

/* ------------------------------------------------------------------ */
/* Session teardown helper (runs on MsQuic / quic-thread contexts).    */
/* ------------------------------------------------------------------ */

static void session_on_disconnected(struct remote_state *s)
{
    bool was = atomic_exchange(&s->session_ready, false);
    if (!was)
        return;

    LOGI("session disconnected");
    post_fallback_once(s);
    input_clear_endpoint(s);
    decode_reset_queue(s);

    pthread_mutex_lock(&s->dgram_lock);
    dgram_reset_locked(s);
    pthread_mutex_unlock(&s->dgram_lock);
}

/* ------------------------------------------------------------------ */
/* QUIC client thread.                                                 */
/* ------------------------------------------------------------------ */

static void quic_wait_ms(struct remote_state *s, uint32_t ms)
{
    struct timespec deadline;
    deadline_from_now(&deadline, ms);
    pthread_mutex_lock(&s->quic_lock);
    while (atomic_load(&s->running) && !s->q_shutdown_requested) {
        int rc = pthread_cond_timedwait(&s->quic_cond, &s->quic_lock, &deadline);
        if (rc == ETIMEDOUT)
            break;
    }
    pthread_mutex_unlock(&s->quic_lock);
}

static void quic_wait_shutdown(struct remote_state *s, uint32_t ms)
{
    struct timespec deadline;
    deadline_from_now(&deadline, ms);
    pthread_mutex_lock(&s->quic_lock);
    while (!s->q_shutdown_complete) {
        int rc = pthread_cond_timedwait(&s->quic_cond, &s->quic_lock, &deadline);
        if (rc == ETIMEDOUT)
            break;
    }
    pthread_mutex_unlock(&s->quic_lock);
}

static void quic_cleanup_connection(struct remote_state *s, HQUIC connection,
                                    bool *connected_out)
{
    (void)connected_out;
    const QUIC_API_TABLE *api = s->api;
    if (!api)
        return;

    HQUIC control = NULL;
    HQUIC keyboard = NULL;
    HQUIC video = NULL;
    pthread_mutex_lock(&s->send_lock);
    control = s->control_stream;
    keyboard = s->keyboard_stream;
    video = s->video_stream;
    s->control_stream = NULL;
    s->keyboard_stream = NULL;
    s->video_stream = NULL;
    pthread_mutex_unlock(&s->send_lock);

    if (control)
        api->StreamClose(control);
    if (keyboard)
        api->StreamClose(keyboard);
    if (video)
        api->StreamClose(video);

    stream_rx_reset_all(s);

    if (connection) {
        api->ConnectionClose(connection);
        pthread_mutex_lock(&s->quic_lock);
        if (s->connection == connection)
            s->connection = NULL;
        pthread_mutex_unlock(&s->quic_lock);
    }
}

/*
 * One connect/handshake/session/teardown cycle.  Returns true when the session
 * reached CONNECTED, so the caller can tell "never connected" from "connected
 * and then lost" for backoff purposes.
 */
static bool quic_attempt(struct remote_state *s, HQUIC registration,
                         HQUIC configuration)
{
    const QUIC_API_TABLE *api = s->api;

    pthread_mutex_lock(&s->quic_lock);
    s->q_connected = false;
    s->q_shutdown_complete = false;
    s->q_shutdown_requested = false;
    pthread_mutex_unlock(&s->quic_lock);

    atomic_store(&s->session_ready, false);
    decode_reset_queue(s);
    pthread_mutex_lock(&s->dgram_lock);
    dgram_reset_locked(s);
    pthread_mutex_unlock(&s->dgram_lock);
    stream_rx_reset_all(s);
    input_clear_endpoint(s);
    input_set_peer_ip(s, NULL);

    /* A fresh connection starts with no negotiated video format. */
    pthread_mutex_lock(&s->media_lock);
    s->video_config_valid = false;
    free(s->video_extradata);
    s->video_extradata = NULL;
    s->video_extradata_size = 0;
    s->hdr_meta_valid = false;
    s->hdr_stream = false;
    s->hello_valid = false;
    pthread_mutex_unlock(&s->media_lock);
    atomic_store(&s->display_error_reported, false);

    char host[REMOTE_MAX_HOST + 1];
    uint16_t port;
    pthread_mutex_lock(&s->cfg_lock);
    strncpy(host, s->host, sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';
    port = s->port;
    bool hdr_requested = s->cfg_hdr && s->cfg_hdr10;
    pthread_mutex_unlock(&s->cfg_lock);

    if (host[0] == '\0' || port == 0) {
        LOGE("no remote endpoint configured");
        post_fallback_once(s);
        return false;
    }

    if (hdr_requested) {
        pthread_mutex_lock(&s->media_lock);
        s->hdr_stream = true;
        pthread_mutex_unlock(&s->media_lock);
    }

    HQUIC connection = NULL;
    QUIC_STATUS status = api->ConnectionOpen(registration,
                                             remote_connection_callback, s,
                                             &connection);
    if (QUIC_FAILED(status) || !connection) {
        LOGE("ConnectionOpen failed: 0x%x", status);
        post_fallback_once(s);
        return false;
    }

    pthread_mutex_lock(&s->quic_lock);
    s->connection = connection;
    pthread_mutex_unlock(&s->quic_lock);

    LOGI("connecting to %s:%u", host, (unsigned)port);
    status = api->ConnectionStart(connection, configuration,
                                  QUIC_ADDRESS_FAMILY_UNSPEC, host, port);
    if (QUIC_FAILED(status)) {
        LOGE("ConnectionStart(%s:%u) failed: 0x%x", host, (unsigned)port, status);
        quic_cleanup_connection(s, connection, NULL);
        post_fallback_once(s);
        return false;
    }

    bool connected = false;
    bool initiated = false;
    uint64_t deadline = mono_ms() + CONNECT_ATTEMPT_MS;

    pthread_mutex_lock(&s->quic_lock);
    for (;;) {
        if (!atomic_load(&s->running))
            break;
        if (s->q_shutdown_complete)
            break;
        if (s->q_connected)
            connected = true;
        if (connected && s->q_shutdown_requested && !initiated) {
            initiated = true;
            pthread_mutex_unlock(&s->quic_lock);
            api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
            pthread_mutex_lock(&s->quic_lock);
            continue;
        }
        if (!connected && mono_ms() > deadline) {
            LOGE("QUIC handshake timed out");
            pthread_mutex_unlock(&s->quic_lock);
            api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
            pthread_mutex_lock(&s->quic_lock);
            deadline = UINT64_MAX;
            continue;
        }
        struct timespec ts;
        deadline_from_now(&ts, 200);
        int rc = pthread_cond_timedwait(&s->quic_cond, &s->quic_lock, &ts);
        if (rc == ETIMEDOUT && !connected && mono_ms() > deadline)
            continue;
    }
    pthread_mutex_unlock(&s->quic_lock);

    bool do_shutdown = false;
    bool shutdown_complete = false;
    pthread_mutex_lock(&s->quic_lock);
    shutdown_complete = s->q_shutdown_complete;
    do_shutdown = !atomic_load(&s->running) ||
                  (!shutdown_complete && s->q_connected);
    pthread_mutex_unlock(&s->quic_lock);
    if (do_shutdown)
        api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
    if (!shutdown_complete)
        quic_wait_shutdown(s, 2000);

    atomic_store(&s->session_ready, false);
    quic_cleanup_connection(s, connection, &connected);
    return connected;
}

static void *quic_thread_func(void *arg)
{
    struct remote_state *s = (struct remote_state *)arg;
    pthread_setname_np(pthread_self(), "alr-quic");

    const QUIC_API_TABLE *api = NULL;
    QUIC_STATUS status = MsQuicOpenVersion(QUIC_API_VERSION_2,
                                           (const void **)&api);
    if (QUIC_FAILED(status) || !api) {
        LOGE("MsQuicOpenVersion failed: 0x%x", status);
        post_fallback_once(s);
        return NULL;
    }
    s->api = api;

    /* These two structs have no explicit size argument in their MsQuic API,
     * so pad them beyond the checked-in header definitions: if the prebuilt
     * libmsquic.so was built from a slightly newer MsQuic that appended fields,
     * its internal copy still stays inside our stack storage. */
    struct {
        QUIC_REGISTRATION_CONFIG cfg;
        uint8_t pad[256];
    } regcfg_storage;
    memset(&regcfg_storage, 0, sizeof(regcfg_storage));
    QUIC_REGISTRATION_CONFIG *regcfg = &regcfg_storage.cfg;
    regcfg->AppName = "AnlandRemote";
    regcfg->ExecutionProfile = QUIC_EXECUTION_PROFILE_LOW_LATENCY;

    HQUIC registration = NULL;
    HQUIC configuration = NULL;
    status = api->RegistrationOpen(regcfg, &registration);
    if (QUIC_FAILED(status) || !registration) {
        LOGE("RegistrationOpen failed: 0x%x", status);
        registration = NULL;
        goto done;
    }

    static uint8_t alpn[] = ALR_ALPN;
    QUIC_BUFFER alpn_buf;
    alpn_buf.Length = (uint32_t)(sizeof(ALR_ALPN) - 1);
    alpn_buf.Buffer = alpn;

    QUIC_SETTINGS settings;
    memset(&settings, 0, sizeof(settings));
    settings.IsSet.PeerBidiStreamCount = 1;
    settings.PeerBidiStreamCount = 3;
    settings.IsSet.PeerUnidiStreamCount = 1;
    settings.PeerUnidiStreamCount = 2;
    settings.IsSet.DatagramReceiveEnabled = 1;
    settings.DatagramReceiveEnabled = 1;
    settings.IsSet.IdleTimeoutMs = 1;
    settings.IdleTimeoutMs = 30000;
    settings.IsSet.KeepAliveIntervalMs = 1;
    settings.KeepAliveIntervalMs = 5000;
    settings.IsSet.HandshakeIdleTimeoutMs = 1;
    settings.HandshakeIdleTimeoutMs = 10000;

    status = api->ConfigurationOpen(registration, &alpn_buf, 1, &settings,
                                    (uint32_t)sizeof(settings), NULL,
                                    &configuration);
    if (QUIC_FAILED(status) || !configuration) {
        LOGE("ConfigurationOpen failed: 0x%x", status);
        configuration = NULL;
        goto done;
    }

    struct {
        QUIC_CREDENTIAL_CONFIG cfg;
        uint8_t pad[256];
    } credential_storage;
    memset(&credential_storage, 0, sizeof(credential_storage));
    QUIC_CREDENTIAL_CONFIG *credential = &credential_storage.cfg;
    credential->Type = QUIC_CREDENTIAL_TYPE_NONE;
    credential->Flags = QUIC_CREDENTIAL_FLAG_CLIENT |
                        QUIC_CREDENTIAL_FLAG_NO_CERTIFICATE_VALIDATION;
    status = api->ConfigurationLoadCredential(configuration, credential);
    if (QUIC_FAILED(status)) {
        LOGE("ConfigurationLoadCredential failed: 0x%x", status);
        goto done;
    }

    uint32_t backoff = RECONNECT_MIN_MS;
    while (atomic_load(&s->running)) {
        bool connected = quic_attempt(s, registration, configuration);
        if (!atomic_load(&s->running))
            break;

        uint32_t wait_ms = backoff;
        if (connected) {
            backoff = RECONNECT_MIN_MS;
        } else if (backoff < RECONNECT_MAX_MS) {
            backoff = (backoff * 2 > RECONNECT_MAX_MS) ? RECONNECT_MAX_MS
                                                       : backoff * 2;
        }
        if (wait_ms > 0)
            quic_wait_ms(s, wait_ms);
    }

done:
    if (configuration)
        api->ConfigurationClose(configuration);
    if (registration)
        api->RegistrationClose(registration);
    MsQuicClose(api);
    s->api = NULL;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Input (bare UDP) thread.                                            */
/* ------------------------------------------------------------------ */

static int input_resolve_endpoint(struct remote_state *s, const char *host,
                                  uint16_t port, int *fd_out,
                                  struct sockaddr_in *addr_out)
{
    (void)s;
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET; /* the input protocol is IPv4-only by design */
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%u", (unsigned)port);

    struct addrinfo *result = NULL;
    int gai = getaddrinfo(host, portstr, &hints, &result);
    if (gai != 0 || !result) {
        LOGE("input: getaddrinfo(%s:%u) failed: %s", host, (unsigned)port,
             gai_strerror(gai));
        if (result)
            freeaddrinfo(result);
        return -1;
    }

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOGE("input: socket failed: %s", strerror(errno));
        freeaddrinfo(result);
        return -1;
    }

    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0) {
        LOGE("input: bind failed: %s", strerror(errno));
        close(fd);
        freeaddrinfo(result);
        return -1;
    }

    memcpy(addr_out, result->ai_addr, sizeof(*addr_out));
    freeaddrinfo(result);
    *fd_out = fd;
    return 0;
}

static void *input_thread_func(void *arg)
{
    struct remote_state *s = (struct remote_state *)arg;
    pthread_setname_np(pthread_self(), "alr-input");

    int fd = -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    bool have_addr = false;

    pthread_mutex_lock(&s->input_lock);
    for (;;) {
        while (atomic_load(&s->running) && !s->udp_dirty && s->input_count == 0)
            pthread_cond_wait(&s->input_cond, &s->input_lock);
        if (!atomic_load(&s->running))
            break;

        if (s->udp_dirty) {
            char host[REMOTE_MAX_HOST + 1];
            uint16_t port = s->udp_port;
            strncpy(host, s->udp_host, sizeof(host) - 1);
            host[sizeof(host) - 1] = '\0';
            s->udp_dirty = false;
            s->udp_ready = false;
            int old_fd = s->udp_fd;
            s->udp_fd = -1;
            pthread_mutex_unlock(&s->input_lock);

            if (old_fd >= 0)
                close(old_fd);
            fd = -1;
            have_addr = false;
            if (host[0] && port) {
                struct sockaddr_in resolved;
                int new_fd = -1;
                if (input_resolve_endpoint(s, host, port, &new_fd, &resolved) == 0) {
                    fd = new_fd;
                    addr = resolved;
                    have_addr = true;
                }
            }

            pthread_mutex_lock(&s->input_lock);
            if (atomic_load(&s->running) && have_addr) {
                s->udp_fd = fd;
                s->udp_addr = addr;
                s->udp_ready = true;
            } else {
                if (fd >= 0) {
                    close(fd);
                    fd = -1;
                }
                have_addr = false;
            }
            continue;
        }

        if (s->input_count == 0)
            continue;

        struct input_batch batch = s->input_q[s->input_head];
        s->input_head = (s->input_head + 1) % INPUT_QUEUE_CAP;
        s->input_count--;
        uint32_t seq = s->input_seq++;
        bool ready = s->udp_ready && s->udp_fd >= 0;
        int send_fd = s->udp_fd;
        struct sockaddr_in target = s->udp_addr;
        pthread_mutex_unlock(&s->input_lock);

        if (ready && send_fd >= 0 && batch.count > 0) {
            uint8_t packet[sizeof(struct alr_input_packet) +
                           ALR_INPUT_MAX_EVENTS * sizeof(struct alr_input_event)];
            struct alr_input_packet hdr;
            memset(&hdr, 0, sizeof(hdr));
            hdr.magic = ALR_INPUT_MAGIC;
            hdr.version = (uint16_t)ALR_PROTOCOL_VERSION;
            hdr.flags = 0;
            hdr.seq = seq;
            hdr.count = batch.count;
            memcpy(packet, &hdr, sizeof(hdr));
            memcpy(packet + sizeof(hdr), batch.events,
                   (size_t)batch.count * sizeof(struct alr_input_event));
            size_t total = sizeof(hdr) +
                           (size_t)batch.count * sizeof(struct alr_input_event);
            ssize_t sent = sendto(send_fd, packet, total, 0,
                                  (struct sockaddr *)&target, sizeof(target));
            if (sent < 0)
                LOGW("input: sendto failed: %s", strerror(errno));
        }
        pthread_mutex_lock(&s->input_lock);
    }

    /* Drop any queued batches. */
    s->input_head = 0;
    s->input_tail = 0;
    s->input_count = 0;
    s->udp_ready = false;
    if (s->udp_fd >= 0) {
        close(s->udp_fd);
        s->udp_fd = -1;
    } else if (fd >= 0) {
        close(fd);
        fd = -1;
    }
    pthread_mutex_unlock(&s->input_lock);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Decode thread.                                                      */
/* ------------------------------------------------------------------ */

static void *decode_thread_func(void *arg)
{
    struct remote_state *s = (struct remote_state *)arg;
    pthread_setname_np(pthread_self(), "alr-decode");

    struct decoder dec;
    memset(&dec, 0, sizeof(dec));
    dec.s = s;
    dec.await_key = true;
    pthread_mutex_init(&dec.render_lock, NULL);
    pthread_cond_init(&dec.render_cond, NULL);

    for (;;) {
        struct dec_item *item = NULL;
        bool flush = false;

        pthread_mutex_lock(&s->decode_lock);
        if (atomic_load(&s->running) && !s->dec_head) {
            struct timespec ts;
            deadline_from_now(&ts, 10);
            (void)pthread_cond_timedwait(&s->decode_cond, &s->decode_lock, &ts);
        }
        if (!atomic_load(&s->running)) {
            free_dec_queue_locked(s);
            pthread_mutex_unlock(&s->decode_lock);
            break;
        }
        flush = s->dec_need_flush;
        s->dec_need_flush = false;
        item = s->dec_head;
        if (item) {
            s->dec_head = item->next;
            if (!s->dec_head)
                s->dec_tail = NULL;
            s->dec_bytes -= item->len;
            s->dec_count--;
            item->next = NULL;
        }
        pthread_mutex_unlock(&s->decode_lock);

        if (flush && dec.codec) {
            AMediaCodec_flush(dec.codec);
            dec.await_key = true;
            dec.have_pts = false;
        }

        if (item) {
            if (item->type == DEC_ITEM_CONFIG) {
                if (!decoder_configure(&dec))
                    post_display_error_once(s, 2);
            } else {
                if (!dec.codec && !decoder_configure(&dec)) {
                    post_display_error_once(s, 2);
                    dec_item_free(item);
                    item = NULL;
                }
                if (item) {
                    int result = decoder_feed(&dec, item->data, item->len,
                                              item->pts_us, item->key);
                    if (result == DEC_FEED_ERROR) {
                        LOGE("decoder feed failed; resetting codec");
                        post_display_error_once(s, 2);
                        decoder_teardown(&dec);
                        /* Reinitialise once the next keyframe arrives. */
                        request_keyframe(s, true);
                    } else if (result == DEC_FEED_DROP && item->key) {
                        /* Could not feed the keyframe now: ask for another. */
                        request_keyframe(s, false);
                    }
                }
            }
            dec_item_free(item);
            item = NULL;
        }

        if (decoder_drain(&dec, item ? 0 : 5000) < 0) {
            LOGE("decoder output drain failed; resetting codec");
            post_display_error_once(s, 2);
            decoder_teardown(&dec);
            request_keyframe(s, true);
        }
    }

    decoder_teardown(&dec);
    pthread_mutex_destroy(&dec.render_lock);
    pthread_cond_destroy(&dec.render_cond);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Event / clipboard-receive (JNI) thread.                             */
/*                                                                     */
/* All Java callbacks are funnelled here: CLIPBOARD_DATA received on   */
/* the QUIC keyboard stream, onFallback, onDisplayError and            */
/* nativeSetConsumerVar.  MsQuic worker threads only enqueue events,   */
/* so JNI never runs on an MsQuic thread and no callback can happen    */
/* after nativeStop() has joined this thread.                          */
/* ------------------------------------------------------------------ */

static void *event_thread_func(void *arg)
{
    struct remote_state *s = (struct remote_state *)arg;
    pthread_setname_np(pthread_self(), "alr-events");

    if (!g_jvm) {
        LOGE("event thread: no JavaVM");
        return NULL;
    }
    JNIEnv *env = NULL;
    if ((*g_jvm)->AttachCurrentThread(g_jvm, (JNIEnv **)&env, NULL) != JNI_OK ||
        !env) {
        LOGE("event thread: AttachCurrentThread failed");
        return NULL;
    }

    for (;;) {
        struct remote_event ev;
        memset(&ev, 0, sizeof(ev));

        pthread_mutex_lock(&s->event_lock);
        while (atomic_load(&s->running) && s->ev_count == 0)
            pthread_cond_wait(&s->event_cond, &s->event_lock);
        if (!atomic_load(&s->running)) {
            free_event_queue_locked(s);
            pthread_mutex_unlock(&s->event_lock);
            break;
        }
        int idx = s->ev_head;
        ev = s->events[idx];
        memset(&s->events[idx], 0, sizeof(s->events[idx]));
        s->ev_head = (idx + 1) % EVENT_QUEUE_CAP;
        s->ev_count--;
        s->ev_bytes -= ev.text_len;
        pthread_mutex_unlock(&s->event_lock);

        dispatch_event(s, env, &ev);
        free(ev.text);
    }

    (*g_jvm)->DetachCurrentThread(g_jvm);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Start / stop.                                                       */
/* ------------------------------------------------------------------ */

static void free_input_queue_locked(struct remote_state *s)
{
    s->input_head = 0;
    s->input_tail = 0;
    s->input_count = 0;
}

static void free_media_state(struct remote_state *s)
{
    pthread_mutex_lock(&s->media_lock);
    free(s->video_extradata);
    s->video_extradata = NULL;
    s->video_extradata_size = 0;
    s->video_config_valid = false;
    s->hdr_meta_valid = false;
    s->hello_valid = false;
    pthread_mutex_unlock(&s->media_lock);
}

/* ------------------------------------------------------------------ */
/* Keyboard/text TCP transport.                                        */
/*                                                                     */
/* Keyboard events are fire-and-forget lines on a persistent TCP       */
/* connection to the bridge's ALR1 port:                               */
/*   KB <action> <evdev-keycode>\n                                     */
/*   TX <utf8-bytes-as-hex>\n                                          */
/* The bridge answers nothing on this connection.  A dedicated thread  */
/* owns the socket and reconnects with a small bounded queue.          */
/* ------------------------------------------------------------------ */

static void tcp_close_locked(struct remote_state *s)
{
    if (s->tcp_fd >= 0) {
        close(s->tcp_fd);
        s->tcp_fd = -1;
    }
}

static void tcp_queue_line(struct remote_state *s, const char *line, size_t len)
{
    if (!line || len == 0 || len >= TCP_LINE_MAX)
        return;
    pthread_mutex_lock(&s->tcp_lock);
    if (s->tcp_count == TCP_QUEUE_CAP) {
        s->tcp_head = (s->tcp_head + 1) % TCP_QUEUE_CAP;
        s->tcp_count--;
    }
    char *dst = s->tcp_q[s->tcp_tail];
    memcpy(dst, line, len);
    dst[len] = '\0';
    s->tcp_tail = (s->tcp_tail + 1) % TCP_QUEUE_CAP;
    s->tcp_count++;
    pthread_mutex_unlock(&s->tcp_lock);
}

static int tcp_connect_endpoint(const char *host, uint16_t port)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char port_text[8];
    snprintf(port_text, sizeof(port_text), "%u", (unsigned)port);
    struct addrinfo *result = NULL;
    if (getaddrinfo(host, port_text, &hints, &result) != 0 || !result)
        return -1;

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        freeaddrinfo(result);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int rc = connect(fd, result->ai_addr, result->ai_addrlen);
    if (rc != 0 && errno != EINPROGRESS) {
        freeaddrinfo(result);
        close(fd);
        return -1;
    }
    if (rc != 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        if (poll(&pfd, 1, 1500) <= 0) {
            freeaddrinfo(result);
            close(fd);
            return -1;
        }
        int so_error = 0;
        socklen_t len = sizeof(so_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) != 0 ||
            so_error != 0) {
            freeaddrinfo(result);
            close(fd);
            return -1;
        }
    }
    freeaddrinfo(result);
    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

static bool tcp_send_all(int fd, const char *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static void *tcp_thread_func(void *arg)
{
    struct remote_state *s = (struct remote_state *)arg;
    pthread_setname_np(pthread_self(), "alr-kbd-tcp");
    char host[REMOTE_MAX_HOST + 1];
    char line[TCP_LINE_MAX];
    uint16_t port = 0;

    while (atomic_load(&s->running)) {
        if (s->tcp_fd < 0) {
            pthread_mutex_lock(&s->cfg_lock);
            strncpy(host, s->host, sizeof(host) - 1);
            host[sizeof(host) - 1] = '\0';
            port = s->port;
            pthread_mutex_unlock(&s->cfg_lock);
            if (host[0] == '\0' || port == 0) {
                usleep(200 * 1000);
                continue;
            }
            int fd = tcp_connect_endpoint(host, (uint16_t)port);
            if (fd < 0) {
                usleep(400 * 1000);
                continue;
            }
            s->tcp_fd = fd;
            LOGI("keyboard TCP connected to %s:%u", host, (unsigned)port);
        }

        bool sent_line = false;
        pthread_mutex_lock(&s->tcp_lock);
        if (s->tcp_count > 0) {
            memcpy(line, s->tcp_q[s->tcp_head], TCP_LINE_MAX);
            s->tcp_head = (s->tcp_head + 1) % TCP_QUEUE_CAP;
            s->tcp_count--;
            sent_line = true;
        }
        pthread_mutex_unlock(&s->tcp_lock);

        if (sent_line) {
            if (!tcp_send_all(s->tcp_fd, line, strlen(line))) {
                LOGE("keyboard TCP send failed; reconnecting");
                close(s->tcp_fd);
                s->tcp_fd = -1;
                usleep(200 * 1000);
            }
            continue;
        }

        struct pollfd pfd = { .fd = s->tcp_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 20);
        if (pr < 0 && errno != EINTR) {
            close(s->tcp_fd);
            s->tcp_fd = -1;
            continue;
        }
        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(s->tcp_fd);
            s->tcp_fd = -1;
            continue;
        }
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char discard[256];
            while (recv(s->tcp_fd, discard, sizeof(discard), MSG_DONTWAIT) > 0) {}
        }
    }
    if (s->tcp_fd >= 0) {
        close(s->tcp_fd);
        s->tcp_fd = -1;
    }
    return NULL;
}

static void tcp_key_send(struct remote_state *s, int action, int keycode)
{
    char line[64];
    int len = snprintf(line, sizeof(line), "KB %d %d\n", action, keycode);
    if (len > 0)
        tcp_queue_line(s, line, (size_t)len);
}

static void tcp_text_send(struct remote_state *s, const uint8_t *data, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    const size_t chunk = 200; /* 400 hex chars + prefix fits one line */
    for (size_t offset = 0; offset < len; offset += chunk) {
        size_t part = len - offset;
        if (part > chunk) part = chunk;
        char line[TCP_LINE_MAX];
        size_t pos = 0;
        line[pos++] = 'T';
        line[pos++] = 'X';
        line[pos++] = ' ';
        for (size_t i = 0; i < part; i++) {
            uint8_t byte = data[offset + i];
            line[pos++] = hex[byte >> 4];
            line[pos++] = hex[byte & 0x0f];
        }
        line[pos++] = '\n';
        tcp_queue_line(s, line, pos);
    }
}

static void join_threads(struct remote_state *s)
{
    if (s->th_tcp_started) {
        pthread_join(s->th_tcp, NULL);
        s->th_tcp_started = false;
    }
    if (s->th_quic_started) {
        pthread_join(s->th_quic, NULL);
        s->th_quic_started = false;
    }
    if (s->th_decode_started) {
        pthread_join(s->th_decode, NULL);
        s->th_decode_started = false;
    }
    if (s->th_input_started) {
        pthread_join(s->th_input, NULL);
        s->th_input_started = false;
    }
    if (s->th_event_started) {
        pthread_join(s->th_event, NULL);
        s->th_event_started = false;
    }
}

static void wake_all_threads(struct remote_state *s)
{
    pthread_mutex_lock(&s->quic_lock);
    pthread_cond_broadcast(&s->quic_cond);
    pthread_mutex_unlock(&s->quic_lock);
    pthread_mutex_lock(&s->decode_lock);
    pthread_cond_broadcast(&s->decode_cond);
    pthread_mutex_unlock(&s->decode_lock);
    pthread_mutex_lock(&s->input_lock);
    pthread_cond_broadcast(&s->input_cond);
    pthread_mutex_unlock(&s->input_lock);
    pthread_mutex_lock(&s->event_lock);
    pthread_cond_broadcast(&s->event_cond);
    pthread_mutex_unlock(&s->event_lock);
}

/* Idempotent; called from nativeStop, nativeStart and nativeDestroy. */
static void remote_stop(JNIEnv *env, struct remote_state *s)
{
    pthread_mutex_lock(&s->lock);
    if (!s->started) {
        pthread_mutex_unlock(&s->lock);
        return;
    }
    s->started = false;
    atomic_store(&s->running, false);
    pthread_mutex_unlock(&s->lock);

    wake_all_threads(s);
    join_threads(s);

    /* After the event thread is gone it is safe (and expected) to unregister
     * the Java clipboard listener from this Java thread. */
    if (env && s->clipboard_obj && s->mid_clip_listen) {
        (*env)->CallVoidMethod(env, s->clipboard_obj, s->mid_clip_listen,
                               JNI_FALSE);
        clear_java_exception(env);
    }

    pthread_mutex_lock(&s->lock);
    if (s->window) {
        ANativeWindow_release(s->window);
        s->window = NULL;
    }
    pthread_mutex_unlock(&s->lock);

    pthread_mutex_lock(&s->input_lock);
    free_input_queue_locked(s);
    s->udp_ready = false;
    s->udp_dirty = false;
    if (s->udp_fd >= 0) {
        close(s->udp_fd);
        s->udp_fd = -1;
    }
    pthread_mutex_unlock(&s->input_lock);

    pthread_mutex_lock(&s->dgram_lock);
    dgram_free_all_locked(s);
    s->dg_discard = true;
    s->dg_started = false;
    pthread_mutex_unlock(&s->dgram_lock);

    pthread_mutex_lock(&s->decode_lock);
    free_dec_queue_locked(s);
    pthread_mutex_unlock(&s->decode_lock);

    stream_rx_reset_all(s);
    free_media_state(s);

    pthread_mutex_lock(&s->event_lock);
    free_event_queue_locked(s);
    pthread_mutex_unlock(&s->event_lock);

    LOGI("remote transport stopped");
}

static bool remote_start(JNIEnv *env, struct remote_state *s, jobject surface,
                         jobject clipboard_target, jobject activity_target)
{
    remote_stop(env, s);

    if (!env || !surface) {
        LOGE("nativeStart: missing env/surface");
        return false;
    }

    if (!g_jvm)
        (*env)->GetJavaVM(env, &g_jvm);

    /* Refresh the Java callback targets. */
    if (s->clipboard_obj) {
        (*env)->DeleteGlobalRef(env, s->clipboard_obj);
        s->clipboard_obj = NULL;
    }
    if (s->activity_obj) {
        (*env)->DeleteGlobalRef(env, s->activity_obj);
        s->activity_obj = NULL;
    }
    s->mid_clip_set_text = NULL;
    s->mid_clip_listen = NULL;
    s->mid_clip_sync = NULL;
    s->mid_act_fallback = NULL;
    s->mid_act_display_error = NULL;
    s->mid_act_consumer_var = NULL;

    if (clipboard_target) {
        s->clipboard_obj = (*env)->NewGlobalRef(env, clipboard_target);
        s->mid_clip_set_text = find_java_method(
            env, s->clipboard_obj, "nativeSetClipboardText",
            "(Ljava/lang/String;)V");
        s->mid_clip_listen =
            find_java_method(env, s->clipboard_obj, "nativeClipListening", "(Z)V");
        s->mid_clip_sync =
            find_java_method(env, s->clipboard_obj, "nativeClipboardSync", "()V");
    }
    if (activity_target) {
        s->activity_obj = (*env)->NewGlobalRef(env, activity_target);
        s->mid_act_fallback =
            find_java_method(env, s->activity_obj, "onFallback", "()V");
        s->mid_act_display_error =
            find_java_method(env, s->activity_obj, "onDisplayError", "(I)V");
        s->mid_act_consumer_var =
            find_java_method(env, s->activity_obj, "nativeSetConsumerVar", "(II)V");
    }

    char host[REMOTE_MAX_HOST + 1];
    uint16_t port;
    pthread_mutex_lock(&s->cfg_lock);
    strncpy(host, s->host, sizeof(host) - 1);
    host[sizeof(host) - 1] = '\0';
    port = s->port;
    pthread_mutex_unlock(&s->cfg_lock);

    if (host[0] == '\0' || port == 0) {
        LOGE("nativeStart: no valid connection URL configured");
        if (s->activity_obj && s->mid_act_fallback) {
            (*env)->CallVoidMethod(env, s->activity_obj, s->mid_act_fallback);
            clear_java_exception(env);
        }
        return false;
    }

    ANativeWindow *window = ANativeWindow_fromSurface(env, surface);
    if (!window) {
        LOGE("nativeStart: ANativeWindow_fromSurface failed");
        if (s->activity_obj && s->mid_act_display_error) {
            (*env)->CallVoidMethod(env, s->activity_obj, s->mid_act_display_error,
                                   (jint)2);
            clear_java_exception(env);
        }
        return false;
    }

    pthread_mutex_lock(&s->lock);
    s->window = window;
    pthread_mutex_unlock(&s->lock);

    bool hdr_pref;
    pthread_mutex_lock(&s->cfg_lock);
    hdr_pref = s->cfg_hdr && s->cfg_hdr10;
    pthread_mutex_unlock(&s->cfg_lock);

    pthread_mutex_lock(&s->media_lock);
    s->video_config_valid = false;
    s->video_w = 0;
    s->video_h = 0;
    s->hdr_meta_valid = false;
    s->hdr_stream = hdr_pref;
    pthread_mutex_unlock(&s->media_lock);

    pthread_mutex_lock(&s->quic_lock);
    s->q_connected = false;
    s->q_shutdown_complete = false;
    s->q_shutdown_requested = false;
    s->connection = NULL;
    pthread_mutex_unlock(&s->quic_lock);

    pthread_mutex_lock(&s->send_lock);
    s->control_stream = NULL;
    s->keyboard_stream = NULL;
    s->video_stream = NULL;
    s->control_seq = 0;
    s->keyboard_seq = 0;
    s->last_keyframe_req_ms = 0;
    pthread_mutex_unlock(&s->send_lock);

    pthread_mutex_lock(&s->input_lock);
    free_input_queue_locked(s);
    s->udp_fd = -1;
    s->udp_ready = false;
    s->udp_dirty = false;
    s->input_seq = 0;
    pthread_mutex_unlock(&s->input_lock);

    pthread_mutex_lock(&s->dgram_lock);
    dgram_reset_locked(s);
    pthread_mutex_unlock(&s->dgram_lock);

    pthread_mutex_lock(&s->decode_lock);
    free_dec_queue_locked(s);
    s->dec_need_flush = false;
    pthread_mutex_unlock(&s->decode_lock);

    pthread_mutex_lock(&s->tcp_lock);
    s->tcp_fd = -1;
    s->tcp_head = 0;
    s->tcp_tail = 0;
    s->tcp_count = 0;
    pthread_mutex_unlock(&s->tcp_lock);

    pthread_mutex_lock(&s->event_lock);
    s->fallback_notified = false;
    pthread_mutex_unlock(&s->event_lock);
    atomic_store(&s->display_error_reported, false);

    set_surface_dataspace(s);

    pthread_mutex_lock(&s->lock);
    s->started = true;
    atomic_store(&s->running, true);
    pthread_mutex_unlock(&s->lock);

    /* The event thread must exist before any network callback fires. */
    if (pthread_create(&s->th_event, NULL, event_thread_func, s) == 0) {
        s->th_event_started = true;
    } else {
        LOGE("failed to create event thread");
        goto fail;
    }
    if (pthread_create(&s->th_tcp, NULL, tcp_thread_func, s) == 0) {
        s->th_tcp_started = true;
    } else {
        LOGE("failed to create keyboard TCP thread");
        goto fail;
    }
    if (pthread_create(&s->th_input, NULL, input_thread_func, s) == 0) {
        s->th_input_started = true;
    } else {
        LOGE("failed to create input thread");
        goto fail;
    }
    if (pthread_create(&s->th_decode, NULL, decode_thread_func, s) == 0) {
        s->th_decode_started = true;
    } else {
        LOGE("failed to create decode thread");
        goto fail;
    }
    if (pthread_create(&s->th_quic, NULL, quic_thread_func, s) == 0) {
        s->th_quic_started = true;
    } else {
        LOGE("failed to create QUIC thread");
        goto fail;
    }

    LOGI("remote transport started (host=%s port=%u)", host, (unsigned)port);
    return true;

fail:
    remote_stop(env, s);
    return false;
}

/* ------------------------------------------------------------------ */
/* JNI entry points: lifecycle.                                        */
/* ------------------------------------------------------------------ */

#define STATE(h) ((struct remote_state *)(uintptr_t)(h))

JNIEXPORT jlong JNICALL
Java_com_anland_consumer_Native_nativeCreate(JNIEnv *env, jclass clazz)
{
    (void)env;
    (void)clazz;

    struct remote_state *s = (struct remote_state *)calloc(1, sizeof(*s));
    if (!s)
        return 0;

    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->cfg_lock, NULL);
    pthread_mutex_init(&s->media_lock, NULL);
    pthread_mutex_init(&s->quic_lock, NULL);
    pthread_cond_init(&s->quic_cond, NULL);
    pthread_mutex_init(&s->send_lock, NULL);
    pthread_mutex_init(&s->input_lock, NULL);
    pthread_cond_init(&s->input_cond, NULL);
    pthread_mutex_init(&s->dgram_lock, NULL);
    pthread_mutex_init(&s->decode_lock, NULL);
    pthread_cond_init(&s->decode_cond, NULL);
    pthread_mutex_init(&s->event_lock, NULL);
    pthread_cond_init(&s->event_cond, NULL);
    pthread_mutex_init(&s->tcp_lock, NULL);
    s->tcp_fd = -1;

    atomic_init(&s->running, false);
    atomic_init(&s->session_ready, false);
    atomic_init(&s->display_error_reported, false);

    s->port = REMOTE_DEFAULT_PORT;
    s->cfg_refresh_mhz = REMOTE_DEFAULT_REFRESH_MHZ;
    s->cfg_hdr_white_nits = 203;
    s->cfg_hdr_gain_percent = 100;
    s->udp_fd = -1;
    s->ctrl_ref.s = s;
    s->ctrl_ref.kind = RSTREAM_CONTROL;
    s->key_ref.s = s;
    s->key_ref.kind = RSTREAM_KEYBOARD;
    s->vid_ref.s = s;
    s->vid_ref.kind = RSTREAM_VIDEO;
    s->dg_discard = true;

    LOGI("instance %p created", (void *)s);
    return (jlong)(uintptr_t)s;
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeDestroy(JNIEnv *env, jclass clazz,
                                              jlong handle)
{
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;

    remote_stop(env, s);

    if (env) {
        if (s->clipboard_obj) {
            (*env)->DeleteGlobalRef(env, s->clipboard_obj);
            s->clipboard_obj = NULL;
        }
        if (s->activity_obj) {
            (*env)->DeleteGlobalRef(env, s->activity_obj);
            s->activity_obj = NULL;
        }
    }

    pthread_mutex_destroy(&s->event_lock);
    pthread_cond_destroy(&s->event_cond);
    pthread_mutex_destroy(&s->decode_lock);
    pthread_cond_destroy(&s->decode_cond);
    pthread_mutex_destroy(&s->dgram_lock);
    pthread_mutex_destroy(&s->input_lock);
    pthread_cond_destroy(&s->input_cond);
    pthread_mutex_destroy(&s->send_lock);
    pthread_mutex_destroy(&s->quic_lock);
    pthread_mutex_destroy(&s->tcp_lock);
    pthread_cond_destroy(&s->quic_cond);
    pthread_mutex_destroy(&s->media_lock);
    pthread_mutex_destroy(&s->cfg_lock);
    pthread_mutex_destroy(&s->lock);

    LOGI("instance %p destroyed", (void *)s);
    free(s);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeConfigure(
    JNIEnv *env, jclass clazz, jlong handle, jstring socketPath, jboolean useRoot,
    jstring helperPath, jstring bridgePath, jboolean topappEnable,
    jstring topappPath, jint topappMode, jstring topappStops, jboolean hdrEnabled,
    jboolean hdr10Supported)
{
    (void)clazz;
    (void)useRoot;
    (void)helperPath;
    (void)bridgePath;
    (void)topappEnable;
    (void)topappPath;
    (void)topappMode;
    (void)topappStops;

    struct remote_state *s = STATE(handle);
    if (!s)
        return;

    char url[REMOTE_MAX_URL + 1];
    copy_jstring(env, socketPath, url, sizeof(url));

    char host[REMOTE_MAX_HOST + 1];
    uint16_t port = 0;
    bool parsed = parse_remote_url(url, host, sizeof(host), &port);

    pthread_mutex_lock(&s->cfg_lock);
    if (parsed) {
        strncpy(s->host, host, sizeof(s->host) - 1);
        s->host[sizeof(s->host) - 1] = '\0';
        s->port = port;
    } else {
        s->host[0] = '\0';
        s->port = 0;
    }
    /* The root/helper/top-app arguments belong to the removed local consumer;
     * foreground scheduling is now done by the bridge. */
    s->cfg_hdr = (hdrEnabled == JNI_TRUE);
    s->cfg_hdr10 = (hdr10Supported == JNI_TRUE);
    pthread_mutex_unlock(&s->cfg_lock);

    if (parsed)
        LOGI("configured endpoint %s:%u hdr=%d", host, (unsigned)port,
             s->cfg_hdr ? 1 : 0);
    else
        LOGE("configure: invalid endpoint URL \"%s\" (expected quic://host:port)",
             url);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeStart(JNIEnv *env, jclass clazz, jlong handle,
                                            jobject surface, jobject clipboardTarget,
                                            jobject activityTarget)
{
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    (void)remote_start(env, s, surface, clipboardTarget, activityTarget);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeStop(JNIEnv *env, jclass clazz, jlong handle)
{
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    remote_stop(env, s);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetFocused(JNIEnv *env, jclass clazz,
                                                 jlong handle, jboolean focused)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    /* Camera streaming is removed in this product revision; focus no longer
     * selects a camera client. Kept for JNI compatibility. */
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_focused = (focused == JNI_TRUE);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetCustomResolution(JNIEnv *env, jclass clazz,
                                                          jlong handle, jint width,
                                                          jint height)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_custom_w = clamp_int(width, 0, 16384);
    s->cfg_custom_h = clamp_int(height, 0, 16384);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetScreenSize(JNIEnv *env, jclass clazz,
                                                    jlong handle, jint width,
                                                    jint height)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_screen_w = clamp_int(width, 0, 16384);
    s->cfg_screen_h = clamp_int(height, 0, 16384);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetHdrSdrWhiteNits(JNIEnv *env, jclass clazz,
                                                         jlong handle, jint nits)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    /* Stored for completeness: HDR tone mapping is owned by the bridge, whose
     * v1 protocol has no client -> bridge hdr-control message. */
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_hdr_white_nits = clamp_int(nits, 80, 500);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetHdrContentGainPercent(JNIEnv *env,
                                                               jclass clazz,
                                                               jlong handle,
                                                               jint percent)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_hdr_gain_percent = clamp_int(percent, 50, 200);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetRefreshRate(JNIEnv *env, jclass clazz,
                                                     jlong handle, jfloat hz)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || !finite_float(hz) || hz <= 0.0f)
        return;
    uint32_t mhz = (uint32_t)(hz * 1000.0f + 0.5f);
    if (mhz < 1000u)
        mhz = 1000u;
    if (mhz > 1000000u)
        mhz = 1000000u;
    bool renegotiate = false;
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_refresh_mhz = mhz;
    /* The protocol carries refresh only in HELLO_REQ (where the bridge maps it
     * to the encoder fps).  When the Android display rate changes while a
     * session is up, re-send HELLO with the new rate, but debounce it so a
     * flapping display does not restart the bridge encoder repeatedly. */
    uint32_t last = s->last_hello_refresh_mhz;
    if (atomic_load(&s->session_ready) && last != 0 &&
        last != mhz && (last > mhz ? last - mhz : mhz - last) >= 1000u) {
        uint64_t now = mono_ms();
        if (s->last_hello_ms == 0 || now - s->last_hello_ms >= 2000u)
            renegotiate = true;
    }
    pthread_mutex_unlock(&s->cfg_lock);

    if (renegotiate) {
        LOGI("refresh changed to %umHz; re-negotiating HELLO", (unsigned)mhz);
        send_hello(s);
    }
}

/* ------------------------------------------------------------------ */
/* JNI entry points: input.                                            */
/* ------------------------------------------------------------------ */

static void input_enqueue(struct remote_state *s, const struct alr_input_event *events,
                          uint16_t count)
{
    if (!s || !events || count == 0 || count > ALR_INPUT_MAX_EVENTS)
        return;

    pthread_mutex_lock(&s->input_lock);
    if (!atomic_load(&s->running) || !s->udp_ready) {
        pthread_mutex_unlock(&s->input_lock);
        return;
    }
    if (s->input_count >= INPUT_QUEUE_CAP) {
        /* Stale input is worse than dropped input: reset the backlog. */
        s->input_head = 0;
        s->input_tail = 0;
        s->input_count = 0;
    }
    struct input_batch *batch = &s->input_q[s->input_tail];
    batch->count = count;
    memcpy(batch->events, events, (size_t)count * sizeof(*events));
    s->input_tail = (s->input_tail + 1) % INPUT_QUEUE_CAP;
    s->input_count++;
    pthread_cond_signal(&s->input_cond);
    pthread_mutex_unlock(&s->input_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendTouch(JNIEnv *env, jclass clazz,
                                                jlong handle, jint action, jfloat x,
                                                jfloat y, jint pointer_id)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || action < 0 || action > 2 || !finite_float(x) || !finite_float(y))
        return;
    struct alr_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ALR_INPUT_TYPE_TOUCH;
    ev.touch.action = action;
    ev.touch.x = x;
    ev.touch.y = y;
    ev.touch.pointer_id = pointer_id;
    input_enqueue(s, &ev, 1);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendTouchFrame(JNIEnv *env, jclass clazz,
                                                     jlong handle)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    struct alr_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ALR_INPUT_TYPE_TOUCH_FRAME;
    input_enqueue(s, &ev, 1);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendKey(JNIEnv *env, jclass clazz,
                                              jlong handle, jint action,
                                              jint keycode)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || action < 0 || action > 2)
        return;
    /* Keyboard events use the TCP control transport (see tcp_key_send). */
    tcp_key_send(s, action, keycode);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendMouseMotion(JNIEnv *env, jclass clazz,
                                                      jlong handle, jfloat x,
                                                      jfloat y, jfloat dx, jfloat dy)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || !finite_float(x) || !finite_float(y) || !finite_float(dx) ||
        !finite_float(dy))
        return;
    struct alr_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ALR_INPUT_TYPE_POINTER_MOTION;
    ev.pointer_motion.x = x;
    ev.pointer_motion.y = y;
    ev.pointer_motion.dx = dx;
    ev.pointer_motion.dy = dy;
    input_enqueue(s, &ev, 1);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendMouseButton(JNIEnv *env, jclass clazz,
                                                      jlong handle, jint button,
                                                      jboolean pressed)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || button < 0)
        return;
    struct alr_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ALR_INPUT_TYPE_POINTER_BUTTON;
    ev.pointer_button.button = (uint32_t)button;
    ev.pointer_button.pressed = (pressed == JNI_TRUE) ? 1 : 0;
    input_enqueue(s, &ev, 1);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendMouseScroll(JNIEnv *env, jclass clazz,
                                                      jlong handle, jint axis,
                                                      jfloat value)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || axis < 0 || !finite_float(value))
        return;
    struct alr_input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = ALR_INPUT_TYPE_POINTER_AXIS;
    ev.pointer_axis.axis = (uint32_t)axis;
    ev.pointer_axis.value = value;
    ev.pointer_axis.discrete = 0;
    input_enqueue(s, &ev, 1);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendTabletSample(
    JNIEnv *env, jclass clazz, jlong handle, jint tool_id, jint tool_type,
    jint capabilities, jint device_id, jfloat x, jfloat y, jfloat pressure,
    jfloat tilt_x, jfloat tilt_y, jfloat distance, jint flags, jint buttons,
    jlong time_msec)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    if (!finite_float(x) || !finite_float(y) || !finite_float(pressure) ||
        !finite_float(tilt_x) || !finite_float(tilt_y) ||
        !finite_float(distance))
        return;

    uint32_t frame_flags = (uint32_t)flags;
    uint32_t frame_buttons = (uint32_t)buttons;
    if (frame_flags & ALR_TABLET_FLAG_CANCELED) {
        frame_flags = ALR_TABLET_FLAG_CANCELED;
        frame_buttons = 0;
        pressure = 0.0f;
    } else if (!(frame_flags & ALR_TABLET_FLAG_PROXIMITY)) {
        frame_flags = 0;
        frame_buttons = 0;
        pressure = 0.0f;
    }

    struct alr_input_event ev[4];
    memset(ev, 0, sizeof(ev));
    ev[0].type = ALR_INPUT_TYPE_TABLET_TOOL;
    ev[0].tablet_tool.tool_id = (uint32_t)tool_id;
    ev[0].tablet_tool.tool_type = (uint32_t)tool_type;
    ev[0].tablet_tool.capabilities = (uint32_t)capabilities;
    ev[0].tablet_tool.device_id = (uint32_t)device_id;

    ev[1].type = ALR_INPUT_TYPE_TABLET_POSITION;
    ev[1].tablet_position.tool_id = (uint32_t)tool_id;
    ev[1].tablet_position.x = x;
    ev[1].tablet_position.y = y;
    ev[1].tablet_position.pressure = pressure;

    ev[2].type = ALR_INPUT_TYPE_TABLET_TILT;
    ev[2].tablet_tilt.tool_id = (uint32_t)tool_id;
    ev[2].tablet_tilt.tilt_x = tilt_x;
    ev[2].tablet_tilt.tilt_y = tilt_y;
    ev[2].tablet_tilt.distance = distance;

    ev[3].type = ALR_INPUT_TYPE_TABLET_FRAME;
    ev[3].tablet_frame.tool_id = (uint32_t)tool_id;
    ev[3].tablet_frame.flags = frame_flags;
    ev[3].tablet_frame.buttons = frame_buttons;
    ev[3].tablet_frame.time_msec = (uint32_t)time_msec;

    /* One atomic UDP packet: tool/position/tilt/frame must never reorder or be
     * split, and tablet samples are never translated into touch. */
    input_enqueue(s, ev, 4);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendClipboard(JNIEnv *env, jclass clazz,
                                                    jlong handle, jbyteArray data)
{
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || !data)
        return;
    jsize len = (*env)->GetArrayLength(env, data);
    if (len <= 0)
        return;
    if (len > (jsize)MAX_CLIPBOARD_TEXT) {
        LOGW("clipboard push of %d bytes exceeds limit", (int)len);
        return;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf)
        return;
    (*env)->GetByteArrayRegion(env, data, 0, len, (jbyte *)buf);
    keyboard_send(s, ALR_MSG_CLIPBOARD_SET, buf, (size_t)len);
    free(buf);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSendTextInput(JNIEnv *env, jclass clazz,
                                                    jlong handle, jbyteArray data)
{
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s || !data)
        return;
    jsize len = (*env)->GetArrayLength(env, data);
    if (len <= 0)
        return;
    if (len > (jsize)MAX_TEXT_INPUT) {
        LOGW("text input of %d bytes exceeds limit", (int)len);
        return;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)len);
    if (!buf)
        return;
    (*env)->GetByteArrayRegion(env, data, 0, len, (jbyte *)buf);
    tcp_text_send(s, buf, (size_t)len);
    free(buf);
}

/* ------------------------------------------------------------------ */
/* JNI entry points: audio/camera stubs (removed in this revision).    */
/* ------------------------------------------------------------------ */

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetMicEnabled(JNIEnv *env, jclass clazz,
                                                    jlong handle, jboolean enabled)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    /* Audio capture and forwarding are removed from this product revision. */
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_mic = (enabled == JNI_TRUE);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetAudioLatency(JNIEnv *env, jclass clazz,
                                                      jlong handle, jint speakerMs,
                                                      jint micMs)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    /* Explicit no-op: no audio path exists in the remote client. */
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_audio_speaker_ms = clamp_int(speakerMs, 0, 5000);
    s->cfg_audio_mic_ms = clamp_int(micMs, 0, 5000);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_Native_nativeSetAudioKeepalive(JNIEnv *env, jclass clazz,
                                                        jlong handle,
                                                        jboolean enabled)
{
    (void)env;
    (void)clazz;
    struct remote_state *s = STATE(handle);
    if (!s)
        return;
    /* Explicit no-op: no audio path exists in the remote client. */
    pthread_mutex_lock(&s->cfg_lock);
    s->cfg_audio_keepalive = (enabled == JNI_TRUE);
    pthread_mutex_unlock(&s->cfg_lock);
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_CameraServices_nativeInitCameraService(JNIEnv *env,
                                                                jclass clazz,
                                                                jobject activity)
{
    (void)env;
    (void)clazz;
    (void)activity;
    /* Camera forwarding is removed from this product revision. */
    LOGI("CameraServices.nativeInitCameraService: no-op in remote client");
}

JNIEXPORT void JNICALL
Java_com_anland_consumer_CameraServices_nativeDestroyCameraService(JNIEnv *env,
                                                                   jclass clazz)
{
    (void)env;
    (void)clazz;
    LOGI("CameraServices.nativeDestroyCameraService: no-op in remote client");
}
