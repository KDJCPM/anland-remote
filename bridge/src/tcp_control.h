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

    TcpControl(std::string ip, uint16_t port, Handler handler);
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
    int listen_fd_ = -1;
    std::atomic<bool> stop_{false};
    std::thread accept_thread_;

    std::mutex clients_mutex_;
    std::set<int> client_fds_;
    std::vector<ClientThread> client_threads_;
};

}  // namespace alr

#endif  // ALR_TCP_CONTROL_H
