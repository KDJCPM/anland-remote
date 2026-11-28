#include "encoder.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video-event.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include "log.h"

namespace alr {
namespace {

std::once_flag g_gst_init_once;
bool g_gst_ready = false;

void init_gstreamer_once() {
    std::call_once(g_gst_init_once, [] {
        GError* error = nullptr;
        g_gst_ready = gst_init_check(nullptr, nullptr, &error) != FALSE;
        if (!g_gst_ready) {
            logf("GStreamer: gst_init_check failed: %s",
                 error != nullptr ? error->message : "unknown error");
            if (error) g_error_free(error);
        }
    });
}

int64_t monotonic_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

/* Cheap sampled hash for the optional static-frame suppression.  It is not a
 * content hash; it only needs to notice typical desktop changes cheaply. */
uint64_t static_frame_hash(const uint8_t* data, size_t size) {
    uint64_t hash = 1469598103934665603ull;
    const size_t stride = 257;
    for (size_t i = 0; i < size; i += stride) {
        hash ^= data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

bool factory_available(const char* name) {
    GstElementFactory* factory = gst_element_factory_find(name);
    if (factory == nullptr) return false;
    gst_object_unref(factory);
    return true;
}

void append_start_code(std::vector<uint8_t>& out) {
    out.push_back(0);
    out.push_back(0);
    out.push_back(0);
    out.push_back(1);
}

/* Extract VPS/SPS/PPS NAL units from an Annex-B access unit. */
bool extract_extradata(const uint8_t* data, size_t size, Codec codec,
                       std::vector<uint8_t>& extra, bool& has_idr) {
    extra.clear();
    has_idr = false;
    size_t i = 0;
    while (i + 3 < size) {
        size_t start = SIZE_MAX;
        size_t prefix = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            start = i;
            prefix = 3;
        } else if (i + 4 < size && data[i] == 0 && data[i + 1] == 0 &&
                   data[i + 2] == 0 && data[i + 3] == 1) {
            start = i;
            prefix = 4;
        }
        if (start == SIZE_MAX) {
            ++i;
            continue;
        }
        const size_t nal_start = start + prefix;
        size_t nal_end = size;
        for (size_t j = nal_start; j + 3 <= size; ++j) {
            if (data[j] == 0 && data[j + 1] == 0 &&
                ((j + 2 < size && data[j + 2] == 1) ||
                 (j + 3 < size && data[j + 2] == 0 && data[j + 3] == 1))) {
                nal_end = j;
                break;
            }
        }
        if (nal_start < nal_end) {
            const uint8_t first = data[nal_start];
            bool keep = false;
            if (codec == Codec::H264) {
                const unsigned type = first & 0x1f;
                keep = (type == 7 || type == 8);
                if (type == 5) has_idr = true;
            } else {
                const unsigned type = (first >> 1) & 0x3f;
                keep = (type == 32 || type == 33 || type == 34);
                if (type >= 16 && type <= 21) has_idr = true;
            }
            if (keep) {
                append_start_code(extra);
                extra.insert(extra.end(), data + nal_start, data + nal_end);
            }
        }
        i = nal_end;
    }
    return !extra.empty();
}

}  // namespace

Encoder::~Encoder() { stop(); }

void Encoder::set_frame_sink(FrameSink sink) {
    std::lock_guard<std::mutex> lock(sink_mutex_);
    frame_sink_ = std::move(sink);
}
void Encoder::set_config_sink(ConfigSink sink) {
    std::lock_guard<std::mutex> lock(sink_mutex_);
    config_sink_ = std::move(sink);
}
void Encoder::set_recycle_sink(RecycleSink sink) {
    std::lock_guard<std::mutex> lock(sink_mutex_);
    recycle_sink_ = std::move(sink);
}

EncoderCapabilities Encoder::probe_gstreamer() {
    EncoderCapabilities caps;
    init_gstreamer_once();
    caps.gstreamer_available = g_gst_ready;
    if (g_gst_ready) {
        caps.has_x264 = factory_available("x264enc") &&
                        factory_available("h264parse") &&
                        factory_available("videoconvert");
        caps.has_x265 = factory_available("x265enc") &&
                        factory_available("h265parse") &&
                        factory_available("videoconvert");
        logf("GStreamer: ready (x264enc=%s x265enc=%s)", caps.has_x264 ? "yes" : "no",
             caps.has_x265 ? "yes" : "no");
        logf("GStreamer: hardware candidates vaapi=%s/%s nv=%s/%s v4l2=%s/%s",
             factory_available("vah264enc") ? "h264" : "-",
             factory_available("vah265enc") ? "h265" : "-",
             factory_available("nvh264enc") ? "h264" : "-",
             factory_available("nvh265enc") ? "h265" : "-",
             factory_available("v4l2h264enc") ? "h264" : "-",
             factory_available("v4l2h265enc") ? "h265" : "-");
    }
    return caps;
}

size_t Encoder::frame_bytes(const EncoderConfig& cfg) {
    return static_cast<size_t>(cfg.width) * cfg.height * 4u;
}

bool Encoder::alive() const { return alive_.load(); }

EncoderConfig Encoder::config() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_;
}

VideoConfigInfo Encoder::latest_config() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return latest_config_;
}

Encoder::Stats Encoder::stats() const {
    Stats out;
    out.submitted = stat_submitted_.load();
    out.dropped_input = stat_dropped_.load();
    out.encoded = stat_encoded_.load();
    return out;
}

bool Encoder::start(const EncoderConfig& cfg, std::string& error) {
    std::lock_guard<std::mutex> lock(lifecycle_);
    return start_locked(cfg, error);
}

void Encoder::stop() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    stop_locked();
}

bool Encoder::start_locked(const EncoderConfig& cfg, std::string& error) {
    stop_locked();
    init_gstreamer_once();
    if (!g_gst_ready) {
        error = "GStreamer is not available";
        return false;
    }
    if (cfg.width < 16 || cfg.height < 16 || cfg.width > 16384 ||
        cfg.height > 16384) {
        error = "invalid encoder geometry";
        return false;
    }
    if (cfg.fps == 0) {
        error = "invalid encoder fps";
        return false;
    }

    config_ = cfg;
    ++generation_;
    const char* skip_static = std::getenv("ALR_SKIP_STATIC");
    skip_static_ = skip_static != nullptr && *skip_static != '\0' &&
                   std::strcmp(skip_static, "0") != 0;
    have_last_hash_ = false;
    force_keyframe_ = true;
    {
        std::lock_guard<std::mutex> clock(config_mutex_);
        latest_config_ = VideoConfigInfo{};
        latest_config_.codec = cfg.codec;
        latest_config_.hdr = cfg.hdr;
        latest_config_.width = cfg.width;
        latest_config_.height = cfg.height;
        latest_config_.fps = cfg.fps;
        latest_config_.bitrate_kbps = cfg.bitrate_kbps;
        latest_config_.generation = generation_;
    }

    char desc[1024];
    if (cfg.codec == Codec::HEVC) {
        std::snprintf(desc, sizeof(desc),
                      "appsrc name=src is-live=true format=time block=false "
                      "max-buffers=3 leaky-type=downstream ! videoconvert ! "
                      "video/x-raw,format=I420_10LE,width=%u,height=%u,framerate=%u/1 ! "
                      "x265enc name=enc tune=zerolatency speed-preset=ultrafast "
                      "bitrate=%u key-int-max=%u ! "
                      "video/x-h265,stream-format=byte-stream,alignment=au ! "
                      "h265parse config-interval=-1 ! "
                      "appsink name=sink sync=false emit-signals=false max-buffers=3 drop=true",
                      cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps,
                      cfg.gop == 0 ? 30u : cfg.gop);
    } else {
        std::snprintf(desc, sizeof(desc),
                      "appsrc name=src is-live=true format=time block=false "
                      "max-buffers=3 leaky-type=downstream ! videoconvert ! "
                      "video/x-raw,format=I420,width=%u,height=%u,framerate=%u/1 ! "
                      "x264enc name=enc tune=zerolatency speed-preset=ultrafast "
                      "bitrate=%u key-int-max=%u bframes=0 aud=true ! "
                      "video/x-h264,stream-format=byte-stream,alignment=au ! "
                      "h264parse config-interval=-1 ! "
                      "appsink name=sink sync=false emit-signals=false max-buffers=3 drop=true",
                      cfg.width, cfg.height, cfg.fps, cfg.bitrate_kbps,
                      cfg.gop == 0 ? 30u : cfg.gop);
    }

    GError* gerror = nullptr;
    pipeline_ = gst_parse_launch(desc, &gerror);
    if (pipeline_ == nullptr) {
        error = std::string("gst_parse_launch failed: ") +
                (gerror != nullptr ? gerror->message : "unknown error");
        if (gerror) g_error_free(gerror);
        return false;
    }
    if (gerror != nullptr) {
        /* Non-fatal parse warnings are common (e.g. delayed linking). */
        g_error_free(gerror);
    }

    appsrc_element_ = gst_bin_get_by_name(GST_BIN(pipeline_), "src");
    appsink_element_ = gst_bin_get_by_name(GST_BIN(pipeline_), "sink");
    GstElement* enc = gst_bin_get_by_name(GST_BIN(pipeline_), "enc");
    if (appsrc_element_ == nullptr || appsink_element_ == nullptr || enc == nullptr) {
        if (enc) gst_object_unref(enc);
        error = "GStreamer pipeline is missing appsrc/appsink/encoder";
        stop_locked();
        return false;
    }
    appsrc_ = GST_APP_SRC(appsrc_element_);
    appsink_ = GST_APP_SINK(appsink_element_);

    GstCaps* caps = gst_caps_new_simple(
        "video/x-raw",
        "format", G_TYPE_STRING, cfg.hdr ? "BGR10A2_LE" : "BGRA",
        "width", G_TYPE_INT, static_cast<int>(cfg.width),
        "height", G_TYPE_INT, static_cast<int>(cfg.height),
        "framerate", GST_TYPE_FRACTION, static_cast<int>(cfg.fps), 1, nullptr);
    gst_app_src_set_caps(appsrc_, caps);
    gst_caps_unref(caps);
    g_object_set(G_OBJECT(appsrc_), "max-bytes",
                 static_cast<guint64>(frame_bytes(cfg)) * 3u, nullptr);
    if (cfg.codec == Codec::HEVC) {
        g_object_set(G_OBJECT(enc), "option-string",
                     "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc",
                     nullptr);
    }
    gst_object_unref(enc);

    const GstStateChangeReturn state = gst_element_set_state(pipeline_, GST_STATE_PLAYING);
    if (state == GST_STATE_CHANGE_FAILURE) {
        error = "GStreamer pipeline failed to start";
        stop_locked();
        return false;
    }

    stop_reader_.store(false);
    alive_.store(true);
    running_ = true;
    reader_thread_ = std::thread(&Encoder::reader_main, this);
    logf("GStreamer encoder started: %s %ux%u@%u %ukbps",
         cfg.codec == Codec::HEVC ? "hevc" : "h264", cfg.width, cfg.height,
         cfg.fps, cfg.bitrate_kbps);
    return true;
}

void Encoder::stop_locked() {
    stop_reader_.store(true);
    alive_.store(false);
    if (appsrc_ != nullptr) {
        gst_app_src_end_of_stream(appsrc_);
    }
    if (pipeline_ != nullptr) {
        gst_element_set_state(pipeline_, GST_STATE_NULL);
    }
    if (reader_thread_.joinable()) reader_thread_.join();
    if (appsink_ != nullptr) {
        gst_object_unref(GST_OBJECT_CAST(appsink_));
        appsink_ = nullptr;
        appsink_element_ = nullptr;
    }
    if (appsrc_ != nullptr) {
        gst_object_unref(GST_OBJECT_CAST(appsrc_));
        appsrc_ = nullptr;
        appsrc_element_ = nullptr;
    }
    if (pipeline_ != nullptr) {
        gst_object_unref(GST_OBJECT_CAST(pipeline_));
        pipeline_ = nullptr;
    }
    if (running_) logf("GStreamer encoder stopped");
    running_ = false;
}

bool Encoder::submit(std::vector<uint8_t>&& frame, int64_t pts_us) {
    stat_submitted_.fetch_add(1);
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (!running_ || appsrc_ == nullptr) {
        stat_dropped_.fetch_add(1);
        return false;
    }
    const size_t expected = frame_bytes(config_);
    if (frame.size() != expected) {
        if (frame.size() < expected) return false;
        frame.resize(expected);
    }
    if (skip_static_) {
        const uint64_t hash = static_frame_hash(frame.data(), frame.size());
        const int64_t now = monotonic_us();
        /* Always submit when an IDR was requested, and keep one frame every
         * 500 ms so GStreamer cannot stall waiting for input. */
        if (!force_keyframe_ && have_last_hash_ && hash == last_hash_ &&
            now - last_submit_us_ < 500000) {
            stat_dropped_.fetch_add(1);
            return true;
        }
        last_hash_ = hash;
        have_last_hash_ = true;
        last_submit_us_ = now;
    }
    force_keyframe_ = false;
    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, frame.size(), nullptr);
    if (buffer == nullptr) {
        stat_dropped_.fetch_add(1);
        return false;
    }
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(buffer);
        stat_dropped_.fetch_add(1);
        return false;
    }
    std::memcpy(map.data, frame.data(), frame.size());
    gst_buffer_unmap(buffer, &map);
    GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(pts_us) * 1000ull;
    GST_BUFFER_DURATION(buffer) =
        gst_util_uint64_scale_int(GST_SECOND, 1, static_cast<int>(config_.fps));
    const GstFlowReturn ret = gst_app_src_push_buffer(appsrc_, buffer);
    if (ret != GST_FLOW_OK) {
        stat_dropped_.fetch_add(1);
        return false;
    }
    return true;
}

void Encoder::request_keyframe() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (!running_ || appsrc_element_ == nullptr) return;
    force_keyframe_ = true;
    GstEvent* event = gst_video_event_new_downstream_force_key_unit(
        GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE, TRUE, 0);
    if (event == nullptr) return;
    if (!gst_element_send_event(appsrc_element_, event)) {
        gst_event_unref(event);
        logf("GStreamer: force-key-unit event was not accepted");
    }
}

bool Encoder::handle_sample() {
    GstSample* sample = gst_app_sink_try_pull_sample(appsink_, 100 * GST_MSECOND);
    if (sample == nullptr) {
        if (gst_app_sink_is_eos(appsink_)) {
            logf("GStreamer: appsink EOS");
            alive_.store(false);
        }
        return false;
    }
    GstBuffer* buffer = gst_sample_get_buffer(sample);
    if (buffer != nullptr) {
        GstMapInfo map;
        if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            const bool key = !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
            GstClockTime pts = GST_BUFFER_PTS(buffer);
            if (!GST_CLOCK_TIME_IS_VALID(pts)) pts = GST_CLOCK_TIME_NONE;
            const int64_t pts_us = GST_CLOCK_TIME_IS_VALID(pts)
                                       ? static_cast<int64_t>(pts / 1000ull)
                                       : -1;
            handle_access_unit(map.data, map.size, pts_us, key);
            gst_buffer_unmap(buffer, &map);
        }
    }
    gst_sample_unref(sample);
    return true;
}

void Encoder::handle_access_unit(const uint8_t* data, size_t size, int64_t pts_us,
                                 bool keyframe) {
    if (data == nullptr || size == 0) return;
    std::vector<uint8_t> extra;
    bool has_idr = false;
    if (extract_extradata(data, size, config_.codec, extra, has_idr)) {
        std::lock_guard<std::mutex> clock(config_mutex_);
        latest_config_.extradata = std::move(extra);
        latest_config_.generation = generation_;
    }
    if (has_idr) keyframe = true;

    if (keyframe) {
        VideoConfigInfo info;
        {
            std::lock_guard<std::mutex> clock(config_mutex_);
            info = latest_config_;
        }
        if (!info.extradata.empty()) invoke_config_sink(info);
    }

    EncodedFrame frame;
    frame.seq = next_seq_.fetch_add(1);
    frame.pts_us = pts_us >= 0 ? pts_us : 0;
    frame.keyframe = keyframe;
    frame.hdr = config_.hdr;
    frame.width = config_.width;
    frame.height = config_.height;
    frame.config_generation = generation_;
    frame.data.assign(data, data + size);
    stat_encoded_.fetch_add(1);
    invoke_frame_sink(std::move(frame));
}

void Encoder::reader_main() {
    while (!stop_reader_.load()) {
        if (!handle_sample()) {
            if (!alive_.load()) break;
        }
    }
    if (appsink_ != nullptr) {
        while (handle_sample()) {}
    }
}

void Encoder::invoke_config_sink(const VideoConfigInfo& info) {
    ConfigSink sink;
    {
        std::lock_guard<std::mutex> lock(sink_mutex_);
        sink = config_sink_;
    }
    if (sink) sink(info);
}

void Encoder::invoke_frame_sink(EncodedFrame&& frame) {
    FrameSink sink;
    {
        std::lock_guard<std::mutex> lock(sink_mutex_);
        sink = frame_sink_;
    }
    if (sink) sink(std::move(frame));
}

}  // namespace alr
