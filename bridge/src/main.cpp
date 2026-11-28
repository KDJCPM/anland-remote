#include <csignal>
#include <signal.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "bridge.h"
#include "config.h"
#include "log.h"

namespace {

void handle_signal(int /*signal_number*/) { alr::request_stop(); }

}  // namespace

int main(int argc, char* argv[]) {
    const alr::ConfigParseResult parsed = alr::parse_config(argc, argv);
    if (parsed.action == alr::ConfigAction::Help) {
        std::fputs(alr::usage_text(), stdout);
        return 0;
    }
    if (parsed.action == alr::ConfigAction::Error) {
        std::fprintf(stderr, "[anland-re] error: %s\n\n%s", parsed.error.c_str(),
                     alr::usage_text());
        return 2;
    }

    /* The bridge writes to pipes/sockets that may disappear; never die on
     * SIGPIPE (children restore SIG_DFL after fork). */
    std::signal(SIGPIPE, SIG_IGN);

    struct sigaction action;
    std::memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    ::sigaction(SIGINT, &action, nullptr);
    ::sigaction(SIGTERM, &action, nullptr);

    alr::Bridge bridge(parsed.config);
    return bridge.run();
}
