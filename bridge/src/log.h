/*
 * Minimal thread-safe stderr logging with the required "[anland-re]" prefix.
 * All diagnostics go to stderr; stdout is reserved for --help.
 */
#ifndef ALR_LOG_H
#define ALR_LOG_H

namespace alr {

void log_set_verbose(bool verbose);
bool log_verbose();

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void vlogf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

}  // namespace alr

#endif  // ALR_LOG_H
