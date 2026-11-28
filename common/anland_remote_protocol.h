/*
 * Anland Remote wire protocol, version 1.
 *
 * The bridge (anland-re) is an Anland v3 Consumer: it owns the display buffers
 * handed to the host compositor and converts the Anland v3 stream into:
 *
 *   QUIC (UDP, alre port)
 *     - one client-initiated bidirectional control stream (framed)
 *     - one server-initiated unidirectional reliable video stream
 *       (codec config, keyframes, HDR metadata)
 *     - QUIC datagrams (non-key video frames, fragmented)
 *     - one client-initiated bidirectional keyboard/clipboard stream
 *   bare UDP (udp port)
 *     - touch / pointer / tablet input only
 *   TCP (alre port, same number)
 *     - private settings / foreground-scheduling text protocol
 *
 * All multi-byte fields are little endian (Android and desktop targets are
 * little endian; explicit helpers are provided for completeness).
 */
#ifndef ANLAND_REMOTE_PROTOCOL_H
#define ANLAND_REMOTE_PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ALR_PROTOCOL_VERSION 1u

#define ALR_ALPN "anland-remote/1"
#define ALR_FRAME_MAGIC  0x414C5246u /* "ALRF" */
#define ALR_DGRAM_MAGIC  0x414C5244u /* "ALRD" */
#define ALR_INPUT_MAGIC  0x414C5249u /* "ALRI" */
#define ALR_TCP_MAGIC    "ALR1"

#define ALR_DEFAULT_SOCK  "/run/display.sock"
#define ALR_DEFAULT_ALRE  "0.0.0.0:8080"
#define ALR_DEFAULT_UDP   8081

/* Video codecs. */
enum {
    ALR_CODEC_H264 = 0,
    ALR_CODEC_HEVC = 1,
};

/* alr_hello_req.flags / alr_hello_resp.flags */
#define ALR_HELLO_FLAG_HDR          0x00000001u
#define ALR_HELLO_FLAG_TOUCHPAD     0x00000002u /* advisory only */
#define ALR_HELLO_FLAG_PREFER_HEVC  0x00000004u
#define ALR_HELLO_FLAG_TEST_PATTERN 0x00000008u

/* alr_video_frame flags (reliable frame messages only) */
#define ALR_VIDEO_FLAG_KEYFRAME     0x00000001u
#define ALR_VIDEO_FLAG_CODEC_CONFIG 0x00000002u
#define ALR_VIDEO_FLAG_HDR          0x00000004u

/* alr_datagram.flags */
#define ALR_DGRAM_FLAG_KEYFRAME     0x00000001u
#define ALR_DGRAM_FLAG_HDR          0x00000002u
#define ALR_DGRAM_FLAG_LAST_FRAG    0x00000004u

/* Frame message types. */
enum alr_msg_type {
    ALR_MSG_HELLO_REQ       = 1,  /* control stream, client -> bridge */
    ALR_MSG_HELLO_RESP      = 2,  /* control stream, bridge -> client */
    ALR_MSG_VIDEO_CONFIG    = 3,  /* reliable video stream */
    ALR_MSG_VIDEO_FRAME     = 4,  /* reliable video stream (keyframes) */
    ALR_MSG_HDR_METADATA    = 5,  /* reliable video stream */
    ALR_MSG_KEY_EVENT       = 6,  /* keyboard stream, client -> bridge */
    ALR_MSG_TEXT_INPUT      = 7,  /* keyboard stream, client -> bridge */
    ALR_MSG_CLIPBOARD_SET   = 8,  /* keyboard stream, client -> bridge */
    ALR_MSG_CLIPBOARD_DATA  = 9,  /* keyboard stream, bridge -> client */
    ALR_MSG_KEYFRAME_REQ    = 10, /* control stream, client -> bridge */
    ALR_MSG_STATUS          = 11, /* control stream, bridge -> client */
    ALR_MSG_PING            = 12,
    ALR_MSG_PONG            = 13,
    ALR_MSG_CONSUMER_VAR    = 14, /* control stream, bridge -> client */
    ALR_MSG_DISCONNECT      = 15,
};

/*
 * Every QUIC stream message starts with this 32-byte header followed by
 * payload_size bytes. `size` excludes this header. The receiver must bound
 * payload_size (ALR_MAX_FRAME_PAYLOAD) before allocating.
 */
struct alr_frame_hdr {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t flags;
    uint32_t size;
    uint64_t seq;
    int64_t  pts_us;
} __attribute__((packed));

#define ALR_MAX_FRAME_PAYLOAD (64u * 1024u * 1024u)
/* Per-channel payload caps shared by both implementations.  They keep a
 * corrupt/hostile length from aborting an otherwise healthy session. */
#define ALR_MAX_VIDEO_FRAME     (16u * 1024u * 1024u)
#define ALR_MAX_CONTROL_PAYLOAD (64u * 1024u)
#define ALR_MAX_CLIPBOARD_PAYLOAD (1024u * 1024u)
#define ALR_MAX_DATAGRAM_FRAME  (4u * 1024u * 1024u)
#define ALR_INPUT_MAX_EVENTS 8
#define ALR_DGRAM_MAX_PAYLOAD 1100u
#define ALR_TCP_MAX_LINE 1024u

/* The Anland v3 20-byte input record (same layout as common/protocol.h). */
struct alr_input_event {
    uint32_t type;
    union {
        struct { int32_t action; float x, y; int32_t pointer_id; } touch;
        struct { int32_t action; int32_t keycode; } key;
        struct { float x, y, dx, dy; } pointer_motion;
        struct { uint32_t button; int32_t pressed; } pointer_button;
        struct { uint32_t axis; float value; int32_t discrete; } pointer_axis;
        struct { uint32_t refresh_mhz; } display;
        struct { uint32_t size; } clipboard;
        struct { uint32_t size; } text_input;
        struct { uint32_t action; int32_t value; } input_action;
        struct { uint32_t type; uint32_t fdnum; } resource;
        struct { uint32_t tool_id, tool_type, capabilities, device_id; } tablet_tool;
        struct { uint32_t tool_id; float x, y, pressure; } tablet_position;
        struct { uint32_t tool_id; float tilt_x, tilt_y, distance; } tablet_tilt;
        struct { uint32_t tool_id, flags, buttons, time_msec; } tablet_frame;
        struct { uint32_t padding[4]; };
    };
} __attribute__((packed));

/* InputEvent type values mirrored so both sides share one header. */
#define ALR_INPUT_TYPE_TOUCH          1
#define ALR_INPUT_TYPE_KEY            2
#define ALR_INPUT_TYPE_POINTER_MOTION 3
#define ALR_INPUT_TYPE_POINTER_BUTTON 4
#define ALR_INPUT_TYPE_POINTER_AXIS   5
#define ALR_INPUT_TYPE_TOUCH_FRAME    6
#define ALR_INPUT_TYPE_DISPLAY_REFRESH 7
#define ALR_INPUT_TYPE_CLIPBOARD      8
#define ALR_INPUT_TYPE_TEXT_INPUT     9
#define ALR_INPUT_TYPE_TABLET_TOOL     13
#define ALR_INPUT_TYPE_TABLET_POSITION 14
#define ALR_INPUT_TYPE_TABLET_TILT     15
#define ALR_INPUT_TYPE_TABLET_FRAME    16

#define ALR_INPUT_ACTION_DOWN 0
#define ALR_INPUT_ACTION_UP   1
#define ALR_INPUT_ACTION_MOVE 2

struct alr_hello_req {
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t flags;
    char     client[32];
} __attribute__((packed));

struct alr_hello_resp {
    uint32_t udp_port;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t codec;
    uint32_t bitrate_kbps;
    uint32_t fps;
    uint32_t flags;
    char     server[64];
} __attribute__((packed));

struct alr_video_config {
    uint32_t codec;
    uint32_t width;
    uint32_t height;
    uint32_t profile;
    uint32_t extradata_size;
    uint32_t flags;
    uint8_t  reserved[8];
} __attribute__((packed));

struct alr_hdr_metadata {
    uint8_t  primaries;       /* H.273: 9 = BT.2020 */
    uint8_t  transfer;        /* 16 = PQ, 18 = HLG */
    uint8_t  matrix;          /* 9 = BT.2020 non-constant */
    uint8_t  full_range;      /* 1 = full range */
    uint16_t max_cll;         /* nits */
    uint16_t max_fall;        /* nits */
    uint32_t max_luminance;   /* mastering display, 0.0001 cd/m2 units */
    uint32_t min_luminance;
    uint32_t max_content_light;
    uint32_t max_frame_average_light;
    uint8_t  reserved[8];
} __attribute__((packed));

struct alr_key_event {
    uint32_t action;          /* ALR_INPUT_ACTION_* */
    int32_t  keycode;         /* Linux evdev keycode (Anland v3 convention) */
    uint32_t repeat;
    uint32_t unicode;
} __attribute__((packed));

struct alr_status {
    uint32_t width;
    uint32_t height;
    uint32_t codec;
    uint32_t hdr;
    uint32_t fps;
    uint32_t bitrate_kbps;
    uint32_t frames_sent;
    uint32_t frames_dropped;
    uint64_t uptime_ms;
    uint32_t clients;
    uint32_t reserved;
} __attribute__((packed));

struct alr_consumer_var {
    uint32_t var;
    uint32_t value;
} __attribute__((packed));

/* Touch UDP packet. `count` alr_input_event records follow immediately. */
struct alr_input_packet {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t seq;
    uint32_t count;
} __attribute__((packed));

/* QUIC datagram: header followed by payload_size arbitrary fragment bytes. */
struct alr_datagram_hdr {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t seq;
    uint64_t pts_us;
    uint32_t frame_size;
    uint16_t frag_index;
    uint16_t frag_count;
    uint32_t payload_size;
} __attribute__((packed));

/* TCP settings protocol: one request line and one response line. */
#define ALR_TCP_REQ_PREFIX  "ALR1 "
#define ALR_TCP_RESP_OK     "ALR1 OK"
#define ALR_TCP_RESP_ERR    "ALR1 ERR"

/* ------------------------------------------------------------------ */
/* Small endian helpers.                                               */
/* ------------------------------------------------------------------ */

static inline uint16_t alr_le16(uint16_t v) { return v; }
static inline uint32_t alr_le32(uint32_t v) { return v; }
static inline uint64_t alr_le64(uint64_t v) { return v; }

static inline uint16_t alr_get_u16(const void *p)
{
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
static inline uint32_t alr_get_u32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}
static inline uint64_t alr_get_u64(const void *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

#define ALR_STATIC_ASSERT(cond, name) typedef char alr_static_assert_##name[(cond) ? 1 : -1]
ALR_STATIC_ASSERT(sizeof(struct alr_frame_hdr) == 32, frame_hdr);
ALR_STATIC_ASSERT(sizeof(struct alr_input_event) == 20, input_event);
ALR_STATIC_ASSERT(sizeof(struct alr_input_packet) == 16, input_packet);
ALR_STATIC_ASSERT(sizeof(struct alr_datagram_hdr) == 32, datagram_hdr);
ALR_STATIC_ASSERT(sizeof(struct alr_hello_req) == 48, hello_req);
ALR_STATIC_ASSERT(sizeof(struct alr_hello_resp) == 96, hello_resp);
ALR_STATIC_ASSERT(sizeof(struct alr_video_config) == 32, video_config);
ALR_STATIC_ASSERT(sizeof(struct alr_hdr_metadata) == 32, hdr_metadata);
ALR_STATIC_ASSERT(sizeof(struct alr_key_event) == 16, key_event);
ALR_STATIC_ASSERT(sizeof(struct alr_status) == 48, status);

#ifdef __cplusplus
}
#endif

#endif /* ANLAND_REMOTE_PROTOCOL_H */
