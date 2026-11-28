#include "tcp_control.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>

#include "anland_remote_protocol.h"
#include "log.h"

namespace alr {
namespace {

constexpr int kIdleTimeoutMs = 30000;
constexpr size_t kMaxResponseBytes = 8192;

std::string trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    auto is_space = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (begin < end && is_space(text[begin])) ++begin;
    while (end > begin && is_space(text[end - 1])) --end;
    return text.substr(begin, end - begin);
}

std::string to_upper(std::string text) {
    for (char& c : text) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return text;
}

bool send_all(int fd, const void* data, size_t size) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < size) {
        ssize_t n = ::send(fd, bytes + sent, size - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

}  // namespace

TcpControl::TcpControl(std::string ip, uint16_t port, Handler handler,
                       KeyHandler key_handler, TextHandler text_handler)
    : ip_(std::move(ip)),
      port_(port),
      handler_(std::move(handler)),
      key_handler_(std::move(key_handler)),
      text_handler_(std::move(text_handler)) {}

TcpControl::~TcpControl() { stop(); }

namespace {

int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool decode_hex(const std::string& text, std::string& out) {
    if ((text.size() & 1u) != 0 || text.size() > 800) return false;
    out.clear();
    out.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2) {
        const int hi = hex_nibble(text[i]);
        const int lo = hex_nibble(text[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

}  // namespace

bool TcpControl::parse_request(const std::string& line, TcpRequest& request,
                               std::string& error) {
    std::string text = trim(line);
    request = TcpRequest{};
    request.raw = text;
    const std::string prefix = ALR_TCP_REQ_PREFIX;
    if (text.compare(0, prefix.size(), prefix) != 0) {
        error = "missing 'ALR1 ' prefix";
        return false;
    }
    text = trim(text.substr(prefix.size()));
    if (text.empty()) {
        error = "empty command";
        return false;
    }
    size_t position = 0;
    while (position < text.size()) {
        while (position < text.size() && (text[position] == ' ' || text[position] == '\t'))
            ++position;
        size_t end = position;
        while (end < text.size() && text[end] != ' ' && text[end] != '\t') ++end;
        if (end == position) break;
        const std::string token = text.substr(position, end - position);
        position = end;
        const size_t equals = token.find('=');
        if (equals == std::string::npos) {
            if (request.command.empty()) {
                request.command = to_upper(token);
            } else {
                error = "unexpected bare token '" + token + "'";
                return false;
            }
        } else {
            if (request.command.empty()) {
                error = "key=value before the command";
                return false;
            }
            const std::string key = token.substr(0, equals);
            const std::string value = token.substr(equals + 1);
            if (key.empty()) {
                error = "empty argument name";
                return false;
            }
            request.args[key] = value;
        }
    }
    if (request.command.empty()) {
        error = "no command";
        return false;
    }
    return true;
}

bool TcpControl::start(std::string& error) {
    if (listen_fd_ >= 0) {
        error = "TCP control already started";
        return false;
    }
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::string("socket(AF_INET, SOCK_STREAM): ") + std::strerror(errno);
        return false;
    }
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in address;
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port_);
    if (::inet_pton(AF_INET, ip_.c_str(), &address.sin_addr) != 1) {
        error = "invalid TCP bind address '" + ip_ + "'";
        ::close(fd);
        return false;
    }
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&address), sizeof(address)) < 0) {
        error = "bind(TCP " + ip_ + ":" + std::to_string(port_) + "): " +
                std::strerror(errno) +
                " (another anland-re or service may already be listening; "
                "stop it or choose a different --alre-port)";
        ::close(fd);
        return false;
    }
    if (::listen(fd, 8) < 0) {
        error = "listen(TCP): " + std::string(std::strerror(errno));
        ::close(fd);
        return false;
    }
    listen_fd_ = fd;
    stop_.store(false);
    accept_thread_ = std::thread(&TcpControl::accept_loop, this);
    logf("TCP settings listening on %s:%u", ip_.c_str(), port_);
    return true;
}

void TcpControl::stop() {
    if (listen_fd_ < 0 && !accept_thread_.joinable()) return;
    stop_.store(true);
    if (accept_thread_.joinable()) accept_thread_.join();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        for (int fd : client_fds_) ::shutdown(fd, SHUT_RDWR);
    }
    for (ClientThread& entry : client_threads_) {
        if (entry.thread.joinable()) entry.thread.join();
    }
    client_threads_.clear();
}

void TcpControl::accept_loop() {
    while (!stop_.load()) {
        struct pollfd pfd;
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int result;
        do {
            result = ::poll(&pfd, 1, 200);
        } while (result < 0 && errno == EINTR);
        if (stop_.load()) break;
        if (result <= 0) continue;

        for (;;) {
            int client_fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (client_fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR) continue;
                break;
            }
            {
                std::lock_guard<std::mutex> lock(clients_mutex_);
                client_fds_.insert(client_fd);
            }
            /* Reap finished one-shot clients so a settings session does not
             * accumulate joinable threads for the life of the bridge. */
            for (auto it = client_threads_.begin(); it != client_threads_.end();) {
                if (it->done && it->done->load()) {
                    if (it->thread.joinable()) it->thread.join();
                    it = client_threads_.erase(it);
                } else {
                    ++it;
                }
            }
            auto done = std::make_shared<std::atomic<bool>>(false);
            client_threads_.push_back(ClientThread{
                std::thread(&TcpControl::serve_client, this, client_fd, done), done});
        }
    }
}

bool TcpControl::send_response(int client_fd, const std::string& response) {
    std::string line = response;
    if (line.size() > kMaxResponseBytes) line.resize(kMaxResponseBytes);
    line.push_back('\n');
    return send_all(client_fd, line.data(), line.size());
}

void TcpControl::serve_client(int client_fd,
                              std::shared_ptr<std::atomic<bool>> done) {
    std::string buffer;
    int64_t last_activity_ms = 0;
    {
        using namespace std::chrono;
        last_activity_ms =
            duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }
    bool running = true;
    while (!stop_.load() && running) {
        struct pollfd pfd;
        pfd.fd = client_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int result;
        do {
            result = ::poll(&pfd, 1, 250);
        } while (result < 0 && errno == EINTR);
        if (stop_.load()) break;

        if (result == 0) {
            using namespace std::chrono;
            const int64_t now =
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
            if (now - last_activity_ms > kIdleTimeoutMs) break;
            continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP)) break;

        char chunk[512];
        ssize_t n = ::recv(client_fd, chunk, sizeof(chunk), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (n == 0) break;
        buffer.append(chunk, static_cast<size_t>(n));
        {
            using namespace std::chrono;
            last_activity_ms =
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
        }

        for (;;) {
            const size_t newline = buffer.find('\n');
            if (newline == std::string::npos) {
                if (buffer.size() > ALR_TCP_MAX_LINE) {
                    send_response(client_fd,
                                  "ALR1 ERR code=line_too_long msg=request exceeds 1024 bytes");
                    running = false;
                }
                break;
            }
            std::string line = buffer.substr(0, newline);
            buffer.erase(0, newline + 1);
            if (line.size() > ALR_TCP_MAX_LINE) {
                send_response(client_fd,
                              "ALR1 ERR code=line_too_long msg=request exceeds 1024 bytes");
                running = false;
                break;
            }
            const std::string keyboard_line = trim(line);
            if (keyboard_line.empty()) continue;
            if (keyboard_line.compare(0, 3, "KB ") == 0 ||
                keyboard_line.compare(0, 3, "KB\t") == 0) {
                unsigned action = 0;
                int keycode = -1;
                if (std::sscanf(keyboard_line.c_str(), "KB %u %d", &action,
                                &keycode) == 2 &&
                    action <= 2 && key_handler_) {
                    key_handler_(action, keycode);
                }
                continue; /* fire and forget: no response */
            }
            if (keyboard_line.compare(0, 3, "TX ") == 0 ||
                keyboard_line.compare(0, 3, "TX\t") == 0) {
                std::string utf8;
                if (decode_hex(keyboard_line.substr(3), utf8) &&
                    !utf8.empty() && text_handler_) {
                    text_handler_(utf8);
                }
                continue; /* fire and forget: no response */
            }
            TcpRequest request;
            std::string error;
            std::string response;
            if (!parse_request(line, request, error)) {
                response = "ALR1 ERR code=bad_request msg=" + error;
            } else if (!handler_) {
                response = "ALR1 ERR code=internal msg=no handler";
            } else {
                response = handler_(request);
                if (response.empty()) response = "ALR1 OK";
            }
            if (!send_response(client_fd, response)) {
                running = false;
                break;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        client_fds_.erase(client_fd);
    }
    ::close(client_fd);
    if (done) done->store(true);
}

}  // namespace alr
