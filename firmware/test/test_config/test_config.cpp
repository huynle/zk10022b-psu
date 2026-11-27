#include <unity.h>
#include <ArduinoJson.h>
#include <string>
#include "device_config.h"
#include "sim_rig.h"

void setUp() {}
void tearDown() {}

// A complete, valid config with DISTINCTIVE secrets (so leaks are easy to grep for).
static const char* SECRET_WIFI = "wifiSECRET-xyz123";
static const char* SECRET_TOKEN = "mgt_TOKENSECRET_abcdef";
static const char* SECRET_MQTT = "mqttSECRET-pw";
static const char* SECRET_OTA = "otaSECRET-pw";
static const char* SECRET_PIN = "73190284";

static DeviceConfig good() {
    DeviceConfig c = makeDefaultConfig("1a2b", SECRET_PIN);
    c.wifi_ssid = "HomeNet";
    c.wifi_pass = SECRET_WIFI;
    c.gateway_host = "gateway.example.org";
    c.tunnel_token = SECRET_TOKEN;
    c.mqtt_enabled = true;
    c.mqtt_host = "192.168.1.10";
    c.mqtt_user = "mqttuser";
    c.mqtt_pass = SECRET_MQTT;
    c.ota_password = SECRET_OTA;
    return c;
}
static bool errFor(const std::vector<std::string>& e, const char* field) {
    std::string p = std::string(field) + ":";
    for (auto& s : e) if (s.compare(0, p.size(), p) == 0) return true;
    return false;
}
static std::vector<std::string> errs(DeviceConfig c) { return validate(c); }
static bool leaks(const std::string& text) {
    for (const char* s : {SECRET_WIFI, SECRET_TOKEN, SECRET_MQTT, SECRET_OTA, SECRET_PIN})
        if (text.find(s) != std::string::npos) return true;
    return false;
}

// ================================================================ defaults
void test_defaults() {
    DeviceConfig c = makeDefaultConfig("1a2b", "12345678");
    TEST_ASSERT_EQUAL_STRING("psu-1a2b", c.device_name.c_str());
    TEST_ASSERT_EQUAL(443, c.gateway_port);
    TEST_ASSERT_EQUAL(8883, c.mqtt_port);                      // v0.3.1: TLS broker port is the default
    TEST_ASSERT_TRUE(c.mqtt_tls);
    TEST_ASSERT_FALSE(c.mqtt_enabled);
    TEST_ASSERT_TRUE(c.gateway_auth == GatewayAuth::TunnelToken);
    TEST_ASSERT_EQUAL(12500, c.max_vset_cv);                   // default caps EQUAL the ceilings (owner decision yc63gmfx)
    TEST_ASSERT_EQUAL(2200, c.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, c.max_power_w);
    TEST_ASSERT_EQUAL(PSU_ABS_MAX_VSET_CV, c.max_vset_cv);
    TEST_ASSERT_EQUAL(PSU_ABS_MAX_ISET_CA, c.max_iset_ca);
    TEST_ASSERT_EQUAL(3600, c.max_lease_s);
    TEST_ASSERT_EQUAL(60, c.default_lease_s);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("off", c.ota_auto.c_str(), "no automatic update traffic unless the owner turns it on");
    TEST_ASSERT_EQUAL(24, c.ota_interval_h);
    TEST_ASSERT_EQUAL_STRING("stable", c.ota_channel.c_str());
    TEST_ASSERT_EQUAL_STRING("12345678", c.setup_pin.c_str());
    TEST_ASSERT_EQUAL_STRING("psu/psu-1a2b", effectiveMqttPrefix(c).c_str());
    TEST_ASSERT_EQUAL(0, errs(c).size());                      // defaults are syntactically valid...
    TEST_ASSERT_FALSE(isComplete(c));                          // ...but not complete
    auto m = missingRequired(c);
    TEST_ASSERT_EQUAL(3, m.size());
}
void test_default_limits_equal_design_spec_defaults() {
    PsuLimits l = limitsFromConfig(makeDefaultConfig("0000", "00000000"));
    PsuLimits spec;
    TEST_ASSERT_EQUAL(spec.max_vset_cv, l.max_vset_cv);
    TEST_ASSERT_EQUAL(spec.max_iset_ca, l.max_iset_ca);
    TEST_ASSERT_EQUAL(spec.max_power_w, l.max_power_w);
    TEST_ASSERT_EQUAL(spec.max_lease_s, l.max_lease_s);
    TEST_ASSERT_EQUAL(spec.default_lease_s, l.default_lease_s);
}
void test_prefix_override_and_follows_name() {
    DeviceConfig c = good();
    c.device_name = "bench-2";
    TEST_ASSERT_EQUAL_STRING("psu/bench-2", effectiveMqttPrefix(c).c_str());
    c.mqtt_prefix = "lab/a";
    TEST_ASSERT_EQUAL_STRING("lab/a", effectiveMqttPrefix(c).c_str());
}
void test_setup_pin_from_random_is_8_digits_zero_padded() {
    TEST_ASSERT_EQUAL_STRING("00000000", setupPinFromRandom(0).c_str());
    TEST_ASSERT_EQUAL_STRING("00000042", setupPinFromRandom(42).c_str());
    TEST_ASSERT_EQUAL_STRING("00000007", setupPinFromRandom(100000007u).c_str());   // modulo 1e8
    for (uint32_t r : {1u, 99999999u, 0xFFFFFFFFu, 123456789u}) {
        std::string p = setupPinFromRandom(r);
        TEST_ASSERT_EQUAL(8, p.size());
        for (char ch : p) TEST_ASSERT_TRUE(ch >= '0' && ch <= '9');
    }
}

// ================================================================ validation: every field
void test_good_config_is_valid_and_complete() {
    DeviceConfig c = good();
    TEST_ASSERT_EQUAL(0, validate(c).size());
    TEST_ASSERT_TRUE(isComplete(c));
    TEST_ASSERT_EQUAL(0, missingRequired(c).size());
}
void test_device_name() {
    const std::string n32(32, 'a');
    for (const char* ok : {"a", "psu-1a2b", "bench-02", "0", n32.c_str()}) {
        DeviceConfig c = good(); c.device_name = ok;
        TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "device_name"), ok);
    }
    for (const char* bad : {"", "Has Space", "under_score", "dot.name", "ünï", "a/b"}) {
        DeviceConfig c = good(); c.device_name = bad;
        TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "device_name"), bad);
    }
    DeviceConfig c = good(); c.device_name = std::string(33, 'a');
    TEST_ASSERT_TRUE(errFor(errs(c), "device_name"));
    TEST_ASSERT_TRUE(isValidDeviceName("x-y"));
    TEST_ASSERT_FALSE(isValidDeviceName("X"));
}
void test_device_name_is_normalised_trimmed_lowercased() {
    DeviceConfig c = good(); c.device_name = "  Bench-1 ";
    TEST_ASSERT_EQUAL(0, validate(c).size());
    TEST_ASSERT_EQUAL_STRING("bench-1", c.device_name.c_str());
}
void test_wifi_ssid() {
    DeviceConfig c = good(); c.wifi_ssid = std::string(32, 'x');
    TEST_ASSERT_FALSE(errFor(errs(c), "wifi_ssid"));
    c.wifi_ssid = std::string(33, 'x');
    TEST_ASSERT_TRUE(errFor(errs(c), "wifi_ssid"));
    c.wifi_ssid = "bad\nssid";
    TEST_ASSERT_TRUE(errFor(errs(c), "wifi_ssid"));
    c.wifi_ssid = "My Home WiFi";                      // spaces are legal in SSIDs
    TEST_ASSERT_FALSE(errFor(errs(c), "wifi_ssid"));
}
void test_wifi_pass() {
    DeviceConfig c = good();
    for (const char* ok : {"", "12345678", "a long passphrase with spaces!"}) { c.wifi_pass = ok; TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "wifi_pass"), ok); }
    c.wifi_pass = std::string(63, 'p'); TEST_ASSERT_FALSE(errFor(errs(c), "wifi_pass"));
    c.wifi_pass = std::string(64, 'a'); TEST_ASSERT_FALSE(errFor(errs(c), "wifi_pass"));   // 64 hex chars = raw PSK
    c.wifi_pass = std::string(64, 'g'); TEST_ASSERT_TRUE(errFor(errs(c), "wifi_pass"));
    c.wifi_pass = "short"; TEST_ASSERT_TRUE(errFor(errs(c), "wifi_pass"));
    c.wifi_pass = std::string(65, 'p'); TEST_ASSERT_TRUE(errFor(errs(c), "wifi_pass"));
    c.wifi_pass = "tab\tinside"; TEST_ASSERT_TRUE(errFor(errs(c), "wifi_pass"));
}
void test_gateway_host_syntax() {
    for (const char* ok : {"gateway.huynle.com", "a", "my-host", "10.0.0.5", "192.168.1.200", "sub.domain.example.org", "xn--bcher-kva.example"}) {
        DeviceConfig c = good(); c.gateway_host = ok;
        TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "gateway_host"), ok);
    }
    for (const char* bad : {"-bad.example", "bad-.example", "bad..example", ".lead", "trail.", "has space.com", "under_score.com",
                            "999.1.1.1", "1.2.3", "1.2.3.4.5", "http://x.com", "x.com/path", "x.com:443", "[::1]", "a$b"}) {
        DeviceConfig c = good(); c.gateway_host = bad;
        TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "gateway_host"), bad);
    }
    DeviceConfig c = good(); c.gateway_host = std::string(64, 'a') + ".com";     // label > 63
    TEST_ASSERT_TRUE(errFor(errs(c), "gateway_host"));
    c.gateway_host = std::string(254, 'a');
    TEST_ASSERT_TRUE(errFor(errs(c), "gateway_host"));
    c = good(); c.gateway_host = "  GATEWAY.Example.ORG ";
    TEST_ASSERT_EQUAL(0, validate(c).size());
    TEST_ASSERT_EQUAL_STRING("gateway.example.org", c.gateway_host.c_str());
    TEST_ASSERT_TRUE(isValidHost("10.0.2.3"));
    TEST_ASSERT_FALSE(isValidHost("10.0.2.256"));
}
void test_ports() {
    DeviceConfig c = good();
    c.gateway_port = 0; TEST_ASSERT_TRUE(errFor(errs(c), "gateway_port"));
    c.gateway_port = 1; TEST_ASSERT_FALSE(errFor(errs(c), "gateway_port"));
    c.gateway_port = 65535; TEST_ASSERT_FALSE(errFor(errs(c), "gateway_port"));
    c.mqtt_port = 0; TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_port"));
    c.mqtt_port = 8883; TEST_ASSERT_FALSE(errFor(errs(c), "mqtt_port"));
}
void test_gateway_auth_enroll_code_is_reserved() {
    DeviceConfig c = good(); c.gateway_auth = GatewayAuth::EnrollCode;
    auto e = errs(c);
    TEST_ASSERT_TRUE(errFor(e, "gateway_auth"));
}
void test_tunnel_token_shape() {
    DeviceConfig c = good();
    for (const char* ok : {"mgt_abcd", "mgt_Zk3-_x.Y~9"}) { c.tunnel_token = ok; TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "tunnel_token"), ok); }
    c.tunnel_token = "mgt_" + std::string(124, 'a'); TEST_ASSERT_FALSE(errFor(errs(c), "tunnel_token"));   // 128 total
    c.tunnel_token = "mgt_" + std::string(125, 'a'); TEST_ASSERT_TRUE(errFor(errs(c), "tunnel_token"));
    for (const char* bad : {"mgt_abc", "abcd_efghij", "MGT_abcdefgh", "mgt_ab cd", "mgt_ab\ncd", "mgt_\xC3\xA9tokenxx"}) {
        c.tunnel_token = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "tunnel_token"), bad);
    }
}
void test_validation_messages_never_contain_secret_values() {
    DeviceConfig c = good();
    c.tunnel_token = "mgt_x";                  // invalid, distinctive prefix irrelevant: use secrets in bad fields
    c.wifi_pass = std::string("short") ;
    c.mqtt_pass = std::string(80, 'Q');
    c.ota_password = "tiny";
    std::string all;
    for (auto& e : validate(c)) all += e + "\n";
    TEST_ASSERT_TRUE(all.find("mgt_x") == std::string::npos);
    TEST_ASSERT_TRUE(all.find("short") == std::string::npos);
    TEST_ASSERT_TRUE(all.find("tiny") == std::string::npos);
    TEST_ASSERT_TRUE(all.find(std::string(80, 'Q')) == std::string::npos);
}
void test_mqtt_block() {
    DeviceConfig c = good();
    c.mqtt_host = "bad host"; TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_host"));
    c.mqtt_enabled = false; c.mqtt_host = "bad host";            // disabled + garbage host still flagged if non-empty
    TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_host"));
    c = good(); c.mqtt_host = "";                                // enabled without host
    TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_host"));
    c = good(); c.mqtt_enabled = false; c.mqtt_host = "";
    TEST_ASSERT_EQUAL(0, errs(c).size());
    c = good(); c.mqtt_user = std::string(65, 'u'); TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_user"));
    c = good(); c.mqtt_pass = std::string(65, 'p'); TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_pass"));
    const std::string p65(65, 'a');
    for (const char* bad : {"/lead", "trail/", "a//b", "wild#card", "plus+sign", "has space", p65.c_str()}) {
        c = good(); c.mqtt_prefix = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "mqtt_prefix"), bad);
    }
    for (const char* ok : {"psu/zk", "lab_a/psu-1", "x"}) {
        c = good(); c.mqtt_prefix = ok; TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "mqtt_prefix"), ok);
    }
}
void test_mqtt_tls_is_part_of_config_equality_and_survives_a_store_roundtrip() {
    DeviceConfig a = good(), b = good();
    TEST_ASSERT_TRUE(a == b);
    b.mqtt_tls = !a.mqtt_tls;
    TEST_ASSERT_TRUE(a != b);
    MemConfigStore store;
    TEST_ASSERT_TRUE(store.save(b));
    DeviceConfig loaded;
    TEST_ASSERT_TRUE(store.load(loaded));
    TEST_ASSERT_EQUAL(b.mqtt_tls, loaded.mqtt_tls);
}
void test_show_and_status_json_state_the_mqtt_transport_clearly() {
    DeviceConfig c = good();
    c.mqtt_tls = true; c.mqtt_port = 8883;
    std::string on = renderShow(c);
    TEST_ASSERT_TRUE(on.find("mqtt_tls") != std::string::npos);
    TEST_ASSERT_TRUE(on.find("TLS") != std::string::npos);
    TEST_ASSERT_TRUE(on.find("PLAIN") == std::string::npos);
    c.mqtt_tls = false; c.mqtt_port = 1883;
    std::string off = renderShow(c);
    TEST_ASSERT_TRUE_MESSAGE(off.find("PLAIN") != std::string::npos, off.c_str());      // unencrypted is spelled out
    TEST_ASSERT_TRUE(off.find("unencrypted") != std::string::npos);
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, configStatusJson(c, "x")));
    TEST_ASSERT_FALSE(d["mqtt_tls"].as<bool>());
    c.mqtt_tls = true;
    deserializeJson(d, configStatusJson(c, "x"));
    TEST_ASSERT_TRUE(d["mqtt_tls"].as<bool>());
}
void test_mqtt_prefix_rules_for_topics() {
    DeviceConfig c = good();
    for (const char* bad : {"a+b", "a/#", "#", "+", "/lead", "trail/", "a//b", "has space", "ünï"}) {
        c = good(); c.mqtt_prefix = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "mqtt_prefix"), bad);
    }
    c = good(); c.mqtt_prefix = std::string(64, 'a'); TEST_ASSERT_FALSE(errFor(errs(c), "mqtt_prefix"));
    c = good(); c.mqtt_prefix = std::string(65, 'a'); TEST_ASSERT_TRUE(errFor(errs(c), "mqtt_prefix"));
    c = good(); c.mqtt_prefix = "psu/lab-psu"; TEST_ASSERT_FALSE(errFor(errs(c), "mqtt_prefix"));
    c = good(); c.mqtt_prefix = ""; TEST_ASSERT_FALSE(errFor(errs(c), "mqtt_prefix"));                 // empty = default
    c.device_name = "psu-1a2b";
    TEST_ASSERT_EQUAL_STRING("psu/psu-1a2b", effectiveMqttPrefix(c).c_str());
}
void test_ota_password() {
    DeviceConfig c = good();
    c.ota_password = ""; TEST_ASSERT_FALSE(errFor(errs(c), "ota_password"));      // empty = OTA off
    c.ota_password = "1234567"; TEST_ASSERT_TRUE(errFor(errs(c), "ota_password"));
    c.ota_password = "12345678"; TEST_ASSERT_FALSE(errFor(errs(c), "ota_password"));
    c.ota_password = std::string(65, 'o'); TEST_ASSERT_TRUE(errFor(errs(c), "ota_password"));
}
void test_setup_pin() {
    DeviceConfig c = good();
    for (const char* bad : {"", "1234567", "123456789", "abcdefgh", "1234 678"}) { c.setup_pin = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "setup_pin"), bad); }
    c.setup_pin = "00000000"; TEST_ASSERT_FALSE(errFor(errs(c), "setup_pin"));
}
void test_limits_ceilings_and_positivity() {
    DeviceConfig c = good();
    c.max_vset_cv = 12500; TEST_ASSERT_FALSE(errFor(errs(c), "max_vset_cv"));
    c.max_vset_cv = 12501; TEST_ASSERT_TRUE(errFor(errs(c), "max_vset_cv"));
    c.max_vset_cv = 3000; TEST_ASSERT_FALSE(errFor(errs(c), "max_vset_cv"));
    c.max_vset_cv = 0; TEST_ASSERT_TRUE(errFor(errs(c), "max_vset_cv"));
    c.max_vset_cv = 65535; TEST_ASSERT_TRUE(errFor(errs(c), "max_vset_cv"));
    c = good();
    c.max_iset_ca = 2200; TEST_ASSERT_FALSE(errFor(errs(c), "max_iset_ca"));
    c.max_iset_ca = 2201; TEST_ASSERT_TRUE(errFor(errs(c), "max_iset_ca"));
    c.max_iset_ca = 1000; TEST_ASSERT_FALSE(errFor(errs(c), "max_iset_ca"));
    c.max_iset_ca = 0; TEST_ASSERT_TRUE(errFor(errs(c), "max_iset_ca"));
    c = good();
    c.max_power_w = 1; TEST_ASSERT_FALSE(errFor(errs(c), "max_power_w"));
    c.max_power_w = 1500; TEST_ASSERT_FALSE(errFor(errs(c), "max_power_w"));
    c.max_power_w = 1501; TEST_ASSERT_TRUE(errFor(errs(c), "max_power_w"));
    c.max_power_w = 0; TEST_ASSERT_TRUE(errFor(errs(c), "max_power_w"));
    c.max_power_w = 65535; TEST_ASSERT_TRUE(errFor(errs(c), "max_power_w"));
    c = good();
    c.max_lease_s = 3600; TEST_ASSERT_FALSE(errFor(errs(c), "max_lease_s"));
    c.max_lease_s = 3601; TEST_ASSERT_TRUE(errFor(errs(c), "max_lease_s"));
    c.max_lease_s = 0; TEST_ASSERT_TRUE(errFor(errs(c), "max_lease_s"));
    c = good();
    c.default_lease_s = 0; TEST_ASSERT_TRUE(errFor(errs(c), "default_lease_s"));
    c.default_lease_s = 4; TEST_ASSERT_TRUE(errFor(errs(c), "default_lease_s"));          // below the 5 s minimum lease
    c.default_lease_s = 5; TEST_ASSERT_FALSE(errFor(errs(c), "default_lease_s"));
    c.max_lease_s = 120; c.default_lease_s = 121; TEST_ASSERT_TRUE(errFor(errs(c), "default_lease_s"));
    c.default_lease_s = 120; TEST_ASSERT_FALSE(errFor(errs(c), "default_lease_s"));
}
void test_missing_required_lists_each_field() {
    DeviceConfig c = good();
    c.wifi_ssid = ""; c.gateway_host = ""; c.tunnel_token = "";
    auto m = missingRequired(c);
    TEST_ASSERT_EQUAL(3, m.size());
    c = good(); c.tunnel_token = "";
    m = missingRequired(c);
    TEST_ASSERT_EQUAL(1, m.size());
    TEST_ASSERT_TRUE(m[0].find("tunnel_token") != std::string::npos);
    TEST_ASSERT_FALSE(isComplete(c));
}
void test_is_complete_false_when_any_field_invalid() {
    DeviceConfig c = good(); c.gateway_port = 0;
    TEST_ASSERT_FALSE(isComplete(c));
}

// ================================================================ store
void test_mem_store_roundtrip_and_erase() {
    MemConfigStore s;
    DeviceConfig out;
    TEST_ASSERT_FALSE(s.load(out));
    DeviceConfig c = good();
    TEST_ASSERT_TRUE(s.save(c));
    TEST_ASSERT_TRUE(s.load(out));
    TEST_ASSERT_TRUE(out == c);
    c.device_name = "other";
    TEST_ASSERT_TRUE(out != c);
    s.erase();
    TEST_ASSERT_FALSE(s.load(out));
}

// ================================================================ masking
void test_mask_secret() {
    TEST_ASSERT_EQUAL_STRING("set", maskSecret("anything"));
    TEST_ASSERT_EQUAL_STRING("unset", maskSecret(""));
}
void test_show_masks_all_secrets_and_shows_the_rest() {
    std::string t = renderShow(good());
    TEST_ASSERT_FALSE_MESSAGE(leaks(t), t.c_str());
    for (const char* k : {"device_name", "wifi_ssid", "wifi_pass", "gateway_host", "gateway_port", "tunnel_token", "mqtt_host",
                          "mqtt_pass", "mqtt_prefix", "ota_password", "max_vset_cv", "max_iset_ca", "max_power_w", "max_lease_s", "default_lease_s", "ota_auto", "ota_interval_h", "ota_channel", "setup_pin"})
        TEST_ASSERT_TRUE_MESSAGE(t.find(k) != std::string::npos, k);
    TEST_ASSERT_TRUE(t.find("HomeNet") != std::string::npos);
    TEST_ASSERT_TRUE(t.find("gateway.example.org") != std::string::npos);
    TEST_ASSERT_TRUE(t.find("psu-1a2b") != std::string::npos);
    DeviceConfig e = makeDefaultConfig("1a2b", SECRET_PIN);
    std::string u = renderShow(e);
    TEST_ASSERT_FALSE(leaks(u));
    TEST_ASSERT_TRUE(u.find("unset") != std::string::npos);
}
void test_status_json_masks_all_secrets() {
    std::string t = configStatusJson(good(), "9.9.9");
    TEST_ASSERT_FALSE_MESSAGE(leaks(t), t.c_str());
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, t));
    TEST_ASSERT_EQUAL_STRING("set", d["tunnel_token"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", d["wifi_pass"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", d["mqtt_pass"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", d["ota_password"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", d["setup_pin"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("9.9.9", d["fw_version"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("psu-1a2b", d["device_name"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("off", d["ota_auto"].as<const char*>());
    TEST_ASSERT_EQUAL(24, d["ota_interval_h"].as<int>());
    TEST_ASSERT_EQUAL_STRING("stable", d["ota_channel"].as<const char*>());
    TEST_ASSERT_TRUE(d["configured"].as<bool>());
    DeviceConfig e = makeDefaultConfig("1a2b", SECRET_PIN);
    JsonDocument d2; deserializeJson(d2, configStatusJson(e, "x"));
    TEST_ASSERT_EQUAL_STRING("unset", d2["tunnel_token"].as<const char*>());
    TEST_ASSERT_FALSE(d2["configured"].as<bool>());
}

// ================================================================ OTA settings (esp-fleet-ota)
void test_ota_settings_are_validated() {
    DeviceConfig c = good();
    for (const char* ok : {"off", "check", "install"}) { c.ota_auto = ok; TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "ota_auto"), ok); }
    for (const char* bad : {"", "on", "OFF", "Install", "install ", "auto", "yes"}) { c.ota_auto = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "ota_auto"), bad); }
    c.ota_auto = "off";
    for (uint32_t ok : {1u, 24u, 8760u}) { c.ota_interval_h = ok; TEST_ASSERT_FALSE(errFor(errs(c), "ota_interval_h")); }
    for (uint32_t bad : {0u, 8761u, 4000000000u}) { c.ota_interval_h = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "ota_interval_h"), std::to_string(bad).c_str()); }
    c.ota_interval_h = 24;
    for (const char* ok : {"stable", "beta"}) { c.ota_channel = ok; TEST_ASSERT_FALSE_MESSAGE(errFor(errs(c), "ota_channel"), ok); }
    for (const char* bad : {"", "Stable", "nightly", "stable/", "../beta", "beta "}) { c.ota_channel = bad; TEST_ASSERT_TRUE_MESSAGE(errFor(errs(c), "ota_channel"), bad); }
}
void test_ota_settings_take_part_in_equality_and_never_make_a_config_incomplete() {
    DeviceConfig a = good(), b = good();
    TEST_ASSERT_TRUE(a == b);
    b.ota_auto = "check"; TEST_ASSERT_TRUE(a != b); b = a;
    b.ota_interval_h = 6; TEST_ASSERT_TRUE(a != b); b = a;
    b.ota_channel = "beta"; TEST_ASSERT_TRUE(a != b);
    TEST_ASSERT_TRUE(isComplete(a));
    a.ota_auto = "install";
    TEST_ASSERT_TRUE(isComplete(a));
    MemConfigStore s; DeviceConfig out;
    TEST_ASSERT_TRUE(s.save(a)); TEST_ASSERT_TRUE(s.load(out));
    TEST_ASSERT_EQUAL_STRING("install", out.ota_auto.c_str());
}
// ================================================================ limits -> controller (defense in depth)
void test_limits_from_config_values() {
    DeviceConfig c = good();
    c.max_vset_cv = 1500; c.max_iset_ca = 300; c.max_lease_s = 600; c.default_lease_s = 30;
    PsuLimits l = limitsFromConfig(c);
    TEST_ASSERT_EQUAL(1500, l.max_vset_cv);
    TEST_ASSERT_EQUAL(300, l.max_iset_ca);
    TEST_ASSERT_EQUAL(600, l.max_lease_s);
    TEST_ASSERT_EQUAL(30, l.default_lease_s);
    TEST_ASSERT_FALSE(l.allow_protection_raise);          // never from config
    c.max_power_w = 800;
    TEST_ASSERT_EQUAL(800, limitsFromConfig(c).max_power_w);
}
void test_old_stored_limits_are_preserved_not_migrated() {
    // A unit provisioned before v0.3.0 stored 20.00 V / 5.00 A. Loading and validating it keeps those values (no silent
    // migration to the new 125 V / 22 A defaults); only the new field max_power_w takes its default.
    DeviceConfig old = good();
    old.max_vset_cv = 2000; old.max_iset_ca = 500; old.max_power_w = 1500;
    MemConfigStore store;
    TEST_ASSERT_TRUE(store.save(old));
    DeviceConfig loaded;
    TEST_ASSERT_TRUE(store.load(loaded));
    TEST_ASSERT_EQUAL(2000, loaded.max_vset_cv);
    TEST_ASSERT_EQUAL(500, loaded.max_iset_ca);
    TEST_ASSERT_EQUAL(0, errs(loaded).size());
    PsuLimits l = limitsFromConfig(loaded);
    TEST_ASSERT_EQUAL(2000, l.max_vset_cv);
    TEST_ASSERT_EQUAL(500, l.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, l.max_power_w);
    SimRig rig(l);
    rig.sim.vinRaw = 14000;
    rig.ctl.begin(); rig.run(1200);
    TEST_ASSERT_TRUE(rig.ctl.setVoltage(20.0).ok);
    TEST_ASSERT_EQUAL(Err::OverCap, rig.ctl.setVoltage(20.01).err);   // the old, lower cap still holds
}
void test_limits_from_hostile_config_are_clamped_to_ceilings() {
    DeviceConfig c = good();
    c.max_vset_cv = 65535; c.max_iset_ca = 65535; c.max_power_w = 65535; c.max_lease_s = 4000000000u; c.default_lease_s = 4000000000u;
    PsuLimits l = limitsFromConfig(c);
    TEST_ASSERT_EQUAL(12500, l.max_vset_cv);
    TEST_ASSERT_EQUAL(2200, l.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, l.max_power_w);
    TEST_ASSERT_EQUAL(3600, l.max_lease_s);
    TEST_ASSERT_EQUAL(3600, l.default_lease_s);
}
void test_controller_reclamps_even_if_handed_bad_limits() {
    PsuLimits bad;
    bad.max_vset_cv = 65535; bad.max_iset_ca = 65535; bad.max_lease_s = 999999; bad.default_lease_s = 999999;
    SimRig rig(bad);
    TEST_ASSERT_EQUAL(12500, rig.ctl.limits().max_vset_cv);
    TEST_ASSERT_EQUAL(2200, rig.ctl.limits().max_iset_ca);
    TEST_ASSERT_EQUAL(3600, rig.ctl.limits().max_lease_s);
    rig.ctl.begin(); rig.run(1200);
    TEST_ASSERT_TRUE(rig.ctl.setCurrent(10.0).ok);
    TEST_ASSERT_TRUE(rig.ctl.setVoltage(125.0).ok);                     // 125 V * 10 A = 1250 W
    OpResult over = rig.ctl.setVoltage(125.01);
    TEST_ASSERT_FALSE(over.ok);
    TEST_ASSERT_EQUAL(Err::OverCap, over.err);
    TEST_ASSERT_FALSE(rig.ctl.setCurrent(22.01).ok);
    TEST_ASSERT_FALSE(rig.ctl.outputOn(3601).ok);
}
void test_controller_honours_lowered_runtime_limits() {
    DeviceConfig c = good();
    c.max_vset_cv = 1000; c.max_iset_ca = 200; c.max_lease_s = 120; c.default_lease_s = 20;
    SimRig rig(limitsFromConfig(c));
    rig.ctl.begin(); rig.run(1200);
    TEST_ASSERT_TRUE(rig.ctl.setVoltage(10.0).ok);
    OpResult o = rig.ctl.setVoltage(10.01);
    TEST_ASSERT_EQUAL(Err::OverCap, o.err);
    TEST_ASSERT_FALSE(rig.ctl.setCurrent(2.01).ok);
    TEST_ASSERT_TRUE(rig.ctl.setCurrent(2.0).ok);
    TEST_ASSERT_FALSE(rig.ctl.outputOn(121).ok);
    TEST_ASSERT_TRUE(rig.ctl.outputOn().ok);
    TEST_ASSERT_EQUAL(20, rig.ctl.status().lease_remaining_s);       // runtime default lease
    // the device's own V-SET above the (lowered) cap blocks switch-on
    rig.ctl.outputOff();
    rig.sim.vset = 1100;
    OpResult r = rig.ctl.outputOn();
    TEST_ASSERT_EQUAL(Err::SetpointOverCap, r.err);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_defaults);
    RUN_TEST(test_default_limits_equal_design_spec_defaults);
    RUN_TEST(test_prefix_override_and_follows_name);
    RUN_TEST(test_setup_pin_from_random_is_8_digits_zero_padded);
    RUN_TEST(test_good_config_is_valid_and_complete);
    RUN_TEST(test_device_name);
    RUN_TEST(test_device_name_is_normalised_trimmed_lowercased);
    RUN_TEST(test_wifi_ssid);
    RUN_TEST(test_wifi_pass);
    RUN_TEST(test_gateway_host_syntax);
    RUN_TEST(test_ports);
    RUN_TEST(test_gateway_auth_enroll_code_is_reserved);
    RUN_TEST(test_tunnel_token_shape);
    RUN_TEST(test_validation_messages_never_contain_secret_values);
    RUN_TEST(test_mqtt_block);
    RUN_TEST(test_mqtt_tls_is_part_of_config_equality_and_survives_a_store_roundtrip);
    RUN_TEST(test_show_and_status_json_state_the_mqtt_transport_clearly);
    RUN_TEST(test_mqtt_prefix_rules_for_topics);
    RUN_TEST(test_ota_password);
    RUN_TEST(test_setup_pin);
    RUN_TEST(test_limits_ceilings_and_positivity);
    RUN_TEST(test_missing_required_lists_each_field);
    RUN_TEST(test_is_complete_false_when_any_field_invalid);
    RUN_TEST(test_mem_store_roundtrip_and_erase);
    RUN_TEST(test_mask_secret);
    RUN_TEST(test_show_masks_all_secrets_and_shows_the_rest);
    RUN_TEST(test_status_json_masks_all_secrets);
    RUN_TEST(test_limits_from_config_values);
    RUN_TEST(test_old_stored_limits_are_preserved_not_migrated);
    RUN_TEST(test_limits_from_hostile_config_are_clamped_to_ceilings);
    RUN_TEST(test_controller_reclamps_even_if_handed_bad_limits);
    RUN_TEST(test_controller_honours_lowered_runtime_limits);
    RUN_TEST(test_ota_settings_are_validated);
    RUN_TEST(test_ota_settings_take_part_in_equality_and_never_make_a_config_incomplete);
    return UNITY_END();
}
