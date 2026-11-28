/*
 * Bare-UDP touch / pointer / tablet input receiver.
 *
 * The Android app sends `struct alr_input_packet` + up to ALR_INPUT_MAX_EVENTS
 * `struct alr_input_event` records to this port. Packets are accepted only from
 * the IP address of the active QUIC peer (learned at HELLO); every other source
 * is dropped. A tablet sample is kept in one batch so its atomic ordering is
 * preserved when forwarded to the Anland daemon.
 */
#ifndef ALR_UDP_INPUT_H
#define ALR_UDP_INPUT_H

#include <sys/socket.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "input.h"

namespace alr {

class UdpInput {
public:
    using Sink = std::function<void(InputBatch&&)>;

    explicit UdpInput(uint16_t port);
    ~UdpInput();

    UdpInput(const UdpInput&) = delete;
    UdpInput& operator=(const UdpInput&) = delete;

    void set_sink(Sink sink);
    bool start(std::string& error);
    void stop();

    /* Restrict accepted packets to this numeric peer IP ("" clears). */
    void set_peer_ip(const std::string& numeric_ip);
    void clear_peer();

private:
    void loop();
    bool source_allowed(const struct sockaddr_storage& source) const;

    uint16_t port_;
    int fd_ = -1;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    Sink sink_;

    mutable std::mutex peer_mutex_;
    int peer_family_ = 0; /* 0 = no peer learned yet */
    uint8_t peer_address_[16] = {0};
};

}  // namespace alr

#endif  // ALR_UDP_INPUT_H
