#include "bridge.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>

#include "log.h"

namespace alr {
namespace {

std::atomic<bool> g_stop_requested{false};

int64_t steady_now_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

PipelineConfig normalize(PipelineConfig cfg) {
    if (cfg.width == 0) cfg.width = PipelineConfig::kDefaultWidth;
    if (cfg.height == 0) cfg.height = PipelineConfig::kDefaultHeight;
    if (cfg.width < 16) cfg.width = 16;
    if (cfg.height < 16) cfg.height = 16;
    cfg.width = std::min<uint32_t>(cfg.width, 7680) & ~1u;
    cfg.height = std::min<uint32_t>(cfg.height, 4320) & ~1u;
    if (cfg.fps == 0) cfg.fps = PipelineConfig::kDefaultFps;
    cfg.fps = std::min<uint32_t>(cfg.fps, 240);
    if (cfg.bitrate_kbps == 0) cfg.bitrate_kbps = PipelineConfig::kDefaultBitrateKbps;
    cfg.bitrate_kbps = std::min<uint32_t>(cfg.bitrate_kbps, 200000);
    if (cfg.refresh_mhz == 0) cfg.refresh_mhz = PipelineConfig::kDefaultRefreshMhz;
    cfg.refresh_mhz = std::min<uint32_t>(cfg.refresh_mhz, 1000000);
    if (cfg.hdr) cfg.codec = Codec::HEVC;
    return cfg;
}

std::string sanitize_token(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '-') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "error";
    return out;
}

std::string err_response(const std::string& code, const std::string& message) {
    return "ALR1 ERR code=" + code + " msg=" + sanitize_token(message);
}

std::vector<std::string> split_commas(const std::string& text) {
    std::vector<std::string> out;
    std::string current;
    for (char c : text) {
        if (c == ',') {
            if (!current.empty()) out.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) out.push_back(current);
    return out;
}

bool parse_uint(const std::string& text, uint32_t& value) {
    if (text.empty() || text.size() > 9) return false;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
    }
    value = static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    return true;
}

bool parse_resolution(const std::string& text, uint32_t& width, uint32_t& height) {
    const size_t separator = text.find_first_of("xX");
    if (separator == std::string::npos || separator == 0) return false;
    uint32_t w = 0;
    uint32_t h = 0;
    if (!parse_uint(text.substr(0, separator), w)) return false;
    if (!parse_uint(text.substr(separator + 1), h)) return false;
    if (w < 16 || h < 16 || w > 7680 || h > 4320) return false;
    width = w;
    height = h;
    return true;
}

}  // namespace

void request_stop() { g_stop_requested.store(true); }
bool stop_requested() { return g_stop_requested.load(); }

namespace {

/* A connect() to the Anland socket succeeds only when a live daemon is already
 * listening there.  A stale socket file does not accept connections and is
 * safely replaced by the embedded daemon. */
bool unix_socket_live(const std::string& path) {
    if (path.size() >= sizeof(((struct sockaddr_un*)nullptr)->sun_path))
        return false;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_un address;
    std::memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    const bool live = ::connect(fd, reinterpret_cast<struct sockaddr*>(&address),
                                sizeof(address)) == 0;
    ::close(fd);
    return live;
}

}  // namespace

Bridge::Bridge(Config config)
    : config_(std::move(config)),
      pipeline_(config_.sock_path, encoder_),
      udp_(config_.udp_port),
      tcp_(config_.alre_ip, config_.alre_port,
           [this](const TcpRequest& request) { return handle_tcp_request(request); },
           [this](uint32_t action, int32_t keycode) {
               struct alr_key_event event{};
               event.action = action;
               event.keycode = keycode;
               on_key_event(event);
           },
           [this](const std::string& utf8) {
               on_text_input(std::vector<uint8_t>(utf8.begin(), utf8.end()));
           }) {}

Bridge::~Bridge() { shutdown(); }

int Bridge::run() {
    if (!init()) {
        shutdown();
        return 1;
    }
    logf("bridge ready: sock=%s alre=%s:%u udp=%u", config_.sock_path.c_str(),
         config_.alre_ip.c_str(), config_.alre_port, config_.udp_port);

    int tick = 0;
    while (!stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        ++tick;
        if ((tick % 25) == 0 && quic_.has_active_connection()) {
            quic_.send_status(build_status());
        }
    }
    logf("shutting down");
    shutdown();
    return 0;
}

bool Bridge::init() {
    start_time_us_ = steady_now_us();
    log_set_verbose(config_.verbose);
    config_default_ = normalize(PipelineConfig{});
    config_current_ = config_default_;

    encoder_caps_ = Encoder::probe_gstreamer();
    if (!encoder_caps_.gstreamer_available) {
        logf("fatal: GStreamer is required (install libgstreamer1.0-0 and plugins)");
        return false;
    }
    if (!encoder_caps_.has_x264 && !encoder_caps_.has_x265) {
        logf("fatal: GStreamer has neither x264enc nor x265enc; install "
             "gstreamer1.0-plugins-ugly (x264) or gstreamer1.0-plugins-bad (x265)");
        return false;
    }
    if (!encoder_caps_.has_x264) {
        logf("GStreamer has no x264enc; SDR will use x265enc instead");
        config_default_.codec = Codec::HEVC;
        config_current_ = config_default_;
    }

    encoder_.set_frame_sink(
        [this](EncodedFrame&& frame) { quic_.publish_frame(std::move(frame)); });
    encoder_.set_config_sink(
        [this](const VideoConfigInfo& info) { on_video_config_published(info); });

    CapturePipeline::Hooks hooks;
    hooks.on_state = [this](const PipelineConfig& cfg, bool ok,
                            const std::string& error) {
        if (ok) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            config_current_ = cfg;
        } else {
            logf("pipeline: configuration not applied: %s", error.c_str());
        }
    };
    pipeline_.set_hooks(std::move(hooks));

    std::string error;
    if (!pipeline_.preflight(error)) {
        logf("fatal: %s", error.c_str());
        return false;
    }
    quic_.set_handler(this);
    QuicServerOptions quic_options;
    quic_options.alre_ip = config_.alre_ip;
    quic_options.alre_port = config_.alre_port;
    quic_options.cert_file = config_.cert_file;
    quic_options.key_file = config_.key_file;
    /* Start QUIC before the encoder/capture threads: when no --cert/--key is
     * supplied, QuicServer generates one with a forked openssl child.  Forking
     * a multithreaded process can deadlock on malloc locks. */
    if (!quic_.start(quic_options, error)) {
        logf("fatal: %s", error.c_str());
        return false;
    }
    if (!start_display_daemon(error)) {
        logf("fatal: %s", error.c_str());
        return false;
    }
    /* Bind the TCP settings/keyboard listener before starting the capture and
     * encoder threads.  A port conflict is a configuration error, not a reason
     * to start (and then immediately stop) the whole encoding pipeline. */
    udp_.set_sink([this](InputBatch&& batch) { enqueue_input(std::move(batch)); });
    if (!udp_.start(error)) {
        logf("fatal: %s", error.c_str());
        return false;
    }
    if (!tcp_.start(error)) {
        logf("fatal: %s", error.c_str());
        return false;
    }
    pipeline_.start(config_default_);

    control_thread_ = std::thread(&Bridge::control_main, this);
    output_thread_ = std::thread(&Bridge::output_main, this);
    input_thread_ = std::thread(&Bridge::input_main, this);

    PipelineConfig applied;
    std::string pipeline_error;
    if (pipeline_.wait_config(1, 3000, applied, pipeline_error)) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        config_current_ = applied;
        logf("initial pipeline: %ux%u@%u %s %s", applied.width, applied.height,
             applied.fps, codec_name(applied.codec), applied.hdr ? "HDR" : "SDR");
    } else {
        logf("initial pipeline is not ready yet (%s); will keep retrying",
             pipeline_error.c_str());
    }
    return true;
}

void Bridge::shutdown() {
    stopping_.store(true);

    output_stopping_.store(true);
    if (output_thread_.joinable()) output_thread_.join();

    udp_.stop();
    tcp_.stop();

    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        control_stopping_ = true;
    }
    control_cv_.notify_all();
    pipeline_.stop();
    daemon_.stop();
    if (control_thread_.joinable()) control_thread_.join();

    quic_.stop();

    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        input_stopping_ = true;
    }
    input_cv_.notify_all();
    if (input_thread_.joinable()) input_thread_.join();

    scheduler_.restore_all();
}

/* ------------------------------------------------------------------ */
/* QuicServer::Handler (MsQuic worker threads: only enqueue).          */
/* ------------------------------------------------------------------ */
void Bridge::on_hello(uint64_t connection_id, const struct alr_hello_req& request,
                      uint64_t seq, int64_t pts_us) {
    ControlJob job;
    job.type = ControlJobType::Hello;
    job.connection_id = connection_id;
    job.hello = request;
    job.seq = seq;
    job.pts_us = pts_us;
    post_control_job(job);
}

void Bridge::on_keyframe_request() {
    ControlJob job;
    job.type = ControlJobType::Keyframe;
    post_control_job(job);
}

void Bridge::on_ping(uint64_t seq, int64_t pts_us) {
    ControlJob job;
    job.type = ControlJobType::Ping;
    job.seq = seq;
    job.pts_us = pts_us;
    post_control_job(job);
}

void Bridge::on_disconnect_request() {
    ControlJob job;
    job.type = ControlJobType::Disconnect;
    post_control_job(job);
}

void Bridge::on_key_event(const struct alr_key_event& event) {
    const uint64_t seen = key_events_received_.fetch_add(1) + 1;
    if (seen <= 16)
        logf("input: key event #%llu action=%u code=%d",
             static_cast<unsigned long long>(seen), event.action, event.keycode);
    InputBatch batch;
    struct InputEvent input{};
    std::memset(&input, 0, sizeof(input));
    input.type = INPUT_TYPE_KEY;
    input.key.action = event.action;
    input.key.keycode = event.keycode;
    batch.events.push_back(input);
    enqueue_input(std::move(batch));
}

void Bridge::on_text_input(std::vector<uint8_t> data) {
    InputBatch batch;
    struct InputEvent input{};
    std::memset(&input, 0, sizeof(input));
    input.type = INPUT_TYPE_TEXT_INPUT;
    input.text_input.size = static_cast<uint32_t>(data.size());
    batch.events.push_back(input);
    batch.payload = std::move(data);
    batch.has_payload = true;
    enqueue_input(std::move(batch));
}

void Bridge::on_clipboard_set(std::vector<uint8_t> data) {
    InputBatch batch;
    struct InputEvent input{};
    std::memset(&input, 0, sizeof(input));
    input.type = INPUT_TYPE_CLIPBOARD;
    input.clipboard.size = static_cast<uint32_t>(data.size());
    batch.events.push_back(input);
    batch.payload = std::move(data);
    batch.has_payload = true;
    enqueue_input(std::move(batch));
}

void Bridge::on_session_ended() {
    ControlJob job;
    job.type = ControlJobType::SessionEnded;
    post_control_job(job);
}

/* ------------------------------------------------------------------ */
/* Worker threads.                                                     */
/* ------------------------------------------------------------------ */
void Bridge::post_control_job(ControlJob job) {
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        if (control_stopping_) return;
        if (control_queue_.size() >= 64) control_queue_.pop_front();
        control_queue_.push_back(job);
    }
    control_cv_.notify_one();
}

void Bridge::control_main() {
    for (;;) {
        ControlJob job;
        {
            std::unique_lock<std::mutex> lock(control_mutex_);
            control_cv_.wait(lock, [this] {
                return control_stopping_ || !control_queue_.empty();
            });
            if (control_stopping_ && control_queue_.empty()) break;
            job = control_queue_.front();
            control_queue_.pop_front();
        }
        switch (job.type) {
            case ControlJobType::Hello:
                handle_hello(job.connection_id, job.hello, job.seq);
                break;
            case ControlJobType::Keyframe: {
                logf("keyframe requested by client");
                /* Retry a transient StreamOpen/Start failure: without this the
                 * session would never receive video because the client only
                 * sends HELLO once. */
                const uint64_t id = quic_.active_connection_id();
                if (id != 0) quic_.start_video_stream(id);
                request_keyframe_coalesced();
                break;
            }
            case ControlJobType::Ping:
                quic_.send_pong(job.seq, job.pts_us);
                break;
            case ControlJobType::Disconnect:
                logf("client requested disconnect");
                quic_.disconnect_active();
                break;
            case ControlJobType::SessionEnded:
                udp_.clear_peer();
                scheduler_.restore_all();
                break;
        }
    }
}

void Bridge::enqueue_input(InputBatch&& batch) {
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        if (input_stopping_) return;
        if (input_queue_.size() >= 64) input_queue_.pop_front();
        input_queue_.push_back(std::move(batch));
    }
    input_cv_.notify_one();
}

void Bridge::input_main() {
    for (;;) {
        InputBatch batch;
        {
            std::unique_lock<std::mutex> lock(input_mutex_);
            input_cv_.wait(lock, [this] {
                return input_stopping_ || !input_queue_.empty();
            });
            if (input_stopping_ && input_queue_.empty()) break;
            batch = std::move(input_queue_.front());
            input_queue_.pop_front();
        }
        if (!pipeline_.push_input_batch(batch))
            input_forward_errors_.fetch_add(1);
    }
}

void Bridge::output_main() {
    while (!output_stopping_.load()) {
        const bool handled = pipeline_.poll_output(
            200, [this](const struct OutputEvent& event,
                        const std::vector<uint8_t>& payload) -> bool {
                switch (event.type) {
                    case OUTPUT_TYPE_CLIPBOARD:
                        if (!payload.empty()) quic_.send_clipboard_data(payload);
                        return true;
                    case OUTPUT_TYPE_SCHEDULING:
                        scheduler_.on_scheduling(event.scheduling.pid,
                                                 event.scheduling.flags);
                        return true;
                    case OUTPUT_TYPE_SET_CONSUMER_VAR:
                        quic_.send_consumer_var(event.set_consumer_var.var,
                                                event.set_consumer_var.value);
                        return true;
                    default:
                        return false;
                }
            });
        /* poll_output returns immediately while the consumer is down or the
         * test pattern is active; do not spin a core during reconnect. */
        if (!handled)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

/* ------------------------------------------------------------------ */
/* HELLO handling.                                                     */
/* ------------------------------------------------------------------ */
PipelineConfig Bridge::desired_config_for_hello(
    const struct alr_hello_req& request) const {
    PipelineConfig want;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        want = config_current_;
    }
    /* 0 means "bridge default", not "whatever the previous session used". */
    if (request.width != 0)
        want.width = request.width;
    else
        want.width = config_default_.width;
    if (request.height != 0)
        want.height = request.height;
    else
        want.height = config_default_.height;
    if (request.refresh_mhz != 0) {
        want.refresh_mhz = std::min<uint32_t>(request.refresh_mhz, 1000000);
        uint32_t fps = want.refresh_mhz / 1000;
        if (fps < 24) fps = 24;
        if (fps > 240) fps = 240;
        want.fps = fps;
    }
    const bool want_hdr = (request.flags & ALR_HELLO_FLAG_HDR) != 0;
    if (want_hdr && !encoder_caps_.has_x265) {
        logf("HELLO: HDR requested but GStreamer has no x265enc; using SDR H.264");
    }
    if (want_hdr && encoder_caps_.has_x265) {
        want.hdr = true;
        want.codec = Codec::HEVC;
    } else {
        want.hdr = false;
        if (!encoder_caps_.has_x264 && encoder_caps_.has_x265)
            want.codec = Codec::HEVC;
        else if ((request.flags & ALR_HELLO_FLAG_PREFER_HEVC) != 0 &&
                 encoder_caps_.has_x265)
            want.codec = Codec::HEVC;
        else
            want.codec = Codec::H264;
    }
    want.test_pattern = (request.flags & ALR_HELLO_FLAG_TEST_PATTERN) != 0;
    return normalize(want);
}

bool Bridge::apply_config(const PipelineConfig& desired, int timeout_ms,
                          PipelineConfig& applied, std::string& error) {
    PipelineConfig wanted = normalize(desired);
    if (wanted.hdr && !encoder_caps_.has_x265) {
        wanted.hdr = false;
        wanted.codec = encoder_caps_.has_x264 ? Codec::H264 : Codec::HEVC;
    }
    if (wanted.hdr) wanted.codec = Codec::HEVC;
    if (wanted.codec == Codec::H264 && !encoder_caps_.has_x264 && encoder_caps_.has_x265)
        wanted.codec = Codec::HEVC;

    const uint64_t generation = pipeline_.request_config(wanted);
    const bool ok = pipeline_.wait_config(generation, timeout_ms, applied, error);
    if (applied.width != 0) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        config_current_ = applied;
    }
    if (!ok) logf("pipeline reconfiguration failed: %s", error.c_str());
    return ok;
}

void Bridge::handle_hello(uint64_t connection_id, const struct alr_hello_req& request,
                          uint64_t seq) {
    (void)seq;
    const PipelineConfig want = desired_config_for_hello(request);
    PipelineConfig applied = want;
    std::string error;
    bool ok = apply_config(want, 5000, applied, error);
    if (!ok && want.hdr) {
        PipelineConfig fallback = want;
        fallback.hdr = false;
        fallback.codec = encoder_caps_.has_x264 ? Codec::H264 : Codec::HEVC;
        PipelineConfig fallback_applied;
        if (apply_config(fallback, 5000, fallback_applied, error)) {
            applied = fallback_applied;
            ok = true;
        }
    }

    (void)applied;
    PipelineConfig actual;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        actual = config_current_;
    }

    {
        const std::string peer_ip = quic_.peer_ip();
        if (peer_ip.empty())
            logf("HELLO: QUIC peer address is not available yet; touch UDP stays "
                 "unpinned until the next HELLO/address update");
        else
            udp_.set_peer_ip(peer_ip);
    }

    struct alr_hello_resp resp;
    std::memset(&resp, 0, sizeof(resp));
    resp.udp_port = config_.udp_port;
    resp.width = actual.width;
    resp.height = actual.height;
    resp.refresh_mhz = actual.refresh_mhz;
    resp.codec = static_cast<uint32_t>(actual.codec);
    resp.bitrate_kbps = actual.bitrate_kbps;
    resp.fps = actual.fps;
    resp.flags = actual.hdr ? ALR_HELLO_FLAG_HDR : 0;
    std::snprintf(resp.server, sizeof(resp.server), "anland-re/1.0");

    if (!quic_.send_hello_resp(connection_id, resp)) {
        logf("HELLO: could not reply (connection replaced?)");
        return;
    }
    if (!quic_.start_video_stream(connection_id)) {
        logf("HELLO: could not open the reliable video stream");
    }
    if (actual.hdr) quic_.publish_hdr_metadata(build_hdr_metadata());
    publish_encoder_config();
    quic_.send_status(build_status());
    request_keyframe_coalesced();

    logf("HELLO: client -> %ux%u@%u codec=%s hdr=%d udp=%u", actual.width, actual.height,
         actual.fps, codec_name(actual.codec), actual.hdr ? 1 : 0, config_.udp_port);
    if (!ok) logf("HELLO: replied with the last usable configuration (%s)", error.c_str());
}

void Bridge::on_video_config_published(const VideoConfigInfo& info) {
    quic_.publish_video_config(info);
    if (info.hdr) quic_.publish_hdr_metadata(build_hdr_metadata());
}

void Bridge::publish_encoder_config() {
    const VideoConfigInfo latest = encoder_.latest_config();
    if (!latest.extradata.empty()) quic_.publish_video_config(latest);
}

/* ------------------------------------------------------------------ */
/* Status / HDR metadata.                                              */
/* ------------------------------------------------------------------ */
bool Bridge::start_display_daemon(std::string& error) {
    if (unix_socket_live(config_.sock_path)) {
        logf("using existing Anland display_daemon on %s",
             config_.sock_path.c_str());
        return true;
    }
    /* No live daemon: anland-re hosts the daemon itself so the compositor
     * backend can connect to the usual --sock path without a second process. */
    return daemon_.start(config_.sock_path, error);
}

bool Bridge::request_keyframe_coalesced() {
    const int64_t now = steady_now_us();
    {
        std::lock_guard<std::mutex> lock(keyframe_mutex_);
        if (last_keyframe_us_ != 0 && now - last_keyframe_us_ < 750000)
            return false;
        last_keyframe_us_ = now;
    }
    encoder_.request_keyframe();
    return true;
}

struct alr_status Bridge::build_status() const {
    struct alr_status status;
    std::memset(&status, 0, sizeof(status));
    PipelineConfig cfg;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cfg = config_current_;
    }
    const Encoder::Stats encoder_stats = encoder_.stats();
    const QuicServer::Stats quic_stats = quic_.stats();
    status.width = cfg.width;
    status.height = cfg.height;
    status.codec = static_cast<uint32_t>(cfg.codec);
    status.hdr = cfg.hdr ? 1u : 0u;
    status.fps = cfg.fps;
    status.bitrate_kbps = cfg.bitrate_kbps;
    status.frames_sent = static_cast<uint32_t>(
        std::min<uint64_t>(quic_stats.frames_sent, 0xffffffffull));
    status.frames_dropped = static_cast<uint32_t>(std::min<uint64_t>(
        quic_stats.frames_dropped + encoder_stats.dropped_input, 0xffffffffull));
    const int64_t uptime_us = steady_now_us() - start_time_us_;
    status.uptime_ms = static_cast<uint64_t>(uptime_us < 0 ? 0 : uptime_us / 1000);
    status.clients = quic_.has_active_connection() ? 1u : 0u;
    return status;
}

struct alr_hdr_metadata Bridge::build_hdr_metadata() const {
    struct alr_hdr_metadata metadata;
    std::memset(&metadata, 0, sizeof(metadata));
    metadata.primaries = 9;   /* BT.2020 */
    metadata.transfer = 16;   /* SMPTE ST 2084 (PQ) */
    metadata.matrix = 9;      /* BT.2020 non-constant luminance */
    metadata.full_range = 0;  /* limited range, as x265 encodes by default */
    metadata.max_cll = 1000;
    metadata.max_fall = 400;
    metadata.max_luminance = 10000000; /* 1000 nits in 0.0001 cd/m2 units */
    metadata.min_luminance = 50;       /* 0.005 nits */
    metadata.max_content_light = 1000;
    metadata.max_frame_average_light = 400;
    return metadata;
}

/* ------------------------------------------------------------------ */
/* TCP settings protocol.                                              */
/* ------------------------------------------------------------------ */
std::string Bridge::tcp_status_line() {
    const struct alr_status status = build_status();
    char buffer[512];
    std::snprintf(buffer, sizeof(buffer),
                  "ALR1 OK width=%u height=%u codec=%s hdr=%u fps=%u bitrate=%u "
                  "frames=%u dropped=%u clients=%u udp_port=%u keys=%llu "
                  "input_errors=%llu uptime=%llu",
                  status.width, status.height, codec_name(static_cast<Codec>(status.codec)),
                  status.hdr, status.fps, status.bitrate_kbps, status.frames_sent,
                  status.frames_dropped, status.clients, config_.udp_port,
                  static_cast<unsigned long long>(key_events_received_.load()),
                  static_cast<unsigned long long>(input_forward_errors_.load()),
                  static_cast<unsigned long long>(status.uptime_ms));
    return std::string(buffer);
}

std::string Bridge::handle_tcp_request(const TcpRequest& request) {
    const std::string& command = request.command;
    if (command == "HELLO") {
        return "ALR1 OK protocol=1 bridge=anland-re version=1";
    }
    if (command == "STATUS") {
        return tcp_status_line();
    }
    if (command == "PING") {
        return "ALR1 OK pong=1";
    }
    if (command == "KEY") {
        int code = 30;
        int action = 0;
        auto code_it = request.args.find("code");
        if (code_it != request.args.end()) {
            try { code = std::stoi(code_it->second); } catch (...) { code = 30; }
        }
        auto action_it = request.args.find("action");
        if (action_it != request.args.end()) {
            try { action = std::stoi(action_it->second); } catch (...) { action = 0; }
        }
        InputBatch batch;
        struct InputEvent input{};
        std::memset(&input, 0, sizeof(input));
        input.type = INPUT_TYPE_KEY;
        input.key.action = action;
        input.key.keycode = code;
        batch.events.push_back(input);
        enqueue_input(std::move(batch));
        char buffer[96];
        std::snprintf(buffer, sizeof(buffer), "ALR1 OK key_code=%d action=%d",
                      code, action);
        return std::string(buffer);
    }
    if (command == "KEYFRAME") {
        const bool scheduled = request_keyframe_coalesced();
        return scheduled ? "ALR1 OK keyframe=1" : "ALR1 OK keyframe=coalesced";
    }
    if (command == "DISCONNECT") {
        quic_.disconnect_active();
        udp_.clear_peer();
        return "ALR1 OK disconnected=1";
    }
    if (command == "TEST") {
        PipelineConfig want;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            want = config_current_;
        }
        uint32_t enable = 1;
        auto on_it = request.args.find("on");
        if (on_it != request.args.end() && on_it->second == "0") enable = 0;
        bool hdr = false;
        auto hdr_it = request.args.find("hdr");
        if (hdr_it != request.args.end()) {
            if (hdr_it->second == "1") {
                hdr = true;
                if (!encoder_caps_.has_x265)
                    return err_response("hdr_unsupported", "GStreamer has no x265enc");
            } else if (hdr_it->second != "0") {
                return err_response("bad_arg", "hdr must be 0 or 1");
            }
        }
        want.test_pattern = enable != 0;
        if (enable != 0) {
            want.hdr = hdr;
            if (hdr) {
                want.codec = Codec::HEVC;
            } else {
                want.codec = encoder_caps_.has_x264 ? Codec::H264 : Codec::HEVC;
            }
        }
        PipelineConfig applied;
        std::string error;
        const bool ok = apply_config(want, 5000, applied, error);
        if (!ok && error.find("encoder start failed") != std::string::npos)
            return err_response("reconfigure_failed", error);
        char buffer[160];
        std::snprintf(buffer, sizeof(buffer), "ALR1 OK test=%u hdr=%u", enable,
                      applied.hdr ? 1u : 0u);
        return std::string(buffer);
    }
    if (command == "SET") {
        PipelineConfig want;
        PipelineConfig before;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            want = config_current_;
            before = config_current_;
        }
        bool hdr_set = false;
        bool hdr = want.hdr;
        bool codec_set = false;
        Codec codec = want.codec;
        bool foreground_set = false;
        Scheduler::Policy foreground = scheduler_.policy();
        std::vector<std::string> stops;
        bool stops_set = false;
        bool changed = false;

        for (const auto& entry : request.args) {
            const std::string& key = entry.first;
            const std::string& value = entry.second;
            if (key == "resolution") {
                if (value == "auto") {
                    want.width = config_default_.width;
                    want.height = config_default_.height;
                } else if (!parse_resolution(value, want.width, want.height)) {
                    return err_response("bad_arg", "resolution must be auto or WxH");
                }
                changed = true;
            } else if (key == "hdr") {
                if (value != "0" && value != "1")
                    return err_response("bad_arg", "hdr must be 0 or 1");
                hdr_set = true;
                hdr = (value == "1");
                changed = true;
            } else if (key == "codec") {
                if (value == "h264") {
                    if (!encoder_caps_.has_x264)
                        return err_response("codec_unavailable", "GStreamer has no x264enc");
                    codec = Codec::H264;
                } else if (value == "hevc") {
                    if (!encoder_caps_.has_x265)
                        return err_response("codec_unavailable", "GStreamer has no x265enc");
                    codec = Codec::HEVC;
                } else {
                    return err_response("bad_arg", "codec must be h264 or hevc");
                }
                codec_set = true;
                changed = true;
            } else if (key == "bitrate") {
                uint32_t bitrate = 0;
                if (!parse_uint(value, bitrate) || bitrate < 100 || bitrate > 200000)
                    return err_response("bad_arg", "bitrate must be 100..200000 kbps");
                want.bitrate_kbps = bitrate;
                changed = true;
            } else if (key == "fps") {
                uint32_t fps = 0;
                if (!parse_uint(value, fps) || fps < 1 || fps > 240)
                    return err_response("bad_arg", "fps must be 1..240");
                want.fps = fps;
                changed = true;
            } else if (key == "foreground") {
                bool policy_ok = false;
                foreground = Scheduler::parse_policy(value, policy_ok);
                if (!policy_ok)
                    return err_response("bad_arg",
                                        "foreground must be off, focused or session");
                foreground_set = true;
            } else if (key == "stops") {
                stops = split_commas(value);
                stops_set = true;
            } else {
                return err_response("bad_arg", "unknown argument " + key);
            }
        }

        if (hdr_set) {
            want.hdr = hdr;
            if (hdr) {
                if (!encoder_caps_.has_x265)
                    return err_response("hdr_unsupported", "GStreamer has no x265enc");
                want.codec = Codec::HEVC;
            }
        }
        if (codec_set && !(hdr_set && hdr)) {
            want.codec = codec;
            if (codec == Codec::H264 && want.hdr) want.hdr = false;
        }
        if (want.hdr) want.codec = Codec::HEVC;

        PipelineConfig applied;
        std::string error;
        if (changed && !(want == before)) {
            const bool ok = apply_config(want, 5000, applied, error);
            if (!ok && error.find("encoder start failed") != std::string::npos)
                return err_response("reconfigure_failed", error);
        }
        if (foreground_set || stops_set) {
            scheduler_.set_policy(foreground_set ? foreground : scheduler_.policy(),
                                  stops_set ? stops : std::vector<std::string>{});
        }

        PipelineConfig actual;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            actual = config_current_;
        }
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer),
                      "ALR1 OK width=%u height=%u codec=%s hdr=%u fps=%u bitrate=%u "
                      "foreground=%s test=%u",
                      actual.width, actual.height, codec_name(actual.codec),
                      actual.hdr ? 1u : 0u, actual.fps, actual.bitrate_kbps,
                      Scheduler::policy_name(scheduler_.policy()),
                      actual.test_pattern ? 1u : 0u);
        return std::string(buffer);
    }
    return err_response("unknown_command", "unsupported command " + command);
}

}  // namespace alr
