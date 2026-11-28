/*
 * Bridge orchestration: owns every component and the worker threads that keep
 * network callbacks off the capture/encoder hot path.
 */
#ifndef ALR_BRIDGE_H
#define ALR_BRIDGE_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "capture_pipeline.h"
#include "config.h"
#include "embedded_daemon.h"
#include "encoder.h"
#include "input.h"
#include "quic_server.h"
#include "scheduler.h"
#include "tcp_control.h"
#include "udp_input.h"

namespace alr {

/* Async-signal-safe bridge shutdown flag (SIGINT/SIGTERM). */
void request_stop();
bool stop_requested();

class Bridge : public QuicServer::Handler {
public:
    explicit Bridge(Config config);
    ~Bridge() override;

    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    /* Returns the process exit code. */
    int run();

    /* QuicServer::Handler — called from MsQuic worker threads. */
    void on_hello(uint64_t connection_id, const struct alr_hello_req& req, uint64_t seq,
                  int64_t pts_us) override;
    void on_keyframe_request() override;
    void on_ping(uint64_t seq, int64_t pts_us) override;
    void on_disconnect_request() override;
    void on_key_event(const struct alr_key_event& event) override;
    void on_text_input(std::vector<uint8_t> data) override;
    void on_clipboard_set(std::vector<uint8_t> data) override;
    void on_session_ended() override;

private:
    enum class ControlJobType {
        Hello,
        Keyframe,
        Ping,
        Disconnect,
        SessionEnded,
    };
    struct ControlJob {
        ControlJobType type = ControlJobType::Ping;
        uint64_t connection_id = 0;
        struct alr_hello_req hello{};
        uint64_t seq = 0;
        int64_t pts_us = 0;
    };

    bool init();
    void shutdown();
    void control_main();
    void output_main();
    void input_main();

    void post_control_job(ControlJob job);
    void enqueue_input(InputBatch&& batch);

    void handle_hello(uint64_t connection_id, const struct alr_hello_req& request,
                      uint64_t seq);
    PipelineConfig desired_config_for_hello(const struct alr_hello_req& request) const;
    bool apply_config(const PipelineConfig& desired, int timeout_ms,
                      PipelineConfig& applied, std::string& error);
    std::string handle_tcp_request(const TcpRequest& request);
    std::string tcp_status_line();
    void on_video_config_published(const VideoConfigInfo& info);

    struct alr_status build_status() const;
    struct alr_hdr_metadata build_hdr_metadata() const;
    void publish_encoder_config();
    bool request_keyframe_coalesced();
    bool start_display_daemon(std::string& error);

    Config config_;
    FfmpegCapabilities ffmpeg_caps_;

    Encoder encoder_;
    EmbeddedDaemon daemon_;
    CapturePipeline pipeline_;
    QuicServer quic_;
    UdpInput udp_;
    TcpControl tcp_;
    Scheduler scheduler_;

    mutable std::mutex state_mutex_;
    PipelineConfig config_current_;
    PipelineConfig config_default_;

    std::atomic<bool> stopping_{false};
    std::atomic<uint64_t> key_events_received_{0};
    std::atomic<uint64_t> input_forward_errors_{0};

    /* IDR requests can arrive from the control worker, TCP and HELLO at almost
     * the same time.  Rebuilding the ffmpeg child for each one would stall the
     * stream, so coalesce them into at most one restart per interval. */
    std::mutex keyframe_mutex_;
    int64_t last_keyframe_us_ = 0;

    /* Control-message worker (HELLO / keyframe / ping / disconnect). */
    std::mutex control_mutex_;
    std::condition_variable control_cv_;
    std::deque<ControlJob> control_queue_;
    bool control_stopping_ = false;
    std::thread control_thread_;

    /* Input forwarder: the only thread that writes Anland input events. */
    std::mutex input_mutex_;
    std::condition_variable input_cv_;
    std::deque<InputBatch> input_queue_;
    bool input_stopping_ = false;
    std::thread input_thread_;

    /* Anland producer output events (clipboard / scheduling / consumer vars). */
    std::atomic<bool> output_stopping_{false};
    std::thread output_thread_;

    int64_t start_time_us_ = 0;
};

}  // namespace alr

#endif  // ALR_BRIDGE_H
