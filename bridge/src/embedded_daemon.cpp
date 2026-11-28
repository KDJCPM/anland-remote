#include "embedded_daemon.h"

#include <cerrno>
#include <cstring>

extern "C" {
#include "display_daemon.h"
}

#include "log.h"

namespace alr {

EmbeddedDaemon::~EmbeddedDaemon() { stop(); }

bool EmbeddedDaemon::start(const std::string& sock_path, std::string& error) {
    if (ctx_ != nullptr) {
        error = "embedded daemon already running";
        return false;
    }
    struct daemon_ctx* ctx = nullptr;
    if (::daemon_create(&ctx, sock_path.c_str()) < 0) {
        error = "cannot create embedded Anland daemon on '" + sock_path + "'";
        return false;
    }
    ctx_ = ctx;
    thread_ = std::thread([ctx] {
        ::daemon_run(ctx);
    });
    logf("embedded Anland display_daemon listening on %s", sock_path.c_str());
    return true;
}

void EmbeddedDaemon::stop() {
    if (ctx_ == nullptr) return;
    ::daemon_stop(ctx_);
    if (thread_.joinable()) thread_.join();
    ::daemon_destroy(ctx_);
    ctx_ = nullptr;
}

}  // namespace alr
