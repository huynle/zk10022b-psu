#include <unity.h>
#include "device_config.h"
#include <string>
#include <vector>
#include "edc/console.h"

struct Host : IConsoleHost {
    int reboots = 0, portals = 0, resets = 0;
    std::string statusText() override { return "mode=normal wifi=connected tunnel=up"; }
    void requestReboot() override { reboots++; }
    void requestPortal() override { portals++; }
    void requestFactoryReset() override { resets++; }
    std::vector<std::string> otaCalls;
    std::string otaCommand(const std::string& sub, const std::string& arg) override { otaCalls.push_back(sub + "|" + arg); return "{\"from\":\"host\",\"sub\":\"" + sub + "\"}"; }
};

static const char* PIN = "73190284";
static DeviceConfig cfg;
static MemConfigStore store;
static Host host;
static Console* con;

void setUp() {
    cfg = makeDefaultConfig("1a2b", PIN);
    store = MemConfigStore();
    host = Host();
    delete con;
    con = new Console(cfg, store, host);
}
void tearDown() {}

static std::string run(const std::string& line) { return con->handle(line); }
static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static bool isErr(const std::string& s) { return s.compare(0, 5, "error") == 0; }

// ================================================================ line buffer
void test_linebuffer_basic_and_crlf() {
    LineBuffer b;
    for (char c : std::string("show")) TEST_ASSERT_TRUE(b.feed(c) == LineBuffer::Result::None);
    TEST_ASSERT_TRUE(b.feed('\r') == LineBuffer::Result::None);                 // CR ignored
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Line);
    TEST_ASSERT_EQUAL_STRING("show", b.line().c_str());
    for (char c : std::string("help")) b.feed(c);
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Line);                 // reset between lines
    TEST_ASSERT_EQUAL_STRING("help", b.line().c_str());
}
void test_linebuffer_backspace() {
    LineBuffer b;
    for (char c : std::string("shoo")) b.feed(c);
    b.feed('\b'); b.feed('w');
    b.feed(0x7F); b.feed('w');
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Line);
    TEST_ASSERT_EQUAL_STRING("show", b.line().c_str());
}
void test_linebuffer_overflow_is_flagged_and_recovers() {
    LineBuffer b;
    for (size_t i = 0; i < CONSOLE_MAX_LINE; i++) TEST_ASSERT_TRUE(b.feed('a') == LineBuffer::Result::None);
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Line);                 // exactly 256 is fine
    TEST_ASSERT_EQUAL(256, b.line().size());
    for (size_t i = 0; i < CONSOLE_MAX_LINE + 1; i++) b.feed('a');
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Overflow);
    for (char c : std::string("help")) b.feed(c);
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Line);
    TEST_ASSERT_EQUAL_STRING("help", b.line().c_str());
}
void test_linebuffer_blank_line_yields_empty_line() {
    LineBuffer b;
    TEST_ASSERT_TRUE(b.feed('\n') == LineBuffer::Result::Line);
    TEST_ASSERT_EQUAL(0, b.line().size());
}

// ================================================================ basics
void test_help_lists_every_command() {
    std::string h = run("help");
    for (const char* c : {"help", "status", "show", "set", "save", "wifi", "gateway", "token", "mqtt", "name", "limits", "pin",
                          "portal", "reboot", "factory-reset", "ota status", "ota check", "ota update <version>", "ota_auto", "ota_interval_h", "ota_channel"})
        TEST_ASSERT_TRUE_MESSAGE(has(h, c), c);
}
void test_unknown_command_is_helpful() {
    std::string r = run("frobnicate now");
    TEST_ASSERT_TRUE(isErr(r));
    TEST_ASSERT_TRUE(has(r, "unknown command"));
    TEST_ASSERT_TRUE(has(r, "help"));
    // a pasted secret typed as a "command" must not be echoed back
    std::string leak = run("mgt_PASTEDTOKEN12345");
    TEST_ASSERT_TRUE(isErr(leak));
    TEST_ASSERT_FALSE(has(leak, "PASTEDTOKEN"));
}
void test_empty_and_whitespace_lines_are_silent() {
    TEST_ASSERT_EQUAL(0, run("").size());
    TEST_ASSERT_EQUAL(0, run("   \t ").size());
}
void test_overlong_line_rejected_and_not_executed() {
    std::string line = "reboot" + std::string(300, ' ') + "x";
    std::string r = run(line);
    TEST_ASSERT_TRUE(isErr(r));
    TEST_ASSERT_TRUE(has(r, "256"));
    TEST_ASSERT_EQUAL(0, host.reboots);
    run(std::string(256, 'a'));                       // 256 is accepted as a line (and is an unknown command)
}
void test_commands_are_case_insensitive_args_are_not() {
    run("WIFI Home Pass1234!");
    TEST_ASSERT_EQUAL_STRING("Home", cfg.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Pass1234!", cfg.wifi_pass.c_str());
}
void test_status_passthrough() {
    TEST_ASSERT_TRUE(has(run("status"), "tunnel=up"));
}
void test_unterminated_quote() {
    std::string r = run("wifi \"My Home");
    TEST_ASSERT_TRUE(isErr(r));
    TEST_ASSERT_EQUAL(0, cfg.wifi_ssid.size());
}

// ================================================================ show / pin / secrecy
void test_show_is_masked_and_never_prints_pin() {
    run("wifi Home SuperSecret99");
    run("token mgt_SECRETTOKEN1");
    std::string s = run("show");
    TEST_ASSERT_TRUE(has(s, "wifi_ssid = Home"));
    TEST_ASSERT_TRUE(has(s, "wifi_pass = set"));
    TEST_ASSERT_TRUE(has(s, "tunnel_token = set"));
    TEST_ASSERT_FALSE(has(s, "SuperSecret99"));
    TEST_ASSERT_FALSE(has(s, "mgt_SECRETTOKEN1"));
    TEST_ASSERT_FALSE(has(s, PIN));
    TEST_ASSERT_TRUE(has(s, "unsaved"));
}
void test_pin_command_reveals_pin_only_here() {
    std::string p = run("pin");
    TEST_ASSERT_TRUE(has(p, PIN));
    for (const char* cmd : {"help", "status", "show", "limits", "save", "portal"}) {
        std::string out = run(cmd);
        TEST_ASSERT_FALSE_MESSAGE(has(out, PIN), cmd);
    }
}
void test_setup_pin_cannot_be_set() {
    std::string r = run(std::string("set setup_pin 11111111"));
    TEST_ASSERT_TRUE(isErr(r));
    TEST_ASSERT_EQUAL_STRING(PIN, cfg.setup_pin.c_str());
}
void test_secrets_never_echoed_by_any_command() {
    const char* S1 = "ZZsecretZZ1", *S2 = "ZZsecretZZ2", *S3 = "ZZsecretZZ3", *S4 = "ZZsecretZZ4";
    std::string all;
    all += run(std::string("wifi Home ") + S1);
    all += run(std::string("set wifi_pass ") + S1);
    all += run(std::string("token mgt_") + S2);
    all += run(std::string("set tunnel_token mgt_") + S2);
    all += run(std::string("mqtt broker.local 1883 user ") + S3);
    all += run(std::string("set mqtt_pass ") + S3);
    all += run(std::string("set ota_password ") + S4);
    all += run("show"); all += run("save"); all += run("status");
    for (const char* s : {S1, S2, S3, S4}) TEST_ASSERT_FALSE_MESSAGE(has(all, s), s);
    // also not in error output for rejected values
    std::string bad = run(std::string("set wifi_pass ") + "x");      // too short -> error must not echo it
    TEST_ASSERT_TRUE(isErr(bad));
    TEST_ASSERT_FALSE(has(bad, " x"));
    TEST_ASSERT_EQUAL_STRING(S1, cfg.wifi_pass.c_str());              // rejected set did not change anything
}
void test_redact_for_log() {
    TEST_ASSERT_EQUAL_STRING("wifi Home ***", Console::redactForLog("wifi Home hunter22").c_str());
    TEST_ASSERT_EQUAL_STRING("wifi \"My Home\" ***", Console::redactForLog("wifi \"My Home\" hunter22").c_str());
    TEST_ASSERT_EQUAL_STRING("token ***", Console::redactForLog("token mgt_abcdef").c_str());
    TEST_ASSERT_EQUAL_STRING("mqtt host 1883 user ***", Console::redactForLog("mqtt host 1883 user pw").c_str());
    TEST_ASSERT_EQUAL_STRING("set wifi_pass ***", Console::redactForLog("set wifi_pass hunter22").c_str());
    TEST_ASSERT_EQUAL_STRING("set tunnel_token ***", Console::redactForLog("set tunnel_token mgt_x").c_str());
    TEST_ASSERT_EQUAL_STRING("set ota_password ***", Console::redactForLog("set ota_password abcdefgh").c_str());
    TEST_ASSERT_EQUAL_STRING("set device_name bench", Console::redactForLog("set device_name bench").c_str());
    TEST_ASSERT_EQUAL_STRING("show", Console::redactForLog("show").c_str());
    TEST_ASSERT_EQUAL_STRING("<unparseable>", Console::redactForLog("wifi \"unterminated hunter22").c_str());
}

// ================================================================ set / shortcuts
void test_set_every_key() {
    struct { const char* line; } ok[] = {
        {"set device_name bench-9"}, {"set wifi_ssid HomeNet"}, {"set wifi_pass passw0rd1"}, {"set gateway_host gw.example.org"},
        {"set gateway_port 8443"}, {"set gateway_auth token"}, {"set tunnel_token mgt_abcdefgh"}, {"set mqtt_enabled on"},
        {"set mqtt_host 10.0.0.2"}, {"set mqtt_port 8883"}, {"set mqtt_user u"}, {"set mqtt_pass mqttpass1"},
        {"set mqtt_prefix lab/psu1"}, {"set mqtt_tls off"}, {"set ota_password otapass12"}, {"set max_vset_cv 1500"}, {"set max_iset_ca 300"}, {"set max_power_w 900"},
        {"set max_lease_s 600"}, {"set default_lease_s 30"}, {"set ota_auto Install"}, {"set ota_interval_h 6"}, {"set ota_channel beta"},
    };
    for (auto& c : ok) { std::string r = run(c.line); TEST_ASSERT_FALSE_MESSAGE(isErr(r), (std::string(c.line) + " -> " + r).c_str()); }
    TEST_ASSERT_EQUAL_STRING("bench-9", cfg.device_name.c_str());
    TEST_ASSERT_EQUAL_STRING("HomeNet", cfg.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("passw0rd1", cfg.wifi_pass.c_str());
    TEST_ASSERT_EQUAL_STRING("gw.example.org", cfg.gateway_host.c_str());
    TEST_ASSERT_EQUAL(8443, cfg.gateway_port);
    TEST_ASSERT_EQUAL_STRING("mgt_abcdefgh", cfg.tunnel_token.c_str());
    TEST_ASSERT_TRUE(cfg.mqtt_enabled);
    TEST_ASSERT_EQUAL_STRING("10.0.0.2", cfg.mqtt_host.c_str());
    TEST_ASSERT_EQUAL(8883, cfg.mqtt_port);
    TEST_ASSERT_EQUAL_STRING("u", cfg.mqtt_user.c_str());
    TEST_ASSERT_EQUAL_STRING("mqttpass1", cfg.mqtt_pass.c_str());
    TEST_ASSERT_EQUAL_STRING("lab/psu1", cfg.mqtt_prefix.c_str());
    TEST_ASSERT_FALSE(cfg.mqtt_tls);
    TEST_ASSERT_EQUAL_STRING("otapass12", cfg.ota_password.c_str());
    TEST_ASSERT_EQUAL(1500, cfg.max_vset_cv);
    TEST_ASSERT_EQUAL(300, cfg.max_iset_ca);
    TEST_ASSERT_EQUAL(900, cfg.max_power_w);
    TEST_ASSERT_EQUAL(600, cfg.max_lease_s);
    TEST_ASSERT_EQUAL(30, cfg.default_lease_s);
    TEST_ASSERT_EQUAL_STRING("install", cfg.ota_auto.c_str());                 // enum words are case-insensitive on the console
    TEST_ASSERT_EQUAL(6, cfg.ota_interval_h);
    TEST_ASSERT_EQUAL_STRING("beta", cfg.ota_channel.c_str());
}
void test_ota_settings_console_errors_leave_the_config_unchanged() {
    for (const char* bad : {"set ota_auto", "set ota_auto on", "set ota_auto yes", "set ota_auto check,install", "set ota_interval_h 0", "set ota_interval_h 8761",
                            "set ota_interval_h -1", "set ota_interval_h 6h", "set ota_interval_h 99999999999", "set ota_channel nightly", "set ota_channel", "set ota_channel stable/x"}) {
        DeviceConfig before = cfg;
        std::string r = run(bad);
        TEST_ASSERT_TRUE_MESSAGE(isErr(r), bad);
        TEST_ASSERT_TRUE_MESSAGE(cfg == before, bad);
    }
    TEST_ASSERT_TRUE(has(run("set ota_auto on"), "off|check|install"));
    TEST_ASSERT_TRUE(has(run("set ota_channel nightly"), "stable|beta"));
    TEST_ASSERT_TRUE(has(run("set ota_interval_h 0"), "1..8760"));
}
void test_ota_settings_are_saved_and_not_secret() {
    run("set ota_auto check"); run("set ota_interval_h 12"); run("set ota_channel beta");
    TEST_ASSERT_FALSE(isErr(run("save")));
    TEST_ASSERT_EQUAL_STRING("check", store.data.ota_auto.c_str());
    TEST_ASSERT_EQUAL(12, store.data.ota_interval_h);
    TEST_ASSERT_EQUAL_STRING("beta", store.data.ota_channel.c_str());
    std::string shown = run("show");
    TEST_ASSERT_TRUE(has(shown, "ota_auto"));
    TEST_ASSERT_TRUE(has(shown, "check"));
    TEST_ASSERT_FALSE(has(Console::redactForLog("set ota_auto check"), "***"));
    TEST_ASSERT_FALSE(has(Console::redactForLog("ota update 0.4.1"), "***"));
}
void test_ota_command_passes_status_check_and_exact_update_to_the_host() {
    TEST_ASSERT_EQUAL_STRING("{\"from\":\"host\",\"sub\":\"status\"}", run("ota status").c_str());
    TEST_ASSERT_TRUE(has(run("ota check"), "\"check\""));
    TEST_ASSERT_TRUE(has(run("OTA Update 0.4.1"), "\"update\""));
    TEST_ASSERT_EQUAL(3, (int)host.otaCalls.size());
    TEST_ASSERT_EQUAL_STRING("status|", host.otaCalls[0].c_str());
    TEST_ASSERT_EQUAL_STRING("check|", host.otaCalls[1].c_str());
    TEST_ASSERT_EQUAL_STRING("update|0.4.1", host.otaCalls[2].c_str());
    TEST_ASSERT_EQUAL_MESSAGE(0, host.reboots, "the console never reboots by itself: the library does after the download");
}
void test_ota_command_rejects_missing_or_extra_arguments_before_the_host_is_asked() {
    for (const char* bad : {"ota", "ota bogus", "ota status now", "ota status force", "ota check 0.4.1", "ota check force force", "ota update",
                            "ota update force", "ota update latest now", "ota update 0.4.1 0.4.2", "ota update 0.4.1 force now", "ota update \"\""}) {
        std::string r = run(bad);
        TEST_ASSERT_TRUE_MESSAGE(isErr(r), bad);
        TEST_ASSERT_TRUE_MESSAGE(has(r, "ota status|check [force]|update <version> [force]"), bad);
    }
    TEST_ASSERT_EQUAL_MESSAGE(0, (int)host.otaCalls.size(), "nothing reached the OTA service");
    TEST_ASSERT_TRUE(has(run("ota update"), "exact"));
}
void test_ota_command_without_a_service_says_so() {
    struct Bare : IConsoleHost {
        std::string statusText() override { return ""; }
        void requestReboot() override {}
        void requestPortal() override {}
        void requestFactoryReset() override {}
    } bare;
    DeviceConfig c = cfg; MemConfigStore st;
    Console con2(c, st, bare);
    TEST_ASSERT_TRUE(isErr(con2.handle("ota status")));
    TEST_ASSERT_TRUE(has(con2.handle("ota status"), "not available"));
}
void test_set_errors() {
    for (const char* bad : {"set", "set device_name", "set nosuchkey 1", "set gateway_port abc", "set gateway_port 70000", "set gateway_port 0",
                            "set gateway_port -1", "set mqtt_enabled maybe", "set mqtt_tls maybe", "set mqtt_tls", "set mqtt_prefix a+b", "set mqtt_prefix /x", "set mqtt_prefix x/", "set mqtt_prefix a#", "set max_vset_cv 12501", "set max_iset_ca 2201", "set max_vset_cv 0", "set max_power_w 1501", "set max_power_w 0", "set max_power_w 12x", "set max_power_w -5",
                            "set max_lease_s 3601", "set device_name BAD_NAME", "set gateway_host http://x", "set tunnel_token nope",
                            "set gateway_auth enroll", "set max_vset_cv 12x", "set device_name a b"}) {
        DeviceConfig before = cfg;
        std::string r = run(bad);
        TEST_ASSERT_TRUE_MESSAGE(isErr(r), bad);
        TEST_ASSERT_TRUE_MESSAGE(cfg == before, bad);                      // rejected => unchanged
    }
    std::string r = run("set nosuchkey 1");
    TEST_ASSERT_TRUE(has(r, "wifi_ssid"));                                  // lists the valid keys
}
void test_set_can_clear_with_empty_quotes() {
    run("set wifi_pass passw0rd1");
    std::string r = run("set wifi_pass \"\"");
    TEST_ASSERT_FALSE(isErr(r));
    TEST_ASSERT_EQUAL(0, cfg.wifi_pass.size());
}
void test_wifi_command_quotes_and_open_network() {
    run("wifi \"My Home Net\" \"pass word 1\"");
    TEST_ASSERT_EQUAL_STRING("My Home Net", cfg.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("pass word 1", cfg.wifi_pass.c_str());
    run("wifi Cafe");
    TEST_ASSERT_EQUAL_STRING("Cafe", cfg.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL(0, cfg.wifi_pass.size());                             // one arg = open network
    TEST_ASSERT_TRUE(isErr(run("wifi")));
    TEST_ASSERT_TRUE(isErr(run("wifi a b c")));
    TEST_ASSERT_TRUE(isErr(run("wifi Home short")));                        // password too short
    TEST_ASSERT_EQUAL_STRING("Cafe", cfg.wifi_ssid.c_str());                // and nothing was half-applied
}
void test_gateway_command() {
    run("gateway gw.example.org");
    TEST_ASSERT_EQUAL_STRING("gw.example.org", cfg.gateway_host.c_str());
    TEST_ASSERT_EQUAL(443, cfg.gateway_port);
    run("gateway 192.168.1.5 8443");
    TEST_ASSERT_EQUAL(8443, cfg.gateway_port);
    TEST_ASSERT_TRUE(isErr(run("gateway")));
    TEST_ASSERT_TRUE(isErr(run("gateway bad_host")));
    TEST_ASSERT_TRUE(isErr(run("gateway ok.example 99999")));
    TEST_ASSERT_TRUE(isErr(run("gateway a b c")));
    TEST_ASSERT_EQUAL_STRING("192.168.1.5", cfg.gateway_host.c_str());
}
void test_token_command() {
    TEST_ASSERT_FALSE(isErr(run("token mgt_abcdefghij")));
    TEST_ASSERT_EQUAL_STRING("mgt_abcdefghij", cfg.tunnel_token.c_str());
    TEST_ASSERT_TRUE(isErr(run("token abcdefghij")));
    TEST_ASSERT_TRUE(isErr(run("token")));
    TEST_ASSERT_TRUE(isErr(run("token mgt_abc")));
    TEST_ASSERT_EQUAL_STRING("mgt_abcdefghij", cfg.tunnel_token.c_str());
}
void test_mqtt_command() {
    std::string r = run("mqtt broker.local");
    TEST_ASSERT_TRUE(cfg.mqtt_enabled);
    TEST_ASSERT_EQUAL_STRING("broker.local", cfg.mqtt_host.c_str());
    TEST_ASSERT_EQUAL(8883, cfg.mqtt_port);                                   // default port is the TLS port now
    TEST_ASSERT_TRUE(cfg.mqtt_tls);
    TEST_ASSERT_TRUE(has(r, "TLS"));
    TEST_ASSERT_FALSE(has(r, "PLAIN"));
    r = run("mqtt broker.local 1883");
    TEST_ASSERT_EQUAL(1883, cfg.mqtt_port);
    TEST_ASSERT_FALSE(cfg.mqtt_tls);                                          // the port decides the default ...
    TEST_ASSERT_TRUE_MESSAGE(has(r, "PLAIN"), r.c_str());                     // ... and unencrypted is spelled out
    TEST_ASSERT_TRUE(has(r, "unencrypted"));
    run("set mqtt_tls on");                                                   // an explicit choice is possible afterwards
    TEST_ASSERT_TRUE(cfg.mqtt_tls);
    run("mqtt 10.0.0.9 8883 bob hunter222");
    TEST_ASSERT_EQUAL(8883, cfg.mqtt_port);
    TEST_ASSERT_TRUE(cfg.mqtt_tls);
    TEST_ASSERT_EQUAL_STRING("bob", cfg.mqtt_user.c_str());
    TEST_ASSERT_EQUAL_STRING("hunter222", cfg.mqtt_pass.c_str());
    run("mqtt off");
    TEST_ASSERT_FALSE(cfg.mqtt_enabled);
    TEST_ASSERT_EQUAL_STRING("10.0.0.9", cfg.mqtt_host.c_str());             // settings kept, only disabled
    TEST_ASSERT_TRUE(isErr(run("mqtt")));
    TEST_ASSERT_TRUE(isErr(run("mqtt bad_host")));
    TEST_ASSERT_TRUE(isErr(run("mqtt h 0")));
    TEST_ASSERT_TRUE(isErr(run("mqtt h 1883 u p extra")));
}
void test_mqtt_prefix_can_be_cleared_back_to_the_default() {
    run("set mqtt_prefix psu/lab-psu");
    TEST_ASSERT_EQUAL_STRING("psu/lab-psu", cfg.mqtt_prefix.c_str());
    TEST_ASSERT_FALSE(isErr(run("set mqtt_prefix \"\"")));
    TEST_ASSERT_EQUAL_STRING("", cfg.mqtt_prefix.c_str());
}
void test_help_lists_the_new_keys() {
    std::string h = run("help");
    TEST_ASSERT_TRUE(has(h, "mqtt_tls"));
    TEST_ASSERT_TRUE(has(h, "mqtt_prefix"));
}
void test_name_command() {
    TEST_ASSERT_FALSE(isErr(run("name bench-2")));
    TEST_ASSERT_EQUAL_STRING("bench-2", cfg.device_name.c_str());
    TEST_ASSERT_TRUE(isErr(run("name Bad Name")));
    TEST_ASSERT_TRUE(isErr(run("name BAD_NAME")));
    TEST_ASSERT_TRUE(isErr(run("name")));
    TEST_ASSERT_EQUAL_STRING("bench-2", cfg.device_name.c_str());
}
void test_limits_command() {
    std::string r = run("limits 15 3");
    TEST_ASSERT_FALSE(isErr(r));
    TEST_ASSERT_EQUAL(1500, cfg.max_vset_cv);
    TEST_ASSERT_EQUAL(300, cfg.max_iset_ca);
    run("limits 12.34 2.5");
    TEST_ASSERT_EQUAL(1234, cfg.max_vset_cv);
    TEST_ASSERT_EQUAL(250, cfg.max_iset_ca);
    run("limits 125 22");                                                      // exactly the ceilings
    TEST_ASSERT_EQUAL(12500, cfg.max_vset_cv);
    TEST_ASSERT_EQUAL(2200, cfg.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, cfg.max_power_w);                                  // untouched without a third argument
    TEST_ASSERT_FALSE(isErr(run("limits 60 10 600")));                         // optional power cap in watts
    TEST_ASSERT_EQUAL(6000, cfg.max_vset_cv);
    TEST_ASSERT_EQUAL(1000, cfg.max_iset_ca);
    TEST_ASSERT_EQUAL(600, cfg.max_power_w);
    run("limits 125 22 1500");
    TEST_ASSERT_EQUAL(1500, cfg.max_power_w);
    for (const char* bad : {"limits 125.01 5", "limits 20 22.01", "limits 0 5", "limits 5 0", "limits -1 5", "limits abc 5", "limits 5", "limits", "limits 1 2 3 4",
                            "limits 10 10 0", "limits 10 10 1501", "limits 10 10 1.5", "limits 10 10 abc"}) {
        DeviceConfig before = cfg;
        TEST_ASSERT_TRUE_MESSAGE(isErr(run(bad)), bad);
        TEST_ASSERT_TRUE_MESSAGE(cfg == before, bad);
    }
    TEST_ASSERT_TRUE(has(run("limits 99 99"), "22"));                           // message names the ceiling
    TEST_ASSERT_TRUE(has(run("limits 200 5"), "125"));
}

// ================================================================ save
void test_save_persists_valid_config() {
    run("wifi Home passw0rd1"); run("gateway gw.example.org"); run("token mgt_abcdefgh");
    TEST_ASSERT_TRUE(con->dirty());
    std::string r = run("save");
    TEST_ASSERT_FALSE(isErr(r));
    TEST_ASSERT_EQUAL(1, store.saves);
    TEST_ASSERT_TRUE(store.data == cfg);
    TEST_ASSERT_FALSE(con->dirty());
    TEST_ASSERT_FALSE(has(r, "incomplete"));
    TEST_ASSERT_TRUE(has(r, "reboot"));
}
void test_save_incomplete_config_is_saved_with_note() {
    run("name bench-3");
    std::string r = run("save");
    TEST_ASSERT_FALSE(isErr(r));
    TEST_ASSERT_EQUAL(1, store.saves);
    TEST_ASSERT_TRUE(has(r, "incomplete"));
    TEST_ASSERT_TRUE(has(r, "wifi_ssid"));
    TEST_ASSERT_TRUE(has(r, "tunnel_token"));
}
void test_save_with_errors_lists_them_and_saves_nothing() {
    run("wifi Home passw0rd1"); run("gateway gw.example.org"); run("token mgt_abcdefgh");
    run("set max_lease_s 30");                       // default_lease_s (60) now exceeds it: caught at save
    std::string r = run("save");
    TEST_ASSERT_TRUE(isErr(r));
    TEST_ASSERT_TRUE(has(r, "default_lease_s"));
    TEST_ASSERT_EQUAL(0, store.saves);
    TEST_ASSERT_TRUE(con->dirty());
    run("set default_lease_s 20");
    TEST_ASSERT_FALSE(isErr(run("save")));
    TEST_ASSERT_EQUAL(1, store.saves);
}
void test_save_reports_storage_failure() {
    store.failSave = true;
    run("name bench-4");
    std::string r = run("save");
    TEST_ASSERT_TRUE(isErr(r));
    TEST_ASSERT_TRUE(con->dirty());
}
void test_save_never_leaks_secrets_in_error_list() {
    run("wifi Home passw0rd1"); run("gateway gw.example.org"); run("token mgt_SECRETTOK123");
    run("set max_lease_s 30");
    std::string r = run("save");
    TEST_ASSERT_FALSE(has(r, "SECRETTOK123"));
    TEST_ASSERT_FALSE(has(r, "passw0rd1"));
}

// ================================================================ actions
void test_portal_and_reboot_call_host() {
    std::string p = run("portal");
    TEST_ASSERT_EQUAL(1, host.portals);
    TEST_ASSERT_TRUE(has(p, "600"));
    run("name bench-5");
    std::string r = run("reboot");
    TEST_ASSERT_EQUAL(1, host.reboots);
    TEST_ASSERT_TRUE(has(r, "unsaved"));            // warns that changes are lost
}
void test_factory_reset_requires_exact_confirmation() {
    for (const char* bad : {"factory-reset", "factory-reset CONFIRM", "factory-reset confirm psu-1a2b", "factory-reset CONFIRM wrong-name",
                            "factory-reset CONFIRM psu-1a2b extra", "factory-reset YES psu-1a2b"}) {
        std::string r = run(bad);
        TEST_ASSERT_TRUE_MESSAGE(isErr(r), bad);
        TEST_ASSERT_EQUAL_MESSAGE(0, host.resets, bad);
    }
    TEST_ASSERT_TRUE(has(run("factory-reset"), "factory-reset CONFIRM psu-1a2b"));   // tells the user what to type
    std::string ok = run("factory-reset CONFIRM psu-1a2b");
    TEST_ASSERT_FALSE(isErr(ok));
    TEST_ASSERT_EQUAL(1, host.resets);
}
void test_factory_reset_uses_the_saved_device_name_not_unsaved_edit() {
    run("name other");                              // unsaved
    run("factory-reset CONFIRM other");
    TEST_ASSERT_EQUAL(0, host.resets);
    run("factory-reset CONFIRM psu-1a2b");
    TEST_ASSERT_EQUAL(1, host.resets);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_linebuffer_basic_and_crlf);
    RUN_TEST(test_linebuffer_backspace);
    RUN_TEST(test_linebuffer_overflow_is_flagged_and_recovers);
    RUN_TEST(test_linebuffer_blank_line_yields_empty_line);
    RUN_TEST(test_help_lists_every_command);
    RUN_TEST(test_unknown_command_is_helpful);
    RUN_TEST(test_empty_and_whitespace_lines_are_silent);
    RUN_TEST(test_overlong_line_rejected_and_not_executed);
    RUN_TEST(test_commands_are_case_insensitive_args_are_not);
    RUN_TEST(test_status_passthrough);
    RUN_TEST(test_unterminated_quote);
    RUN_TEST(test_show_is_masked_and_never_prints_pin);
    RUN_TEST(test_pin_command_reveals_pin_only_here);
    RUN_TEST(test_setup_pin_cannot_be_set);
    RUN_TEST(test_secrets_never_echoed_by_any_command);
    RUN_TEST(test_redact_for_log);
    RUN_TEST(test_set_every_key);
    RUN_TEST(test_set_errors);
    RUN_TEST(test_ota_settings_console_errors_leave_the_config_unchanged);
    RUN_TEST(test_ota_settings_are_saved_and_not_secret);
    RUN_TEST(test_ota_command_passes_status_check_and_exact_update_to_the_host);
    RUN_TEST(test_ota_command_rejects_missing_or_extra_arguments_before_the_host_is_asked);
    RUN_TEST(test_ota_command_without_a_service_says_so);
    RUN_TEST(test_set_can_clear_with_empty_quotes);
    RUN_TEST(test_wifi_command_quotes_and_open_network);
    RUN_TEST(test_gateway_command);
    RUN_TEST(test_token_command);
    RUN_TEST(test_mqtt_command);
    RUN_TEST(test_mqtt_prefix_can_be_cleared_back_to_the_default);
    RUN_TEST(test_help_lists_the_new_keys);
    RUN_TEST(test_name_command);
    RUN_TEST(test_limits_command);
    RUN_TEST(test_save_persists_valid_config);
    RUN_TEST(test_save_incomplete_config_is_saved_with_note);
    RUN_TEST(test_save_with_errors_lists_them_and_saves_nothing);
    RUN_TEST(test_save_reports_storage_failure);
    RUN_TEST(test_save_never_leaks_secrets_in_error_list);
    RUN_TEST(test_portal_and_reboot_call_host);
    RUN_TEST(test_factory_reset_requires_exact_confirmation);
    RUN_TEST(test_factory_reset_uses_the_saved_device_name_not_unsaved_edit);
    return UNITY_END();
}
