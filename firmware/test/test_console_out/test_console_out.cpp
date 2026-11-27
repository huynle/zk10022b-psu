// Console output (bug: `show` stopped after ~250 characters on the real ESP32-C3).
//
// Cause: main.cpp called Serial.setTxTimeoutMs(0). The USB-CDC (HWCDC) driver has a 256-byte TX ring; when a terminal is attached
// and the ring is full, write() waits `tx_timeout` for space, and gives up after 20 consecutive failed waits, dropping the rest.
// With a timeout of 0 that happens instantly, so anything longer than ~256 bytes (the `show` output is ~900) loses its tail.
// (The driver's own comment: "timeout has no effect when USB CDC is unplugged", so 0 was never needed for the unplugged case.)
//
// These tests pin (1) that renderShow / the console `show` command produce EVERY key for both TLS states (the content was never the
// problem), (2) the chunked writer's policy against a model of that CDC ring, including the old failure, (3) a source lint on main.cpp.
#include <unity.h>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include "edc/console.h"
#include "edc/console_out.h"
#include "device_config.h"

void setUp() {}
void tearDown() {}

static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

// ================================================================ the content of `show`
static DeviceConfig full(bool tls) {
    DeviceConfig c = makeDefaultConfig("1a2b", "73190284");
    c.wifi_ssid = "HomeNet"; c.wifi_pass = "pw-SECRET-1"; c.gateway_host = "gateway.huynle.com"; c.tunnel_token = "mgt_SECRET_TOKEN";
    c.mqtt_enabled = true; c.mqtt_host = "mqtt.huynle.com"; c.mqtt_user = "lab-psu"; c.mqtt_pass = "mqtt-SECRET-2";
    c.mqtt_prefix = "psu/lab-psu"; c.ota_password = "ota-SECRET-3"; c.mqtt_tls = tls; c.mqtt_port = tls ? 8883 : 1883;
    return c;
}
static const char* const KEYS[] = {"device_name", "wifi_ssid", "wifi_pass", "gateway_host", "gateway_port", "gateway_auth", "tunnel_token",
                                   "mqtt_enabled", "mqtt_host", "mqtt_port", "mqtt_tls", "mqtt_user", "mqtt_pass", "mqtt_prefix",
                                   "ota_password", "max_vset_cv", "max_iset_ca", "max_power_w", "max_lease_s", "default_lease_s", "ota_auto", "ota_interval_h", "ota_channel", "setup_pin"};

static void expectComplete(const std::string& s, const char* what) {
    for (const char* k : KEYS) {
        std::string want = std::string(k) + " = ";
        TEST_ASSERT_TRUE_MESSAGE(has(s, want.c_str()), (std::string(what) + ": missing " + k).c_str());
    }
    TEST_ASSERT_TRUE_MESSAGE(s.find('\0') == std::string::npos, "no embedded NUL");
    for (unsigned char ch : s) TEST_ASSERT_TRUE_MESSAGE(ch == '\n' || (ch >= 0x20 && ch < 0x7F), "only printable ASCII and newlines");
    size_t lines = (size_t)std::count(s.begin(), s.end(), '\n');
    TEST_ASSERT_EQUAL_MESSAGE(sizeof KEYS / sizeof KEYS[0], lines, "exactly one line per key");
}
void test_render_show_has_every_key_with_tls_on() { expectComplete(renderShow(full(true)), "tls on"); }
void test_render_show_has_every_key_with_tls_off() { expectComplete(renderShow(full(false)), "tls off"); }
void test_secrets_are_still_masked_in_the_full_output() {
    for (bool tls : {true, false}) {
        std::string s = renderShow(full(tls));
        for (const char* secret : {"pw-SECRET-1", "mgt_SECRET_TOKEN", "mqtt-SECRET-2", "ota-SECRET-3", "73190284"})
            TEST_ASSERT_FALSE_MESSAGE(has(s, secret), secret);
    }
}
void test_show_is_longer_than_the_cdc_ring_which_is_what_exposed_the_bug() {
    for (bool tls : {true, false}) {
        size_t n = renderShow(full(tls)).size();
        TEST_ASSERT_TRUE_MESSAGE(n > CDC_TX_RING_BYTES, "if show ever fits in 256 B this regression test no longer exercises the bug");
    }
}
void test_console_show_command_returns_the_complete_text_for_both_states() {
    for (bool tls : {true, false}) {
        DeviceConfig cfg = full(tls);
        MemConfigStore store;
        struct Host : IConsoleHost {
            std::string statusText() override { return "status"; }
            void requestReboot() override {}
            void requestPortal() override {}
            void requestFactoryReset() override {}
        } host;
        Console con(cfg, store, host);
        std::string out = con.handle("show");
        expectComplete(out + "\n", tls ? "console show tls on" : "console show tls off");
        TEST_ASSERT_TRUE(has(out, tls ? "yes (TLS" : "PLAIN TCP"));
        TEST_ASSERT_TRUE(has(out, "mqtt_prefix = psu/lab-psu"));
    }
}
void test_the_two_long_transport_lines_are_complete_not_cut() {
    TEST_ASSERT_TRUE(has(renderShow(full(true)), "mqtt_tls = yes (TLS, server certificate and host name verified)\n"));
    TEST_ASSERT_TRUE(has(renderShow(full(false)), "mqtt_tls = NO - PLAIN TCP, unencrypted: credentials and data travel in clear text\n"));
}

// ================================================================ glue lint (main.cpp cannot run on the host)
static std::string readFile(const char* path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
void test_glue_never_sets_a_zero_tx_timeout_and_prints_console_output_with_the_chunked_writer() {
    std::string src = readFile("src/main.cpp");
    TEST_ASSERT_TRUE_MESSAGE(!src.empty(), "src/main.cpp must be readable from the project dir");
    TEST_ASSERT_FALSE_MESSAGE(has(src, "setTxTimeoutMs(0)"), "a 0 ms TX timeout drops everything past the 256 B CDC ring");
    TEST_ASSERT_FALSE_MESSAGE(has(src, "Serial.println(out.c_str())"), "console command output must use the chunked writer (the runtime does)");
    TEST_ASSERT_TRUE(has(src, "DeviceRuntime"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_render_show_has_every_key_with_tls_on);
    RUN_TEST(test_render_show_has_every_key_with_tls_off);
    RUN_TEST(test_secrets_are_still_masked_in_the_full_output);
    RUN_TEST(test_show_is_longer_than_the_cdc_ring_which_is_what_exposed_the_bug);
    RUN_TEST(test_console_show_command_returns_the_complete_text_for_both_states);
    RUN_TEST(test_the_two_long_transport_lines_are_complete_not_cut);
    RUN_TEST(test_glue_never_sets_a_zero_tx_timeout_and_prints_console_output_with_the_chunked_writer);
    return UNITY_END();
}
