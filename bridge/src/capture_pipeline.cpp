#include "capture_pipeline.h"

#include <drm_fourcc.h>
#include <gbm.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "anland_consumer_c.h"
#include "log.h"

namespace alr {
namespace {

int64_t now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

bool wait_fence(int fd, int timeout_ms) {
    if (fd < 0) return false;
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int result;
    do {
        result = ::poll(&pfd, 1, timeout_ms);
    } while (result < 0 && errno == EINTR);
    return result > 0;
}

PipelineConfig normalize_config(PipelineConfig cfg) {
    if (cfg.width == 0) cfg.width = PipelineConfig::kDefaultWidth;
    if (cfg.height == 0) cfg.height = PipelineConfig::kDefaultHeight;
    if (cfg.width > 7680) cfg.width = 7680;
    if (cfg.height > 4320) cfg.height = 4320;
    cfg.width &= ~1u;   /* H.264/H.265 4:2:0 needs even dimensions */
    cfg.height &= ~1u;
    if (cfg.width < 16) cfg.width = 16;
    if (cfg.height < 16) cfg.height = 16;
    if (cfg.fps == 0) cfg.fps = PipelineConfig::kDefaultFps;
    if (cfg.fps > 240) cfg.fps = 240;
    if (cfg.bitrate_kbps == 0) cfg.bitrate_kbps = PipelineConfig::kDefaultBitrateKbps;
    if (cfg.refresh_mhz == 0) cfg.refresh_mhz = PipelineConfig::kDefaultRefreshMhz;
    return cfg;
}

EncoderConfig to_encoder_config(const PipelineConfig& cfg) {
    EncoderConfig out;
    out.codec = cfg.codec;
    out.hdr = cfg.hdr;
    out.width = cfg.width;
    out.height = cfg.height;
    out.fps = cfg.fps;
    out.bitrate_kbps = cfg.bitrate_kbps;
    out.gop = 60;
    return out;
}

uint32_t packed_pixel(bool hdr, uint8_t r, uint8_t g, uint8_t b) {
    if (hdr) {
        /* x2bgr10le: R in the low 10 bits, G next, B next, 2-bit X on top. */
        uint32_t rr = static_cast<uint32_t>(r) * 1023u / 255u;
        uint32_t gg = static_cast<uint32_t>(g) * 1023u / 255u;
        uint32_t bb = static_cast<uint32_t>(b) * 1023u / 255u;
        return rr | (gg << 10) | (bb << 20) | (0x3u << 30);
    }
    /* bgra in memory: low byte B, then G, R, X. */
    return static_cast<uint32_t>(b) | (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(r) << 16) | (0xFFu << 24);
}

void fill_test_pattern(uint8_t* data, uint32_t width, uint32_t height, bool hdr,
                       uint64_t frame_index) {
    static const uint8_t bars[8][3] = {
        {255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
        {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0},
    };
    const uint32_t bar_width = width / 8 > 0 ? width / 8 : 1;
    const uint32_t stripe = static_cast<uint32_t>((frame_index * 17) % width);
    uint32_t* pixels = reinterpret_cast<uint32_t*>(data);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t index = x / bar_width;
            if (index > 7) index = 7;
            uint8_t r = bars[index][0];
            uint8_t g = bars[index][1];
            uint8_t b = bars[index][2];
            if (x >= stripe && x < stripe + 24) {
                r = g = b = 255;
            }
            /* Moving horizontal band so the encoder always sees motion. */
            uint32_t band = (y + static_cast<uint32_t>(frame_index * 7)) % height;
            if (band < 8) {
                r = 255;
                g = 128;
                b = 0;
            }
            pixels[static_cast<size_t>(y) * width + x] = packed_pixel(hdr, r, g, b);
        }
    }
}

}  // namespace

CapturePipeline::CapturePipeline(std::string sock_path, Encoder& encoder)
    : sock_path_(std::move(sock_path)), encoder_(encoder) {
    pending_ = normalize_config(PipelineConfig{});
}

CapturePipeline::~CapturePipeline() {
    stop();
    /* The recycle callback captures `this`; drop it before member destruction. */
    encoder_.set_recycle_sink(nullptr);
}

void CapturePipeline::set_hooks(Hooks hooks) { hooks_ = std::move(hooks); }

bool CapturePipeline::preflight(std::string& error) {
    return gbm_.open(error);
}

void CapturePipeline::start(const PipelineConfig& initial) {
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        pending_ = normalize_config(initial);
        ++pending_generation_;
        stop_.store(false);
        stopping_ = false;
    }
    encoder_.set_recycle_sink([this](std::vector<uint8_t>&& frame) {
        recycle_frame(std::move(frame));
    });
    thread_ = std::thread(&CapturePipeline::thread_main, this);
}

void CapturePipeline::stop() {
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        stopping_ = true;
    }
    stop_.store(true);
    cfg_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    teardown_consumer();
    encoder_.stop();
    if (gbm_.is_open()) {
        gbm_.release(buffers_);
        gbm_.close();
    }
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        frame_pool_.clear();
    }
}

uint64_t CapturePipeline::request_config(const PipelineConfig& cfg) {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    pending_ = normalize_config(cfg);
    ++pending_generation_;
    cfg_cv_.notify_all();
    return pending_generation_;
}

bool CapturePipeline::wait_config(uint64_t generation, int timeout_ms,
                                  PipelineConfig& applied, std::string& error) {
    std::unique_lock<std::mutex> lock(cfg_mutex_);
    const bool signalled = cfg_cv_.wait_for(
        lock, std::chrono::milliseconds(timeout_ms),
        [this, generation] { return stopping_ || applied_generation_ >= generation; });
    if (stopping_ || stop_.load()) {
        error = "bridge is shutting down";
        applied = applied_;
        return false;
    }
    if (!signalled || applied_generation_ < generation) {
        error = "configuration change timed out";
        applied = applied_;
        return false;
    }
    applied = applied_;
    error = applied_error_;
    return applied_ok_;
}

PipelineConfig CapturePipeline::applied_config() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return applied_;
}

uint64_t CapturePipeline::applied_generation() const {
    std::lock_guard<std::mutex> lock(cfg_mutex_);
    return applied_generation_;
}

void CapturePipeline::report_state(const PipelineConfig& cfg, bool ok,
                                   const std::string& error) {
    Hooks hooks = hooks_;
    if (hooks.on_state) hooks.on_state(cfg, ok, error);
}

void CapturePipeline::mark_applied(uint64_t generation, const PipelineConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        applied_ = cfg;
        applied_generation_ = generation;
        applied_ok_ = true;
        applied_error_.clear();
    }
    cfg_cv_.notify_all();
    report_state(cfg, true, std::string());
}

void CapturePipeline::mark_failed(uint64_t generation, const PipelineConfig& cfg,
                                  const std::string& error) {
    {
        std::lock_guard<std::mutex> lock(cfg_mutex_);
        applied_ = cfg;
        applied_generation_ = generation;
        applied_ok_ = false;
        applied_error_ = error;
    }
    cfg_cv_.notify_all();
    report_state(cfg, false, error);
}

bool CapturePipeline::interruptible_sleep(uint32_t milliseconds, uint64_t generation) {
    const uint32_t step = 25;
    uint32_t slept = 0;
    while (!stop_.load() && slept < milliseconds) {
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pending_generation_ != generation) return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
        slept += step;
    }
    return stop_.load();
}

std::vector<uint8_t> CapturePipeline::acquire_frame(size_t bytes) {
    std::vector<uint8_t> frame;
    {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        if (!frame_pool_.empty()) {
            frame = std::move(frame_pool_.back());
            frame_pool_.pop_back();
        }
    }
    if (frame.size() != bytes) frame.resize(bytes);
    return frame;
}

void CapturePipeline::recycle_frame(std::vector<uint8_t>&& frame) {
    if (frame.empty()) return;
    std::lock_guard<std::mutex> lock(pool_mutex_);
    if (frame_pool_.size() < kMaxPooledFrames)
        frame_pool_.push_back(std::move(frame));
}

void CapturePipeline::fallback_callback(void* userdata) {
    auto* self = static_cast<CapturePipeline*>(userdata);
    if (self != nullptr) self->fallback_.store(true);
}

void CapturePipeline::exit_fallback_callback(void* userdata) {
    auto* self = static_cast<CapturePipeline*>(userdata);
    if (self != nullptr) self->fallback_.store(false);
}

bool CapturePipeline::setup_consumer(const PipelineConfig& cfg) {
    if (!gbm_.is_open()) {
        logf("capture: DRM/GBM device is not open");
        return false;
    }
    display_ctx* ctx = nullptr;
    if (connect_to_deamon(&ctx, sock_path_.c_str()) < 0) {
        logf("capture: cannot connect to Anland daemon socket '%s'", sock_path_.c_str());
        return false;
    }

    /* The vendored library starts each connection in its internal fallback
     * state and only becomes active once the daemon has acknowledged the buffer
     * handoff (select_dmabuf() drives that transition). Mirror that state so the
     * capture loop can tell "no buffer selected yet" apart from "the producer
     * sent a frame without a render fence". */
    fallback_.store(true);
    set_fallback_callback(ctx, &CapturePipeline::fallback_callback, this);
    set_exit_fallback_callback(ctx, &CapturePipeline::exit_fallback_callback, this);

    const uint32_t anland_format =
        cfg.hdr ? kAnlandFormatRgba1010102 : kAnlandFormatBgra8888;
    if (set_screen_info(ctx, cfg.width, cfg.height, anland_format, cfg.refresh_mhz) < 0) {
        logf("capture: set_screen_info(%ux%u) failed", cfg.width, cfg.height);
        disconnect(ctx);
        return false;
    }

    const uint32_t drm_format = cfg.hdr ? DRM_FORMAT_ABGR2101010 : DRM_FORMAT_XRGB8888;
    std::string error;
    std::vector<GbmDevice::Buffer> new_buffers;
    if (!gbm_.allocate(cfg.width, cfg.height, drm_format, kNumCaptureBuffers,
                       new_buffers, error)) {
        logf("capture: %s", error.c_str());
        disconnect(ctx);
        return false;
    }

    std::vector<int> fds(new_buffers.size(), -1);
    std::vector<struct buf_info> infos(new_buffers.size());
    bool ok = true;
    for (size_t i = 0; i < new_buffers.size(); ++i) {
        fds[i] = gbm_bo_get_fd(new_buffers[i].bo);
        if (fds[i] < 0) {
            logf("capture: gbm_bo_get_fd failed for buffer %zu", i);
            ok = false;
            break;
        }
        std::memset(&infos[i], 0, sizeof(infos[i]));
        infos[i].stride = new_buffers[i].stride;
        infos[i].width = cfg.width;
        infos[i].height = cfg.height;
        infos[i].format = anland_format;
        uint64_t modifier = gbm_bo_get_modifier(new_buffers[i].bo);
        if (modifier == DRM_FORMAT_MOD_INVALID) modifier = DRM_FORMAT_MOD_LINEAR;
        infos[i].modifier = modifier;
        infos[i].offset = 0;
    }

    if (ok) {
        if (push_dmabufs(ctx, fds.data(), infos.data(),
                         static_cast<int>(new_buffers.size())) < 0) {
            logf("capture: push_dmabufs failed");
            ok = false;
        }
    }

    if (!ok) {
        /* gbm_bo_get_fd() returns a borrowed descriptor; releasing the BOs is
         * enough to close nothing extra. */
        gbm_.release(new_buffers);
        disconnect(ctx);
        return false;
    }

    {
        std::unique_lock<std::shared_mutex> lock(gate_);
        ctx_ = ctx;
        buffers_ = std::move(new_buffers);
        buffer_count_ = static_cast<uint32_t>(buffers_.size());
    }
    logf("capture: connected to %s, %ux%u@%u.%03uHz %s, %u linear dmabufs", sock_path_.c_str(),
         cfg.width, cfg.height, cfg.refresh_mhz / 1000, cfg.refresh_mhz % 1000,
         cfg.hdr ? "HDR" : "SDR", buffer_count_);
    return true;
}

void CapturePipeline::teardown_consumer() {
    struct display_ctx* ctx = nullptr;
    std::vector<GbmDevice::Buffer> buffers;
    {
        std::unique_lock<std::shared_mutex> lock(gate_);
        ctx = ctx_;
        ctx_ = nullptr;
        buffers = std::move(buffers_);
        buffers_.clear();
        buffer_count_ = 0;
    }
    if (ctx != nullptr) disconnect(ctx);
    gbm_.release(buffers);
}

bool CapturePipeline::run_capture(const PipelineConfig& cfg, uint64_t generation) {
    const size_t row_bytes = static_cast<size_t>(cfg.width) * 4u;
    const size_t frame_bytes = row_bytes * cfg.height;
    int index = 0;

    while (!stop_.load()) {
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pending_generation_ != generation) return true;
        }
        /* Do NOT treat the library's initial fallback state as a failure here:
         * select_dmabuf() below is what drives the fallback -> active handshake
         * (FDS_READY from the daemon).  Returning early here made the bridge
         * reconnect forever as soon as it saw the initial state. */
        if (buffer_count_ == 0 || buffers_.size() < static_cast<size_t>(buffer_count_)) {
            logf("capture: buffer set disappeared");
            return false;
        }

        int fence = -1;
        int select_result = 0;
        bool selected = false;
        {
            std::shared_lock<std::shared_mutex> lock(gate_);
            if (ctx_ == nullptr) return false;
            /* While the consumer is in its (re)connect handshake select_dmabuf()
             * drives the fallback->active transition; it returns success without
             * selecting anything until the daemon is ready. */
            select_result = ::select_dmabuf(ctx_, index);
            if (select_result == 0) {
                if (fallback_.load()) {
                    selected = false;
                } else {
                    selected = true;
                    fence = ::refresh_done(ctx_);
                }
            }
        }
        if (select_result < 0) {
            logf("capture: select_dmabuf(%d) failed", index);
            return false;
        }
        if (!selected) {
            if (stop_.load()) return true;
            if (!fallback_.load()) continue; /* transitioned while polling */
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (fence < 0 && fallback_.load()) {
            /* The library re-deposits its fds and can leave fallback by itself on
             * the next select_dmabuf(); keep the same consumer instead of tearing
             * it down.  Recreating it would churn the daemon/producer pairing and
             * can cause a reconnect storm. */
            logf("capture: Anland consumer fell back; waiting for re-handshake");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (fence >= 0) {
            const bool ready = wait_fence(fence, 1000);
            ::close(fence);
            if (!ready) {
                /* The producer may still be writing this buffer.  Never encode
                 * a torn frame; skip it and advance to the next buffer. */
                logf("capture: render fence wait timed out; dropping frame");
                index = (index + 1) % static_cast<int>(buffer_count_);
                continue;
            }
        }

        const GbmDevice::Buffer& buffer = buffers_[static_cast<size_t>(index)];
        if (buffer.map == nullptr || buffer.stride < row_bytes) {
            logf("capture: buffer %d is not mappable", index);
            return false;
        }
        std::vector<uint8_t> frame = acquire_frame(frame_bytes);
        const uint8_t* source = static_cast<const uint8_t*>(buffer.map);
        for (uint32_t row = 0; row < cfg.height; ++row) {
            std::memcpy(frame.data() + static_cast<size_t>(row) * row_bytes,
                        source + static_cast<size_t>(row) * buffer.stride, row_bytes);
        }
        index = (index + 1) % static_cast<int>(buffer_count_);

        if (!encoder_.submit(std::move(frame), now_us())) {
            if (!encoder_.alive()) {
                logf("capture: encoder died; restarting");
                return false;
            }
        }
        if (!encoder_.alive()) {
            logf("capture: encoder died; restarting");
            return false;
        }
    }
    return true;
}

bool CapturePipeline::run_test_pattern(const PipelineConfig& cfg, uint64_t generation) {
    const size_t frame_bytes = static_cast<size_t>(cfg.width) * cfg.height * 4u;
    const int64_t frame_us = 1000000 / static_cast<int64_t>(cfg.fps == 0 ? 60 : cfg.fps);
    int64_t next_deadline = now_us();
    uint64_t index = 0;
    logf("capture: test pattern %ux%u@%u %s", cfg.width, cfg.height, cfg.fps,
         cfg.hdr ? "HDR" : "SDR");
    while (!stop_.load()) {
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            if (pending_generation_ != generation) return true;
        }
        std::vector<uint8_t> frame = acquire_frame(frame_bytes);
        fill_test_pattern(frame.data(), cfg.width, cfg.height, cfg.hdr, index++);
        encoder_.submit(std::move(frame), now_us());
        if (!encoder_.alive()) {
            logf("capture: encoder died; restarting");
            return false;
        }
        next_deadline += frame_us;
        int64_t delay = next_deadline - now_us();
        if (delay < 0) {
            next_deadline = now_us();
            delay = 0;
        }
        while (delay > 0 && !stop_.load()) {
            int64_t chunk = delay > 5000 ? 5000 : delay;
            std::this_thread::sleep_for(std::chrono::microseconds(chunk));
            delay = next_deadline - now_us();
        }
    }
    return true;
}

void CapturePipeline::thread_main() {
    uint32_t backoff_ms = 100;
    if (!gbm_.is_open()) {
        std::string error;
        if (!gbm_.open(error)) {
            logf("capture: %s", error.c_str());
            PipelineConfig cfg;
            uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> lock(cfg_mutex_);
                cfg = pending_;
                generation = pending_generation_;
            }
            mark_failed(generation, cfg, error);
            return;
        }
    }

    while (!stop_.load()) {
        PipelineConfig cfg;
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(cfg_mutex_);
            cfg = pending_;
            generation = pending_generation_;
        }

        /* Start/restart the encoder when its parameters changed. */
        if (!encoder_started_ || !(encoder_config_ == cfg)) {
            encoder_.stop();
            encoder_started_ = false;
            std::string error;
            if (!encoder_.start(to_encoder_config(cfg), error)) {
                logf("capture: encoder start failed: %s", error.c_str());
                mark_failed(generation, cfg, "encoder start failed: " + error);
                interruptible_sleep(1000, generation);
                continue;
            }
            encoder_started_ = true;
            encoder_config_ = cfg;
        }

        /* (Re)connect the Anland consumer when geometry/HDR/source changed.
         * The daemon validates screen_info per connection, so a different
         * resolution means a fresh connection. */
        if (cfg.test_pattern) {
            teardown_consumer();
        } else if (ctx_ == nullptr || !consumer_config_.same_consumer_geometry(cfg)) {
            teardown_consumer();
            if (!setup_consumer(cfg)) {
                logf("capture: consumer setup failed; retrying in %u ms", backoff_ms);
                mark_failed(generation, cfg, "cannot connect to the Anland daemon");
                if (interruptible_sleep(backoff_ms, generation)) {
                    if (stop_.load()) break;
                    backoff_ms = 100;
                    continue;
                }
                backoff_ms = backoff_ms < 2000 ? backoff_ms * 2 : 2000;
                continue;
            }
            consumer_config_ = cfg;
            backoff_ms = 100;
        }

        mark_applied(generation, cfg);

        const bool run_ok = cfg.test_pattern ? run_test_pattern(cfg, generation)
                                             : run_capture(cfg, generation);
        if (stop_.load()) break;
        if (!run_ok) {
            if (!encoder_.alive()) {
                encoder_started_ = false;
                logf("capture: encoder process exited; restarting");
                if (interruptible_sleep(100, generation)) continue;
                continue;
            }
            /* Consumer loss: drop the connection and retry with backoff. */
            teardown_consumer();
            consumer_config_ = PipelineConfig{};
            if (interruptible_sleep(backoff_ms, generation)) {
                if (stop_.load()) break;
                backoff_ms = 100;
                continue;
            }
            backoff_ms = backoff_ms < 2000 ? backoff_ms * 2 : 2000;
        }
    }

    teardown_consumer();
    encoder_.stop();
    encoder_started_ = false;
}

bool CapturePipeline::poll_output(int timeout_ms, const OutputEventFn& handler) {
    std::shared_lock<std::shared_mutex> lock(gate_);
    if (ctx_ == nullptr) return false;
    struct OutputEvent event;
    std::memset(&event, 0, sizeof(event));
    const int result = ::poll_output_event(ctx_, &event, timeout_ms);
    if (result < 0) {
        /* poll_output_event already marks the library's fallback state on a
         * transport error/HUP.  The capture loop drives the re-handshake; do not
         * force an extra reconnect from this thread. */
        logf("output: Anland data channel desync/error");
        return false;
    }
    if (result == 0) return false;

    if (event.type == OUTPUT_TYPE_CLIPBOARD) {
        const uint64_t size = event.clipboard.size;
        std::vector<uint8_t> payload;
        if (size <= kMaxClipboardBytes) {
            payload.resize(static_cast<size_t>(size));
            if (size > 0) {
                if (::poll_output_event_extend_data(ctx_, payload.data(), payload.size(),
                                                  2000) <= 0) {
                    logf("output: failed to read clipboard payload (%llu bytes)",
                         static_cast<unsigned long long>(size));
                    payload.clear();
                }
            }
        } else {
            /* Keep the framed stream in sync but never allocate attacker-sized
             * buffers: drain in bounded chunks and drop the payload. */
            logf("output: dropping oversized clipboard payload (%llu bytes)",
                 static_cast<unsigned long long>(size));
            uint64_t remaining = size;
            std::vector<uint8_t> chunk(1024 * 1024);
            while (remaining > 0) {
                size_t want = remaining > chunk.size() ? chunk.size()
                                                       : static_cast<size_t>(remaining);
                if (::poll_output_event_extend_data(ctx_, chunk.data(), want, 2000) <= 0)
                    break;
                remaining -= want;
            }
        }
        if (handler) handler(event, payload);
        return true;
    }

    const std::vector<uint8_t> empty;
    bool handled = false;
    if (handler) handled = handler(event, empty);
    if (!handled) ::handle_unhandled_event(ctx_, &event);
    return true;
}

bool CapturePipeline::push_input_batch(const InputBatch& batch) {
    std::shared_lock<std::shared_mutex> lock(gate_);
    if (ctx_ == nullptr || batch.events.empty()) return false;
    const size_t count = batch.events.size();
    for (size_t i = 0; i < count; ++i) {
        struct InputEvent event = batch.events[i];
        const bool last = (i + 1 == count);
        if (last && batch.has_payload) {
            if (event.type == INPUT_TYPE_TEXT_INPUT)
                event.text_input.size = static_cast<uint32_t>(batch.payload.size());
            else if (event.type == INPUT_TYPE_CLIPBOARD)
                event.clipboard.size = static_cast<uint32_t>(batch.payload.size());
            ::push_input_event_with_length(ctx_, &event,
                                          const_cast<uint8_t*>(batch.payload.data()),
                                          batch.payload.size());
        } else {
            ::push_input_event(ctx_, &event);
        }
    }
    return true;
}

bool CapturePipeline::request_keyframe() {
    if (!encoder_.alive()) return false;
    encoder_.request_keyframe();
    return encoder_.alive();
}

}  // namespace alr
