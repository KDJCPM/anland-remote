/*
 * In-process Anland v3 display_daemon.
 *
 * anland-re is normally the only Anland process that needs to run on the host:
 * rather than requiring a separately started display_daemon, the bridge can
 * host the daemon's rendezvous logic itself.  The producer (compositor
 * backend) then connects to the same --sock path it always used, and the
 * bridge's consumer side connects right back to this in-process listener.
 */
#ifndef ALR_EMBEDDED_DAEMON_H
#define ALR_EMBEDDED_DAEMON_H

#include <string>
#include <thread>

struct daemon_ctx;

namespace alr {

class EmbeddedDaemon {
public:
    EmbeddedDaemon() = default;
    ~EmbeddedDaemon();

    EmbeddedDaemon(const EmbeddedDaemon&) = delete;
    EmbeddedDaemon& operator=(const EmbeddedDaemon&) = delete;

    /* Binds/listens synchronously, then runs the daemon loop on a thread.
     * Returns false with `error` set when the socket cannot be created. */
    bool start(const std::string& sock_path, std::string& error);

    /* Stops and joins the loop, closes all client fds, unlinks the socket. */
    void stop();

    bool running() const { return ctx_ != nullptr; }

private:
    struct daemon_ctx* ctx_ = nullptr;
    std::thread thread_;
};

}  // namespace alr

#endif  // ALR_EMBEDDED_DAEMON_H
