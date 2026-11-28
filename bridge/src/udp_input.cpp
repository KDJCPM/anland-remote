#include "udp_input.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "anland_remote_protocol.h"
#include "log.h"

namespace alr {
namespace {

constexpr int kReceiveBufferBytes = 4 * 1024 * 1024;
constexpr size_t kMaxDatagram = 8192;

static_assert(sizeof(struct alr_input_event) == sizeof(struct InputEvent),
              "alr_input_event and the Anland v3 InputEvent must share one ABI");

}  // namespace

UdpInput::UdpInput(uint16_t port) : port_(port) {}

UdpInput::~UdpInput() { stop(); }

void UdpInput::set_sink(Sink sink) {
    /* Must be called before start(); the pointer is not swapped live. */
    sink_ = std::move(sink);
}

bool UdpInput::start(std::string& error) {
    if (fd_ >= 0) {
        error = "UDP input already started";
        return false;
    }
    int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::string("socket(AF_INET, SOCK_DGRAM): ") + std::strerror(errno);
        return false;
    }
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int buffer_size = kReceiveBufferBytes;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size));

    struct sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(port_);
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) < 0) {
        error = "bind(UDP " + std::to_string(port_) + "): " + std::strerror(errno);
        ::close(fd);
        return false;
    }

    fd_ = fd;
    stop_.store(false);
    thread_ = std::thread(&UdpInput::loop, this);
    logf("touch UDP listening on 0.0.0.0:%u", port_);
    return true;
}

void UdpInput::stop() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void UdpInput::set_peer_ip(const std::string& numeric_ip) {
    std::lock_guard<std::mutex> lock(peer_mutex_);
    if (numeric_ip.empty()) {
        peer_family_ = 0;
        std::memset(peer_address_, 0, sizeof(peer_address_));
        return;
    }
    uint8_t buffer[16];
    if (::inet_pton(AF_INET, numeric_ip.c_str(), buffer) == 1) {
        peer_family_ = AF_INET;
        std::memcpy(peer_address_, buffer, 4);
        logf("touch UDP: accepting input from %s", numeric_ip.c_str());
        return;
    }
    if (::inet_pton(AF_INET6, numeric_ip.c_str(), buffer) == 1) {
        peer_family_ = AF_INET6;
        std::memcpy(peer_address_, buffer, 16);
        logf("touch UDP: accepting input from %s", numeric_ip.c_str());
        return;
    }
    peer_family_ = 0;
}

void UdpInput::clear_peer() {
    std::lock_guard<std::mutex> lock(peer_mutex_);
    peer_family_ = 0;
    std::memset(peer_address_, 0, sizeof(peer_address_));
}

bool UdpInput::source_allowed(const struct sockaddr_storage& source) const {
    std::lock_guard<std::mutex> lock(peer_mutex_);
    if (peer_family_ == AF_INET) {
        if (source.ss_family != AF_INET) return false;
        const auto* addr = reinterpret_cast<const struct sockaddr_in*>(&source);
        return std::memcmp(&addr->sin_addr, peer_address_, 4) == 0;
    }
    if (peer_family_ == AF_INET6) {
        if (source.ss_family != AF_INET6) return false;
        const auto* addr = reinterpret_cast<const struct sockaddr_in6*>(&source);
        return std::memcmp(&addr->sin6_addr, peer_address_, 16) == 0;
    }
    return false;
}

void UdpInput::loop() {
    uint8_t buffer[kMaxDatagram];
    uint64_t dropped_foreign = 0;
    uint64_t dropped_malformed = 0;

    while (!stop_.load()) {
        struct pollfd pfd;
        pfd.fd = fd_;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int result;
        do {
            result = ::poll(&pfd, 1, 200);
        } while (result < 0 && errno == EINTR);
        if (stop_.load()) break;
        if (result <= 0) continue;

        for (;;) {
            struct sockaddr_storage source;
            std::memset(&source, 0, sizeof(source));
            socklen_t source_length = sizeof(source);
            ssize_t received = ::recvfrom(fd_, buffer, sizeof(buffer), MSG_DONTWAIT,
                                          reinterpret_cast<struct sockaddr*>(&source),
                                          &source_length);
            if (received < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (received < static_cast<ssize_t>(sizeof(struct alr_input_packet))) {
                ++dropped_malformed;
                continue;
            }
            if (!source_allowed(source)) {
                ++dropped_foreign;
                if (dropped_foreign == 1 || (dropped_foreign % 256) == 0) {
                    logf("touch UDP: dropping packets from an unexpected source (%llu so far)",
                         static_cast<unsigned long long>(dropped_foreign));
                }
                continue;
            }
            struct alr_input_packet packet;
            std::memcpy(&packet, buffer, sizeof(packet));
            if (packet.magic != ALR_INPUT_MAGIC ||
                packet.version != ALR_PROTOCOL_VERSION || packet.count == 0 ||
                packet.count > ALR_INPUT_MAX_EVENTS) {
                ++dropped_malformed;
                continue;
            }
            const size_t expected =
                sizeof(struct alr_input_packet) +
                static_cast<size_t>(packet.count) * sizeof(struct alr_input_event);
            if (static_cast<size_t>(received) < expected) {
                ++dropped_malformed;
                continue;
            }
            InputBatch batch;
            batch.events.resize(packet.count);
            std::memcpy(batch.events.data(), buffer + sizeof(struct alr_input_packet),
                        static_cast<size_t>(packet.count) * sizeof(struct alr_input_event));
            if (sink_) sink_(std::move(batch));
        }
        if (dropped_malformed != 0 && (dropped_malformed % 256) == 0) {
            logf("touch UDP: %llu malformed packets dropped",
                 static_cast<unsigned long long>(dropped_malformed));
        }
    }
}

}  // namespace alr
