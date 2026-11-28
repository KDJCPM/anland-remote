#include "quic_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "log.h"
#include "wire.h"

namespace alr {
namespace {

constexpr size_t kMaxVideoQueueItems = 24;
constexpr size_t kMaxInflightStreamBytes = 32ull * 1024ull * 1024ull;
constexpr size_t kMaxDatagramsInflight = 512;
constexpr size_t kMaxStreamRxBuffer = static_cast<size_t>(ALR_MAX_FRAME_PAYLOAD) + 64;
constexpr uint64_t kMaxVideoBackpressureBytes = 32ull * 1024ull * 1024ull;

bool run_program(const std::vector<std::string>& argv, std::string& output) {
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
        ::dup2(fds[1], STDERR_FILENO);
        ::close(fds[0]);
        ::close(fds[1]);
        ::signal(SIGPIPE, SIG_DFL);
        std::vector<char*> args;
        args.reserve(argv.size() + 1);
        for (const std::string& a : argv) args.push_back(const_cast<char*>(a.c_str()));
        args.push_back(nullptr);
        ::execvp(args[0], args.data());
        ::_exit(127);
    }
    ::close(fds[1]);
    char chunk[4096];
    for (;;) {
        ssize_t n = ::read(fds[0], chunk, sizeof(chunk));
        if (n > 0) {
            output.append(chunk, static_cast<size_t>(n));
            if (output.size() > (256u << 10)) break;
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
    return r == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

}  // namespace

QuicServer::QuicServer() = default;

QuicServer::~QuicServer() { stop(); }

/* ------------------------------------------------------------------ */
/* Startup / shutdown.                                                 */
/* ------------------------------------------------------------------ */
bool QuicServer::generate_self_signed_certificate(std::string& error) {
    char pattern[] = "/tmp/anland-re.XXXXXX";
    char* dir = ::mkdtemp(pattern);
    if (dir == nullptr) {
        error = std::string("mkdtemp: ") + std::strerror(errno);
        return false;
    }
    cert_dir_ = dir;
    cert_path_ = cert_dir_ + "/cert.pem";
    key_path_ = cert_dir_ + "/key.pem";
    const std::vector<std::string> argv = {
        "openssl", "req",   "-x509",   "-newkey", "rsa:2048", "-sha256",
        "-nodes",  "-days", "3650",    "-keyout", key_path_,  "-out",
        cert_path_, "-subj", "/CN=anland-re",
    };
    std::string output;
    if (!run_program(argv, output)) {
        error = "failed to generate a self-signed certificate with openssl: " + output;
        cleanup_certificate_files();
        return false;
    }
    cert_generated_ = true;
    logf("using a generated self-signed TLS certificate (%s). This is intended "
         "for trusted LANs only; pass --cert/--key for a pinned certificate.",
         cert_path_.c_str());
    return true;
}

void QuicServer::cleanup_certificate_files() {
    if (!cert_generated_) return;
    if (!cert_path_.empty()) ::unlink(cert_path_.c_str());
    if (!key_path_.empty()) ::unlink(key_path_.c_str());
    if (!cert_dir_.empty()) ::rmdir(cert_dir_.c_str());
    cert_generated_ = false;
    cert_path_.clear();
    key_path_.clear();
    cert_dir_.clear();
}

bool QuicServer::start(const QuicServerOptions& options, std::string& error) {
    if (started_) {
        error = "QUIC server already started";
        return false;
    }
    options_ = options;

    if (options_.cert_file.empty() || options_.key_file.empty()) {
        if (!generate_self_signed_certificate(error)) {
            cleanup_certificate_files();
            return false;
        }
    } else {
        cert_path_ = options_.cert_file;
        key_path_ = options_.key_file;
    }

    QUIC_STATUS status = MsQuicOpen2(&api_);
    if (QUIC_FAILED(status) || api_ == nullptr) {
        error = "MsQuicOpen2 failed (0x" + std::to_string(status) + ")";
        cleanup_certificate_files();
        return false;
    }

    QUIC_REGISTRATION_CONFIG registration_config;
    registration_config.AppName = "anland-re";
    registration_config.ExecutionProfile = QUIC_EXECUTION_PROFILE_LOW_LATENCY;
    status = api_->RegistrationOpen(&registration_config, &registration_);
    if (QUIC_FAILED(status)) {
        error = "MsQuic RegistrationOpen failed";
        if (registration_ != nullptr) {
            api_->RegistrationClose(registration_);
            registration_ = nullptr;
        }
        MsQuicClose(api_);
        api_ = nullptr;
        cleanup_certificate_files();
        return false;
    }

    QUIC_SETTINGS settings{};
    settings.IsSet.DatagramReceiveEnabled = TRUE;
    settings.DatagramReceiveEnabled = TRUE;
    settings.IsSet.PeerBidiStreamCount = TRUE;
    settings.PeerBidiStreamCount = 2;
    settings.IsSet.PeerUnidiStreamCount = TRUE;
    settings.PeerUnidiStreamCount = 0;
    settings.IsSet.IdleTimeoutMs = TRUE;
    settings.IdleTimeoutMs = 30000;
    settings.IsSet.KeepAliveIntervalMs = TRUE;
    settings.KeepAliveIntervalMs = 5000;
    settings.IsSet.HandshakeIdleTimeoutMs = TRUE;
    settings.HandshakeIdleTimeoutMs = 10000;
    settings.IsSet.SendBufferingEnabled = TRUE;
    settings.SendBufferingEnabled = TRUE;
    settings.IsSet.CongestionControlAlgorithm = TRUE;
    /* BBR is an experimental opt-in: the public header hides the enum unless
     * preview features are enabled, and the linked MsQuic build may not include
     * it. ConfigurationOpen is retried with CUBIC if BBR is rejected. */
    const char* cc_env = std::getenv("ALR_CC");
    const bool want_bbr = cc_env != nullptr &&
                          (std::strcmp(cc_env, "bbr") == 0 ||
                           std::strcmp(cc_env, "BBR") == 0);
    const auto cc_bbr = static_cast<QUIC_CONGESTION_CONTROL_ALGORITHM>(1);
    settings.CongestionControlAlgorithm =
        want_bbr ? cc_bbr : QUIC_CONGESTION_CONTROL_ALGORITHM_CUBIC;
    logf("QUIC: congestion control = %s", want_bbr ? "bbr" : "cubic");

    QUIC_BUFFER alpn;
    alpn.Length = static_cast<uint32_t>(std::strlen(ALR_ALPN));
    alpn.Buffer = const_cast<uint8_t*>(reinterpret_cast<const uint8_t*>(ALR_ALPN));
    status = api_->ConfigurationOpen(registration_, &alpn, 1, &settings,
                                     sizeof(settings), this, &configuration_);
    if (QUIC_FAILED(status) && want_bbr) {
        logf("QUIC: BBR is not supported by this MsQuic build (0x%x); falling back to CUBIC",
             status);
        settings.CongestionControlAlgorithm = QUIC_CONGESTION_CONTROL_ALGORITHM_CUBIC;
        status = api_->ConfigurationOpen(registration_, &alpn, 1, &settings,
                                         sizeof(settings), this, &configuration_);
    }
    if (QUIC_FAILED(status)) {
        error = "MsQuic ConfigurationOpen failed";
        if (registration_ != nullptr) {
            api_->RegistrationClose(registration_);
            registration_ = nullptr;
        }
        MsQuicClose(api_);
        api_ = nullptr;
        cleanup_certificate_files();
        return false;
    }

    QUIC_CERTIFICATE_FILE certificate_file;
    certificate_file.PrivateKeyFile = key_path_.c_str();
    certificate_file.CertificateFile = cert_path_.c_str();
    QUIC_CREDENTIAL_CONFIG credential{};
    credential.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
    credential.Flags = QUIC_CREDENTIAL_FLAG_NONE;
    credential.CertificateFile = &certificate_file;
    status = api_->ConfigurationLoadCredential(configuration_, &credential);
    if (QUIC_FAILED(status)) {
        error = "MsQuic ConfigurationLoadCredential failed for " + cert_path_ + " / " +
                key_path_;
        if (configuration_ != nullptr) {
            api_->ConfigurationClose(configuration_);
            configuration_ = nullptr;
        }
        if (registration_ != nullptr) {
            api_->RegistrationClose(registration_);
            registration_ = nullptr;
        }
        MsQuicClose(api_);
        api_ = nullptr;
        cleanup_certificate_files();
        return false;
    }

    status = api_->ListenerOpen(registration_, &QuicServer::listener_callback, this,
                                &listener_);
    if (QUIC_FAILED(status)) {
        error = "MsQuic ListenerOpen failed";
        if (configuration_ != nullptr) {
            api_->ConfigurationClose(configuration_);
            configuration_ = nullptr;
        }
        if (registration_ != nullptr) {
            api_->RegistrationClose(registration_);
            registration_ = nullptr;
        }
        MsQuicClose(api_);
        api_ = nullptr;
        cleanup_certificate_files();
        return false;
    }

    QUIC_ADDR address;
    std::memset(&address, 0, sizeof(address));
    int family = AF_INET;
    if (options_.alre_ip.find(':') != std::string::npos) family = AF_INET6;
    QuicAddrSetFamily(&address, static_cast<QUIC_ADDRESS_FAMILY>(family));
    if (family == AF_INET) {
        if (::inet_pton(AF_INET, options_.alre_ip.c_str(), &address.Ipv4.sin_addr) != 1) {
            error = "--alre-ip is not a valid IPv4 literal";
            stop();
            return false;
        }
    } else {
        if (::inet_pton(AF_INET6, options_.alre_ip.c_str(), &address.Ipv6.sin6_addr) != 1) {
            error = "--alre-ip is not a valid IPv6 literal";
            stop();
            return false;
        }
    }
    QuicAddrSetPort(&address, options_.alre_port);

    status = api_->ListenerStart(listener_, &alpn, 1, &address);
    if (QUIC_SUCCEEDED(status)) listener_started_ = true;
    if (QUIC_FAILED(status)) {
        error = "MsQuic ListenerStart failed on the requested ip:port (" +
                std::to_string(status) + ")";
        stop();
        return false;
    }

    started_ = true;
    sender_stop_.store(false);
    sender_thread_ = std::thread(&QuicServer::sender_main, this);
    logf("QUIC listening on %s:%u (ALPN %s)", options_.alre_ip.c_str(), options_.alre_port,
         ALR_ALPN);
    return true;
}

void QuicServer::stop_sender() {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        sender_stop_.store(true);
    }
    queue_cv_.notify_all();
    if (sender_thread_.joinable()) sender_thread_.join();
    std::deque<VideoItem*> leftover;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        leftover.swap(video_queue_);
    }
    for (VideoItem* item : leftover) delete item;
}

void QuicServer::stop() {
    if (!started_ && api_ == nullptr && listener_ == nullptr) {
        cleanup_certificate_files();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(api_mutex_);
        stopping_ = true;
    }
    stop_sender();

    if (listener_ != nullptr && api_ != nullptr) {
        if (listener_started_) {
            api_->ListenerStop(listener_);
            {
                std::unique_lock<std::mutex> lock(api_mutex_);
                listener_stopped_cv_.wait_for(lock, std::chrono::seconds(2),
                                              [this] { return listener_stop_seen_; });
            }
            listener_started_ = false;
        }
        api_->ListenerClose(listener_);
        listener_ = nullptr;
    }

    HQUIC connection = nullptr;
    {
        std::lock_guard<std::mutex> lock(api_mutex_);
        connection = connection_;
    }
    bool connection_closed = (connection == nullptr);
    if (connection != nullptr && api_ != nullptr) {
        api_->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
        std::unique_lock<std::mutex> lock(api_mutex_);
        connection_closed = conn_closed_cv_.wait_for(
            lock, std::chrono::seconds(5), [this] { return connection_ == nullptr; });
    }

    if (!connection_closed) {
        /* The library still owns live handles: releasing datagram buffers here
         * could race a late DATAGRAM_SEND_STATE_CHANGED callback, so leave them
         * to the process exit path instead of risking a double free. */
        std::lock_guard<std::mutex> lock(datagram_mutex_);
        datagram_buffers_.clear();
        logf("QUIC: timed out waiting for the connection to close; skipping library cleanup");
        started_ = false;
        cleanup_certificate_files();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(datagram_mutex_);
        for (DgramBuf* buffer : datagram_buffers_) delete buffer;
        datagram_buffers_.clear();
    }

    if (api_ != nullptr) {
        if (configuration_ != nullptr) {
            api_->ConfigurationClose(configuration_);
            configuration_ = nullptr;
        }
        if (registration_ != nullptr) {
            api_->RegistrationClose(registration_);
            registration_ = nullptr;
        }
        MsQuicClose(api_);
        api_ = nullptr;
    }
    started_ = false;
    cleanup_certificate_files();
}

/* ------------------------------------------------------------------ */
/* Listener / connection callbacks.                                    */
/* ------------------------------------------------------------------ */
QUIC_STATUS QUIC_API QuicServer::listener_callback(HQUIC listener, void* context,
                                                   QUIC_LISTENER_EVENT* event) {
    auto* self = static_cast<QuicServer*>(context);
    if (self != nullptr && event != nullptr) self->handle_listener_event(listener, event);
    return QUIC_STATUS_SUCCESS;
}

void QuicServer::handle_listener_event(HQUIC listener, QUIC_LISTENER_EVENT* event) {
    (void)listener;
    switch (event->Type) {
        case QUIC_LISTENER_EVENT_NEW_CONNECTION: {
            HQUIC connection = event->NEW_CONNECTION.Connection;
            auto* ctx = new ConnCtx();
            ctx->server = this;
            ctx->handle = connection;
            api_->SetCallbackHandler(connection, reinterpret_cast<void*>(
                                                    &QuicServer::connection_callback),
                                     ctx);
            bool stopping_now = false;
            {
                std::lock_guard<std::mutex> lock(api_mutex_);
                stopping_now = stopping_;
            }
            if (stopping_now) {
                /* Shutting down: reject; the shutdown callback closes the handle
                 * exactly once. */
                api_->ConnectionShutdown(connection,
                                         QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
                return;
            }
            const QUIC_STATUS status =
                api_->ConnectionSetConfiguration(connection, configuration_);
            if (QUIC_FAILED(status)) {
                logf("QUIC: ConnectionSetConfiguration failed (0x%x)", status);
                /* Leave the context to the shutdown callback so the handle is
                 * closed exactly once. */
                return;
            }
            adopt_connection(connection, ctx);
            break;
        }
        case QUIC_LISTENER_EVENT_STOP_COMPLETE: {
            std::lock_guard<std::mutex> lock(api_mutex_);
            listener_stop_seen_ = true;
            listener_stopped_cv_.notify_all();
            break;
        }
        case QUIC_LISTENER_EVENT_DOS_MODE_CHANGED: {
            vlogf("QUIC: DoS mode %s",
                  event->DOS_MODE_CHANGED.DosModeEnabled ? "enabled" : "disabled");
            break;
        }
    }
}

void QuicServer::adopt_connection(HQUIC connection, ConnCtx* ctx) {
    HQUIC previous = nullptr;
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(api_mutex_);
        previous = connection_;
        connection_ = connection;
        connection_ctx_ = ctx;
        id = next_connection_id_++;
        ctx->id = id;
        active_connection_id_ = id;
        control_stream_ = nullptr;
        keyboard_stream_ = nullptr;
        video_stream_ = nullptr;
        config_sent_generation_ = 0;
        config_valid_ = false;
        hdr_valid_ = false;
        hdr_sent_generation_ = 0;
        have_peer_addr_ = false;
        datagram_send_enabled_.store(false);
        datagram_max_payload_.store(0);
    }
    if (previous != nullptr && previous != connection) {
        logf("QUIC: replacing the previous client connection");
        api_->ConnectionShutdown(previous, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
    }
    update_peer_address(connection);
    logf("QUIC: accepted client connection #%llu from %s",
         static_cast<unsigned long long>(id), peer_ip().c_str());
}

void QuicServer::update_peer_address(HQUIC connection) {
    if (api_ == nullptr || connection == nullptr) return;
    QUIC_ADDR address;
    std::memset(&address, 0, sizeof(address));
    uint32_t length = sizeof(address);
    const QUIC_STATUS status =
        api_->GetParam(connection, QUIC_PARAM_CONN_REMOTE_ADDRESS, &length, &address);
    if (QUIC_FAILED(status) || length < sizeof(struct sockaddr)) return;
    std::lock_guard<std::mutex> lock(api_mutex_);
    peer_addr_ = address;
    have_peer_addr_ = true;
}

QUIC_STATUS QUIC_API QuicServer::connection_callback(HQUIC connection, void* context,
                                                     QUIC_CONNECTION_EVENT* event) {
    auto* ctx = static_cast<ConnCtx*>(context);
    if (ctx != nullptr && ctx->server != nullptr && event != nullptr)
        ctx->server->handle_connection_event(ctx, event);
    (void)connection;
    return QUIC_STATUS_SUCCESS;
}

void QuicServer::handle_connection_event(ConnCtx* ctx, QUIC_CONNECTION_EVENT* event) {
    switch (event->Type) {
        case QUIC_CONNECTION_EVENT_CONNECTED: {
            update_peer_address(ctx->handle);
            const uint8_t enabled = TRUE;
            api_->SetParam(ctx->handle, QUIC_PARAM_CONN_DATAGRAM_SEND_ENABLED,
                           sizeof(enabled), &enabled);
            logf("QUIC: connection #%llu handshake complete (peer %s)",
                 static_cast<unsigned long long>(ctx->id), peer_ip().c_str());
            break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_TRANSPORT: {
            logf("QUIC: connection #%llu shutdown by transport (0x%x)",
                 static_cast<unsigned long long>(ctx->id),
                 event->SHUTDOWN_INITIATED_BY_TRANSPORT.Status);
            break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_INITIATED_BY_PEER: {
            logf("QUIC: connection #%llu closed by peer (0x%llx)",
                 static_cast<unsigned long long>(ctx->id),
                 static_cast<unsigned long long>(
                     event->SHUTDOWN_INITIATED_BY_PEER.ErrorCode));
            break;
        }
        case QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE: {
            on_connection_shutdown_complete(ctx);
            break;
        }
        case QUIC_CONNECTION_EVENT_PEER_ADDRESS_CHANGED: {
            if (event->PEER_ADDRESS_CHANGED.Address != nullptr) {
                std::lock_guard<std::mutex> lock(api_mutex_);
                peer_addr_ = *event->PEER_ADDRESS_CHANGED.Address;
                have_peer_addr_ = true;
            }
            break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_STATE_CHANGED: {
            const auto& state = event->DATAGRAM_STATE_CHANGED;
            if (state.SendEnabled && state.MaxSendLength > sizeof(struct alr_datagram_hdr)) {
                datagram_send_enabled_.store(true);
                datagram_max_payload_.store(
                    static_cast<uint32_t>(state.MaxSendLength -
                                          sizeof(struct alr_datagram_hdr)));
                vlogf("QUIC: datagrams enabled, max send payload %u bytes",
                      datagram_max_payload_.load());
            } else {
                const bool was_enabled = datagram_send_enabled_.exchange(false);
                datagram_max_payload_.store(0);
                if (was_enabled) {
                    logf("QUIC: peer stopped supporting QUIC datagrams; non-key "
                         "frames are dropped until a keyframe request");
                }
            }
            break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED: {
            /* The protocol is one-way for datagrams today; ignore client
             * datagrams without allocating anything. */
            break;
        }
        case QUIC_CONNECTION_EVENT_DATAGRAM_SEND_STATE_CHANGED: {
            auto* state = &event->DATAGRAM_SEND_STATE_CHANGED;
            if (state->ClientContext != nullptr &&
                QUIC_DATAGRAM_SEND_STATE_IS_FINAL(state->State)) {
                auto* buffer = static_cast<DgramBuf*>(state->ClientContext);
                {
                    std::lock_guard<std::mutex> lock(datagram_mutex_);
                    datagram_buffers_.erase(buffer);
                }
                state->ClientContext = nullptr;
                delete buffer;
            }
            break;
        }
        case QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED: {
            HQUIC stream = event->PEER_STREAM_STARTED.Stream;
            auto* stream_ctx = new StreamCtx();
            stream_ctx->server = this;
            stream_ctx->handle = stream;
            stream_ctx->conn = ctx;
            stream_ctx->kind = StreamCtx::Kind::Unknown;
            /* Install the callback before publishing the stream role, so a
             * concurrent clipboard send can never target a stream with no
             * handler yet. */
            api_->SetCallbackHandler(stream,
                                     reinterpret_cast<void*>(&QuicServer::stream_callback),
                                     stream_ctx);
            {
                std::lock_guard<std::mutex> lock(api_mutex_);
                if (connection_ctx_ != ctx) {
                    logf("QUIC: stream from a non-active connection ignored");
                    api_->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
                    break;
                }
                /* The client opens its two bidirectional streams in protocol
                 * order: control first, keyboard second.  Classifying on
                 * stream-open (as well as on the first frame) lets desktop
                 * clipboard updates flow even when the phone clipboard is empty
                 * and the keyboard stream is still idle.  Unidirectional client
                 * streams are not part of v1. */
                const bool unidirectional =
                    (event->PEER_STREAM_STARTED.Flags &
                     QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL) != 0;
                if (!unidirectional) {
                    if (control_stream_ == nullptr) {
                        stream_ctx->kind = StreamCtx::Kind::Control;
                        control_stream_ = stream_ctx;
                        logf("QUIC: client stream -> control");
                    } else if (keyboard_stream_ == nullptr) {
                        stream_ctx->kind = StreamCtx::Kind::Keyboard;
                        keyboard_stream_ = stream_ctx;
                        logf("QUIC: client stream -> keyboard");
                    } else {
                        logf("QUIC: unexpected third bidirectional client stream");
                    }
                }
            }
            break;
        }
        case QUIC_CONNECTION_EVENT_STREAMS_AVAILABLE:
            break;
        case QUIC_CONNECTION_EVENT_PEER_NEEDS_STREAMS:
            break;
        default:
            break;
    }
}

void QuicServer::on_connection_shutdown_complete(ConnCtx* ctx) {
    bool was_active = false;
    {
        std::lock_guard<std::mutex> lock(api_mutex_);
        if (connection_ctx_ == ctx) {
            was_active = true;
            connection_ = nullptr;
            connection_ctx_ = nullptr;
            control_stream_ = nullptr;
            keyboard_stream_ = nullptr;
            video_stream_ = nullptr;
            active_connection_id_ = 0;
            have_peer_addr_ = false;
            datagram_send_enabled_.store(false);
            datagram_max_payload_.store(0);
        }
        conn_closed_cv_.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(datagram_mutex_);
        for (auto it = datagram_buffers_.begin(); it != datagram_buffers_.end();) {
            DgramBuf* buffer = *it;
            if (buffer->connection_id == ctx->id) {
                it = datagram_buffers_.erase(it);
                delete buffer;
            } else {
                ++it;
            }
        }
    }
    api_->ConnectionClose(ctx->handle);
    delete ctx;
    if (was_active) {
        logf("QUIC: session ended");
        if (handler_ != nullptr) handler_->on_session_ended();
    }
}

/* ------------------------------------------------------------------ */
/* Stream callbacks.                                                   */
/* ------------------------------------------------------------------ */
QUIC_STATUS QUIC_API QuicServer::stream_callback(HQUIC stream, void* context,
                                                 QUIC_STREAM_EVENT* event) {
    auto* ctx = static_cast<StreamCtx*>(context);
    if (ctx != nullptr && ctx->server != nullptr && event != nullptr)
        ctx->server->handle_stream_event(ctx, event);
    (void)stream;
    return QUIC_STATUS_SUCCESS;
}

void QuicServer::handle_stream_event(StreamCtx* ctx, QUIC_STREAM_EVENT* event) {
    switch (event->Type) {
        case QUIC_STREAM_EVENT_RECEIVE: {
            const uint64_t total = event->RECEIVE.TotalBufferLength;
            if (ctx->rx.size() + total > kMaxStreamRxBuffer) {
                logf("QUIC: stream receive buffer overflow (%zu + %llu); aborting stream",
                     ctx->rx.size(), static_cast<unsigned long long>(total));
                api_->StreamShutdown(ctx->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
                return;
            }
            for (uint32_t i = 0; i < event->RECEIVE.BufferCount; ++i) {
                const QUIC_BUFFER& buffer = event->RECEIVE.Buffers[i];
                if (buffer.Length != 0)
                    ctx->rx.insert(ctx->rx.end(), buffer.Buffer,
                                   buffer.Buffer + buffer.Length);
            }
            api_->StreamReceiveComplete(ctx->handle, total);
            process_stream_buffer(ctx);
            break;
        }
        case QUIC_STREAM_EVENT_SEND_COMPLETE: {
            auto* buffer = static_cast<SendBuf*>(event->SEND_COMPLETE.ClientContext);
            if (buffer != nullptr) {
                if (buffer->ack_keyframe_id != 0) {
                    std::lock_guard<std::mutex> lock(kf_ack_mutex_);
                    if (buffer->ack_keyframe_id > kf_ack_done_id_)
                        kf_ack_done_id_ = buffer->ack_keyframe_id;
                    kf_ack_cv_.notify_all();
                }
                free_send_buffer(buffer);
            }
            break;
        }
        case QUIC_STREAM_EVENT_PEER_SEND_SHUTDOWN:
            vlogf("QUIC: peer finished sending on a stream");
            break;
        case QUIC_STREAM_EVENT_PEER_SEND_ABORTED:
        case QUIC_STREAM_EVENT_PEER_RECEIVE_ABORTED:
            vlogf("QUIC: peer aborted a stream (0x%llx)",
                  static_cast<unsigned long long>(event->PEER_SEND_ABORTED.ErrorCode));
            break;
        case QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE: {
            on_stream_shutdown_complete(ctx);
            break;
        }
        case QUIC_STREAM_EVENT_START_COMPLETE: {
            if (QUIC_FAILED(event->START_COMPLETE.Status)) {
                logf("QUIC: stream start failed (0x%x)", event->START_COMPLETE.Status);
            }
            break;
        }
        case QUIC_STREAM_EVENT_IDEAL_SEND_BUFFER_SIZE:
            break;
        default:
            break;
    }
}

void QuicServer::on_stream_shutdown_complete(StreamCtx* ctx) {
    {
        std::lock_guard<std::mutex> lock(api_mutex_);
        if (control_stream_ == ctx) control_stream_ = nullptr;
        if (keyboard_stream_ == ctx) keyboard_stream_ = nullptr;
        if (video_stream_ == ctx) video_stream_ = nullptr;
    }
    api_->StreamClose(ctx->handle);
    delete ctx;
}

void QuicServer::free_send_buffer(SendBuf* buffer) {
    if (buffer == nullptr) return;
    inflight_stream_bytes_.fetch_sub(buffer->total_bytes);
    delete buffer;
}

/* ------------------------------------------------------------------ */
/* Incoming frame dispatch.                                            */
/* ------------------------------------------------------------------ */
void QuicServer::classify_stream_if_needed(StreamCtx* ctx, uint16_t type) {
    if (ctx->kind != StreamCtx::Kind::Unknown) return;
    bool is_control = false;
    bool is_keyboard = false;
    switch (type) {
        case ALR_MSG_HELLO_REQ:
        case ALR_MSG_KEYFRAME_REQ:
        case ALR_MSG_PING:
        case ALR_MSG_DISCONNECT:
            is_control = true;
            break;
        case ALR_MSG_KEY_EVENT:
        case ALR_MSG_TEXT_INPUT:
        case ALR_MSG_CLIPBOARD_SET:
            is_keyboard = true;
            break;
        default:
            break;
    }
    if (!is_control && !is_keyboard) {
        logf("QUIC: unknown message type %u on a client stream", type);
        return;
    }
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (is_control) {
        if (control_stream_ != nullptr) {
            logf("QUIC: duplicate control stream ignored");
            return;
        }
        ctx->kind = StreamCtx::Kind::Control;
        control_stream_ = ctx;
    } else {
        if (keyboard_stream_ != nullptr) {
            logf("QUIC: duplicate keyboard stream ignored");
            return;
        }
        ctx->kind = StreamCtx::Kind::Keyboard;
        keyboard_stream_ = ctx;
    }
    vlogf("QUIC: classified client stream as %s",
          is_control ? "control" : "keyboard");
}

void QuicServer::process_stream_buffer(StreamCtx* ctx) {
    for (;;) {
        if (ctx->rx.size() < sizeof(struct alr_frame_hdr)) return;
        struct alr_frame_hdr hdr;
        if (!parse_frame_header(ctx->rx.data(), ctx->rx.size(), hdr)) {
            logf("QUIC: malformed frame header on a client stream; aborting stream");
            api_->StreamShutdown(ctx->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
            return;
        }
        const size_t total = sizeof(struct alr_frame_hdr) + hdr.size;
        if (ctx->rx.size() < total) return;
        const uint8_t* payload = ctx->rx.data() + sizeof(struct alr_frame_hdr);
        if (ctx->kind == StreamCtx::Kind::Unknown) {
            classify_stream_if_needed(ctx, hdr.type);
            if (ctx->kind == StreamCtx::Kind::Unknown) {
                api_->StreamShutdown(ctx->handle, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 0);
                return;
            }
        }
        if (ctx->kind == StreamCtx::Kind::Control) {
            handle_control_frame(ctx, hdr, payload, hdr.size);
        } else if (ctx->kind == StreamCtx::Kind::Keyboard) {
            handle_keyboard_frame(ctx, hdr, payload, hdr.size);
        }
        ctx->rx.erase(ctx->rx.begin(),
                      ctx->rx.begin() + static_cast<std::ptrdiff_t>(total));
    }
}

void QuicServer::handle_control_frame(StreamCtx* ctx, const struct alr_frame_hdr& hdr,
                                      const uint8_t* payload, size_t size) {
    switch (hdr.type) {
        case ALR_MSG_HELLO_REQ: {
            if (size < sizeof(struct alr_hello_req)) {
                logf("QUIC: short HELLO_REQ (%zu bytes)", size);
                return;
            }
            struct alr_hello_req request;
            std::memcpy(&request, payload, sizeof(request));
            vlogf("QUIC: HELLO_REQ %ux%u refresh=%u flags=0x%x client='%.*s'",
                  request.width, request.height, request.refresh_mhz, request.flags, 32,
                  request.client);
            if (handler_ != nullptr)
                handler_->on_hello(ctx->conn->id, request, hdr.seq, hdr.pts_us);
            break;
        }
        case ALR_MSG_KEYFRAME_REQ:
            if (handler_ != nullptr) handler_->on_keyframe_request();
            break;
        case ALR_MSG_PING:
            if (handler_ != nullptr) handler_->on_ping(hdr.seq, hdr.pts_us);
            break;
        case ALR_MSG_DISCONNECT:
            if (handler_ != nullptr) handler_->on_disconnect_request();
            break;
        default:
            vlogf("QUIC: ignoring control message type %u", hdr.type);
            break;
    }
}

void QuicServer::handle_keyboard_frame(StreamCtx* ctx, const struct alr_frame_hdr& hdr,
                                       const uint8_t* payload, size_t size) {
    (void)ctx;
    switch (hdr.type) {
        case ALR_MSG_KEY_EVENT: {
            if (size < sizeof(struct alr_key_event)) return;
            struct alr_key_event event;
            std::memcpy(&event, payload, sizeof(event));
            if (handler_ != nullptr) handler_->on_key_event(event);
            break;
        }
        case ALR_MSG_TEXT_INPUT: {
            std::vector<uint8_t> data(payload, payload + size);
            if (handler_ != nullptr) handler_->on_text_input(std::move(data));
            break;
        }
        case ALR_MSG_CLIPBOARD_SET: {
            std::vector<uint8_t> data(payload, payload + size);
            if (handler_ != nullptr) handler_->on_clipboard_set(std::move(data));
            break;
        }
        default:
            vlogf("QUIC: ignoring keyboard message type %u", hdr.type);
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Sending.                                                            */
/* ------------------------------------------------------------------ */
bool QuicServer::stream_send_payload(HQUIC stream, uint16_t type, uint32_t flags,
                                     uint64_t seq, int64_t pts_us,
                                     std::vector<uint8_t>&& payload,
                                     uint64_t ack_keyframe_id) {
    if (api_ == nullptr || stream == nullptr) return false;
    auto* buffer = new SendBuf();
    std::memset(&buffer->hdr, 0, sizeof(buffer->hdr));
    buffer->hdr.magic = ALR_FRAME_MAGIC;
    buffer->hdr.version = static_cast<uint16_t>(ALR_PROTOCOL_VERSION);
    buffer->hdr.type = type;
    buffer->hdr.flags = flags;
    buffer->hdr.size = static_cast<uint32_t>(payload.size());
    buffer->hdr.seq = seq;
    buffer->hdr.pts_us = pts_us;
    buffer->payload = std::move(payload);
    buffer->ack_keyframe_id = ack_keyframe_id;
    buffer->buffer_count = 1;
    buffer->buffers[0].Length = static_cast<uint32_t>(sizeof(struct alr_frame_hdr));
    buffer->buffers[0].Buffer = reinterpret_cast<uint8_t*>(&buffer->hdr);
    buffer->total_bytes = static_cast<uint32_t>(sizeof(struct alr_frame_hdr));
    if (!buffer->payload.empty()) {
        buffer->buffers[1].Length = static_cast<uint32_t>(buffer->payload.size());
        buffer->buffers[1].Buffer = buffer->payload.data();
        buffer->buffer_count = 2;
        buffer->total_bytes += static_cast<uint32_t>(buffer->payload.size());
    }
    inflight_stream_bytes_.fetch_add(buffer->total_bytes);
    const QUIC_STATUS status =
        api_->StreamSend(stream, buffer->buffers, buffer->buffer_count,
                         QUIC_SEND_FLAG_NONE, buffer);
    if (QUIC_FAILED(status)) {
        inflight_stream_bytes_.fetch_sub(buffer->total_bytes);
        delete buffer;
        return false;
    }
    return true;
}

bool QuicServer::send_control_locked(uint16_t type, uint32_t flags, uint64_t seq,
                                     int64_t pts_us, const void* payload, size_t size) {
    if (control_stream_ == nullptr) return false;
    std::vector<uint8_t> data;
    if (payload != nullptr && size != 0)
        data.assign(static_cast<const uint8_t*>(payload),
                    static_cast<const uint8_t*>(payload) + size);
    return stream_send_payload(control_stream_->handle, type, flags, seq, pts_us,
                               std::move(data));
}

bool QuicServer::send_hello_resp(uint64_t connection_id,
                                 const struct alr_hello_resp& resp) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (connection_ctx_ == nullptr || connection_ctx_->id != connection_id) return false;
    return send_control_locked(ALR_MSG_HELLO_RESP, 0, next_msg_seq_.fetch_add(1), 0,
                               &resp, sizeof(resp));
}

bool QuicServer::start_video_stream(uint64_t connection_id) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (connection_ctx_ == nullptr || connection_ctx_->id != connection_id) return false;
    if (video_stream_ != nullptr) return true;
    HQUIC stream = nullptr;
    const QUIC_STATUS status =
        api_->StreamOpen(connection_, QUIC_STREAM_OPEN_FLAG_UNIDIRECTIONAL,
                         &QuicServer::stream_callback, nullptr, &stream);
    if (QUIC_FAILED(status)) {
        logf("QUIC: StreamOpen(video) failed");
        return false;
    }
    auto* ctx = new StreamCtx();
    ctx->server = this;
    ctx->handle = stream;
    ctx->conn = connection_ctx_;
    ctx->kind = StreamCtx::Kind::Video;
    api_->SetCallbackHandler(stream, reinterpret_cast<void*>(&QuicServer::stream_callback),
                             ctx);
    video_stream_ = ctx;
    config_sent_generation_ = 0;
    /* Start the stream explicitly: the server-initiated stream is otherwise
     * invisible to the peer. */
    const QUIC_STATUS start_status =
        api_->StreamStart(stream, QUIC_STREAM_START_FLAG_IMMEDIATE);
    if (QUIC_FAILED(start_status)) {
        logf("QUIC: StreamStart(video) failed");
        return false;
    }
    vlogf("QUIC: reliable video stream opened");
    return true;
}

bool QuicServer::send_status(const struct alr_status& status) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    return send_control_locked(ALR_MSG_STATUS, 0, next_msg_seq_.fetch_add(1), 0, &status,
                               sizeof(status));
}

bool QuicServer::send_pong(uint64_t seq, int64_t pts_us) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    return send_control_locked(ALR_MSG_PONG, 0, seq, pts_us, nullptr, 0);
}

bool QuicServer::send_consumer_var(uint32_t var, uint32_t value) {
    struct alr_consumer_var payload;
    payload.var = var;
    payload.value = value;
    std::lock_guard<std::mutex> lock(api_mutex_);
    return send_control_locked(ALR_MSG_CONSUMER_VAR, 0, next_msg_seq_.fetch_add(1), 0,
                               &payload, sizeof(payload));
}

bool QuicServer::send_clipboard_data(const std::vector<uint8_t>& payload) {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (keyboard_stream_ == nullptr) return false;
    if (payload.size() > ALR_MAX_CLIPBOARD_PAYLOAD) {
        logf("QUIC: clipboard payload too large (%zu bytes); dropped",
             payload.size());
        return false;
    }
    std::vector<uint8_t> copy(payload);
    return stream_send_payload(keyboard_stream_->handle, ALR_MSG_CLIPBOARD_DATA, 0,
                               next_msg_seq_.fetch_add(1), 0, std::move(copy));
}

/* ------------------------------------------------------------------ */
/* Outgoing video pipeline.                                            */
/* ------------------------------------------------------------------ */
void QuicServer::publish_video_config(const VideoConfigInfo& config) {
    enqueue_video_item(VideoItem{VideoItem::Kind::Config, config, {}, {}});
}

void QuicServer::publish_hdr_metadata(const struct alr_hdr_metadata& metadata) {
    VideoItem item;
    item.kind = VideoItem::Kind::HdrMetadata;
    item.hdr = metadata;
    enqueue_video_item(std::move(item));
}

void QuicServer::publish_frame(EncodedFrame&& frame) {
    VideoItem item;
    item.kind = VideoItem::Kind::Frame;
    item.frame = std::move(frame);
    enqueue_video_item(std::move(item));
}

void QuicServer::enqueue_video_item(VideoItem&& item) {
    std::vector<VideoItem*> dropped;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        const bool is_frame = (item.kind == VideoItem::Kind::Frame);
        if (is_frame && video_queue_.size() >= kMaxVideoQueueItems) {
            /* Bounded handoff: drop the oldest queued *frame* (never a pending
             * codec-config or HDR-metadata update) so the capture/encode path
             * never blocks on the network. */
            for (auto it = video_queue_.begin(); it != video_queue_.end(); ++it) {
                if ((*it)->kind == VideoItem::Kind::Frame) {
                    dropped.push_back(*it);
                    video_queue_.erase(it);
                    break;
                }
            }
            stat_frames_dropped_.fetch_add(1);
        }
        /* Hard cap even for control items: an encoder restarted in a loop must
         * never unbound this queue. */
        while (video_queue_.size() >= kMaxVideoQueueItems * 2) {
            dropped.push_back(video_queue_.front());
            video_queue_.pop_front();
        }
        auto* heap_item = new VideoItem(std::move(item));
        video_queue_.push_back(heap_item);
    }
    for (VideoItem* item_ptr : dropped) delete item_ptr;
    queue_cv_.notify_one();
}

void QuicServer::sender_main() {
    for (;;) {
        VideoItem* item = nullptr;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait_for(lock, std::chrono::milliseconds(200), [this] {
                return sender_stop_.load() || !video_queue_.empty();
            });
            if (sender_stop_.load()) break;
            if (video_queue_.empty()) continue;
            item = video_queue_.front();
            video_queue_.pop_front();
        }
        if (item == nullptr) continue;

        if (item->kind == VideoItem::Kind::Config) {
            std::lock_guard<std::mutex> lock(api_mutex_);
            latest_config_ = item->config;
            config_valid_ = !latest_config_.extradata.empty();
            if (config_valid_) send_video_config_locked();
        } else if (item->kind == VideoItem::Kind::HdrMetadata) {
            std::lock_guard<std::mutex> lock(api_mutex_);
            latest_hdr_ = item->hdr;
            hdr_valid_ = true;
        } else if (item->kind == VideoItem::Kind::Frame) {
            EncodedFrame& frame = item->frame;
            if (frame.keyframe) {
                bool sent = false;
                size_t keyframe_bytes = frame.data.size();
                const uint64_t keyframe_seq = frame.seq;
                std::unique_lock<std::mutex> lock(api_mutex_);
                const bool size_ok = keyframe_bytes <= ALR_MAX_VIDEO_FRAME;
                if (video_stream_ != nullptr && !size_ok) {
                    logf("QUIC: keyframe too large (%zu bytes > %u); dropped",
                         keyframe_bytes, (unsigned)ALR_MAX_VIDEO_FRAME);
                } else if (video_stream_ != nullptr) {
                    const bool config_matches =
                        config_valid_ && latest_config_.generation == frame.config_generation;
                    const bool hdr_ready = !frame.hdr || hdr_valid_;
                    if (!config_matches) {
                        vlogf("QUIC: keyframe dropped because its codec config is not ready");
                    } else if (!hdr_ready) {
                        vlogf("QUIC: HDR keyframe dropped because HDR metadata is not ready");
                    } else if (!send_video_config_locked()) {
                        vlogf("QUIC: keyframe dropped because the codec config could not be sent");
                    } else if (inflight_stream_bytes_.load() > kMaxVideoBackpressureBytes) {
                        vlogf("QUIC: reliable stream is backed up; dropping keyframe");
                    } else {
                        uint64_t kf_id = 0;
                        {
                            std::lock_guard<std::mutex> lock(kf_ack_mutex_);
                            kf_id = ++kf_ack_next_id_;
                        }
                        sent = stream_send_payload(
                            video_stream_->handle, ALR_MSG_VIDEO_FRAME,
                            ALR_VIDEO_FLAG_KEYFRAME | (frame.hdr ? ALR_VIDEO_FLAG_HDR : 0),
                            frame.seq, frame.pts_us, std::move(frame.data), kf_id);
                        if (sent) {
                            /* Do not hold api_mutex_ while waiting for the ack:
                             * STATUS/HELLO/clipboard sends must stay responsive. */
                            lock.unlock();
                            std::unique_lock<std::mutex> ack_lock(kf_ack_mutex_);
                            kf_ack_cv_.wait_for(ack_lock, std::chrono::milliseconds(750),
                                                [this, kf_id] {
                                                    return kf_ack_done_id_ >= kf_id;
                                                });
                        }
                    }
                }
                if (sent) {
                    stat_frames_sent_.fetch_add(1);
                    vlogf("QUIC: sent keyframe seq=%llu (%zu bytes)",
                          static_cast<unsigned long long>(keyframe_seq), keyframe_bytes);
                } else {
                    stat_frames_dropped_.fetch_add(1);
                }
            } else {
                bool ready = false;
                {
                    std::lock_guard<std::mutex> lock(api_mutex_);
                    ready = video_stream_ != nullptr && config_valid_ &&
                            config_sent_generation_ == frame.config_generation &&
                            (!frame.hdr || hdr_sent_generation_ == frame.config_generation);
                }
                if (!ready) {
                    stat_frames_dropped_.fetch_add(1);
                } else if (inflight_stream_bytes_.load() > kMaxInflightStreamBytes) {
                    stat_frames_dropped_.fetch_add(1);
                } else {
                    send_datagram_frame(frame);
                }
            }
        }
        delete item;
    }
}

bool QuicServer::send_video_config_locked() {
    if (video_stream_ == nullptr) return false;
    if (!config_valid_ || latest_config_.extradata.empty()) return false;

    if (config_sent_generation_ != latest_config_.generation) {
        struct alr_video_config config;
        std::memset(&config, 0, sizeof(config));
        config.codec = static_cast<uint32_t>(latest_config_.codec);
        config.width = latest_config_.width;
        config.height = latest_config_.height;
        config.profile = latest_config_.hdr ? 2u : 1u;
        config.extradata_size = static_cast<uint32_t>(latest_config_.extradata.size());
        config.flags = latest_config_.hdr ? ALR_VIDEO_FLAG_HDR : 0;

        std::vector<uint8_t> payload;
        payload.resize(sizeof(config) + latest_config_.extradata.size());
        std::memcpy(payload.data(), &config, sizeof(config));
        std::memcpy(payload.data() + sizeof(config), latest_config_.extradata.data(),
                    latest_config_.extradata.size());
        const bool ok = stream_send_payload(
            video_stream_->handle, ALR_MSG_VIDEO_CONFIG,
            latest_config_.hdr ? ALR_VIDEO_FLAG_HDR : 0u,
            next_msg_seq_.fetch_add(1), 0, std::move(payload));
        if (!ok) return false;
        config_sent_generation_ = latest_config_.generation;
    }

    /* HDR metadata is mandatory before the first HDR frame, and may become
     * available after the codec config (they are published as separate queue
     * items), so make sure it is flushed even when the config was already sent. */
    if (latest_config_.hdr && hdr_valid_ &&
        hdr_sent_generation_ != latest_config_.generation) {
        struct alr_hdr_metadata metadata = latest_hdr_;
        std::vector<uint8_t> hdr_payload(sizeof(metadata));
        std::memcpy(hdr_payload.data(), &metadata, sizeof(metadata));
        if (!stream_send_payload(video_stream_->handle, ALR_MSG_HDR_METADATA,
                                 ALR_VIDEO_FLAG_HDR, next_msg_seq_.fetch_add(1), 0,
                                 std::move(hdr_payload))) {
            return false;
        }
        hdr_sent_generation_ = latest_config_.generation;
    }

    if (latest_config_.hdr && !hdr_valid_) return false;
    return true;
}

bool QuicServer::send_datagram_frame(const EncodedFrame& frame) {
    if (!datagram_send_enabled_.load()) {
        stat_frames_dropped_.fetch_add(1);
        return false;
    }
    const uint32_t max_payload = datagram_max_payload_.load();
    if (max_payload < 64) {
        stat_frames_dropped_.fetch_add(1);
        return false;
    }
    size_t fragment_size = std::min<size_t>(ALR_DGRAM_MAX_PAYLOAD, max_payload);
    if (fragment_size == 0) fragment_size = 1;
    const size_t frame_size = frame.data.size();
    size_t fragment_count = (frame_size + fragment_size - 1) / fragment_size;
    if (fragment_count == 0) fragment_count = 1;
    if (frame_size > ALR_MAX_DATAGRAM_FRAME) {
        stat_frames_dropped_.fetch_add(1);
        return false;
    }
    if (fragment_count > 65535) {
        stat_frames_dropped_.fetch_add(1);
        return false;
    }

    std::lock_guard<std::mutex> lock(api_mutex_);
    if (connection_ == nullptr) return false;
    const uint64_t connection_id = active_connection_id_;

    size_t sent = 0;
    for (size_t index = 0; index < fragment_count; ++index) {
        const size_t offset = index * fragment_size;
        const size_t length = std::min(fragment_size, frame_size - offset);
        auto* buffer = new DgramBuf();
        buffer->connection_id = connection_id;
        buffer->data.resize(sizeof(struct alr_datagram_hdr) + length);
        struct alr_datagram_hdr header;
        std::memset(&header, 0, sizeof(header));
        header.magic = ALR_DGRAM_MAGIC;
        header.version = static_cast<uint16_t>(ALR_PROTOCOL_VERSION);
        header.flags = (frame.hdr ? ALR_DGRAM_FLAG_HDR : 0u) |
                       (index + 1 == fragment_count ? ALR_DGRAM_FLAG_LAST_FRAG : 0u);
        header.seq = frame.seq;
        header.pts_us = frame.pts_us;
        header.frame_size = static_cast<uint32_t>(frame_size);
        header.frag_index = static_cast<uint16_t>(index);
        header.frag_count = static_cast<uint16_t>(fragment_count);
        header.payload_size = static_cast<uint32_t>(length);
        std::memcpy(buffer->data.data(), &header, sizeof(header));
        if (length != 0) {
            std::memcpy(buffer->data.data() + sizeof(header), frame.data.data() + offset,
                        length);
        }
        buffer->buffer.Length = static_cast<uint32_t>(buffer->data.size());
        buffer->buffer.Buffer = buffer->data.data();
        {
            std::lock_guard<std::mutex> dlock(datagram_mutex_);
            if (datagram_buffers_.size() >= kMaxDatagramsInflight) {
                /* Network is behind; do not queue unbounded datagram buffers. */
                delete buffer;
                stat_frames_dropped_.fetch_add(1);
                return sent != 0;
            }
            datagram_buffers_.insert(buffer);
        }
        const QUIC_STATUS status = api_->DatagramSend(
            connection_, &buffer->buffer, 1, QUIC_SEND_FLAG_NONE, buffer);
        if (QUIC_FAILED(status)) {
            {
                std::lock_guard<std::mutex> dlock(datagram_mutex_);
                datagram_buffers_.erase(buffer);
            }
            delete buffer;
            stat_frames_dropped_.fetch_add(1);
            return sent != 0;
        }
        ++sent;
        stat_datagrams_sent_.fetch_add(1);
    }
    if (sent == fragment_count) stat_frames_sent_.fetch_add(1);
    else stat_frames_dropped_.fetch_add(1);
    return sent != 0;
}

/* ------------------------------------------------------------------ */
/* Queries.                                                            */
/* ------------------------------------------------------------------ */
void QuicServer::disconnect_active() {
    HQUIC connection = nullptr;
    {
        std::lock_guard<std::mutex> lock(api_mutex_);
        connection = connection_;
    }
    if (connection != nullptr && api_ != nullptr) {
        logf("QUIC: disconnecting the active session on request");
        api_->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    }
}

bool QuicServer::has_active_connection() const {
    std::lock_guard<std::mutex> lock(api_mutex_);
    return connection_ != nullptr;
}

uint64_t QuicServer::active_connection_id() const {
    std::lock_guard<std::mutex> lock(api_mutex_);
    return active_connection_id_;
}

std::string QuicServer::peer_ip() const {
    std::lock_guard<std::mutex> lock(api_mutex_);
    if (!have_peer_addr_) return std::string();
    char text[INET6_ADDRSTRLEN];
    std::memset(text, 0, sizeof(text));
    if (peer_addr_.Ip.sa_family == AF_INET) {
        if (::inet_ntop(AF_INET, &peer_addr_.Ipv4.sin_addr, text, sizeof(text)) == nullptr)
            return std::string();
    } else if (peer_addr_.Ip.sa_family == AF_INET6) {
        if (::inet_ntop(AF_INET6, &peer_addr_.Ipv6.sin6_addr, text, sizeof(text)) == nullptr)
            return std::string();
    } else {
        return std::string();
    }
    return std::string(text);
}

QuicServer::Stats QuicServer::stats() const {
    Stats out;
    out.frames_sent = stat_frames_sent_.load();
    out.frames_dropped = stat_frames_dropped_.load();
    out.datagrams_sent = stat_datagrams_sent_.load();
    return out;
}

}  // namespace alr
