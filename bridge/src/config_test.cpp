/* Unit tests for the CLI parser (CTest target anland-config-test). */
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "config.h"

namespace {

int g_failures = 0;

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,       \
                         #condition);                                           \
            ++g_failures;                                                       \
        }                                                                       \
    } while (0)

alr::ConfigParseResult parse(std::vector<std::string> args) {
    std::vector<char*> argv;
    args.insert(args.begin(), std::string("anland-re"));
    for (std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    return alr::parse_config(static_cast<int>(argv.size()), argv.data());
}

void test_defaults() {
    const alr::ConfigParseResult result = parse({});
    CHECK(result.action == alr::ConfigAction::Run);
    CHECK(result.config.sock_path == std::string(ALR_DEFAULT_SOCK));
    CHECK(result.config.alre_ip == "0.0.0.0");
    CHECK(result.config.alre_port == 8080);
    CHECK(result.config.udp_port == 8081);
    CHECK(!result.config.verbose);
}

void test_long_form() {
    const alr::ConfigParseResult result =
        parse({"--sock", "/tmp/x.sock", "--alre-ip", "10.0.0.2", "--alre-port", "9000",
               "--udp", "9001", "--cert", "/tmp/c.pem", "--key", "/tmp/k.pem",
               "--verbose"});
    CHECK(result.action == alr::ConfigAction::Run);
    CHECK(result.config.sock_path == "/tmp/x.sock");
    CHECK(result.config.alre_ip == "10.0.0.2");
    CHECK(result.config.alre_port == 9000);
    CHECK(result.config.udp_port == 9001);
    CHECK(result.config.cert_file == "/tmp/c.pem");
    CHECK(result.config.key_file == "/tmp/k.pem");
    CHECK(result.config.verbose);
}

void test_compact() {
    const alr::ConfigParseResult result = parse(
        {"-c", "sock:/run/display.sock,alre:192.168.1.5\\:8123,udp:8124"});
    CHECK(result.action == alr::ConfigAction::Run);
    CHECK(result.config.sock_path == "/run/display.sock");
    CHECK(result.config.alre_ip == "192.168.1.5");
    CHECK(result.config.alre_port == 8123);
    CHECK(result.config.udp_port == 8124);

    /* Quoted value, as would remain when the whole spec is single-quoted. */
    const alr::ConfigParseResult quoted = parse(
        {"-c", "sock:/run/s,alre:\"127.0.0.1\\:9000\",udp:9001"});
    CHECK(quoted.action == alr::ConfigAction::Run);
    CHECK(quoted.config.alre_ip == "127.0.0.1");
    CHECK(quoted.config.alre_port == 9000);

    /* Unescaped colon also works (key split on first colon). */
    const alr::ConfigParseResult plain =
        parse({"-c", "alre:127.0.0.1:9100,udp:9101"});
    CHECK(plain.action == alr::ConfigAction::Run);
    CHECK(plain.config.alre_port == 9100);
}

void test_errors() {
    CHECK(parse({"--help"}).action == alr::ConfigAction::Help);
    CHECK(parse({"--bogus"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--alre-port", "0"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--alre-port", "70000"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--alre-ip", "not-an-ip"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--alre-ip", "::"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--cert", "/tmp/c.pem"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--alre-port", "8081"}).action == alr::ConfigAction::Error);
    CHECK(parse({"-c", "bogus:1"}).action == alr::ConfigAction::Error);
    CHECK(parse({"--udp"}).action == alr::ConfigAction::Error);
}

void test_parse_host_port() {
    std::string ip;
    uint16_t port = 0;
    std::string error;
    CHECK(alr::parse_host_port("1.2.3.4:80", ip, port, error));
    CHECK(ip == "1.2.3.4");
    CHECK(port == 80);
    CHECK(alr::parse_host_port("[::1]:8080", ip, port, error));
    CHECK(ip == "::1");
    CHECK(port == 8080);
    CHECK(!alr::parse_host_port("1.2.3.4", ip, port, error));
    CHECK(!alr::parse_host_port("1.2.3.4:0", ip, port, error));
}

}  // namespace

int main() {
    test_defaults();
    test_long_form();
    test_compact();
    test_errors();
    test_parse_host_port();
    if (g_failures != 0) {
        std::fprintf(stderr, "%d config test(s) failed\n", g_failures);
        return 1;
    }
    std::puts("config tests passed");
    return 0;
}
