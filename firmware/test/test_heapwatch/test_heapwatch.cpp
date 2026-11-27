// Heap observability for the day-long measurement (fw 0.3.2): smallest largest-free-block seen since boot, MQTT shed counter,
// ring size (halved to 1200), and the console status line.
#include <unity.h>
#include <ArduinoJson.h>
#include <fstream>
#include <sstream>
#include <string>
#include "edc/heap_watch.h"
#include "psu_mcp_server.h"
#include "mqtt_logic.h"
#include "edc/platform_info.h"
#include "sim_rig.h"

void setUp() {}
void tearDown() {}
static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

// ---- device info
class P : public IPlatformInfo {
public:
    PlatformInfo get() override {
        PlatformInfo p;
        p.heap_free = 38000; p.heap_min_free = 17200; p.heap_largest_block = 28000; p.heap_min_largest_block = 21000;
        p.mqtt.enabled = true; p.mqtt.sheds = 3;
        return p;
    }
};

// ---- HeapWatch
void test_psu_info_reports_heap_min_largest_block_and_mqtt_sheds() {
    SimRig rig;
    rig.ctl.begin(); rig.run(1200);
    PsuMcpServer mcp(rig.ctl);
    P p; mcp.setPlatform(&p);
    McpHttpResponse r = mcp.handlePost("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"psu_info\",\"arguments\":{}}}");
    JsonDocument d; TEST_ASSERT_FALSE(deserializeJson(d, r.body));
    JsonObject o = d["result"]["structuredContent"];
    TEST_ASSERT_EQUAL(17200, o["heap_min_free"].as<int>());
    TEST_ASSERT_EQUAL(28000, o["heap_largest_block"].as<int>());
    TEST_ASSERT_EQUAL(21000, o["heap_min_largest_block"].as<int>());
    TEST_ASSERT_EQUAL(3, o["mqtt"]["sheds"].as<int>());
}

// ---- ring: halved
void test_ring_default_is_1200_samples_4_minutes_and_a_compile_time_define() {
    PsuLimits l;
    TEST_ASSERT_EQUAL(1200, l.ring_samples);
    TEST_ASSERT_EQUAL(1200, PSU_RING_SAMPLES);
    TEST_ASSERT_EQUAL(240000, (int)(l.ring_samples * l.sample_ms));            // 4 minutes
    TEST_ASSERT_EQUAL(19200, (int)(sizeof(Sample) * l.ring_samples));          // 18.75 KB (was 37.5 KB)
    std::ifstream f("include/config.h"); std::stringstream ss; ss << f.rdbuf();
    TEST_ASSERT_TRUE_MESSAGE(has(ss.str(), "#ifndef PSU_RING_SAMPLES"), "must stay an overridable define");
}
void test_psu_limits_and_description_say_four_minutes() {
    SimRig rig;
    rig.ctl.begin(); rig.run(1200);
    PsuMcpServer mcp(rig.ctl);
    McpHttpResponse r = mcp.handlePost("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
    TEST_ASSERT_TRUE(has(r.body, "4 minutes"));
    TEST_ASSERT_FALSE(has(r.body, "8 minutes"));
    McpHttpResponse l = mcp.handlePost("{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"psu_limits\",\"arguments\":{}}}");
    JsonDocument d; deserializeJson(d, l.body);
    TEST_ASSERT_EQUAL(1200, d["result"]["structuredContent"]["ring_samples"].as<int>());
}
void test_dropped_appears_after_a_ring_of_1200_wraps() {
    SimRig rig;
    rig.ctl.begin();
    rig.run(250000, 50);                           // > 240 s: the 1200-entry ring has wrapped
    SampleQuery q = rig.ctl.ring().query(200, 1, true, 1);
    TEST_ASSERT_TRUE(q.dropped > 0);
    TEST_ASSERT_EQUAL(1200, (int)rig.ctl.ring().size());
    TEST_ASSERT_EQUAL(q.latest_seq - 1199, q.oldest_seq);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_psu_info_reports_heap_min_largest_block_and_mqtt_sheds);
    RUN_TEST(test_ring_default_is_1200_samples_4_minutes_and_a_compile_time_define);
    RUN_TEST(test_psu_limits_and_description_say_four_minutes);
    RUN_TEST(test_dropped_appears_after_a_ring_of_1200_wraps);
    return UNITY_END();
}
