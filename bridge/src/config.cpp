#include "config.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace alr {
namespace {

constexpr const char* kUsage =
    "usage: anland-re [options]\n"
    "\n"
    "  anland-re --sock <path> --alre-ip <ip> --alre-port <port> --udp <port>\n"
    "\n"
    "Options:\n"
    "  --sock PATH        Anland v3 daemon socket          (default /run/display.sock)\n"
    "  --alre-ip IP       Address the QUIC/TCP listeners bind (default 0.0.0.0)\n"
    "  --alre-port PORT   QUIC + TCP settings port         (default 8080)\n"
    "  --udp PORT         touch/pointer/tablet UDP port    (default 8081)\n"
    "  --cert FILE        TLS certificate (PEM); generated when omitted\n"
    "  --key FILE         TLS private key (PEM); required with --cert\n"
    "  -c, --compact SPEC compact config, e.g.\n"
    "                     sock:/run/display.sock,alre:\"0.0.0.0\\:8080\",udp:8081\n"
    "  -v, --verbose      verbose logging\n"
    "  -h, --help         show this help\n";

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string trim(const std::string& in) {
    size_t b = 0;
    size_t e = in.size();
    while (b < e && is_space(in[b])) ++b;
    while (e > b && is_space(in[e - 1])) --e;
    return in.substr(b, e - b);
}

std::string strip_quotes(const std::string& in) {
    if (in.size() >= 2 && in.front() == '"' && in.back() == '"')
        return in.substr(1, in.size() - 2);
    if (in.size() >= 2 && in.front() == '\'' && in.back() == '\'')
        return in.substr(1, in.size() - 2);
    return in;
}

bool parse_port(const std::string& text, uint16_t& port) {
    if (text.empty() || text.size() > 5) return false;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
    }
    errno = 0;
    unsigned long v = std::strtoul(text.c_str(), nullptr, 10);
    if (errno != 0 || v == 0 || v > 65535) return false;
    port = static_cast<uint16_t>(v);
    return true;
}

bool valid_ip_literal(const std::string& ip) {
    if (ip.empty()) return false;
    unsigned char buf[16];
    return inet_pton(AF_INET, ip.c_str(), buf) == 1 ||
           inet_pton(AF_INET6, ip.c_str(), buf) == 1;
}

/* Split "a,b,c" honouring backslash escapes. Escapes are removed. */
std::vector<std::string> split_segments(const std::string& spec) {
    std::vector<std::string> out;
    std::string cur;
    for (size_t i = 0; i < spec.size(); ++i) {
        char c = spec[i];
        if (c == '\\' && i + 1 < spec.size()) {
            cur.push_back(spec[++i]);
        } else if (c == ',') {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

/* Apply one compact key/value pair. Returns false and sets error on failure. */
bool apply_compact_kv(Config& cfg, const std::string& key, const std::string& raw_value,
                      std::string& error) {
    const std::string value = strip_quotes(trim(raw_value));
    if (value.empty()) {
        error = "empty value for '" + key + "' in compact config";
        return false;
    }
    if (key == "sock") {
        cfg.sock_path = value;
    } else if (key == "udp") {
        if (!parse_port(value, cfg.udp_port)) {
            error = "invalid udp port '" + value + "'";
            return false;
        }
    } else if (key == "alre") {
        std::string ip;
        uint16_t port = 0;
        if (!parse_host_port(value, ip, port, error)) {
            error = "invalid alre address '" + value + "': " + error;
            return false;
        }
        cfg.alre_ip = ip;
        cfg.alre_port = port;
    } else if (key == "cert") {
        cfg.cert_file = value;
    } else if (key == "key") {
        cfg.key_file = value;
    } else {
        error = "unknown compact config key '" + key + "'";
        return false;
    }
    return true;
}

}  // namespace

const char* usage_text() { return kUsage; }

bool parse_host_port(const std::string& value, std::string& ip, uint16_t& port,
                     std::string& error) {
    const std::string text = trim(value);
    if (text.empty()) {
        error = "empty address";
        return false;
    }
    if (text.front() == '[') {
        const size_t close = text.find(']');
        if (close == std::string::npos) {
            error = "missing ']' in IPv6 address";
            return false;
        }
        ip = text.substr(1, close - 1);
        if (close + 1 >= text.size() || text[close + 1] != ':') {
            error = "missing port after IPv6 address";
            return false;
        }
        if (!parse_port(text.substr(close + 2), port)) {
            error = "invalid port";
            return false;
        }
    } else {
        const size_t colon = text.rfind(':');
        if (colon == std::string::npos) {
            error = "expected <address>:<port>";
            return false;
        }
        ip = text.substr(0, colon);
        if (!parse_port(text.substr(colon + 1), port)) {
            error = "invalid port";
            return false;
        }
    }
    if (!valid_ip_literal(ip)) {
        error = "'" + ip + "' is not an IPv4 or IPv6 literal";
        return false;
    }
    return true;
}

ConfigParseResult parse_config(int argc, char* const argv[]) {
    ConfigParseResult res;
    Config cfg;

    auto require_value = [&](int& i, const char* name, std::string& out) -> bool {
        if (i + 1 >= argc) {
            res.action = ConfigAction::Error;
            res.error = std::string("missing value for ") + name;
            return false;
        }
        out = argv[++i];
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            res.action = ConfigAction::Help;
            return res;
        } else if (arg == "--verbose" || arg == "-v") {
            cfg.verbose = true;
        } else if (arg == "--sock") {
            if (!require_value(i, "--sock", cfg.sock_path)) return res;
        } else if (arg == "--alre-ip") {
            std::string value;
            if (!require_value(i, "--alre-ip", value)) return res;
            cfg.alre_ip = value;
        } else if (arg == "--alre-port") {
            std::string value;
            if (!require_value(i, "--alre-port", value)) return res;
            if (!parse_port(trim(value), cfg.alre_port)) {
                res.action = ConfigAction::Error;
                res.error = "invalid --alre-port '" + value + "'";
                return res;
            }
        } else if (arg == "--udp") {
            std::string value;
            if (!require_value(i, "--udp", value)) return res;
            if (!parse_port(trim(value), cfg.udp_port)) {
                res.action = ConfigAction::Error;
                res.error = "invalid --udp port '" + value + "'";
                return res;
            }
        } else if (arg == "--cert") {
            if (!require_value(i, "--cert", cfg.cert_file)) return res;
        } else if (arg == "--key") {
            if (!require_value(i, "--key", cfg.key_file)) return res;
        } else if (arg == "-c" || arg == "--compact") {
            std::string spec;
            if (!require_value(i, "--compact", spec)) return res;
            for (const std::string& segment : split_segments(spec)) {
                const std::string piece = trim(segment);
                if (piece.empty()) continue;
                const size_t colon = piece.find(':');
                if (colon == std::string::npos || colon == 0) {
                    res.action = ConfigAction::Error;
                    res.error = "malformed compact config segment '" + piece + "'";
                    return res;
                }
                const std::string key = trim(piece.substr(0, colon));
                const std::string value = piece.substr(colon + 1);
                if (!apply_compact_kv(cfg, key, value, res.error)) {
                    res.action = ConfigAction::Error;
                    return res;
                }
            }
        } else {
            res.action = ConfigAction::Error;
            res.error = "unknown argument '" + arg + "'";
            return res;
        }
    }

    cfg.alre_ip = trim(cfg.alre_ip);
    if (cfg.alre_ip.size() >= 2 && cfg.alre_ip.front() == '[' &&
        cfg.alre_ip.back() == ']') {
        cfg.alre_ip = cfg.alre_ip.substr(1, cfg.alre_ip.size() - 2);
    }
    if (!valid_ip_literal(cfg.alre_ip)) {
        res.action = ConfigAction::Error;
        res.error = "invalid --alre-ip '" + cfg.alre_ip +
                    "' (expected an IPv4 literal)";
        return res;
    }
    /* The bare-UDP touch socket and the private TCP settings listener are
     * AF_INET in protocol v1.  Reject IPv6 up front instead of starting a
     * bridge whose touch input can never match the QUIC peer address. */
    {
        unsigned char v4[4];
        if (inet_pton(AF_INET, cfg.alre_ip.c_str(), v4) != 1) {
            res.action = ConfigAction::Error;
            res.error = "--alre-ip must be an IPv4 address in protocol v1 (got '" +
                        cfg.alre_ip + "')";
            return res;
        }
    }
    if (cfg.sock_path.empty()) {
        res.action = ConfigAction::Error;
        res.error = "--sock path is empty";
        return res;
    }
    if (cfg.alre_port == cfg.udp_port) {
        res.action = ConfigAction::Error;
        res.error = "--alre-port and --udp must differ (both are bound as UDP)";
        return res;
    }
    const bool have_cert = !cfg.cert_file.empty();
    const bool have_key = !cfg.key_file.empty();
    if (have_cert != have_key) {
        res.action = ConfigAction::Error;
        res.error = "--cert and --key must be supplied together";
        return res;
    }

    res.action = ConfigAction::Run;
    res.config = cfg;
    return res;
}

}  // namespace alr
