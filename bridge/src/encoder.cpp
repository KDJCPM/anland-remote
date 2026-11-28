#include "encoder.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "log.h"

namespace alr {
namespace {

constexpr size_t kMaxExtradataBytes = 64 * 1024;
constexpr size_t kMaxParseBuffer = 16u * 1024u * 1024u;

constexpr size_t kNpos = static_cast<size_t>(-1);

size_t find_start_code(const std::vector<uint8_t>& buf, size_t from) {
    if (buf.size() < 3) return kNpos;
    for (size_t i = from; i + 2 < buf.size(); ++i) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) return i;
    }
    return kNpos;
}

std::string env_or(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return fallback;
    return std::string(value);
}

int waitpid_timeout(pid_t pid, int timeout_ms, int* out_status) {
    int waited_ms = 0;
    while (waited_ms <= timeout_ms) {
        int status = 0;
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            if (out_status != nullptr) *out_status = status;
            return 1;
        }
        if (r < 0 && errno != EINTR) return -1;
        ::usleep(10 * 1000);
        waited_ms += 10;
    }
    return 0;
}

/* Run an executable with a captured stdout pipe. Returns true when the program
 * could be spawned and exited successfully. */
bool run_capture(const std::vector<std::string>& argv, std::string& output) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) return false;
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return false;
    }
    if (pid == 0) {
        ::dup2(fds[1], STDOUT_FILENO);
        ::close(fds[0]);
        ::close(fds[1]);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::signal(SIGPIPE, SIG_DFL);
        std::vector<char*> args;
        args.reserve(argv.size() + 1);
        for (const std::string& a : argv)
            args.push_back(const_cast<char*>(a.c_str()));
        args.push_back(nullptr);
        ::execvp(args[0], args.data());
        ::_exit(127);
    }
    ::close(fds[1]);
    char chunk[8192];
    for (;;) {
        ssize_t n = ::read(fds[0], chunk, sizeof(chunk));
        if (n > 0) {
            output.append(chunk, static_cast<size_t>(n));
            if (output.size() > (1u << 20)) break;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    ::close(fds[0]);
    int status = 0;
    pid_t r;
    do {
        r = ::waitpid(pid, &status, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* ------------------------------------------------------------------ */
/* Annex-B access-unit parser.                                         */
/* ------------------------------------------------------------------ */
class AnnexBParser {
public:
    AnnexBParser(const EncoderConfig& cfg, uint64_t generation,
                 std::function<void(const VideoConfigInfo&)> config_sink,
                 std::function<void(EncodedFrame&&)> frame_sink,
                 std::function<int64_t()> pts_provider,
                 std::atomic<uint64_t>* seq_counter)
        : cfg_(cfg),
          generation_(generation),
          config_sink_(std::move(config_sink)),
          frame_sink_(std::move(frame_sink)),
          pts_provider_(std::move(pts_provider)),
          seq_counter_(seq_counter),
          frame_us_(cfg.fps != 0 ? 1000000 / cfg.fps : 16666) {}

    bool feed(const uint8_t* data, size_t size) {
        buf_.insert(buf_.end(), data, data + size);
        scan();
        compact();
        if (buf_.size() > kMaxParseBuffer) {
            logf("ffmpeg: Annex-B parser buffer exceeded %zu bytes, restarting encoder",
                 kMaxParseBuffer);
            return false;
        }
        return true;
    }

private:
    bool is_hevc() const { return cfg_.codec == Codec::HEVC; }

    static uint32_t nal_type_avc(const uint8_t* d, size_t n) {
        return n >= 1 ? (d[0] & 0x1f) : 0xffffffffu;
    }
    static uint32_t nal_type_hevc(const uint8_t* d, size_t n) {
        return n >= 2 ? ((d[0] >> 1) & 0x3f) : 0xffffffffu;
    }

    uint32_t nal_type(size_t start, size_t end) const {
        const uint8_t* d = buf_.data() + start;
        size_t n = end - start;
        return is_hevc() ? nal_type_hevc(d, n) : nal_type_avc(d, n);
    }

    bool is_aud(uint32_t t) const { return is_hevc() ? t == 35 : t == 9; }
    bool is_vcl(uint32_t t) const {
        if (t == 0xffffffffu) return false;
        return is_hevc() ? t <= 31 : (t >= 1 && t <= 5);
    }
    bool is_keyframe_nal(uint32_t t) const {
        return is_hevc() ? (t >= 16 && t <= 23) : t == 5;
    }
    bool is_param_nal(uint32_t t) const {
        return is_hevc() ? (t == 32 || t == 33 || t == 34) : (t == 7 || t == 8);
    }

    /* True when this VCL NAL starts a new picture (first_mb_in_slice == 0 for
     * AVC, first_slice_segment_in_pic_flag == 1 for HEVC). Robust even if the
     * encoder is not emitting AUDs. */
    bool first_slice(size_t start, size_t end) const {
        if (!is_hevc()) {
            /* Skip the 1-byte NAL header, de-escape, then check ue(v) == 0,
             * which is exactly a single leading 1 bit. */
            size_t zeros = 0;
            size_t bits_seen = 0;
            for (size_t i = start + 1; i < end && bits_seen < 32; ++i) {
                uint8_t b = buf_[i];
                if (zeros >= 2 && b == 3) {
                    zeros = 0;
                    continue;
                }
                zeros = (b == 0) ? zeros + 1 : 0;
                ++bits_seen;
                if (b & 0x80) return true;   /* first bit is 1 => value 0 */
                return false;                /* first bit is 0 => value > 0 */
            }
            return true;
        }
        /* HEVC: 2-byte NAL header, then first_slice_segment_in_pic_flag. */
        if (end <= start + 2) return true;
        return (buf_[start + 2] & 0x80) != 0;
    }

    void set_param(uint32_t t, size_t start, size_t end) {
        if (end <= start) return;
        std::vector<uint8_t>* target = nullptr;
        if (is_hevc()) {
            if (t == 32) target = &vps_;
            else if (t == 33) target = &sps_;
            else if (t == 34) target = &pps_;
        } else {
            if (t == 7) target = &sps_;
            else if (t == 8) target = &pps_;
        }
        if (target == nullptr) return;
        std::vector<uint8_t> nal;
        nal.reserve(4 + (end - start));
        nal.push_back(0);
        nal.push_back(0);
        nal.push_back(0);
        nal.push_back(1);
        nal.insert(nal.end(), buf_.begin() + start, buf_.begin() + end);
        if (nal.size() <= kMaxExtradataBytes) {
            *target = std::move(nal);
            params_changed_ = true;
        }
    }

    std::vector<uint8_t> build_extradata() const {
        std::vector<uint8_t> out;
        auto append = [&out](const std::vector<uint8_t>& v) {
            out.insert(out.end(), v.begin(), v.end());
        };
        if (is_hevc() && !vps_.empty()) append(vps_);
        if (!sps_.empty()) append(sps_);
        if (!pps_.empty()) append(pps_);
        return out;
    }

    void emit_config_if_needed() {
        if (config_emitted_ && !params_changed_) return;
        std::vector<uint8_t> extradata = build_extradata();
        if (extradata.empty()) {
            if (!warned_missing_extradata_) {
                logf("ffmpeg: no SPS/PPS seen before a keyframe; dropping it");
                warned_missing_extradata_ = true;
            }
            return;
        }
        VideoConfigInfo info;
        info.codec = cfg_.codec;
        info.hdr = cfg_.hdr;
        info.width = cfg_.width;
        info.height = cfg_.height;
        info.fps = cfg_.fps;
        info.bitrate_kbps = cfg_.bitrate_kbps;
        info.generation = generation_;
        info.extradata = std::move(extradata);
        if (config_sink_) config_sink_(info);
        config_emitted_ = true;
        params_changed_ = false;
    }

    int64_t next_pts() {
        int64_t pts = pts_provider_ ? pts_provider_() : -1;
        if (pts < 0) {
            last_pts_ += static_cast<int64_t>(frame_us_);
            return last_pts_;
        }
        last_pts_ = pts;
        return pts;
    }

    void flush_au(size_t begin, size_t end) {
        if (!au_has_vcl_ || begin == kNpos || end <= begin) {
            au_has_vcl_ = false;
            au_key_ = false;
            return;
        }
        const bool key = au_key_;
        if (key) {
            emit_config_if_needed();
            if (!config_emitted_) {
                /* Cannot describe the stream yet: drop this AU and let the
                 * next keyframe carry it (config is emitted from SPS/PPS which
                 * always precede an IDR). */
                au_has_vcl_ = false;
                au_key_ = false;
                return;
            }
        }
        EncodedFrame frame;
        frame.seq = seq_counter_->fetch_add(1);
        frame.pts_us = next_pts();
        frame.keyframe = key;
        frame.hdr = cfg_.hdr;
        frame.width = cfg_.width;
        frame.height = cfg_.height;
        frame.config_generation = generation_;
        frame.data.assign(buf_.begin() + begin, buf_.begin() + end);
        if (frame_sink_) frame_sink_(std::move(frame));
        au_has_vcl_ = false;
        au_key_ = false;
    }

    void process_nal(size_t start, size_t data_start, size_t end) {
        if (data_start >= end) return;
        const uint32_t t = nal_type(data_start, end);
        if (t == 0xffffffffu) return;

        if (is_aud(t)) {
            if (au_start_ != kNpos && au_has_vcl_) flush_au(au_start_, start);
            au_start_ = start;
            au_has_vcl_ = false;
            au_key_ = false;
            return;
        }

        if (au_start_ == kNpos) au_start_ = start;

        if (is_param_nal(t)) set_param(t, data_start, end);

        if (!is_vcl(t)) return;

        const bool new_picture = first_slice(data_start, end);
        if (new_picture && au_has_vcl_) {
            flush_au(au_start_, start);
            au_start_ = start;
            au_has_vcl_ = false;
            au_key_ = false;
        }
        au_has_vcl_ = true;
        if (is_keyframe_nal(t)) au_key_ = true;
    }

    void scan() {
        for (;;) {
            size_t pos = find_start_code(buf_, search_from_);
            if (pos == kNpos) {
                search_from_ = buf_.size() >= 2 ? buf_.size() - 2 : 0;
                return;
            }
            if (have_last_) process_nal(last_start_, last_data_, pos);
            have_last_ = true;
            last_start_ = pos;
            last_data_ = pos + 3;
            search_from_ = pos + 3;
        }
    }

    void compact() {
        size_t keep_from;
        if (au_start_ != kNpos) {
            keep_from = au_start_;
        } else if (have_last_) {
            keep_from = last_start_;
        } else {
            keep_from = buf_.size() >= 2 ? buf_.size() - 2 : 0;
        }
        if (keep_from == 0) return;
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(keep_from));
        if (au_start_ != kNpos) au_start_ -= keep_from;
        if (have_last_) {
            last_start_ -= keep_from;
            last_data_ -= keep_from;
        }
        search_from_ = search_from_ > keep_from ? search_from_ - keep_from : 0;
    }

    EncoderConfig cfg_;
    uint64_t generation_ = 0;
    std::function<void(const VideoConfigInfo&)> config_sink_;
    std::function<void(EncodedFrame&&)> frame_sink_;
    std::function<int64_t()> pts_provider_;
    std::atomic<uint64_t>* seq_counter_ = nullptr;
    uint32_t frame_us_ = 16666;

    std::vector<uint8_t> buf_;
    size_t search_from_ = 0;
    bool have_last_ = false;
    size_t last_start_ = 0;
    size_t last_data_ = 0;
    size_t au_start_ = kNpos;
    bool au_has_vcl_ = false;
    bool au_key_ = false;

    std::vector<uint8_t> vps_;
    std::vector<uint8_t> sps_;
    std::vector<uint8_t> pps_;
    bool params_changed_ = false;
    bool config_emitted_ = false;
    bool warned_missing_extradata_ = false;

    int64_t last_pts_ = 0;
};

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

size_t Encoder::frame_bytes(const EncoderConfig& cfg) {
    return static_cast<size_t>(cfg.width) * cfg.height * 4u;
}

FfmpegCapabilities Encoder::probe_ffmpeg(std::string& path) {
    FfmpegCapabilities caps;
    path = env_or("ALR_FFMPEG", "ffmpeg");
    std::string output;
    caps.ffmpeg_found = run_capture({path, "-hide_banner", "-encoders"}, output);
    if (!caps.ffmpeg_found) {
        logf("cannot execute '%s -encoders'; install ffmpeg", path.c_str());
        return caps;
    }
    caps.libx264 = output.find("libx264") != std::string::npos;
    caps.libx265 = output.find("libx265") != std::string::npos;
    logf("ffmpeg: %s (libx264=%s libx265=%s)", path.c_str(),
         caps.libx264 ? "yes" : "no", caps.libx265 ? "yes" : "no");
    return caps;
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

void Encoder::recycle(std::vector<uint8_t>&& frame) {
    if (frame.empty()) return;
    RecycleSink sink;
    {
        std::lock_guard<std::mutex> lock(sink_mutex_);
        sink = recycle_sink_;
    }
    if (sink) {
        sink(std::move(frame));
    }
}

bool Encoder::start(const EncoderConfig& cfg, std::string& error) {
    std::lock_guard<std::mutex> lock(lifecycle_);
    stop_locked();
    return start_locked(cfg, error);
}

bool Encoder::start_locked(const EncoderConfig& cfg, std::string& error) {
    EncoderConfig fixed = cfg;
    fixed.width = fixed.width & ~1u;    /* yuv420p needs even dimensions */
    fixed.height = fixed.height & ~1u;
    if (fixed.width < 16) fixed.width = 16;
    if (fixed.height < 16) fixed.height = 16;
    if (fixed.fps == 0) fixed.fps = 60;
    if (fixed.bitrate_kbps == 0) fixed.bitrate_kbps = 12000;

    std::string path = env_or("ALR_FFMPEG", ffmpeg_path_);
    if (path.empty()) path = "ffmpeg";

    std::vector<std::string> args;
    args.push_back(path);
    args.push_back("-hide_banner");
    args.push_back("-loglevel");
    args.push_back("error");
    args.push_back("-nostdin");
    args.push_back("-f");
    args.push_back("rawvideo");
    args.push_back("-pix_fmt");
    /* See types.h: Anland HAL 43 maps to DRM_FORMAT_ABGR2101010 (R in the low
     * 10 bits) and the bridge allocates that fourcc, so the packed word is
     * X2B10G10R10, i.e. ffmpeg x2bgr10le. */
    args.push_back(fixed.hdr ? "x2bgr10le" : "bgra");
    args.push_back("-s");
    args.push_back(std::to_string(fixed.width) + "x" + std::to_string(fixed.height));
    args.push_back("-r");
    args.push_back(std::to_string(fixed.fps));
    args.push_back("-i");
    args.push_back("pipe:0");
    args.push_back("-an");
    const std::string bitrate = std::to_string(fixed.bitrate_kbps) + "k";
    const std::string bufsize = std::to_string(fixed.bitrate_kbps * 2) + "k";

    if (fixed.hdr) {
        args.push_back("-c:v");
        args.push_back("libx265");
        args.push_back("-preset");
        args.push_back("ultrafast");
        args.push_back("-tune");
        args.push_back("zerolatency");
        args.push_back("-pix_fmt");
        args.push_back("yuv420p10le");
        args.push_back("-b:v");
        args.push_back(bitrate);
        args.push_back("-maxrate");
        args.push_back(bitrate);
        args.push_back("-bufsize");
        args.push_back(bufsize);
        args.push_back("-x265-params");
        args.push_back(
            "aud=1:keyint=30:min-keyint=30:scenecut=0:repeat-headers=1:"
            "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc");
        args.push_back("-f");
        args.push_back("hevc");
    } else {
        args.push_back("-c:v");
        args.push_back("libx264");
        args.push_back("-preset");
        args.push_back("ultrafast");
        args.push_back("-tune");
        args.push_back("zerolatency");
        args.push_back("-profile:v");
        args.push_back("high");
        args.push_back("-pix_fmt");
        args.push_back("yuv420p");
        args.push_back("-b:v");
        args.push_back(bitrate);
        args.push_back("-maxrate");
        args.push_back(bitrate);
        args.push_back("-bufsize");
        args.push_back(bufsize);
        args.push_back("-g");
        args.push_back("30");
        args.push_back("-keyint_min");
        args.push_back("30");
        args.push_back("-sc_threshold");
        args.push_back("0");
        args.push_back("-bf");
        args.push_back("0");
        args.push_back("-x264-params");
        args.push_back("aud=1");
        args.push_back("-f");
        args.push_back("h264");
    }
    args.push_back("pipe:1");

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    if (::pipe2(in_pipe, O_CLOEXEC) != 0) {
        error = std::string("pipe2(stdin): ") + std::strerror(errno);
        return false;
    }
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) {
        error = std::string("pipe2(stdout): ") + std::strerror(errno);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        return false;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        error = std::string("fork: ") + std::strerror(errno);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return false;
    }
    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        /* SIGPIPE is ignored by the bridge; restore the default so ffmpeg does
         * not silently ignore a closed stdout. */
        ::signal(SIGPIPE, SIG_DFL);
        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const std::string& a : args)
            argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    /* Parent side of the stdin pipe is non-blocking so a stalled ffmpeg can
     * never wedge the capture thread or shutdown. The child's stdin (the other
     * end of the pipe) keeps its normal blocking semantics. */
    {
        const int flags = ::fcntl(in_pipe[1], F_GETFL);
        if (flags >= 0) ::fcntl(in_pipe[1], F_SETFL, flags | O_NONBLOCK);
    }

    {
        std::lock_guard<std::mutex> qlock(queue_mutex_);
        queue_.clear();
        pending_pts_.clear();
    }
    stdin_fd_ = in_pipe[1];
    stdout_fd_ = out_pipe[0];
    pid_ = pid;
    {
        std::lock_guard<std::mutex> clock(config_mutex_);
        config_ = fixed;
    }
    ++generation_;
    stop_io_.store(false);
    alive_.store(true);
    running_ = true;

    {
        std::lock_guard<std::mutex> clock(config_mutex_);
        latest_config_ = VideoConfigInfo{};
        latest_config_.codec = fixed.codec;
        latest_config_.hdr = fixed.hdr;
        latest_config_.width = fixed.width;
        latest_config_.height = fixed.height;
        latest_config_.fps = fixed.fps;
        latest_config_.bitrate_kbps = fixed.bitrate_kbps;
        latest_config_.generation = generation_;
    }

    auto params = std::make_shared<RunParams>();
    params->cfg = fixed;
    params->generation = generation_;
    writer_thread_ = std::thread(&Encoder::writer_main, this);
    reader_thread_ = std::thread(&Encoder::reader_main, this, params);

    logf("encoder started: %s %ux%u@%u %s%s", codec_name(fixed.codec),
         fixed.width, fixed.height, fixed.fps, bitrate.c_str(),
         fixed.hdr ? " hdr" : "");
    return true;
}

void Encoder::stop() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    stop_locked();
}

void Encoder::stop_locked() {
    stop_io_.store(true);
    queue_cv_.notify_all();

    if (writer_thread_.joinable()) writer_thread_.join();

    if (pid_ > 0) {
        int status = 0;
        int done = waitpid_timeout(pid_, 2000, &status);
        if (done == 0) {
            ::kill(pid_, SIGTERM);
            done = waitpid_timeout(pid_, 1000, &status);
        }
        if (done == 0) {
            ::kill(pid_, SIGKILL);
            int kill_status = 0;
            pid_t r;
            do {
                r = ::waitpid(pid_, &kill_status, 0);
            } while (r < 0 && errno == EINTR);
        }
        pid_ = -1;
    }

    if (reader_thread_.joinable()) reader_thread_.join();

    if (stdin_fd_ >= 0) {
        ::close(stdin_fd_);
        stdin_fd_ = -1;
    }
    if (stdout_fd_ >= 0) {
        ::close(stdout_fd_);
        stdout_fd_ = -1;
    }

    std::deque<RawFrame> leftover;
    std::deque<int64_t> leftover_pts;
    {
        std::lock_guard<std::mutex> qlock(queue_mutex_);
        leftover.swap(queue_);
        leftover_pts.swap(pending_pts_);
    }
    (void)leftover_pts;
    for (RawFrame& frame : leftover) recycle(std::move(frame.data));

    if (running_) logf("encoder stopped");
    running_ = false;
    alive_.store(false);
}

bool Encoder::submit(std::vector<uint8_t>&& frame, int64_t pts_us) {
    const EncoderConfig cfg = config();
    const size_t expected = frame_bytes(cfg);
    if (expected != 0 && frame.size() != expected) {
        if (frame.size() < expected) {
            frame.resize(expected, 0);
        } else {
            frame.resize(expected);
        }
    }
    stat_submitted_.fetch_add(1);
    if (!alive_.load()) {
        stat_dropped_.fetch_add(1);
        recycle(std::move(frame));
        return false;
    }
    std::vector<uint8_t> dropped;
    {
        std::lock_guard<std::mutex> qlock(queue_mutex_);
        if (!running_) {
            stat_dropped_.fetch_add(1);
            dropped = std::move(frame);
        } else {
            if (queue_.size() >= kMaxQueuedFrames) {
                dropped = std::move(queue_.front().data);
                queue_.pop_front();
                stat_dropped_.fetch_add(1);
            }
            RawFrame raw;
            raw.data = std::move(frame);
            raw.pts_us = pts_us;
            queue_.push_back(std::move(raw));
            queue_cv_.notify_one();
        }
    }
    if (!dropped.empty()) recycle(std::move(dropped));
    return true;
}

void Encoder::request_keyframe() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (!running_) return;
    std::string error;
    EncoderConfig cfg = config();
    logf("keyframe requested: restarting ffmpeg");
    stop_locked();
    if (!start_locked(cfg, error))
        logf("encoder restart failed: %s", error.c_str());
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

void Encoder::writer_main() {
    for (;;) {
        RawFrame frame;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait_for(lock, std::chrono::milliseconds(100), [this] {
                return stop_io_.load() || !queue_.empty();
            });
            if (stop_io_.load()) break;
            if (queue_.empty()) continue;
            frame = std::move(queue_.front());
            queue_.pop_front();
        }

        bool ok = true;
        size_t written = 0;
        const uint8_t* data = frame.data.data();
        const size_t total = frame.data.size();
        while (written < total && ok) {
            if (stop_io_.load()) {
                ok = false;
                break;
            }
            struct pollfd pfd;
            pfd.fd = stdin_fd_;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            if (pr == 0) continue;
            if (pfd.revents & (POLLERR | POLLHUP)) {
                ok = false;
                break;
            }
            size_t chunk = total - written;
            if (chunk > 64 * 1024) chunk = 64 * 1024;
            ssize_t n = ::write(stdin_fd_, data + written, chunk);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                ok = false;
                break;
            }
            if (n == 0) {
                ok = false;
                break;
            }
            written += static_cast<size_t>(n);
        }

        if (!ok) {
            alive_.store(false);
            recycle(std::move(frame.data));
            break;
        }
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            pending_pts_.push_back(frame.pts_us);
            while (pending_pts_.size() > 64) pending_pts_.pop_front();
        }
        recycle(std::move(frame.data));
    }

    if (stdin_fd_ >= 0) {
        ::close(stdin_fd_);
        stdin_fd_ = -1;
    }
}

void Encoder::reader_main(const std::shared_ptr<RunParams>& params) {
    AnnexBParser real_parser(
        params->cfg, params->generation,
        [this](const VideoConfigInfo& info) {
            {
                std::lock_guard<std::mutex> lock(config_mutex_);
                latest_config_ = info;
            }
            invoke_config_sink(info);
        },
        [this](EncodedFrame&& frame) {
            stat_encoded_.fetch_add(1);
            invoke_frame_sink(std::move(frame));
        },
        [this]() -> int64_t {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (pending_pts_.empty()) return -1;
            int64_t pts = pending_pts_.front();
            pending_pts_.pop_front();
            return pts;
        },
        &next_seq_);

    std::vector<uint8_t> buffer(64 * 1024);
    for (;;) {
        ssize_t n = ::read(stdout_fd_, buffer.data(), buffer.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) break;
        if (!real_parser.feed(buffer.data(), static_cast<size_t>(n))) {
            break;
        }
    }

    if (!stop_io_.load()) alive_.store(false);
}

}  // namespace alr
