/*
 * Anland v3 consumer + GBM capture pipeline.
 *
 * One worker thread owns the whole capture side:
 *   - restarts the Anland consumer connection (geometry / HDR format changes
 *     require a fresh connection because the daemon validates screen_info once)
 *   - selects a dmabuf, waits for the render fence returned by refresh_done(),
 *     maps the linear BO, copies it into an owned packed frame and feeds the
 *     ffmpeg encoder
 *   - on fallback / daemon loss it tears the connection down and reconnects with
 *     capped exponential backoff (never a busy loop)
 *
 * A second public method, poll_output(), lets the bridge's output-event
 * thread drain clipboard / scheduling / consumer-var events. Both threads share
 * the connection lifecycle through a shared_mutex gate.
 */
#ifndef ALR_CAPTURE_PIPELINE_H
#define ALR_CAPTURE_PIPELINE_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/protocol.h"  // vendored Anland v3 struct OutputEvent / buf_info
#include "encoder.h"
#include "gbm_device.h"
#include "input.h"
#include "types.h"

struct display_ctx;

namespace alr {

class CapturePipeline {
public:
    struct Hooks {
        /* Called from the capture thread whenever a configuration is applied or
         * fails to apply. Must not block. */
        std::function<void(const PipelineConfig& cfg, bool ok, const std::string& error)>
            on_state;
    };

    /* Handler for Anland producer output events. Returns true when handled.
     * `payload` is non-empty only for OUTPUT_TYPE_CLIPBOARD events. */
    using OutputEventFn =
        std::function<bool(const struct OutputEvent& event,
                           const std::vector<uint8_t>& payload)>;

    CapturePipeline(std::string sock_path, Encoder& encoder);
    ~CapturePipeline();

    CapturePipeline(const CapturePipeline&) = delete;
    CapturePipeline& operator=(const CapturePipeline&) = delete;

    void set_hooks(Hooks hooks);

    /* Open the DRM render node / GBM device synchronously. Called before the
     * network listeners start so an unusable GPU makes the process exit with a
     * clear error instead of serving a dead stream. */
    bool preflight(std::string& error);

    /* Start the worker thread with the given base configuration. */
    void start(const PipelineConfig& initial);
    void stop();

    /* Queue a configuration change. Returns the new generation number, to be
     * passed to wait_config(). Asynchronous: the capture thread applies it at
     * the next frame boundary (or after an in-flight reconnect). */
    uint64_t request_config(const PipelineConfig& cfg);
    bool wait_config(uint64_t generation, int timeout_ms, PipelineConfig& applied,
                     std::string& error);

    PipelineConfig applied_config() const;
    uint64_t applied_generation() const;

    /* Drain one Anland output event (blocking up to timeout_ms). */
    bool poll_output(int timeout_ms, const OutputEventFn& handler);

    /* Forward a batch of input events to the daemon. Non-blocking for network
     * callers: only the shared gate is taken. */
    bool push_input_batch(const InputBatch& batch);

    /* Restart ffmpeg to force an IDR. */
    bool request_keyframe();

    Encoder& encoder() { return encoder_; }

private:
    void thread_main();
    bool setup_consumer(const PipelineConfig& cfg);
    void teardown_consumer();
    bool run_capture(const PipelineConfig& cfg, uint64_t generation);
    bool run_test_pattern(const PipelineConfig& cfg, uint64_t generation);
    void mark_applied(uint64_t generation, const PipelineConfig& cfg);
    void mark_failed(uint64_t generation, const PipelineConfig& cfg,
                     const std::string& error);
    void report_state(const PipelineConfig& cfg, bool ok, const std::string& error);
    bool interruptible_sleep(uint32_t milliseconds, uint64_t generation);
    std::vector<uint8_t> acquire_frame(size_t bytes);
    void recycle_frame(std::vector<uint8_t>&& frame);

    static void fallback_callback(void* userdata);
    static void exit_fallback_callback(void* userdata);

    std::string sock_path_;
    Encoder& encoder_;
    Hooks hooks_;

    GbmDevice gbm_;
    std::vector<GbmDevice::Buffer> buffers_;
    uint32_t buffer_count_ = 0;

    /* Connection lifecycle gate: capture and output threads take shared locks,
     * setup/teardown takes the unique lock. */
    std::shared_mutex gate_;
    struct display_ctx* ctx_ = nullptr;
    std::atomic<bool> fallback_{false};
    std::atomic<bool> stop_{false};

    /* Configuration mailbox. */
    mutable std::mutex cfg_mutex_;
    std::condition_variable cfg_cv_;
    PipelineConfig pending_;
    uint64_t pending_generation_ = 0;
    PipelineConfig applied_;
    uint64_t applied_generation_ = 0;
    bool applied_ok_ = false;
    std::string applied_error_;
    bool stopping_ = false;

    std::thread thread_;

    /* Running encoder/consumer state, capture thread only. */
    bool encoder_started_ = false;
    PipelineConfig encoder_config_;
    PipelineConfig consumer_config_;

    /* Frame recycling: the encoder hands written buffers back so steady-state
     * capture does not allocate 1080p frames 60 times per second. */
    std::mutex pool_mutex_;
    std::vector<std::vector<uint8_t>> frame_pool_;
    static constexpr size_t kMaxPooledFrames = 4;
    static constexpr int kNumCaptureBuffers = 4;
    static constexpr uint32_t kMaxDimension = 7680;
    static constexpr uint64_t kMaxClipboardBytes = 64u * 1024u * 1024u;
};

}  // namespace alr

#endif  // ALR_CAPTURE_PIPELINE_H
