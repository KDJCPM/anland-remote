/*
 * Command line configuration for anland-re.
 *
 * Two equivalent syntaxes are supported:
 *
 *   anland-re --sock <path> --alre-ip <ip> --alre-port <port> --udp <port>
 *             [--cert FILE --key FILE] [--verbose]
 *   anland-re -c sock:<path>,alre:"<addr>\:<port>",udp:<port>
 *
 * The compact form accepts a backslash-escaped colon (the shell eats the
 * quotes in `alre:"0.0.0.0\:8080"`, leaving `0.0.0.0\:8080`) and additionally
 * tolerates a literal `alre:0.0.0.0:8080` because the key is split on the
 * first colon only.
 *
 * Parsing is deliberately kept free of side effects and of any socket / DRM
 * dependency so it can be unit tested (see config_test.cpp).
 */
#ifndef ALR_CONFIG_H
#define ALR_CONFIG_H

#include <cstdint>
#include <string>

#include "anland_remote_protocol.h"

namespace alr {

struct Config {
    std::string sock_path = ALR_DEFAULT_SOCK;
    std::string alre_ip = "0.0.0.0";
    uint16_t alre_port = 8080;
    uint16_t udp_port = ALR_DEFAULT_UDP;
    std::string cert_file;
    std::string key_file;
    bool verbose = false;
};

enum class ConfigAction {
    Run,
    Help,
    Error,
};

struct ConfigParseResult {
    ConfigAction action = ConfigAction::Run;
    Config config;
    std::string error;
};

/* Parse argv into a Config. Never exits, never prints. */
ConfigParseResult parse_config(int argc, char* const argv[]);

/* Usage text (no trailing newline guarantee; safe to fputs). */
const char* usage_text();

/* Split a compact "value" that may be an IPv4/IPv6 literal plus a port.
 * Supports "1.2.3.4:8080", "[::1]:8080" and "::1" + separate port only in
 * bracket form. Port must be 1..65535. */
bool parse_host_port(const std::string& value, std::string& ip, uint16_t& port,
                     std::string& error);

}  // namespace alr

#endif  // ALR_CONFIG_H
