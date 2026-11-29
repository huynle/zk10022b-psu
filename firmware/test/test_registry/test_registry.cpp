// The PSU's settings in the esp-device-core registry: the flash layout fw 0.4.1 wrote must still load and be written back unchanged, and
// the safety limits must be impossible to change remotely.
#include <unity.h>
#include <set>
#include <string>
#include <map>
#include <string>
#include <vector>
#include "device_config.h"
#include "edc/config_store.h"
#include "edc/mode_logic.h"

void setUp() {}
void tearDown() {}

struct FakeKv : IKvStore {
    struct Val { char type; std::string s; };   // 'S' string, 'B' bool, 'C' u8, 'H' u16, 'I' u32
    std::map<std::string, Val> m;
    bool begin(bool) override { return true; }
    void end() override {}
    bool isKey(const char* k) override { return m.count(k) > 0; }
    std::string getString(const char* k, const std::string& d) override { auto i = m.find(k); return i != m.end() && i->second.type == 'S' ? i->second.s : d; }
    bool getBool(const char* k, bool d) override { auto i = m.find(k); return i != m.end() && i->second.type == 'B' ? i->second.s == "1" : d; }
    uint8_t getU8(const char* k, uint8_t d) override { auto i = m.find(k); return i != m.end() && i->second.type == 'C' ? (uint8_t)std::stoul(i->second.s) : d; }
    uint16_t getU16(const char* k, uint16_t d) override { auto i = m.find(k); return i != m.end() && i->second.type == 'H' ? (uint16_t)std::stoul(i->second.s) : d; }
    uint32_t getU32(const char* k, uint32_t d) override { auto i = m.find(k); return i != m.end() && i->second.type == 'I' ? (uint32_t)std::stoul(i->second.s) : d; }
    size_t putString(const char* k, const std::string& v) override { m[k] = {'S', v}; return v.size() + 1; }
    size_t putBool(const char* k, bool v) override { m[k] = {'B', v ? "1" : "0"}; return 1; }
    size_t putU8(const char* k, uint8_t v) override { m[k] = {'C', std::to_string(v)}; return 1; }
    size_t putU16(const char* k, uint16_t v) override { m[k] = {'H', std::to_string(v)}; return 2; }
    size_t putU32(const char* k, uint32_t v) override { m[k] = {'I', std::to_string(v)}; return 4; }
    void remove(const char* k) override { m.erase(k); }
    void clear() override { m.clear(); }
};

// The complete "psucfg" namespace of a unit running firmware 0.4.1, as the NvsConfigStore in src/main.cpp wrote it
// (key, Preferences type, value): copied from that source, with distinctive values.
static void firmware041Flash(FakeKv& kv) {
    kv.m = {{"ver", {'C', "1"}},     {"dn", {'S', "bench-1"}},    {"ssid", {'S', "LabNet"}},   {"wpass", {'S', "wifi-pass-1"}}, {"gh", {'S', "gateway.example.com"}},
            {"gp", {'H', "443"}},    {"ga", {'C', "0"}},          {"tok", {'S', "mgt_token_abc"}}, {"me", {'B', "1"}},          {"mh", {'S', "mqtt.example.com"}},
            {"mp", {'H', "8883"}},   {"mtls", {'B', "1"}},        {"mu", {'S', "lab"}},        {"mpass", {'S', "mqtt-pass-1"}},  {"mpre", {'S', "lab/psu1"}},
            {"ota", {'S', "ota-pass-1"}}, {"vmax", {'H', "6000"}}, {"imax", {'H', "1000"}},    {"pmax", {'H', "600"}},           {"lmax", {'I', "1800"}},
            {"ldef", {'I', "30"}},   {"oauto", {'S', "check"}},   {"oint", {'I', "12"}},       {"ochan", {'S', "beta"}},         {"pin", {'S', "73190284"}}};
}

void test_a_unit_flashed_with_fw_0_4_1_keeps_every_setting_after_the_upgrade() {
    FakeKv kv; firmware041Flash(kv);
    RegistryConfigStore st(kv);
    DeviceConfig c;
    TEST_ASSERT_TRUE(st.load(c));
    TEST_ASSERT_EQUAL_STRING("bench-1", c.device_name.c_str());
    TEST_ASSERT_EQUAL_STRING("LabNet", c.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("lab/psu1", c.mqtt_prefix.c_str());
    TEST_ASSERT_EQUAL_MESSAGE(6000, c.max_vset_cv, "a unit provisioned at 60 V keeps it (no silent migration)");
    TEST_ASSERT_EQUAL(1000, c.max_iset_ca);
    TEST_ASSERT_EQUAL(600, c.max_power_w);
    TEST_ASSERT_EQUAL(1800, c.max_lease_s);
    TEST_ASSERT_EQUAL(30, c.default_lease_s);
    TEST_ASSERT_EQUAL_STRING("check", c.ota_auto.c_str());
    TEST_ASSERT_EQUAL(12, c.ota_interval_h);
    TEST_ASSERT_EQUAL_STRING("beta", c.ota_channel.c_str());
    TEST_ASSERT_EQUAL_STRING("73190284", c.setup_pin.c_str());
    TEST_ASSERT_TRUE(isComplete(c));
}
void test_writing_the_config_back_produces_the_identical_flash_image() {
    FakeKv before; firmware041Flash(before);
    FakeKv kv; firmware041Flash(kv);
    RegistryConfigStore st(kv);
    DeviceConfig c; TEST_ASSERT_TRUE(st.load(c));
    kv.m.clear();
    TEST_ASSERT_TRUE(st.save(c));
    TEST_ASSERT_EQUAL((int)before.m.size(), (int)kv.m.size());
    for (auto& e : before.m) {
        TEST_ASSERT_TRUE_MESSAGE(kv.m.count(e.first) == 1, e.first.c_str());
        TEST_ASSERT_EQUAL_MESSAGE(e.second.type, kv.m[e.first].type, e.first.c_str());
        TEST_ASSERT_EQUAL_STRING_MESSAGE(e.second.s.c_str(), kv.m[e.first].s.c_str(), e.first.c_str());
    }
}
void test_a_unit_flashed_before_the_ota_settings_gets_the_defaults_and_keeps_the_rest() {
    FakeKv kv; firmware041Flash(kv);
    for (const char* k : {"oauto", "oint", "ochan"}) kv.m.erase(k);
    RegistryConfigStore st(kv);
    DeviceConfig c; TEST_ASSERT_TRUE(st.load(c));
    TEST_ASSERT_EQUAL_STRING("off", c.ota_auto.c_str());
    TEST_ASSERT_EQUAL(24, c.ota_interval_h);
    TEST_ASSERT_EQUAL_STRING("stable", c.ota_channel.c_str());
    TEST_ASSERT_EQUAL(6000, c.max_vset_cv);
}
void test_a_pre_0_3_0_unit_without_the_power_cap_key_gets_the_ceiling_default() {
    FakeKv kv; firmware041Flash(kv);
    kv.m.erase("pmax");
    RegistryConfigStore st(kv);
    DeviceConfig c; TEST_ASSERT_TRUE(st.load(c));
    TEST_ASSERT_EQUAL(PSU_MAX_POWER_W, c.max_power_w);
}

void test_the_psu_settings_are_registered_in_the_documented_order_with_their_nvs_keys() {
    const char* const want[][2] = {{"max_vset_cv", "vmax"}, {"max_iset_ca", "imax"}, {"max_power_w", "pmax"}, {"max_lease_s", "lmax"}, {"default_lease_s", "ldef"}};
    DeviceConfig c;
    std::vector<std::string> keys;
    for (const SettingDef& d : deviceRegistry().all()) keys.push_back(d.key);
    size_t at = 0;
    while (keys[at] != "ota_password") at++;
    for (size_t i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL_STRING(want[i][0], keys[at + 1 + i].c_str());
        TEST_ASSERT_EQUAL_STRING(want[i][1], deviceRegistry().find(want[i][0])->nvs_key);
    }
    TEST_ASSERT_EQUAL_STRING("ota_auto", keys[at + 6].c_str());
}
void test_every_registered_default_equals_a_fresh_device_config() {
    DeviceConfig c;
    for (const SettingDef& d : deviceRegistry().all()) TEST_ASSERT_EQUAL_STRING_MESSAGE(d.def, d.get(c).c_str(), d.key);
}
void test_the_safety_limits_are_safety_settings_and_never_remote_settable() {
    for (const char* k : {"max_vset_cv", "max_iset_ca", "max_power_w", "max_lease_s", "default_lease_s"}) {
        const SettingDef* d = deviceRegistry().find(k);
        TEST_ASSERT_NOT_NULL_MESSAGE(d, k);
        TEST_ASSERT_TRUE_MESSAGE(d->safety, k);
        TEST_ASSERT_FALSE_MESSAGE(d->remote_settable, k);
        TEST_ASSERT_FALSE_MESSAGE(deviceRegistry().isRemoteSettable(k), k);
        DeviceConfig c, before;
        std::string err;
        TEST_ASSERT_FALSE_MESSAGE(deviceRegistry().applyRemote(c, k, "100", err), k);
        TEST_ASSERT_TRUE_MESSAGE(c == before, k);
    }
}
void test_exactly_the_approved_core_settings_are_remote_settable_and_no_psu_setting() {
    // fw 0.4.5 (esp-device-core 0.7.0 D25, esp-fleet decision df4qjyko B): config_set may change ONLY these core keys, behind one owner
    // approval in the gateway. Every PSU setting (the limits are safety) and every secret, gateway or identity key stays local.
    const std::set<std::string> want = {"mqtt_enabled", "mqtt_host", "mqtt_port", "ota_auto", "ota_interval_h", "ota_channel"};
    std::set<std::string> got;
    for (const SettingDef& d : deviceRegistry().all()) {
        if (!deviceRegistry().isRemoteSettable(d.key)) continue;
        got.insert(d.key);
        TEST_ASSERT_FALSE_MESSAGE(d.secret, d.key);
        TEST_ASSERT_FALSE_MESSAGE(d.safety, d.key);
    }
    TEST_ASSERT_TRUE_MESSAGE(got == want, "the remote-settable set changed: review it with the owner first");
    DeviceConfig c, before;
    std::string err;
    TEST_ASSERT_FALSE(deviceRegistry().applyRemote(c, "ota_channel", "dev", err));      // remotely stable|beta only, even on a bench build
    TEST_ASSERT_TRUE(c == before);
}
void test_an_invalid_limit_keeps_the_unit_in_setup_mode() {
    DeviceConfig c = makeDefaultConfig("1a2b", "12345678");
    c.wifi_ssid = "Home"; c.gateway_host = "gw.example.org"; c.tunnel_token = "mgt_abcdefgh";
    ModeState st; ModeFlags f;
    TEST_ASSERT_TRUE(decideMode(c, 0, WifiState::Connected, st, f).mode == Mode::Normal);
    c.max_vset_cv = 12501;                           // beyond the ceiling => the configuration is not valid
    ModeState st2;
    TEST_ASSERT_TRUE(decideMode(c, 0, WifiState::Connected, st2, f).mode == Mode::Provisioning);
}
void test_the_product_names_reach_the_generic_layers() {
    DeviceConfig c = makeDefaultConfig("1a2b", "12345678");
    TEST_ASSERT_EQUAL_STRING("psu-1a2b", c.device_name.c_str());
    TEST_ASSERT_EQUAL_STRING("psu/psu-1a2b", effectiveMqttPrefix(c).c_str());
    TEST_ASSERT_EQUAL_STRING("PSU setup", deviceRegistry().profile().portal_title.c_str());
    TEST_ASSERT_EQUAL_STRING("psucfg", deviceRegistry().profile().nvs_namespace.c_str());
}
// The identity the runtime appends to the retained MQTT status (esp-device-core 0.3.0): product = the OTA product / manifest path segment,
// board = the board id the release manifests name (the esp32c3 env's FOTA_BOARD).
void test_the_status_identity_names_the_product_and_the_manifest_board() {
    DeviceConfig c;
    TEST_ASSERT_EQUAL_STRING("zk10022b-psu", deviceRegistry().profile().product.c_str());
    TEST_ASSERT_EQUAL_STRING("esp32-c3-devkitm-1", deviceRegistry().profile().board.c_str());
    TEST_ASSERT_EQUAL_STRING_MESSAGE("psu", deviceRegistry().profile().slug.c_str(), "the device name and MQTT prefix stay psu-<mac4> / psu/<name>");
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_a_unit_flashed_with_fw_0_4_1_keeps_every_setting_after_the_upgrade);
    RUN_TEST(test_writing_the_config_back_produces_the_identical_flash_image);
    RUN_TEST(test_a_unit_flashed_before_the_ota_settings_gets_the_defaults_and_keeps_the_rest);
    RUN_TEST(test_a_pre_0_3_0_unit_without_the_power_cap_key_gets_the_ceiling_default);
    RUN_TEST(test_the_psu_settings_are_registered_in_the_documented_order_with_their_nvs_keys);
    RUN_TEST(test_every_registered_default_equals_a_fresh_device_config);
    RUN_TEST(test_the_safety_limits_are_safety_settings_and_never_remote_settable);
    RUN_TEST(test_exactly_the_approved_core_settings_are_remote_settable_and_no_psu_setting);
    RUN_TEST(test_an_invalid_limit_keeps_the_unit_in_setup_mode);
    RUN_TEST(test_the_product_names_reach_the_generic_layers);
    RUN_TEST(test_the_status_identity_names_the_product_and_the_manifest_board);
    return UNITY_END();
}
