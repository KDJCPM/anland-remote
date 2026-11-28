/*
 * GStreamer encoder.
 *
 * Packed frames from the capture thread are pushed into an `appsrc`; the
 * encoder (x264enc/x265enc) and parser run inside the bridge process, and a
 * reader thread pulls complete Annex-B access units from `appsink`.
 *
 * The in-process pipeline removes the old child-process/pipe design and lets
 * IDR requests use GStreamer's downstream force-key-unit event instead of
 * restarting the encoder.
 */
#ifndef ALR_ENCODER_H
#define ALR_ENCODER_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "types.h"

typedef struct _GstElement GstElement;
typedef struct _GstAppSink GstAppSink;
typedef struct _GstAppSrc GstAppSrc;

namespace alr {

struct EncoderConfig {
    Codec codec = Codec::H264;
    bool hdr = false;
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 12000;
    uint32_t gop = 30;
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

struct EncoderCapabilities {
    bool gstreamer_available = false;
    bool has_x264 = false;
    bool has_x265 = false;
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

    /* Initialise GStreamer and probe the needed plugins/elements once. */
    static EncoderCapabilities probe_gstreamer();

    /* Start (or restart) the in-process pipeline with a new configuration. */
    bool start(const EncoderConfig& cfg, std::string& error);
    void stop();

    /* Enqueue one packed raw frame. Non-blocking; appsrc is configured with a
     * small leaky queue so a slow encoder drops old frames instead of stalling
     * capture. */
    bool submit(std::vector<uint8_t>&& frame, int64_t pts_us);

    /* Request an IDR without restarting the encoder. */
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
    void stop_locked();
    bool start_locked(const EncoderConfig& cfg, std::string& error);
    void reader_main();
    bool handle_sample();
    void handle_access_unit(const uint8_t* data, size_t size, int64_t pts_us,
                            bool keyframe);
    void invoke_config_sink(const VideoConfigInfo& info);
    void invoke_frame_sink(EncodedFrame&& frame);

    std::mutex lifecycle_;
    bool running_ = false;
    uint64_t generation_ = 0;
    EncoderConfig config_;
    GstElement* pipeline_ = nullptr;
    GstElement* appsrc_element_ = nullptr;
    GstElement* appsink_element_ = nullptr;
    GstAppSrc* appsrc_ = nullptr;
    GstAppSink* appsink_ = nullptr;
    std::thread reader_thread_;

    bool skip_static_ = false;
    bool have_last_hash_ = false;
    bool force_keyframe_ = false;
    uint64_t last_hash_ = 0;
    int64_t last_submit_us_ = 0;

    std::atomic<bool> alive_{false};
    std::atomic<bool> stop_reader_{false};
    std::atomic<uint64_t> next_seq_{1};
    std::atomic<uint64_t> stat_submitted_{0};
    std::atomic<uint64_t> stat_dropped_{0};
    std::atomic<uint64_t> stat_encoded_{0};

    std::mutex sink_mutex_;
    FrameSink frame_sink_;
    ConfigSink config_sink_;
    RecycleSink recycle_sink_;

    mutable std::mutex config_mutex_;
    VideoConfigInfo latest_config_;
};

}  // namespace alr

#endif  // ALR_ENCODER_H
