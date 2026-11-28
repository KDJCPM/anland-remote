#include <csignal>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "bridge.h"
#include "config.h"
#include "log.h"

namespace {

void handle_signal(int /*signal_number*/) { alr::request_stop(); }

/* Diagnostics for a hard crash.  backtrace() is not strictly async-signal-safe,
 * but this only runs on an already-fatal signal and gives the reporter a usable
 * stack instead of a bare "Segmentation fault". */
void handle_crash(int signal_number) {
    void* frames[64];
    const int count = ::backtrace(frames, 64);
    const char prefix[] = "\n[anland-re] fatal signal, backtrace:\n";
    const ssize_t ignored = ::write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
    (void)ignored;
    ::backtrace_symbols_fd(frames, count, STDERR_FILENO);
    ::_exit(128 + signal_number);
}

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

    struct sigaction crash;
    std::memset(&crash, 0, sizeof(crash));
    crash.sa_handler = handle_crash;
    sigemptyset(&crash.sa_mask);
    crash.sa_flags = SA_RESTART;
    ::sigaction(SIGSEGV, &crash, nullptr);
    ::sigaction(SIGABRT, &crash, nullptr);
    ::sigaction(SIGBUS, &crash, nullptr);
    ::sigaction(SIGILL, &crash, nullptr);
    ::sigaction(SIGFPE, &crash, nullptr);

    alr::Bridge bridge(parsed.config);
    return bridge.run();
}
