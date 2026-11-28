#include "log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace alr {
namespace {

std::atomic<bool> g_verbose{false};
std::mutex g_log_mutex;

void emit(const char* fmt, va_list ap) {
    char message[2048];
    std::vsnprintf(message, sizeof(message), fmt, ap);
    std::lock_guard<std::mutex> lock(g_log_mutex);
    std::fprintf(stderr, "[anland-re] %s\n", message);
    std::fflush(stderr);
}

}  // namespace

void log_set_verbose(bool verbose) { g_verbose.store(verbose); }
bool log_verbose() { return g_verbose.load(); }

void logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    emit(fmt, ap);
    va_end(ap);
}

void vlogf(const char* fmt, ...) {
    if (!g_verbose.load()) return;
    va_list ap;
    va_start(ap, fmt);
    emit(fmt, ap);
    va_end(ap);
}

}  // namespace alr
