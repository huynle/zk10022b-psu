// MQTT over TLS (P1b): transport decision, heap guard, backoff/session state machine, telemetry contract (seq, boot, t),
// buffer sizing. Pure logic only; the Arduino glue in src/main.cpp is covered by a source lint at the end.
#include <unity.h>
#include <ArduinoJson.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include "device_config.h"
#include "mqtt_logic.h"
#include "psu_json.h"
#include "sim_rig.h"

void setUp() {}
void tearDown() {}

static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

// ================================================================ defaults / stored config
// ================================================================ topics, reasons, buffer
// ================================================================ backoff
// ================================================================ heap guard
// ================================================================ telemetry contract
static Sample sample(uint32_t seq, uint16_t v, uint16_t i, uint16_t p, uint8_t flags, uint8_t fault) {
    Sample s; s.seq = seq; s.t_ms = 5000; s.v_out = v; s.i_out = i; s.p_out = p; s.flags = flags; s.fault = fault; return s;
}
static std::string tele(const Sample& s, const char* boot, std::optional<uint64_t> t) {
    char buf[256];
    size_t n = telemetryPayload(s, boot, t, buf, sizeof buf);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL(strlen(buf), n);
    return std::string(buf, n);
}
void test_telemetry_golden_with_time() {
    TEST_ASSERT_EQUAL_STRING(
        "{\"t\":1700000000123,\"seq\":7,\"boot\":\"1a2b3c4d\",\"v\":12.34,\"i\":0.5,\"p\":6.2,\"on\":1,\"cc\":1,\"fault\":0}",
        tele(sample(7, 1234, 50, 62, 0b011, 0), "1a2b3c4d", 1700000000123ULL).c_str());
}
void test_telemetry_golden_omits_t_until_time_is_valid() {
    std::string s = tele(sample(7, 1234, 50, 62, 0b011, 0), "1a2b3c4d", std::nullopt);
    TEST_ASSERT_EQUAL_STRING("{\"seq\":7,\"boot\":\"1a2b3c4d\",\"v\":12.34,\"i\":0.5,\"p\":6.2,\"on\":1,\"cc\":1,\"fault\":0}", s.c_str());
    TEST_ASSERT_FALSE(has(s, "\"t\""));
}
void test_telemetry_keeps_the_ingester_contract_keys_and_adds_only_seq_and_boot() {
    JsonDocument d;
    std::string s = tele(sample(1, 12500, 2200, 15000, 0b001, 6), "00000001", 1700000000000ULL);
    TEST_ASSERT_FALSE(deserializeJson(d, s));
    for (const char* k : {"t", "v", "i", "p", "on", "cc", "fault"}) TEST_ASSERT_TRUE_MESSAGE(d[k].is<JsonVariant>(), k);
    TEST_ASSERT_EQUAL(9, d.size());                                       // t v i p on cc fault + seq + boot
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 125.0, d["v"].as<double>());          // V, A, W as numbers
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 22.0, d["i"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 1500.0, d["p"].as<double>());
    TEST_ASSERT_EQUAL(1, d["on"].as<int>());
    TEST_ASSERT_EQUAL(0, d["cc"].as<int>());
    TEST_ASSERT_EQUAL(6, d["fault"].as<int>());                           // the exact device fault code, not the 2-bit class
    TEST_ASSERT_TRUE(d["boot"].is<const char*>());
    TEST_ASSERT_TRUE(d["seq"].is<uint32_t>());
}
void test_telemetry_cc_is_only_set_while_on() {
    JsonDocument d;
    deserializeJson(d, tele(sample(2, 0, 0, 0, 0b010, 0), "00000001", 1ULL));   // CC bit without output on
    TEST_ASSERT_EQUAL(0, d["on"].as<int>());
    TEST_ASSERT_EQUAL(0, d["cc"].as<int>());
}
void test_telemetry_number_formatting_matches_the_json_serializer_for_every_shape() {
    struct { uint16_t raw; uint16_t div; const char* want; } cases[] = {
        {0, 100, "0"}, {1, 100, "0.01"}, {9, 100, "0.09"}, {10, 100, "0.1"}, {50, 100, "0.5"}, {99, 100, "0.99"}, {100, 100, "1"},
        {1234, 100, "12.34"}, {1230, 100, "12.3"}, {12500, 100, "125"}, {2200, 100, "22"}, {65535, 100, "655.35"},
        {0, 10, "0"}, {1, 10, "0.1"}, {62, 10, "6.2"}, {60, 10, "6"}, {15000, 10, "1500"}, {65535, 10, "6553.5"}};
    for (auto& c : cases) {
        Sample s = sample(1, c.div == 100 ? c.raw : 0, c.div == 100 ? c.raw : 0, c.div == 10 ? c.raw : 0, 1, 0);
        std::string t = tele(s, "00000001", std::nullopt);
        JsonDocument d;
        TEST_ASSERT_FALSE(deserializeJson(d, t));
        std::string key = c.div == 100 ? "\"v\":" : "\"p\":";
        TEST_ASSERT_TRUE_MESSAGE(has(t, (key + c.want + ",").c_str()), (t + " want " + c.want).c_str());
        // and ArduinoJson (what the old implementation used) prints the same number
        JsonDocument ref;
        ref["x"] = c.raw / (double)c.div;
        std::string r; serializeJson(ref["x"], r);
        TEST_ASSERT_EQUAL_STRING(c.want, r.c_str());
    }
}
void test_telemetry_neutralises_a_hostile_boot_id() {
    char buf[256];
    size_t n = telemetryPayload(sample(1, 1, 1, 1, 0, 0), "a\"b\\c\n", 1ULL, buf, sizeof buf);
    JsonDocument d;
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_FALSE(deserializeJson(d, std::string(buf, n)));            // still valid JSON, no injection
    TEST_ASSERT_EQUAL_STRING("a?b?c?", d["boot"].as<const char*>());
}
void test_telemetry_truncation_is_reported_not_sent() {
    char tiny[20];
    TEST_ASSERT_EQUAL(0, telemetryPayload(sample(1, 1, 1, 1, 0, 0), "00000001", 1ULL, tiny, sizeof tiny));
    TEST_ASSERT_EQUAL(0, telemetryPayload(sample(1, 1, 1, 1, 0, 0), "00000001", 1ULL, nullptr, 0));
}
void test_publisher_emits_each_new_sample_once_newest_only() {
    SampleRing ring(10);
    MqttPublisher pub;
    char buf[256];
    TEST_ASSERT_EQUAL(0, pub.nextTelemetry(ring, "00000001", std::nullopt, 0, buf, sizeof buf));   // empty ring
    for (int i = 0; i < 3; i++) { Sample s; s.t_ms = 1000 + i * 200; s.v_out = (uint16_t)(100 + i); ring.push(s); }
    size_t n = pub.nextTelemetry(ring, "00000001", std::nullopt, 1400, buf, sizeof buf);
    TEST_ASSERT_TRUE(n > 0);
    JsonDocument d; deserializeJson(d, std::string(buf, n));
    TEST_ASSERT_EQUAL(3, d["seq"].as<int>());                                              // the newest, seq 1 and 2 are skipped
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 1.02, d["v"].as<double>());
    TEST_ASSERT_EQUAL(0, pub.nextTelemetry(ring, "00000001", std::nullopt, 1500, buf, sizeof buf));   // nothing new
    Sample s; s.t_ms = 1600; ring.push(s);
    TEST_ASSERT_TRUE(pub.nextTelemetry(ring, "00000001", std::nullopt, 1600, buf, sizeof buf) > 0);
    JsonDocument e; deserializeJson(e, std::string(buf));
    TEST_ASSERT_EQUAL(4, e["seq"].as<int>());
}
void test_publisher_t_is_the_sample_time_not_the_publish_time() {
    SampleRing ring(10);
    Sample s; s.t_ms = 9000; ring.push(s);
    MqttPublisher pub;
    char buf[256];
    size_t n = pub.nextTelemetry(ring, "00000001", 1700000000000ULL, 9250, buf, sizeof buf);   // 250 ms after the sample
    JsonDocument d; deserializeJson(d, std::string(buf, n));
    TEST_ASSERT_EQUAL_UINT64(1699999999750ULL, d["t"].as<uint64_t>());
}
void test_publisher_t_absent_when_epoch_is_not_valid() {
    SampleRing ring(10);
    Sample s; s.t_ms = 9000; ring.push(s);
    MqttPublisher pub;
    char buf[256];
    size_t n = pub.nextTelemetry(ring, "00000001", std::optional<uint64_t>(0), 9250, buf, sizeof buf);   // 0 = SNTP not synced
    JsonDocument d; deserializeJson(d, std::string(buf, n));
    TEST_ASSERT_TRUE(d["t"].isNull());
    TEST_ASSERT_FALSE(has(std::string(buf, n), "\"t\":"));
}
void test_publisher_with_the_real_controller_ring_matches_psu_recent_samples_seq() {
    SimRig rig;
    rig.sim.outputOn = true; rig.sim.iset = 50;
    rig.ctl.setBootId(0xABCDEF12u);
    rig.ctl.begin(); rig.run(3000);
    MqttPublisher pub;
    char buf[256];
    size_t n = pub.nextTelemetry(rig.ctl.ring(), rig.ctl.bootId(), std::nullopt, (uint32_t)rig.ctl.nowMs(), buf, sizeof buf);
    JsonDocument d; deserializeJson(d, std::string(buf, n));
    TEST_ASSERT_EQUAL((int)rig.ctl.ring().latestSeq(), d["seq"].as<int>());
    TEST_ASSERT_EQUAL_STRING("abcdef12", d["boot"].as<const char*>());
    TEST_ASSERT_EQUAL(1, d["on"].as<int>());
    TEST_ASSERT_EQUAL(1, d["cc"].as<int>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.5, d["i"].as<double>());
}
void test_sample_records_the_exact_fault_code() {
    SimRig rig;
    rig.ctl.begin(); rig.run(1200);
    rig.sim.fault = 6;                                                                   // a "benign unknown" code seen on the real supply
    rig.run(1500);
    TEST_ASSERT_EQUAL(6, rig.ctl.ring().fromNewest(0).fault);
    TEST_ASSERT_EQUAL(3, (rig.ctl.ring().fromNewest(0).flags >> 2) & 3);                // the 2-bit class is unchanged
    rig.sim.fault = 1; rig.run(1500);
    TEST_ASSERT_EQUAL(1, rig.ctl.ring().fromNewest(0).fault);
    TEST_ASSERT_TRUE(sizeof(Sample) <= 16);
}

// ================================================================ glue lint (src/main.cpp is Arduino-only and cannot run here)
static std::string readFile(const char* path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
void test_glue_hands_the_telemetry_and_status_to_the_library_and_leaves_tls_to_it() {
    std::string src = readFile("src/main.cpp");
    TEST_ASSERT_TRUE_MESSAGE(!src.empty(), "src/main.cpp must be readable from the project dir");
    TEST_ASSERT_TRUE(has(src, "mh.telemetry = gTelemetry.get()"));
    TEST_ASSERT_TRUE(has(src, "gRt->mqtt().setHooks(mh)"));
    TEST_ASSERT_TRUE(has(src, "RingTelemetrySource"));
    // every TLS decision is the library's: this file never touches a TLS client, a CA bundle or the insecure switch
    for (const char* bad : {"setInsecure", "setCACertBundle", "NetworkClientSecure", "PubSubClient", "PSU_TLS_INSECURE"})
        TEST_ASSERT_FALSE_MESSAGE(has(src, bad), bad);
    TEST_ASSERT_FALSE(has(src, ".subscribe("));
    TEST_ASSERT_FALSE(has(src, "setCallback"));
    // the debug switch is mapped to the TUNNEL only and defaults to off
    std::string map = readFile("include/edc_user_config.h");
    TEST_ASSERT_TRUE(has(map, "#define EDC_TLS_INSECURE PSU_TLS_INSECURE"));
    TEST_ASSERT_EQUAL_MESSAGE(0, PSU_TLS_INSECURE, "certificate validation is on in every normal build");
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_telemetry_golden_with_time);
    RUN_TEST(test_telemetry_golden_omits_t_until_time_is_valid);
    RUN_TEST(test_telemetry_keeps_the_ingester_contract_keys_and_adds_only_seq_and_boot);
    RUN_TEST(test_telemetry_cc_is_only_set_while_on);
    RUN_TEST(test_telemetry_number_formatting_matches_the_json_serializer_for_every_shape);
    RUN_TEST(test_telemetry_neutralises_a_hostile_boot_id);
    RUN_TEST(test_telemetry_truncation_is_reported_not_sent);
    RUN_TEST(test_publisher_emits_each_new_sample_once_newest_only);
    RUN_TEST(test_publisher_t_is_the_sample_time_not_the_publish_time);
    RUN_TEST(test_publisher_t_absent_when_epoch_is_not_valid);
    RUN_TEST(test_publisher_with_the_real_controller_ring_matches_psu_recent_samples_seq);
    RUN_TEST(test_sample_records_the_exact_fault_code);
    RUN_TEST(test_glue_hands_the_telemetry_and_status_to_the_library_and_leaves_tls_to_it);
    return UNITY_END();
}
