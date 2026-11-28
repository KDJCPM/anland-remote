/*
 * TCP settings / foreground-scheduling control channel.
 *
 * Listens on the same address and port number as the QUIC listener (TCP has a
 * separate socket namespace). Speaks the line protocol documented in
 * docs/PROTOCOL.md section 6:
 *
 *   ALR1 <COMMAND> [key=value ...]\n
 *   ALR1 OK [key=value ...]\n
 *   ALR1 ERR code=<code> msg=<text>\n
 *
 * One or many requests per connection; lines are bounded by ALR_TCP_MAX_LINE.
 */
#ifndef ALR_TCP_CONTROL_H
#define ALR_TCP_CONTROL_H

#include <atomic>
#include <memory>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace alr {

struct TcpRequest {
    std::string command;  // upper-case command name
    std::map<std::string, std::string> args;
    std::string raw;
};

class TcpControl {
public:
    /* Returns one response line (without the trailing newline). */
    using Handler = std::function<std::string(const TcpRequest& request)>;
    /* Low-latency keyboard input uses the same TCP listener but a separate
     * connection mode: newline-delimited "KB <action> <keycode>" and
     * "TX <utf8-hex>" lines.  These are fire-and-forget (no response). */
    using KeyHandler = std::function<void(uint32_t action, int32_t keycode)>;
    using TextHandler = std::function<void(const std::string& utf8)>;

    TcpControl(std::string ip, uint16_t port, Handler handler,
               KeyHandler key_handler = {}, TextHandler text_handler = {});
    ~TcpControl();

    TcpControl(const TcpControl&) = delete;
    TcpControl& operator=(const TcpControl&) = delete;

    bool start(std::string& error);
    void stop();

    /* Parse one request line; exposed for reuse/testing. */
    static bool parse_request(const std::string& line, TcpRequest& request,
                              std::string& error);

private:
    void accept_loop();
    struct ClientThread {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    void serve_client(int client_fd, std::shared_ptr<std::atomic<bool>> done);
    bool send_response(int client_fd, const std::string& response);

    std::string ip_;
    uint16_t port_;
    Handler handler_;
    KeyHandler key_handler_;
    TextHandler text_handler_;
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread accept_thread_;

    std::mutex clients_mutex_;
    std::set<int> client_fds_;
    std::vector<ClientThread> client_threads_;
};

}  // namespace alr

#endif  // ALR_TCP_CONTROL_H
