/*
 * ffmpeg child-process encoder.
 *
 * The bridge deliberately does not link libav*: it pipes raw packed frames into
 * an `ffmpeg` child (stdin) and reads Annex-B access units back from its stdout.
 * Two I/O threads keep capture non-blocking:
 *
 *   writer thread  bounded input queue -> ffmpeg stdin (drop oldest on overflow)
 *   reader thread  ffmpeg stdout -> Annex-B parser -> access units / extradata
 *
 * The process is restarted by start()/stop()/request_keyframe(); all public
 * methods are thread-safe.
 */
#ifndef ALR_ENCODER_H
#define ALR_ENCODER_H

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "types.h"

namespace alr {

struct EncoderConfig {
    Codec codec = Codec::H264;
    bool hdr = false;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 12000;
    uint32_t gop = 60;
};

struct EncodedFrame {
    uint64_t seq = 0;
    int64_t pts_us = 0;
    bool keyframe = false;
    bool hdr = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t config_generation = 0;
    std::vector<uint8_t> data;  // one complete Annex-B access unit
};

struct VideoConfigInfo {
    Codec codec = Codec::H264;
    bool hdr = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint32_t bitrate_kbps = 0;
    uint64_t generation = 0;
    std::vector<uint8_t> extradata;  // Annex-B SPS/PPS(/VPS)
};

struct FfmpegCapabilities {
    bool ffmpeg_found = false;
    bool libx264 = false;
    bool libx265 = false;
};

class Encoder {
public:
    using FrameSink = std::function<void(EncodedFrame&&)>;
    using ConfigSink = std::function<void(const VideoConfigInfo&)>;
    using RecycleSink = std::function<void(std::vector<uint8_t>&&)>;

    Encoder() = default;
    ~Encoder();

    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    void set_frame_sink(FrameSink sink);
    void set_config_sink(ConfigSink sink);
    void set_recycle_sink(RecycleSink sink);

    /* Probe `ffmpeg -encoders` once at startup. `path` is updated to the
     * executable that will be used (ALR_FFMPEG or "ffmpeg"). */
    static FfmpegCapabilities probe_ffmpeg(std::string& path);

    /* Start (or restart) the ffmpeg child with a new configuration. */
    bool start(const EncoderConfig& cfg, std::string& error);
    void stop();

    /* Enqueue one packed raw frame. Non-blocking; the oldest queued frame is
     * dropped when the bounded queue is full. Takes ownership of the buffer. */
    bool submit(std::vector<uint8_t>&& frame, int64_t pts_us);

    /* Force an IDR by restarting the encoder. */
    void request_keyframe();

    bool alive() const;
    EncoderConfig config() const;
    VideoConfigInfo latest_config() const;

    struct Stats {
        uint64_t submitted = 0;
        uint64_t dropped_input = 0;
        uint64_t encoded = 0;
    };
    Stats stats() const;

    /* Packed bytes per frame for a configuration (4 bytes per pixel). */
    static size_t frame_bytes(const EncoderConfig& cfg);

private:
    struct RawFrame {
        std::vector<uint8_t> data;
        int64_t pts_us = 0;
    };
    struct RunParams {
        EncoderConfig cfg;
        uint64_t generation = 0;
    };

    void stop_locked();
    bool start_locked(const EncoderConfig& cfg, std::string& error);
    void reader_main(const std::shared_ptr<RunParams>& params);
    void writer_main();
    void recycle(std::vector<uint8_t>&& frame);
    void invoke_config_sink(const VideoConfigInfo& info);
    void invoke_frame_sink(EncodedFrame&& frame);

    std::mutex lifecycle_;
    bool running_ = false;
    pid_t pid_ = -1;
    int stdin_fd_ = -1;
    int stdout_fd_ = -1;
    uint64_t generation_ = 0;
    EncoderConfig config_;
    std::string ffmpeg_path_ = "ffmpeg";

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<RawFrame> queue_;
    std::deque<int64_t> pending_pts_;
    static constexpr size_t kMaxQueuedFrames = 4;

    std::atomic<bool> stop_io_{false};
    std::atomic<bool> alive_{false};
    std::atomic<uint64_t> next_seq_{1};
    std::atomic<uint64_t> stat_submitted_{0};
    std::atomic<uint64_t> stat_dropped_{0};
    std::atomic<uint64_t> stat_encoded_{0};

    std::thread reader_thread_;
    std::thread writer_thread_;

    std::mutex sink_mutex_;
    FrameSink frame_sink_;
    ConfigSink config_sink_;
    RecycleSink recycle_sink_;

    mutable std::mutex config_mutex_;
    VideoConfigInfo latest_config_;
};

}  // namespace alr

#endif  // ALR_ENCODER_H
