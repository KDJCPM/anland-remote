/*
 * QUIC server (MsQuic C API).
 *
 * One active client at a time; a new connection replaces the previous one.
 *
 *   - control stream (client-initiated bidi): HELLO_REQ/RESP, KEYFRAME_REQ,
 *     PING/PONG, STATUS, CONSUMER_VAR
 *   - reliable video stream (server-initiated unidi): VIDEO_CONFIG,
 *     HDR_METADATA and every keyframe
 *   - QUIC datagrams: non-key access units, fragmented to <= 1100 byte payloads
 *   - keyboard stream (client-initiated bidi): KEY_EVENT, TEXT_INPUT,
 *     CLIPBOARD_SET in; CLIPBOARD_DATA out
 *
 * All Handler callbacks are invoked from MsQuic worker threads and must only
 * enqueue work (they never block): the bridge owns the worker threads that do
 * the real work. Outgoing video goes through a bounded queue drained by a
 * dedicated sender thread, so the capture/encoder path is never blocked by the
 * network.
 */
#ifndef ALR_QUIC_SERVER_H
#define ALR_QUIC_SERVER_H

#include <msquic.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "anland_remote_protocol.h"
#include "encoder.h"
#include "types.h"

namespace alr {

struct QuicServerOptions {
    std::string alre_ip = "0.0.0.0";
    uint16_t alre_port = 8080;
    std::string cert_file;
    std::string key_file;
};

class QuicServer {
public:
    struct Handler {
        virtual ~Handler() = default;

        virtual void on_hello(uint64_t connection_id, const struct alr_hello_req& req,
                              uint64_t seq, int64_t pts_us) = 0;
        virtual void on_keyframe_request() = 0;
        virtual void on_ping(uint64_t seq, int64_t pts_us) = 0;
        virtual void on_disconnect_request() = 0;
        virtual void on_key_event(const struct alr_key_event& event) = 0;
        virtual void on_text_input(std::vector<uint8_t> data) = 0;
        virtual void on_clipboard_set(std::vector<uint8_t> data) = 0;
        virtual void on_session_ended() = 0;
    };

    struct Stats {
        uint64_t frames_sent = 0;
        uint64_t frames_dropped = 0;
        uint64_t datagrams_sent = 0;
    };

    QuicServer();
    ~QuicServer();

    QuicServer(const QuicServer&) = delete;
    QuicServer& operator=(const QuicServer&) = delete;

    void set_handler(Handler* handler) { handler_ = handler; }

    bool start(const QuicServerOptions& options, std::string& error);
    void stop();

    /* ---- called by bridge worker threads ---- */

    /* Reply to HELLO_REQ on the control stream of `connection_id`. */
    bool send_hello_resp(uint64_t connection_id, const struct alr_hello_resp& resp);
    /* Open the reliable server-initiated video stream for this connection. */
    bool start_video_stream(uint64_t connection_id);

    void publish_video_config(const VideoConfigInfo& config);
    void publish_hdr_metadata(const struct alr_hdr_metadata& metadata);
    void publish_frame(EncodedFrame&& frame);

    bool send_status(const struct alr_status& status);
    bool send_pong(uint64_t seq, int64_t pts_us);
    bool send_consumer_var(uint32_t var, uint32_t value);
    bool send_clipboard_data(const std::vector<uint8_t>& payload);

    /* Drop the active session (TCP DISCONNECT). */
    void disconnect_active();

    bool has_active_connection() const;
    uint64_t active_connection_id() const;
    /* Numeric peer IP of the active connection ("" when none). */
    std::string peer_ip() const;
    Stats stats() const;
    bool datagrams_enabled() const { return datagram_send_enabled_.load(); }

private:
    struct SendBuf {
        struct alr_frame_hdr hdr;
        std::vector<uint8_t> payload;
        QUIC_BUFFER buffers[2];
        uint32_t buffer_count = 1;
        uint32_t total_bytes = 0;
        uint64_t ack_keyframe_id = 0;
    };
    struct DgramBuf {
        std::vector<uint8_t> data;
        QUIC_BUFFER buffer;
        uint64_t connection_id = 0;
    };
    struct VideoItem {
        enum class Kind { Config, HdrMetadata, Frame };
        Kind kind = Kind::Frame;
        VideoConfigInfo config;
        struct alr_hdr_metadata hdr;
        EncodedFrame frame;
    };
    struct ConnCtx {
        QuicServer* server = nullptr;
        HQUIC handle = nullptr;
        uint64_t id = 0;
    };
    struct StreamCtx {
        QuicServer* server = nullptr;
        HQUIC handle = nullptr;
        ConnCtx* conn = nullptr;
        enum class Kind { Unknown, Control, Keyboard, Video } kind = Kind::Unknown;
        std::vector<uint8_t> rx;
    };

    /* MsQuic callbacks (static so they can be passed as C function pointers). */
    static QUIC_STATUS QUIC_API listener_callback(HQUIC listener, void* context,
                                                  QUIC_LISTENER_EVENT* event);
    static QUIC_STATUS QUIC_API connection_callback(HQUIC connection, void* context,
                                                    QUIC_CONNECTION_EVENT* event);
    static QUIC_STATUS QUIC_API stream_callback(HQUIC stream, void* context,
                                                QUIC_STREAM_EVENT* event);

    void handle_listener_event(HQUIC listener, QUIC_LISTENER_EVENT* event);
    void handle_connection_event(ConnCtx* ctx, QUIC_CONNECTION_EVENT* event);
    void handle_stream_event(StreamCtx* ctx, QUIC_STREAM_EVENT* event);
    void handle_control_frame(StreamCtx* ctx, const struct alr_frame_hdr& hdr,
                              const uint8_t* payload, size_t size);
    void handle_keyboard_frame(StreamCtx* ctx, const struct alr_frame_hdr& hdr,
                               const uint8_t* payload, size_t size);
    void process_stream_buffer(StreamCtx* ctx);
    void classify_stream_if_needed(StreamCtx* ctx, uint16_t type);

    void adopt_connection(HQUIC connection, ConnCtx* ctx);
    void on_connection_shutdown_complete(ConnCtx* ctx);
    void on_stream_shutdown_complete(StreamCtx* ctx);
    void update_peer_address(HQUIC connection);

    /* Sending helpers; the caller must hold api_mutex_ where noted. */
    bool stream_send_payload(HQUIC stream, uint16_t type, uint32_t flags, uint64_t seq,
                             int64_t pts_us, std::vector<uint8_t>&& payload,
                             uint64_t ack_keyframe_id = 0);
    bool send_control_locked(uint16_t type, uint32_t flags, uint64_t seq, int64_t pts_us,
                             const void* payload, size_t size);
    bool send_video_config_locked();
    bool send_datagram_frame(const EncodedFrame& frame);
    void free_send_buffer(SendBuf* buffer);

    void sender_main();
    void enqueue_video_item(VideoItem&& item);
    void stop_sender();

    bool generate_self_signed_certificate(std::string& error);
    void cleanup_certificate_files();

    Handler* handler_ = nullptr;
    QuicServerOptions options_;

    const QUIC_API_TABLE* api_ = nullptr;
    HQUIC registration_ = nullptr;
    HQUIC configuration_ = nullptr;
    HQUIC listener_ = nullptr;

    mutable std::mutex api_mutex_;
    std::condition_variable conn_closed_cv_;
    std::condition_variable listener_stopped_cv_;
    HQUIC connection_ = nullptr;
    ConnCtx* connection_ctx_ = nullptr;
    uint64_t next_connection_id_ = 1;
    uint64_t active_connection_id_ = 0;
    StreamCtx* control_stream_ = nullptr;
    StreamCtx* keyboard_stream_ = nullptr;
    StreamCtx* video_stream_ = nullptr;
    bool listener_stop_seen_ = false;
    bool listener_started_ = false;
    bool stopping_ = false;
    QUIC_ADDR peer_addr_{};
    bool have_peer_addr_ = false;

    std::atomic<bool> datagram_send_enabled_{false};
    std::atomic<uint32_t> datagram_max_payload_{0};
    std::atomic<uint64_t> stat_frames_sent_{0};
    std::atomic<uint64_t> stat_frames_dropped_{0};
    std::atomic<uint64_t> stat_datagrams_sent_{0};

    /* Outgoing stream buffers are owned by MsQuic until SEND_COMPLETE. */
    std::atomic<uint64_t> inflight_stream_bytes_{0};

    /* Outstanding datagram buffers, freed in DATAGRAM_SEND_STATE_CHANGED or on
     * connection teardown. */
    std::mutex datagram_mutex_;
    std::unordered_set<DgramBuf*> datagram_buffers_;

    /* Reliable video sender thread state. */
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<VideoItem*> video_queue_;
    std::thread sender_thread_;
    std::atomic<bool> sender_stop_{false};
    /* The sender holds datagrams until the keyframe that anchors them has been
     * acknowledged by MsQuic, so the client buffers at most a few deltas. */
    std::mutex kf_ack_mutex_;
    std::condition_variable kf_ack_cv_;
    uint64_t kf_ack_next_id_ = 0;
    uint64_t kf_ack_done_id_ = 0;
    uint64_t config_sent_generation_ = 0;
    bool config_valid_ = false;
    VideoConfigInfo latest_config_;
    bool hdr_valid_ = false;
    struct alr_hdr_metadata latest_hdr_{};
    uint64_t hdr_sent_generation_ = 0;
    std::atomic<uint64_t> next_msg_seq_{1};

    std::string cert_dir_;
    std::string cert_path_;
    std::string key_path_;
    bool cert_generated_ = false;
    bool started_ = false;
};

}  // namespace alr

#endif  // ALR_QUIC_SERVER_H
