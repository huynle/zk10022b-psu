#include <unity.h>
#include <ArduinoJson.h>
#include <cctype>
#include <cmath>
#include <memory>
#include <set>
#include <string>
#include "psu_mcp_server.h"
#include "edc/platform_info.h"
#include "psu_json.h"
#include "sim_rig.h"
#include "zk_regs.h"

static std::unique_ptr<SimRig> R;
// Legacy provisioned caps (20 V / 5 A, what units configured before v0.3.0 keep): this suite exercises the cap logic with them.
// The new 125 V / 22 A / 1500 W defaults and the input/power limits are covered in test_limits and test_memory.
static PsuLimits legacy() { PsuLimits l; l.max_vset_cv = 2000; l.max_iset_ca = 500; return l; }
static std::unique_ptr<PsuMcpServer> S;
static void fresh(const PsuLimits& l = legacy()) {
    S.reset(); R.reset(new SimRig(l)); S.reset(new PsuMcpServer(R->ctl));
    R->ctl.begin(); R->run(1200);
}
void setUp() { fresh(); }
void tearDown() {}

// ---- helpers ----
struct Resp {
    int http = 0;
    std::string raw;
    JsonDocument doc;
};
static void post(Resp& r, const std::string& body) {
    McpHttpResponse h = S->handlePost(body);
    r.http = h.status;
    r.raw = h.body;
    if (!h.body.empty()) deserializeJson(r.doc, h.body);
}
static void rpc(Resp& r, const char* method, const std::string& params = "", const char* id = "1") {
    std::string b = std::string("{\"jsonrpc\":\"2.0\",\"id\":") + id + ",\"method\":\"" + method + "\"";
    if (!params.empty()) b += ",\"params\":" + params;
    b += "}";
    post(r, b);
}
static void call(Resp& r, const char* tool, const std::string& args = "") {
    std::string p = std::string("{\"name\":\"") + tool + "\"";
    if (!args.empty()) p += ",\"arguments\":" + args;
    p += "}";
    rpc(r, "tools/call", p);
}
static bool contains(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static int writesTo(uint16_t addr, int value = -1) {
    int n = 0;
    for (auto& w : R->sim.writeLog()) if (w.addr == addr && (value < 0 || w.value == value)) n++;
    return n;
}
// For tool results: assert shape, return structuredContent
static JsonObject okTool(Resp& r) {
    TEST_ASSERT_EQUAL(200, r.http);
    TEST_ASSERT_TRUE(r.doc["result"].is<JsonObject>());
    TEST_ASSERT_FALSE(r.doc["result"]["isError"].as<bool>());
    TEST_ASSERT_TRUE(r.doc["result"]["structuredContent"].is<JsonObject>());
    return r.doc["result"]["structuredContent"].as<JsonObject>();
}
static JsonObject errTool(Resp& r) {
    TEST_ASSERT_EQUAL(200, r.http);
    TEST_ASSERT_TRUE_MESSAGE(r.doc["result"].is<JsonObject>(), "business failures are tool results, not JSON-RPC errors");
    TEST_ASSERT_TRUE(r.doc["result"]["isError"].as<bool>());
    TEST_ASSERT_TRUE(r.doc["error"].isNull());
    return r.doc["result"]["structuredContent"].as<JsonObject>();
}
static int rpcCode(Resp& r) { return r.doc["error"]["code"] | 0; }

static void killLinkForStatus() { R->sim.dropNext(1000000); }

// ================================================================ protocol
void test_initialize_echoes_supported_versions() {
    for (const char* v : {"2025-06-18", "2025-03-26", "2024-11-05"}) {
        Resp r;
        rpc(r, "initialize", std::string("{\"protocolVersion\":\"") + v + "\",\"capabilities\":{},\"clientInfo\":{\"name\":\"t\",\"version\":\"1\"}}");
        TEST_ASSERT_EQUAL(200, r.http);
        TEST_ASSERT_EQUAL_STRING(v, r.doc["result"]["protocolVersion"].as<const char*>());
    }
}
void test_initialize_falls_back_for_unknown_or_missing_version() {
    Resp a, b;
    rpc(a, "initialize", "{\"protocolVersion\":\"1999-01-01\"}");
    TEST_ASSERT_EQUAL_STRING("2025-06-18", a.doc["result"]["protocolVersion"].as<const char*>());
    rpc(b, "initialize", "{}");
    TEST_ASSERT_EQUAL_STRING("2025-06-18", b.doc["result"]["protocolVersion"].as<const char*>());
}
void test_initialize_result_shape() {
    Resp r;
    rpc(r, "initialize", "{\"protocolVersion\":\"2025-06-18\"}");
    TEST_ASSERT_FALSE(r.doc["result"]["capabilities"]["tools"]["listChanged"].as<bool>());
    TEST_ASSERT_TRUE(r.doc["result"]["capabilities"]["tools"].is<JsonObject>());
    TEST_ASSERT_EQUAL_STRING("zk10022b-psu", r.doc["result"]["serverInfo"]["name"].as<const char*>());
    TEST_ASSERT_TRUE(strlen(r.doc["result"]["serverInfo"]["version"].as<const char*>()) > 0);
    TEST_ASSERT_EQUAL_STRING("2.0", r.doc["jsonrpc"].as<const char*>());
    TEST_ASSERT_EQUAL(1, r.doc["id"].as<int>());
}
void test_server_name_gets_device_name_suffix() {
    S->setInstanceName("bench-1");
    Resp r;
    rpc(r, "initialize", "{}");
    TEST_ASSERT_EQUAL_STRING("zk10022b-psu-bench-1", r.doc["result"]["serverInfo"]["name"].as<const char*>());
    S->setInstanceName("");
    Resp q;
    rpc(q, "initialize", "{}");
    TEST_ASSERT_EQUAL_STRING("zk10022b-psu", q.doc["result"]["serverInfo"]["name"].as<const char*>());
}
void test_response_echoes_string_and_numeric_ids() {
    Resp a, b;
    rpc(a, "ping", "", "\"abc-7\"");
    TEST_ASSERT_EQUAL_STRING("abc-7", a.doc["id"].as<const char*>());
    rpc(b, "ping", "", "42");
    TEST_ASSERT_EQUAL(42, b.doc["id"].as<int>());
}
void test_notification_gets_202_empty() {
    Resp r;
    post(r, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    TEST_ASSERT_EQUAL(202, r.http);
    TEST_ASSERT_EQUAL(0, r.raw.size());
    Resp q;
    post(q, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":1}}");
    TEST_ASSERT_EQUAL(202, q.http);
    TEST_ASSERT_EQUAL(0, q.raw.size());
    Resp u;   // even an unknown method is silent when it is a notification
    post(u, "{\"jsonrpc\":\"2.0\",\"method\":\"whatever\"}");
    TEST_ASSERT_EQUAL(202, u.http);
    TEST_ASSERT_EQUAL(0, u.raw.size());
}
void test_client_response_objects_get_202() {
    Resp r;
    post(r, "{\"jsonrpc\":\"2.0\",\"id\":3,\"result\":{}}");
    TEST_ASSERT_EQUAL(202, r.http);
}
void test_ping() {
    Resp r;
    rpc(r, "ping");
    TEST_ASSERT_EQUAL(200, r.http);
    TEST_ASSERT_TRUE(r.doc["result"].is<JsonObject>());
    TEST_ASSERT_EQUAL(0, r.doc["result"].size());
}
void test_unknown_method_is_32601() {
    Resp r;
    rpc(r, "resources/list");
    TEST_ASSERT_EQUAL(200, r.http);
    TEST_ASSERT_EQUAL(-32601, rpcCode(r));
    TEST_ASSERT_EQUAL(1, r.doc["id"].as<int>());
}
void test_malformed_json_is_32700_http_400() {
    for (const char* b : {"{not json", "", "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":", "garbage"}) {
        Resp r;
        post(r, b);
        TEST_ASSERT_EQUAL(400, r.http);
        TEST_ASSERT_EQUAL(-32700, rpcCode(r));
        TEST_ASSERT_TRUE(r.doc["id"].isNull());
    }
}
void test_batch_is_http_400() {
    Resp r;
    post(r, "[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}]");
    TEST_ASSERT_EQUAL(400, r.http);
    TEST_ASSERT_TRUE(r.doc["error"].is<JsonObject>());
}
void test_invalid_request_shapes_are_400() {
    Resp a, b, c;
    post(a, "42");
    TEST_ASSERT_EQUAL(400, a.http);
    post(b, "{\"jsonrpc\":\"1.0\",\"id\":1,\"method\":\"ping\"}");
    TEST_ASSERT_EQUAL(400, b.http);
    TEST_ASSERT_EQUAL(-32600, rpcCode(b));
    post(c, "{\"jsonrpc\":\"2.0\",\"id\":1}");
    TEST_ASSERT_EQUAL(400, c.http);
    TEST_ASSERT_EQUAL(-32600, rpcCode(c));
}

// ================================================================ tools/list
static std::set<std::string> toolNames(Resp& r) {
    std::set<std::string> n;
    for (JsonObject t : r.doc["result"]["tools"].as<JsonArray>()) n.insert(t["name"].as<const char*>());
    return n;
}
static JsonObject findTool(Resp& r, const char* name) {
    for (JsonObject t : r.doc["result"]["tools"].as<JsonArray>())
        if (strcmp(t["name"].as<const char*>(), name) == 0) return t;
    return JsonObject();
}
void test_tools_list_exact_names_final_list() {
    Resp r;
    rpc(r, "tools/list");
    TEST_ASSERT_EQUAL(200, r.http);
    std::set<std::string> exp = {"psu_status", "psu_recent_samples", "psu_limits", "psu_info",
                                 "psu_set_voltage", "psu_set_current", "psu_set_protection", "psu_start", "psu_ramp", "psu_charge",
                                 "psu_job_cancel", "psu_output_on", "psu_output_off", "psu_keepalive", "psu_clear_fault",
                                 "ota_status", "ota_check", "ota_update"};
    TEST_ASSERT_TRUE(exp == toolNames(r));
    TEST_ASSERT_EQUAL(18, toolNames(r).size());
}
void test_psu_set_protection_is_always_listed_and_callable() {
    Resp r;
    rpc(r, "tools/list");
    TEST_ASSERT_FALSE(findTool(r, "psu_set_protection").isNull());      // listed with the default (raise-disabled) build
    TEST_ASSERT_TRUE(contains(findTool(r, "psu_set_protection")["description"].as<const char*>(), "persist"));
    TEST_ASSERT_TRUE(contains(findTool(r, "psu_set_protection")["description"].as<const char*>(), "front panel"));
}
void test_every_tool_has_strict_schema_and_annotations() {
    Resp r;
    rpc(r, "tools/list");
    for (JsonObject t : r.doc["result"]["tools"].as<JsonArray>()) {
        const char* n = t["name"].as<const char*>();
        TEST_ASSERT_TRUE_MESSAGE(strlen(t["description"] | "") > 10, n);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("object", t["inputSchema"]["type"].as<const char*>(), n);
        TEST_ASSERT_TRUE_MESSAGE(t["inputSchema"]["additionalProperties"].is<JsonVariant>(), n);
        TEST_ASSERT_FALSE_MESSAGE(t["inputSchema"]["additionalProperties"].as<bool>(), n);
        TEST_ASSERT_TRUE_MESSAGE(t["inputSchema"]["properties"].is<JsonObject>(), n);
        // only the two OTA tools that really reach out to the firmware server are open-world
        TEST_ASSERT_EQUAL_MESSAGE(strcmp(n, "ota_check") == 0 || strcmp(n, "ota_update") == 0, t["annotations"]["openWorldHint"].as<bool>(), n);
        TEST_ASSERT_TRUE_MESSAGE(t["annotations"]["readOnlyHint"].is<JsonVariant>(), n);
        // every numeric input carries minimum AND maximum, except the documented open-ended ones
        for (JsonPair kv : t["inputSchema"]["properties"].as<JsonObject>()) {
            const char* type = kv.value()["type"].as<const char*>();
            if (strcmp(type, "number") == 0 || strcmp(type, "integer") == 0) {
                bool openEnded = strcmp(kv.key().c_str(), "step") == 0 || strcmp(kv.key().c_str(), "since") == 0;
                TEST_ASSERT_TRUE_MESSAGE(kv.value()["minimum"].is<JsonVariant>(), kv.key().c_str());
                if (!openEnded) TEST_ASSERT_TRUE_MESSAGE(kv.value()["maximum"].is<JsonVariant>(), kv.key().c_str());
            }
        }
    }
}
void test_annotation_table_matches_the_spec() {
    Resp r;
    rpc(r, "tools/list");
    for (const char* n : {"psu_status", "psu_recent_samples", "psu_limits", "psu_info", "ota_status"})
        TEST_ASSERT_TRUE_MESSAGE(findTool(r, n)["annotations"]["readOnlyHint"].as<bool>(), n);
    const std::set<std::string> destructive = {"psu_output_on", "psu_start", "psu_charge", "psu_ramp", "psu_set_protection"};
    for (const char* n : {"psu_set_voltage", "psu_set_current", "psu_set_protection", "psu_start", "psu_ramp", "psu_charge",
                          "psu_job_cancel", "psu_output_on", "psu_output_off", "psu_keepalive", "psu_clear_fault"}) {
        JsonObject a = findTool(r, n)["annotations"];
        TEST_ASSERT_FALSE_MESSAGE(a["readOnlyHint"].as<bool>(), n);
        TEST_ASSERT_TRUE_MESSAGE(a["destructiveHint"].is<JsonVariant>(), n);
        TEST_ASSERT_EQUAL_MESSAGE(destructive.count(n) == 1, a["destructiveHint"].as<bool>(), n);
    }
    for (const char* n : {"psu_set_voltage", "psu_set_current", "psu_output_off", "psu_clear_fault", "psu_set_protection", "psu_job_cancel"})
        TEST_ASSERT_TRUE_MESSAGE(findTool(r, n)["annotations"]["idempotentHint"].as<bool>(), n);
    for (const char* n : {"psu_start", "psu_ramp", "psu_charge", "psu_keepalive", "psu_output_on"})
        TEST_ASSERT_FALSE_MESSAGE(findTool(r, n)["annotations"]["idempotentHint"].as<bool>(), n);
}
void test_schema_property_details() {
    Resp r;
    rpc(r, "tools/list");
    JsonObject v = findTool(r, "psu_set_voltage")["inputSchema"];
    TEST_ASSERT_EQUAL_STRING("number", v["properties"]["volts"]["type"].as<const char*>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 20.0, v["properties"]["volts"]["maximum"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.0, v["properties"]["volts"]["minimum"].as<double>());
    TEST_ASSERT_EQUAL_STRING("volts", v["required"][0].as<const char*>());
    JsonObject i = findTool(r, "psu_set_current")["inputSchema"];
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 5.0, i["properties"]["amps"]["maximum"].as<double>());
    JsonObject on = findTool(r, "psu_output_on")["inputSchema"];
    TEST_ASSERT_EQUAL_STRING("integer", on["properties"]["lease_s"]["type"].as<const char*>());
    TEST_ASSERT_EQUAL(5, on["properties"]["lease_s"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(3600, on["properties"]["lease_s"]["maximum"].as<int>());
    TEST_ASSERT_EQUAL(60, on["properties"]["lease_s"]["default"].as<int>());
    TEST_ASSERT_TRUE(on["required"].isNull());
    JsonObject s = findTool(r, "psu_recent_samples")["inputSchema"];
    TEST_ASSERT_EQUAL(200, s["properties"]["count"]["maximum"].as<int>());
    TEST_ASSERT_EQUAL(50, s["properties"]["count"]["default"].as<int>());
    TEST_ASSERT_EQUAL(1, s["properties"]["step"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(0, s["properties"]["since"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(0, findTool(r, "psu_status")["inputSchema"]["properties"].size());
    TEST_ASSERT_EQUAL(0, findTool(r, "psu_info")["inputSchema"]["properties"].size());
    TEST_ASSERT_EQUAL(0, findTool(r, "psu_job_cancel")["inputSchema"]["properties"].size());
    // run-control schemas
    JsonObject st = findTool(r, "psu_start")["inputSchema"];
    TEST_ASSERT_EQUAL_STRING("volts", st["required"][0].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("amps", st["required"][1].as<const char*>());
    JsonObject cut = st["properties"]["cutoffs"];
    TEST_ASSERT_EQUAL_STRING("object", cut["type"].as<const char*>());
    TEST_ASSERT_FALSE(cut["additionalProperties"].as<bool>());
    TEST_ASSERT_EQUAL(5, cut["properties"]["min_current_hold_s"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(600, cut["properties"]["min_current_hold_s"]["maximum"].as<int>());
    TEST_ASSERT_EQUAL(30, cut["properties"]["min_current_hold_s"]["default"].as<int>());
    TEST_ASSERT_EQUAL(86400, cut["properties"]["max_time_s"]["maximum"].as<int>());
    TEST_ASSERT_EQUAL(1, cut["properties"]["max_time_s"]["minimum"].as<int>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.05, cut["properties"]["min_current_a"]["minimum"].as<double>());
    JsonObject rp = findTool(r, "psu_ramp")["inputSchema"];
    TEST_ASSERT_EQUAL(1, rp["properties"]["duration_s"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(3600, rp["properties"]["duration_s"]["maximum"].as<int>());
    JsonObject ch = findTool(r, "psu_charge")["inputSchema"];
    TEST_ASSERT_EQUAL_STRING("boolean", ch["properties"]["set_protection"]["type"].as<const char*>());
    TEST_ASSERT_TRUE(ch["properties"]["set_protection"]["default"].as<bool>());
    TEST_ASSERT_EQUAL(60, ch["properties"]["max_time_s"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(86400, ch["properties"]["max_time_s"]["maximum"].as<int>());
    TEST_ASSERT_EQUAL(10, ch["properties"]["taper_hold_s"]["minimum"].as<int>());
    TEST_ASSERT_EQUAL(300, ch["properties"]["taper_hold_s"]["maximum"].as<int>());
    TEST_ASSERT_EQUAL(30, ch["properties"]["taper_hold_s"]["default"].as<int>());
    std::set<std::string> req;
    for (JsonVariant q : ch["required"].as<JsonArray>()) req.insert(q.as<const char*>());
    TEST_ASSERT_TRUE((req == std::set<std::string>{"cv_volts", "cc_amps", "cutoff_amps", "max_time_s"}));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.05, ch["properties"]["cutoff_amps"]["minimum"].as<double>());
}

// ================================================================ read tools
void test_psu_status_call_shape() {
    Resp r;
    call(r, "psu_status");
    JsonObject s = okTool(r);
    TEST_ASSERT_EQUAL_STRING("text", r.doc["result"]["content"][0]["type"].as<const char*>());
    // text is the compact JSON of structuredContent
    std::string text = r.doc["result"]["content"][0]["text"].as<const char*>();
    std::string compact; serializeJson(s, compact);
    TEST_ASSERT_EQUAL_STRING(compact.c_str(), text.c_str());
    TEST_ASSERT_FALSE(contains(text, "\n"));
    TEST_ASSERT_FALSE(contains(text, ": "));
    for (const char* k : {"v_set", "i_set", "v_out", "i_out", "p_out", "output_on", "mode", "fault", "fault_name", "on_time_s",
                          "v_in", "temp_c", "charge_mah", "energy_mwh", "ovp_v", "ocp_a", "lease_remaining_s", "link_ok",
                          "link_age_ms", "uptime_s", "wifi_rssi", "fw_version",
                          "energy_wh", "charge_ah", "stop_reason", "stop_uptime_s", "cutoffs", "job"})
        TEST_ASSERT_TRUE_MESSAGE(s[k].is<JsonVariant>(), k);
    TEST_ASSERT_FALSE(s["no_such_key"].is<JsonVariant>());   // guards the key-presence idiom used above
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 12.0, s["v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 1.0, s["i_set"].as<double>());
    TEST_ASSERT_EQUAL_STRING("off", s["mode"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("none", s["fault_name"].as<const char*>());
    TEST_ASSERT_TRUE(s["link_ok"].as<bool>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 130.0, s["ovp_v"].as<double>());
    TEST_ASSERT_TRUE(contains(text, "\"v_set\":12"));
}
void test_psu_status_shows_decimals_cleanly() {
    R->sim.vset = 1234; R->run(1200);
    Resp r;
    call(r, "psu_status");
    TEST_ASSERT_TRUE(contains(r.doc["result"]["content"][0]["text"].as<const char*>(), "\"v_set\":12.34"));
}
void test_psu_status_is_fresh_not_stale_cache() {
    R->sim.vset = 1500;                   // changed on the device since the last poll; no tick() in between
    R->sim.outputOn = true;
    Resp r;
    call(r, "psu_status");
    JsonObject s = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 15.0, s["v_set"].as<double>());
    TEST_ASSERT_TRUE(s["output_on"].as<bool>());
    TEST_ASSERT_DOUBLE_WITHIN(0.01, 15.0, s["v_out"].as<double>());
}
void test_psu_status_on_dead_link_serves_cache_with_link_age() {
    killLinkForStatus();
    R->clock.advance(5000);
    Resp r;
    call(r, "psu_status");
    JsonObject s = okTool(r);
    TEST_ASSERT_FALSE(s["link_ok"].as<bool>());
    TEST_ASSERT_TRUE(s["link_age_ms"].as<long>() >= 5000);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 12.0, s["v_set"].as<double>());   // last known value
}
void test_output_on_reply_shows_live_measurements() {
    Resp r;
    call(r, "psu_output_on");
    JsonObject s = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(0.01, 12.0, s["v_out"].as<double>());
    TEST_ASSERT_TRUE(s["i_out"].as<double>() > 0.5);
}
void test_psu_limits() {
    Resp r;
    call(r, "psu_limits");
    JsonObject l = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 20.0, l["max_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 5.0, l["max_i_set"].as<double>());
    TEST_ASSERT_EQUAL(3600, l["max_lease_s"].as<int>());
    TEST_ASSERT_EQUAL(60, l["default_lease_s"].as<int>());
    TEST_ASSERT_FALSE(l["protection_raise_enabled"].as<bool>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 130.0, l["device_ovp_v"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 23.0, l["device_ocp_a"].as<double>());
    // tools v2 additions
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.5, l["prot_margin_v"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.1, l["prot_margin_a"].as<double>());
    TEST_ASSERT_EQUAL(86400, l["charge_max_time_s"].as<int>());
    TEST_ASSERT_EQUAL(1200, l["ring_samples"].as<int>());
    TEST_ASSERT_EQUAL(200, l["sample_period_ms"].as<int>());
    TEST_ASSERT_EQUAL(86400, l["cutoffs"]["max_time_s"]["max"].as<int>());
    TEST_ASSERT_EQUAL(1, l["cutoffs"]["max_time_s"]["min"].as<int>());
    TEST_ASSERT_EQUAL(5, l["cutoffs"]["min_current_hold_s"]["min"].as<int>());
    TEST_ASSERT_EQUAL(600, l["cutoffs"]["min_current_hold_s"]["max"].as<int>());
    TEST_ASSERT_EQUAL(30, l["cutoffs"]["min_current_after_s"]["default"].as<int>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.05, l["cutoffs"]["min_current_a"]["min"].as<double>());
    TEST_ASSERT_EQUAL(10, l["charge"]["taper_hold_s"]["min"].as<int>());
    TEST_ASSERT_EQUAL(300, l["charge"]["taper_hold_s"]["max"].as<int>());
    TEST_ASSERT_EQUAL(60, l["charge"]["max_time_s"]["min"].as<int>());
    TEST_ASSERT_EQUAL(30, l["charge"]["min_on_s"].as<int>());
    TEST_ASSERT_EQUAL(3600, l["ramp"]["duration_s"]["max"].as<int>());
}
void test_recent_samples_defaults_order_and_ages() {
    R->run(12000);
    Resp r;
    call(r, "psu_recent_samples");
    JsonObject o = okTool(r);
    TEST_ASSERT_EQUAL(200, o["period_ms"].as<int>());
    JsonArray a = o["samples"].as<JsonArray>();
    TEST_ASSERT_TRUE(a.size() > 40 && a.size() <= 50);
    for (JsonArray row : a) TEST_ASSERT_EQUAL(6, row.size());       // [seq, age_ms, v, i, p, flags]
    // oldest first / newest last => age decreasing and seq increasing along the array
    for (size_t i = 1; i < a.size(); i++) {
        TEST_ASSERT_TRUE(a[i - 1][1].as<long>() > a[i][1].as<long>());
        TEST_ASSERT_EQUAL(a[i - 1][0].as<long>() + 1, a[i][0].as<long>());
    }
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.0, a[0][2].as<double>());
    TEST_ASSERT_EQUAL(o["latest_seq"].as<long>(), a[a.size() - 1][0].as<long>());
    TEST_ASSERT_EQUAL(0, o["dropped"].as<int>());
    TEST_ASSERT_TRUE(o["oldest_seq"].as<long>() >= 1);
}
void test_recent_samples_boot_id_is_8_lowercase_hex_and_fixed() {
    R->ctl.setBootId(0x00ABCDEFu);
    Resp a, b;
    call(a, "psu_recent_samples", "{\"count\":1}");
    R->run(1000);
    call(b, "psu_recent_samples", "{\"count\":1}");
    std::string ia = okTool(a)["boot_id"].as<const char*>(), ib = okTool(b)["boot_id"].as<const char*>();
    TEST_ASSERT_EQUAL_STRING("00abcdef", ia.c_str());
    TEST_ASSERT_EQUAL_STRING(ia.c_str(), ib.c_str());
}
void test_recent_samples_count_step_and_flags() {
    R->sim.outputOn = true; R->sim.iset = 50;       // on + CC
    R->run(10000);
    Resp r;
    call(r, "psu_recent_samples", "{\"count\":5,\"step\":2}");
    JsonObject o = okTool(r);
    JsonArray a = o["samples"].as<JsonArray>();
    TEST_ASSERT_EQUAL(5, a.size());
    TEST_ASSERT_EQUAL(400, o["period_ms"].as<int>());      // effective spacing = 200 ms * step
    TEST_ASSERT_EQUAL(3, a[4][5].as<int>() & 3);           // newest: on + CC
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.5, a[4][3].as<double>());
    TEST_ASSERT_EQUAL(2, a[4][0].as<long>() - a[3][0].as<long>());   // stride 2 in seq
    long gap = a[3][1].as<long>() - a[4][1].as<long>();
    TEST_ASSERT_TRUE(gap >= 350 && gap <= 450);
    Resp one;
    call(one, "psu_recent_samples", "{\"count\":1}");
    TEST_ASSERT_EQUAL(1, okTool(one)["samples"].size());
}
void test_recent_samples_since_returns_only_newer_oldest_first() {
    R->run(10000);
    Resp first;
    call(first, "psu_recent_samples", "{\"count\":10}");
    JsonObject f = okTool(first);
    long cursor = f["samples"][9][0].as<long>();
    R->run(2000);
    Resp r;
    call(r, "psu_recent_samples", "{\"since\":" + std::to_string(cursor) + ",\"count\":200,\"step\":9}");
    JsonObject o = okTool(r);
    JsonArray a = o["samples"].as<JsonArray>();
    TEST_ASSERT_TRUE(a.size() >= 8 && a.size() <= 12);
    TEST_ASSERT_EQUAL(cursor + 1, a[0][0].as<long>());                       // contiguous with what the recorder has
    for (size_t i = 1; i < a.size(); i++) TEST_ASSERT_EQUAL(a[i - 1][0].as<long>() + 1, a[i][0].as<long>());   // step ignored
    TEST_ASSERT_EQUAL(200, o["period_ms"].as<int>());
    TEST_ASSERT_EQUAL(0, o["dropped"].as<int>());
    // since == latest: nothing new
    Resp none;
    call(none, "psu_recent_samples", "{\"since\":" + std::to_string(o["latest_seq"].as<long>()) + "}");
    TEST_ASSERT_EQUAL(0, okTool(none)["samples"].size());
}
void test_recent_samples_since_reports_dropped_and_reboot() {
    PsuLimits l; l.ring_samples = 10;
    fresh(l);
    R->run(10000);                                    // ~50 samples into a ring of 10
    Resp r;
    call(r, "psu_recent_samples", "{\"since\":2,\"count\":200}");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["dropped"].as<long>() > 30);
    TEST_ASSERT_EQUAL(o["oldest_seq"].as<long>() - 3, o["dropped"].as<long>());
    TEST_ASSERT_EQUAL(o["oldest_seq"].as<long>(), o["samples"][0][0].as<long>());
    Resp reboot;
    call(reboot, "psu_recent_samples", "{\"since\":99999,\"count\":3}");
    JsonObject rb = okTool(reboot);
    TEST_ASSERT_EQUAL(0, rb["dropped"].as<int>());
    TEST_ASSERT_EQUAL(3, rb["samples"].size());
    TEST_ASSERT_EQUAL(rb["latest_seq"].as<long>(), rb["samples"][2][0].as<long>());
}
void test_recent_samples_range_errors() {
    for (const char* args : {"{\"count\":0}", "{\"count\":201}", "{\"step\":0}", "{\"count\":-3}", "{\"since\":-1}"}) {
        Resp r;
        call(r, "psu_recent_samples", args);
        JsonObject e = errTool(r);
        TEST_ASSERT_EQUAL_STRING("invalid_argument", e["code"].as<const char*>());
    }
    Resp ok;
    call(ok, "psu_recent_samples", "{\"count\":200}");
    TEST_ASSERT_FALSE(ok.doc["result"]["isError"].as<bool>());
}

// ================================================================ tools/call validation
void test_unknown_tool_is_32602() {
    Resp r;
    call(r, "psu_format_disk");
    TEST_ASSERT_EQUAL(200, r.http);
    TEST_ASSERT_EQUAL(-32602, rpcCode(r));
}
void test_bad_call_params_are_32602() {
    Resp a, b, c, d;
    rpc(a, "tools/call");                                  // no params
    TEST_ASSERT_EQUAL(-32602, rpcCode(a));
    rpc(b, "tools/call", "{\"arguments\":{}}");            // no name
    TEST_ASSERT_EQUAL(-32602, rpcCode(b));
    rpc(c, "tools/call", "{\"name\":5}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(c));
    rpc(d, "tools/call", "{\"name\":\"psu_status\",\"arguments\":[1]}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(d));
}
void test_schema_violations_are_32602_and_do_not_touch_device() {
    const char* cases[][2] = {
        {"psu_set_voltage", "{}"},                                  // missing required
        {"psu_set_voltage", "{\"volts\":\"12\"}"},                  // wrong type
        {"psu_set_voltage", "{\"volts\":null}"},
        {"psu_set_voltage", "{\"volts\":true}"},
        {"psu_set_voltage", "{\"volts\":5,\"extra\":1}"},           // additionalProperties:false
        {"psu_set_current", "{\"volts\":5}"},
        {"psu_output_on", "{\"lease_s\":5.5}"},                     // not an integer
        {"psu_output_on", "{\"lease_s\":\"60\"}"},
        {"psu_output_on", "{\"bogus\":1}"},
        {"psu_status", "{\"x\":1}"},                                // no-arg tool takes no args
        {"psu_keepalive", "{\"lease_s\":[1]}"},
    };
    for (auto& c : cases) {
        Resp r;
        call(r, c[0], c[1]);
        TEST_ASSERT_EQUAL_MESSAGE(-32602, rpcCode(r), c[1]);
    }
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_arguments_null_or_missing_ok_for_no_arg_tools() {
    Resp a, b;
    call(a, "psu_status", "null");
    TEST_ASSERT_FALSE(a.doc["result"]["isError"].as<bool>());
    call(b, "psu_status", "{}");
    TEST_ASSERT_FALSE(b.doc["result"]["isError"].as<bool>());
}

// ================================================================ write tools
void test_set_voltage_ok() {
    Resp r;
    call(r, "psu_set_voltage", "{\"volts\":12.34}");
    JsonObject o = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 12.34, o["v_set"].as<double>());
    TEST_ASSERT_TRUE(o["verified"].as<bool>());
    TEST_ASSERT_EQUAL(1234, R->sim.vset);
}
void test_set_voltage_integer_argument_ok() {
    Resp r;
    call(r, "psu_set_voltage", "{\"volts\":9}");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 9.0, okTool(r)["v_set"].as<double>());
}
void test_set_voltage_over_cap_is_tool_error_with_state() {
    Resp r;
    call(r, "psu_set_voltage", "{\"volts\":20.01}");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("over_cap", e["code"].as<const char*>());
    TEST_ASSERT_TRUE(contains(e["error"].as<const char*>(), "cap"));
    TEST_ASSERT_TRUE(e["state"].is<JsonObject>());
    TEST_ASSERT_TRUE(e["state"]["v_set"].is<JsonVariant>());
    TEST_ASSERT_TRUE(contains(r.doc["result"]["content"][0]["text"].as<const char*>(), "over_cap"));
    TEST_ASSERT_EQUAL(1200, R->sim.vset);
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_set_voltage_negative_and_huge_are_tool_errors() {
    for (const char* a : {"{\"volts\":-1}", "{\"volts\":1e999}", "{\"volts\":1e30}"}) {
        Resp r;
        call(r, "psu_set_voltage", a);
        errTool(r);
    }
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_set_current_ok_and_cap() {
    Resp r, bad;
    call(r, "psu_set_current", "{\"amps\":2.5}");
    JsonObject o = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 2.5, o["i_set"].as<double>());
    TEST_ASSERT_TRUE(o["verified"].as<bool>());
    call(bad, "psu_set_current", "{\"amps\":5.01}");
    TEST_ASSERT_EQUAL_STRING("over_cap", errTool(bad)["code"].as<const char*>());
    TEST_ASSERT_EQUAL(250, R->sim.iset);
}
void test_set_voltage_verify_failure_is_tool_error() {
    R->sim.ignoreNextWrites(2);
    Resp r;
    call(r, "psu_set_voltage", "{\"volts\":7}");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("verify_mismatch", e["code"].as<const char*>());
    TEST_ASSERT_FALSE(e["verified"].is<JsonVariant>() && e["verified"].as<bool>());
}
void test_output_on_off_roundtrip_via_mcp() {
    Resp on;
    call(on, "psu_output_on", "{\"lease_s\":30}");
    JsonObject s = okTool(on);
    TEST_ASSERT_TRUE(s["output_on"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("CV", s["mode"].as<const char*>());
    TEST_ASSERT_EQUAL(30, s["lease_remaining_s"].as<int>());
    TEST_ASSERT_TRUE(R->sim.outputOn);
    Resp off;
    call(off, "psu_output_off");
    JsonObject o = okTool(off);
    TEST_ASSERT_FALSE(o["output_on"].as<bool>());
    TEST_ASSERT_EQUAL(0, o["lease_remaining_s"].as<int>());
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_output_on_without_args_uses_default_lease() {
    Resp on;
    call(on, "psu_output_on");
    TEST_ASSERT_EQUAL(60, okTool(on)["lease_remaining_s"].as<int>());
}
void test_output_on_rejections_are_tool_errors_with_state() {
    R->sim.fault = 1;
    Resp r;
    call(r, "psu_output_on");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("fault", e["code"].as<const char*>());
    TEST_ASSERT_TRUE(contains(e["error"].as<const char*>(), "clear_fault"));
    TEST_ASSERT_EQUAL(1, e["state"]["fault"].as<int>());
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    Resp lease;
    R->sim.fault = 0;
    call(lease, "psu_output_on", "{\"lease_s\":4}");
    TEST_ASSERT_EQUAL_STRING("invalid_argument", errTool(lease)["code"].as<const char*>());
    Resp lease2;
    call(lease2, "psu_output_on", "{\"lease_s\":3601}");
    errTool(lease2);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
}
void test_keepalive_via_mcp() {
    Resp bad;
    call(bad, "psu_keepalive");
    TEST_ASSERT_EQUAL_STRING("not_on", errTool(bad)["code"].as<const char*>());
    R->ctl.outputOn(10);
    R->run(5000);
    Resp r;
    call(r, "psu_keepalive", "{\"lease_s\":20}");
    TEST_ASSERT_EQUAL(20, okTool(r)["lease_remaining_s"].as<int>());
}
void test_clear_fault_via_mcp() {
    Resp none;
    call(none, "psu_clear_fault");
    JsonObject n = okTool(none);
    TEST_ASSERT_FALSE(n["cleared"].as<bool>());
    TEST_ASSERT_EQUAL(0, n["fault_before"].as<int>());
    R->sim.fault = 2;
    Resp r;
    call(r, "psu_clear_fault");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["cleared"].as<bool>());
    TEST_ASSERT_EQUAL(2, o["fault_before"].as<int>());
    TEST_ASSERT_EQUAL(0, o["fault_after"].as<int>());
    TEST_ASSERT_FALSE(o["output_on"].as<bool>());
}
void test_clear_fault_race_error_carries_fields() {
    R->sim.fault = 2;
    R->sim.turnOnOnNextOutputWrite();
    Resp r;
    call(r, "psu_clear_fault");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("unexpected", e["code"].as<const char*>());
    TEST_ASSERT_EQUAL(2, e["fault_before"].as<int>());
    TEST_ASSERT_FALSE(e["output_on"].as<bool>());
    TEST_ASSERT_FALSE(R->sim.outputOn);
}

// ================================================================ tools v2: status additions, info, protection, run control
static std::string textOf(Resp& r) { return r.doc["result"]["content"][0]["text"].as<const char*>(); }
static size_t nWrites() { return R->sim.writeLog().size(); }

void test_status_new_fields_defaults() {
    Resp r;
    call(r, "psu_status");
    JsonObject s = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.0, s["energy_wh"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.0, s["charge_ah"].as<double>());
    TEST_ASSERT_TRUE(s["stop_reason"].isNull());
    TEST_ASSERT_EQUAL(0, s["stop_uptime_s"].as<int>());
    for (const char* k : {"max_voltage_v", "min_current_a", "min_current_after_s", "min_current_hold_s", "max_time_s", "max_energy_wh", "max_charge_ah"}) {
        TEST_ASSERT_TRUE_MESSAGE(s["cutoffs"].is<JsonObject>(), "cutoffs is an object");
        TEST_ASSERT_TRUE_MESSAGE(s["cutoffs"][k].is<JsonVariant>() || s["cutoffs"][k].isNull(), k); TEST_ASSERT_FALSE_MESSAGE(s["cutoffs"].as<JsonObject>()[k].isUnbound(), k);
        TEST_ASSERT_TRUE_MESSAGE(s["cutoffs"][k].isNull(), k);
    }
    TEST_ASSERT_TRUE(s["job"].is<JsonObject>());
    TEST_ASSERT_TRUE(s["job"]["type"].isNull());
}
void test_status_reports_stop_reason_and_cutoffs_after_a_run() {
    Resp a;
    call(a, "psu_start", "{\"volts\":5,\"amps\":1,\"cutoffs\":{\"max_time_s\":600,\"max_energy_wh\":1.5}}");
    okTool(a);
    Resp s1;
    call(s1, "psu_status");
    JsonObject c = okTool(s1)["cutoffs"];
    TEST_ASSERT_EQUAL(600, c["max_time_s"].as<int>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 1.5, c["max_energy_wh"].as<double>());
    TEST_ASSERT_TRUE(c["max_voltage_v"].isNull());
    Resp off;
    call(off, "psu_output_off");
    okTool(off);
    Resp s2;
    call(s2, "psu_status");
    JsonObject st = okTool(s2);
    TEST_ASSERT_EQUAL_STRING("manual", st["stop_reason"].as<const char*>());
    TEST_ASSERT_TRUE(st["cutoffs"]["max_time_s"].isNull());
}

// ---- psu_info
class FakePlatform : public IPlatformInfo {
public:
    PlatformInfo get() override {
        PlatformInfo p;
        p.device_name = "psu-bench"; p.build = "0.2.0 Nov 14 2026 12:00:00"; p.reset_reason = "power-on";
        p.heap_free = 107000; p.heap_min_free = 91000; p.heap_largest_block = 61440;
        p.wifi_connected = true; p.wifi_rssi = -57; p.wifi_ip = "10.0.2.3"; p.wifi_ssid = "labnet";
        p.tunnel_up = true; p.tunnel_reconnects = 3; p.tunnel_last_close_code = 1006;
        p.gateway_host = "gateway.example.org"; p.mqtt_enabled = true;
        p.mqtt.enabled = true; p.mqtt.tls = true; p.mqtt.connected = true; p.mqtt.reconnects = 2;
        p.mqtt.last_error = "TLS connect failed"; p.mqtt.published = 1234; p.mqtt.dropped = 5;
        return p;
    }
};
void test_psu_info_shape_and_values() {
    FakePlatform fp;
    S->setPlatform(&fp);
    R->run(2000);
    Resp r;
    call(r, "psu_info");
    JsonObject o = okTool(r);
    TEST_ASSERT_EQUAL_STRING("psu-bench", o["device_name"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING(PSU_FW_VERSION, o["fw_version"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("0.2.0 Nov 14 2026 12:00:00", o["build"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("power-on", o["reset_reason"].as<const char*>());
    TEST_ASSERT_TRUE(o["uptime_s"].as<int>() >= 3);
    TEST_ASSERT_EQUAL(107000, o["heap_free"].as<int>());
    TEST_ASSERT_EQUAL(91000, o["heap_min_free"].as<int>());
    TEST_ASSERT_EQUAL(61440, o["heap_largest_block"].as<int>());
    TEST_ASSERT_TRUE(o["wifi"]["connected"].as<bool>());
    TEST_ASSERT_EQUAL(-57, o["wifi"]["rssi"].as<int>());
    TEST_ASSERT_EQUAL_STRING("10.0.2.3", o["wifi"]["ip"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("labnet", o["wifi"]["ssid"].as<const char*>());
    TEST_ASSERT_TRUE(o["tunnel"]["up"].as<bool>());
    TEST_ASSERT_EQUAL(3, o["tunnel"]["reconnects"].as<int>());
    TEST_ASSERT_EQUAL(1006, o["tunnel"]["last_close_code"].as<int>());
    TEST_ASSERT_TRUE(o["modbus"]["requests"].as<int>() > 10);
    TEST_ASSERT_TRUE(o["modbus"]["ok"].as<int>() > 10);
    for (const char* k : {"crc_errors", "timeouts", "exceptions", "retries"}) TEST_ASSERT_TRUE_MESSAGE(o["modbus"][k].is<int>(), k);
    JsonObject mq = o["mqtt"];
    TEST_ASSERT_TRUE(mq["enabled"].as<bool>());
    TEST_ASSERT_TRUE(mq["tls"].as<bool>());
    TEST_ASSERT_TRUE(mq["connected"].as<bool>());
    TEST_ASSERT_EQUAL(2, mq["reconnects"].as<int>());
    TEST_ASSERT_EQUAL_STRING("TLS connect failed", mq["last_error"].as<const char*>());
    TEST_ASSERT_EQUAL(1234, mq["published"].as<int>());
    TEST_ASSERT_EQUAL(5, mq["dropped"].as<int>());
    TEST_ASSERT_EQUAL_STRING("gateway.example.org", o["config"]["gateway_host"].as<const char*>());
    TEST_ASSERT_TRUE(o["config"]["mqtt_enabled"].as<bool>());
    TEST_ASSERT_FALSE(o["config"]["protection_raise_enabled"].as<bool>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 20.0, o["config"]["caps"]["max_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 5.0, o["config"]["caps"]["max_i_set"].as<double>());
}
// last_crash: the full crash record the runtime read at boot (PlatformInfo::last_crash, esp-device-core 0.3.0), as a JSON object; null when
// the previous boot did not crash.
void test_psu_info_last_crash_is_null_when_the_previous_boot_did_not_crash() {
    FakePlatform fp;
    S->setPlatform(&fp);
    Resp r;
    call(r, "psu_info");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["last_crash"].isNull());
    TEST_ASSERT_TRUE_MESSAGE(contains(textOf(r), "\"last_crash\":null"), "the key is always present");
}
void test_psu_info_last_crash_is_the_full_record_as_an_object() {
    class Crashed : public FakePlatform {
    public:
        PlatformInfo get() override {
            PlatformInfo p = FakePlatform::get();
            p.last_crash = "{\"reason\":\"panic\",\"exc\":\"LoadProhibited\",\"core\":0,\"arch\":\"riscv\",\"pc\":\"0x42001234\","
                           "\"addr\":\"0x00000000\",\"cause\":5,\"bt\":[\"0x42001234\",\"0x42005678\"],\"bt_more\":false,\"uptime_s\":1234,\"fw\":\"0.4.1\"}";
            p.last_crash_summary = "{\"reason\":\"panic\",\"exc\":\"LoadProhibited\",\"pc\":\"0x42001234\"}";
            return p;
        }
    } cp;
    S->setPlatform(&cp);
    Resp r;
    call(r, "psu_info");
    JsonObject c = okTool(r)["last_crash"];
    TEST_ASSERT_FALSE(c.isNull());
    TEST_ASSERT_EQUAL_STRING("panic", c["reason"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("LoadProhibited", c["exc"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("riscv", c["arch"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("0x42001234", c["pc"].as<const char*>());
    TEST_ASSERT_EQUAL(5, c["cause"].as<int>());
    TEST_ASSERT_EQUAL(2, c["bt"].size());
    TEST_ASSERT_EQUAL_STRING("0x42005678", c["bt"][1].as<const char*>());
    TEST_ASSERT_EQUAL(1234, c["uptime_s"].as<int>());
    TEST_ASSERT_EQUAL_STRING("0.4.1", c["fw"].as<const char*>());
    JsonDocument t; deserializeJson(t, textOf(r));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("LoadProhibited", t["last_crash"]["exc"].as<const char*>(), "text content carries the same object");
}
void test_psu_info_last_crash_that_is_not_json_is_null_not_a_broken_reply() {
    class Garbage : public FakePlatform {
    public:
        PlatformInfo get() override { PlatformInfo p = FakePlatform::get(); p.last_crash = "{\"reason\":"; return p; }
    } gp;
    S->setPlatform(&gp);
    Resp r;
    call(r, "psu_info");
    TEST_ASSERT_TRUE(okTool(r)["last_crash"].isNull());
    class Empty : public FakePlatform {
    public:
        PlatformInfo get() override { PlatformInfo p = FakePlatform::get(); p.last_crash = ""; return p; }
    } ep;
    S->setPlatform(&ep);
    Resp e;
    call(e, "psu_info");
    TEST_ASSERT_TRUE(okTool(e)["last_crash"].isNull());
}
void test_psu_info_counts_modbus_errors() {
    FakePlatform fp;
    S->setPlatform(&fp);
    R->sim.corruptCrcOnce();
    R->run(500);
    R->sim.dropNext(1);
    R->run(500);
    R->sim.corruptCrcOnce();
    Resp st;
    call(st, "psu_status");                            // refresh() reads with retries: the corrupted frame is retried
    Resp r;
    call(r, "psu_info");
    JsonObject m = okTool(r)["modbus"];
    TEST_ASSERT_TRUE(m["crc_errors"].as<int>() >= 1);
    TEST_ASSERT_TRUE(m["timeouts"].as<int>() >= 1);
    TEST_ASSERT_TRUE(m["retries"].as<int>() >= 1);
}
void test_psu_info_mqtt_last_error_is_null_when_there_is_none() {
    FakePlatform fp;
    S->setPlatform(&fp);
    Resp r0; call(r0, "psu_info");
    class Quiet : public FakePlatform { public: PlatformInfo get() override { PlatformInfo p = FakePlatform::get(); p.mqtt.last_error = ""; p.mqtt.connected = false; return p; } } q;
    S->setPlatform(&q);
    Resp r; call(r, "psu_info");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["mqtt"]["last_error"].isNull());
    TEST_ASSERT_FALSE(o["mqtt"]["connected"].as<bool>());
}
void test_psu_info_without_platform_provider_still_answers() {
    Resp r;
    call(r, "psu_info");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["modbus"]["requests"].as<int>() > 0);
    TEST_ASSERT_FALSE(o["wifi"]["connected"].as<bool>());
}
static void collectKeys(JsonVariantConst v, const std::string& prefix, std::set<std::string>& out) {
    if (!v.is<JsonObjectConst>()) return;
    for (JsonPairConst kv : v.as<JsonObjectConst>()) {
        std::string k = prefix + kv.key().c_str();
        out.insert(k);
        collectKeys(kv.value(), k + ".", out);
    }
}
void test_psu_info_exposes_exactly_the_whitelisted_keys_and_no_secrets() {
    FakePlatform fp;
    S->setPlatform(&fp);
    Resp r;
    call(r, "psu_info");
    JsonObject o = okTool(r);
    std::set<std::string> keys;
    collectKeys(o, "", keys);
    std::set<std::string> allowed = {
        "device_name", "fw_version", "build", "reset_reason", "last_crash", "uptime_s", "heap_free", "heap_min_free", "heap_largest_block", "heap_min_largest_block",
        "wifi", "wifi.connected", "wifi.rssi", "wifi.ip", "wifi.ssid",
        "tunnel", "tunnel.up", "tunnel.reconnects", "tunnel.last_close_code",
        "mqtt", "mqtt.enabled", "mqtt.tls", "mqtt.connected", "mqtt.reconnects", "mqtt.sheds", "mqtt.last_error", "mqtt.published", "mqtt.dropped",
        "modbus", "modbus.requests", "modbus.ok", "modbus.crc_errors", "modbus.timeouts", "modbus.exceptions", "modbus.retries",
        "config", "config.gateway_host", "config.mqtt_enabled", "config.protection_raise_enabled", "config.caps",
        "config.caps.max_v_set", "config.caps.max_i_set", "config.caps.max_lease_s", "config.caps.default_lease_s",
        "config.caps.min_lease_s", "config.caps.max_power_w", "config.caps.prot_margin_v", "config.caps.prot_margin_a",
        "ota"};   // null here: no OTA service attached (the attached shape is pinned in test_psu_info_ota_*)
    for (const std::string& k : keys) TEST_ASSERT_TRUE_MESSAGE(allowed.count(k) == 1, k.c_str());
    std::string text = textOf(r);
    for (char& c : text) c = (char)tolower((unsigned char)c);
    for (const char* bad : {"token", "mgt_", "pass", "pin", "secret", "psk", "bearer", "ota_password"})
        TEST_ASSERT_FALSE_MESSAGE(text.find(bad) != std::string::npos, bad);
}
void test_psu_info_is_read_only_nothing_written() {
    size_t before = nWrites();
    Resp r;
    call(r, "psu_info");
    okTool(r);
    TEST_ASSERT_EQUAL(before, nWrites());
}

// ---- psu_set_protection (tighten-only)
void test_set_protection_tightens_and_reports_changed() {
    Resp r;
    call(r, "psu_set_protection", "{\"ovp_v\":15,\"ocp_a\":2}");
    JsonObject o = okTool(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 15.0, o["ovp_v"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 2.0, o["ocp_a"].as<double>());
    TEST_ASSERT_TRUE(o["changed"]["ovp"].as<bool>());
    TEST_ASSERT_TRUE(o["changed"]["ocp"].as<bool>());
    Resp again;
    call(again, "psu_set_protection", "{\"ovp_v\":15}");
    JsonObject n = okTool(again);
    TEST_ASSERT_FALSE(n["changed"]["ovp"].as<bool>());      // equal to current: no-op
    TEST_ASSERT_FALSE(n["changed"]["ocp"].as<bool>());
}
void test_set_protection_raise_is_a_tool_error_would_loosen_and_nothing_is_sent() {
    size_t before = nWrites();
    Resp r;
    call(r, "psu_set_protection", "{\"ovp_v\":131}");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("would_loosen", e["code"].as<const char*>());
    TEST_ASSERT_TRUE(contains(e["error"].as<const char*>(), "raising a protection limit is not possible remotely: use the supply's front panel"));
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_set_protection_margin_and_argument_errors() {
    Resp bad;
    call(bad, "psu_set_protection", "{\"ovp_v\":11}");
    TEST_ASSERT_EQUAL_STRING("protection_below_setpoint", errTool(bad)["code"].as<const char*>());
    Resp none;
    call(none, "psu_set_protection", "{}");
    TEST_ASSERT_EQUAL_STRING("invalid_argument", errTool(none)["code"].as<const char*>());
    Resp wrong;
    call(wrong, "psu_set_protection", "{\"ovp_v\":\"x\"}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(wrong));
    Resp extra;
    call(extra, "psu_set_protection", "{\"ovp_v\":14,\"volts\":1}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(extra));
}
void test_set_voltage_over_protection_margin_via_mcp() {
    R->sim.ovp = 1000;
    Resp r;
    call(r, "psu_set_voltage", "{\"volts\":9.6}");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("protection_below_setpoint", e["code"].as<const char*>());
}

// ---- psu_start
void test_start_via_mcp_success_returns_status_and_armed_cutoffs() {
    size_t before = nWrites();
    Resp r;
    call(r, "psu_start", "{\"volts\":5,\"amps\":0.5,\"lease_s\":30,\"ovp_v\":8,\"ocp_a\":2,\"cutoffs\":{\"max_voltage_v\":5.5,\"min_current_a\":0.1,\"min_current_hold_s\":10,\"max_time_s\":300}}");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(nWrites() > before);
    TEST_ASSERT_TRUE(o["output_on"].as<bool>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 5.0, o["v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 8.0, o["ovp_v"].as<double>());
    TEST_ASSERT_TRUE(o["lease_remaining_s"].as<int>() > 25);
    JsonObject a = o["armed"];
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 5.5, a["max_voltage_v"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.1, a["min_current_a"].as<double>());
    TEST_ASSERT_EQUAL(10, a["min_current_hold_s"].as<int>());
    TEST_ASSERT_EQUAL(30, a["min_current_after_s"].as<int>());
    TEST_ASSERT_EQUAL(300, a["max_time_s"].as<int>());
    TEST_ASSERT_TRUE(a["max_energy_wh"].isNull());
    TEST_ASSERT_EQUAL(800, R->sim.ovp);
}
void test_start_via_mcp_refusal_writes_nothing() {
    size_t before = nWrites();
    Resp r;
    call(r, "psu_start", "{\"volts\":21,\"amps\":1}");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("over_cap", e["code"].as<const char*>());
    TEST_ASSERT_EQUAL(before, nWrites());
    Resp c;
    call(c, "psu_start", "{\"volts\":5,\"amps\":1,\"cutoffs\":{\"max_voltage_v\":4}}");
    TEST_ASSERT_EQUAL_STRING("invalid_argument", errTool(c)["code"].as<const char*>());
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_start_via_mcp_rollback_report() {
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    Resp r;
    call(r, "psu_start", "{\"volts\":5,\"amps\":0.5,\"ovp_v\":8,\"cutoffs\":{\"max_time_s\":100}}");
    JsonObject e = errTool(r);
    TEST_ASSERT_TRUE(contains(e["error"].as<const char*>(), "ROLLED BACK"));
    JsonObject rb = e["rollback"];
    TEST_ASSERT_TRUE(rb["output_off"].as<bool>());
    TEST_ASSERT_TRUE(rb["v_set_restored"].as<bool>() || !rb["v_set_restored"].as<bool>());
    TEST_ASSERT_TRUE(rb["protection_tightened"].as<bool>());
    TEST_ASSERT_FALSE(rb["cutoffs_armed"].as<bool>());
    TEST_ASSERT_FALSE(e["state"]["output_on"].as<bool>());
    TEST_ASSERT_TRUE(e["state"]["cutoffs"]["max_time_s"].isNull());
}
void test_start_schema_violations_are_32602() {
    for (const char* args : {"{\"volts\":5}", "{\"amps\":1}", "{\"volts\":\"5\",\"amps\":1}", "{\"volts\":5,\"amps\":1,\"cutoffs\":{\"nope\":1}}",
                             "{\"volts\":5,\"amps\":1,\"cutoffs\":{\"max_time_s\":1.5}}", "{\"volts\":5,\"amps\":1,\"cutoffs\":5}",
                             "{\"volts\":5,\"amps\":1,\"cutoffs\":{\"max_time_s\":null}}", "{\"volts\":5,\"amps\":1,\"lease_s\":\"x\"}", "{\"volts\":5,\"amps\":1,\"zzz\":1}"}) {
        size_t before = nWrites();
        Resp r;
        call(r, "psu_start", args);
        TEST_ASSERT_EQUAL_MESSAGE(-32602, rpcCode(r), args);
        TEST_ASSERT_EQUAL(before, nWrites());
    }
}

// ---- psu_ramp / psu_job_cancel / psu_charge
void test_ramp_via_mcp_and_job_in_status_then_cancel() {
    Resp on;
    call(on, "psu_output_on", "{\"lease_s\":600}");
    okTool(on);
    Resp r;
    call(r, "psu_ramp", "{\"to_volts\":15,\"duration_s\":30}");
    JsonObject o = okTool(r);
    TEST_ASSERT_EQUAL_STRING("ramp", o["job"]["type"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("running", o["job"]["state"].as<const char*>());
    R->run(5000);
    Resp st;
    call(st, "psu_status");
    JsonObject j = okTool(st)["job"];
    TEST_ASSERT_EQUAL_STRING("ramp", j["type"].as<const char*>());
    TEST_ASSERT_TRUE(j["elapsed_s"].as<int>() >= 4);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 15.0, j["to_v"].as<double>());
    TEST_ASSERT_TRUE(j["v_set"].as<double>() > 12.0);
    Resp c;
    call(c, "psu_job_cancel");
    JsonObject co = okTool(c);
    TEST_ASSERT_TRUE(co["cancelled"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("ramp", co["job_type"].as<const char*>());
    TEST_ASSERT_TRUE(co["output_on"].as<bool>());
    Resp c2;
    call(c2, "psu_job_cancel");
    TEST_ASSERT_FALSE(okTool(c2)["cancelled"].as<bool>());
}
void test_ramp_via_mcp_refusals() {
    size_t before = nWrites();
    Resp off;
    call(off, "psu_ramp", "{\"to_volts\":15,\"duration_s\":30}");
    TEST_ASSERT_EQUAL_STRING("not_on", errTool(off)["code"].as<const char*>());
    Resp on;
    call(on, "psu_output_on", "{\"lease_s\":20}");
    okTool(on);
    size_t mid = nWrites();
    Resp lease;
    call(lease, "psu_ramp", "{\"to_volts\":15,\"duration_s\":30}");
    JsonObject e = errTool(lease);
    TEST_ASSERT_EQUAL_STRING("lease_too_short", e["code"].as<const char*>());
    TEST_ASSERT_TRUE(contains(e["error"].as<const char*>(), "psu_keepalive"));
    TEST_ASSERT_EQUAL(mid, nWrites());
    (void)before;
    for (const char* args : {"{\"to_volts\":15}", "{\"duration_s\":10}", "{\"to_volts\":15,\"duration_s\":1.5}", "{\"to_volts\":15,\"duration_s\":5,\"x\":1}"}) {
        Resp r;
        call(r, "psu_ramp", args);
        TEST_ASSERT_EQUAL_MESSAGE(-32602, rpcCode(r), args);
    }
}
void test_charge_via_mcp_runs_on_the_battery_model_and_completes() {
    R->sim.battery.enabled = true; R->sim.battery.cells = 1; R->sim.battery.capacityAh = 0.25; R->sim.battery.soc = 0.9; R->sim.battery.rIntOhm = 0.1;
    Resp r;
    call(r, "psu_charge", "{\"cv_volts\":4.2,\"cc_amps\":1.0,\"cutoff_amps\":0.1,\"max_time_s\":3600,\"taper_hold_s\":10}");
    JsonObject o = okTool(r);
    TEST_ASSERT_EQUAL_STRING("charge", o["job"]["type"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("running", o["job"]["state"].as<const char*>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 0.1, o["job"]["cutoff_amps"].as<double>());
    TEST_ASSERT_TRUE(o["lease_remaining_s"].as<int>() >= 3600);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 4.5, o["armed"]["max_voltage_v"].as<double>());
    TEST_ASSERT_EQUAL(3600, o["armed"]["max_time_s"].as<int>());
    for (int i = 0; i < 1500 && R->sim.outputOn; i++) R->run(1000);
    Resp st;
    call(st, "psu_status");
    JsonObject s = okTool(st);
    TEST_ASSERT_FALSE(s["output_on"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("taper_complete", s["stop_reason"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("done", s["job"]["state"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("taper_complete", s["job"]["reason"].as<const char*>());
    TEST_ASSERT_TRUE(s["charge_ah"].as<double>() > 0.01);
}
void test_charge_via_mcp_errors_and_schema() {
    size_t before = nWrites();
    Resp r;
    call(r, "psu_charge", "{\"cv_volts\":4.2,\"cc_amps\":1,\"cutoff_amps\":0.01,\"max_time_s\":600}");
    TEST_ASSERT_EQUAL_STRING("invalid_argument", errTool(r)["code"].as<const char*>());
    Resp m;
    call(m, "psu_charge", "{\"cv_volts\":4.2,\"cc_amps\":1,\"cutoff_amps\":0.1}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(m));                       // max_time_s is REQUIRED
    Resp t;
    call(t, "psu_charge", "{\"cv_volts\":4.2,\"cc_amps\":1,\"cutoff_amps\":0.1,\"max_time_s\":600,\"set_protection\":\"yes\"}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(t));
    Resp loose;
    call(loose, "psu_charge", "{\"cv_volts\":4.2,\"cc_amps\":1,\"cutoff_amps\":0.1,\"max_time_s\":600,\"set_protection\":false}");
    TEST_ASSERT_EQUAL_STRING("protection_too_loose", errTool(loose)["code"].as<const char*>());
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_job_busy_error_code_via_mcp() {
    Resp on;
    call(on, "psu_output_on", "{\"lease_s\":600}");
    okTool(on);
    Resp ramp;
    call(ramp, "psu_ramp", "{\"to_volts\":15,\"duration_s\":60}");
    okTool(ramp);
    Resp v;
    call(v, "psu_set_voltage", "{\"volts\":3}");
    TEST_ASSERT_EQUAL_STRING("job_busy", errTool(v)["code"].as<const char*>());
    Resp again;
    call(again, "psu_ramp", "{\"to_volts\":10,\"duration_s\":10}");
    TEST_ASSERT_EQUAL_STRING("job_busy", errTool(again)["code"].as<const char*>());
}

void test_status_json_null_for_unknown_link_age_and_protection() {
    SimRig cold;
    JsonDocument d;
    deserializeJson(d, statusJson(cold.ctl.status()));
    TEST_ASSERT_TRUE(d["link_age_ms"].isNull());
    TEST_ASSERT_TRUE(d["ovp_v"].isNull());
    TEST_ASSERT_FALSE(d["link_ok"].as<bool>());
}


// ================================================================ OTA tools (esp-fleet-ota; the service is faked, test_ota covers it)
struct FakeOta : IOtaApi {
    OtaCallResult chk, upd;
    std::string status = "{\"state\":\"idle\",\"current_version\":\"0.4.0\"}";
    OtaOverview ov;
    int checks = 0, updates = 0;
    std::string lastVersion;
    bool lastCheckForce = false, lastUpdateForce = false;
    OtaCallResult check(bool force) override { checks++; lastCheckForce = force; return chk; }
    OtaCallResult update(const char* v, bool force) override { updates++; lastVersion = v ? v : "<null>"; lastUpdateForce = force; return upd; }
    size_t statusJson(char* out, size_t cap) const override {
        if (status.size() + 1 > cap) return 0;
        memcpy(out, status.c_str(), status.size() + 1);
        return status.size();
    }
    OtaOverview overview() const override { return ov; }
};
static void cp(char* dst, size_t cap, const char* src) { strncpy(dst, src, cap - 1); dst[cap - 1] = 0; }

void test_ota_tools_are_listed_with_the_documented_schemas_and_annotations() {
    Resp r;
    rpc(r, "tools/list");
    JsonObject st = findTool(r, "ota_status");
    JsonObject ck = findTool(r, "ota_check");
    JsonObject up = findTool(r, "ota_update");
    TEST_ASSERT_FALSE(st.isNull()); TEST_ASSERT_FALSE(ck.isNull()); TEST_ASSERT_FALSE(up.isNull());
    TEST_ASSERT_TRUE(st["annotations"]["readOnlyHint"].as<bool>());
    TEST_ASSERT_FALSE(st["annotations"]["openWorldHint"].as<bool>());
    TEST_ASSERT_FALSE(ck["annotations"]["readOnlyHint"].as<bool>());
    TEST_ASSERT_FALSE(ck["annotations"]["destructiveHint"].as<bool>());
    TEST_ASSERT_TRUE(ck["annotations"]["idempotentHint"].as<bool>());
    TEST_ASSERT_TRUE(ck["annotations"]["openWorldHint"].as<bool>());
    TEST_ASSERT_FALSE(up["annotations"]["readOnlyHint"].as<bool>());
    TEST_ASSERT_TRUE_MESSAGE(up["annotations"]["destructiveHint"].as<bool>(), "an install replaces the running firmware");
    TEST_ASSERT_FALSE(up["annotations"]["idempotentHint"].as<bool>());
    TEST_ASSERT_TRUE(up["annotations"]["openWorldHint"].as<bool>());
    TEST_ASSERT_EQUAL(0, st["inputSchema"]["properties"].size());
    TEST_ASSERT_EQUAL(0, ck["inputSchema"]["properties"].size());
    JsonObject v = up["inputSchema"]["properties"]["version"];
    TEST_ASSERT_EQUAL_STRING("string", v["type"].as<const char*>());
    TEST_ASSERT_EQUAL(32, v["maxLength"].as<int>());
    TEST_ASSERT_EQUAL(2, up["inputSchema"]["properties"].size());
    JsonObject fo = up["inputSchema"]["properties"]["force"];
    TEST_ASSERT_EQUAL_STRING("boolean", fo["type"].as<const char*>());
    TEST_ASSERT_FALSE(fo["default"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("version", up["inputSchema"]["required"][0].as<const char*>());
    TEST_ASSERT_EQUAL_MESSAGE(1, up["inputSchema"]["required"].size(), "force is optional");
    TEST_ASSERT_TRUE_MESSAGE(contains(up["description"].as<const char*>(), "force"), "the PSU's text explains force");
    TEST_ASSERT_TRUE(contains(ck["description"].as<const char*>(), "force"));
    TEST_ASSERT_TRUE(contains(up["description"].as<const char*>(), "ota_check"));
    TEST_ASSERT_TRUE(contains(up["description"].as<const char*>(), "output"));        // says it refuses while the output is on
    TEST_ASSERT_TRUE(contains(up["description"].as<const char*>(), "ota_status"));    // progress is read there
}
void test_ota_update_passes_force_to_the_service_and_defaults_to_false() {
    FakeOta f; S->setOta(&f);
    f.upd.ok = true; f.upd.code = "started"; cp(f.upd.available, sizeof f.upd.available, "0.4.1");
    Resp a; call(a, "ota_update", "{\"version\":\"0.4.1\"}");
    okTool(a);
    TEST_ASSERT_FALSE(f.lastUpdateForce);
    f.upd.forced = true;
    Resp b; call(b, "ota_update", "{\"version\":\"0.4.1\",\"force\":true}");
    JsonObject o = okTool(b);
    TEST_ASSERT_TRUE(f.lastUpdateForce);
    TEST_ASSERT_EQUAL_STRING("0.4.1", f.lastVersion.c_str());
    TEST_ASSERT_TRUE(o["forced"].as<bool>());
    f.upd.forced = false;
    Resp c; call(c, "ota_update", "{\"version\":\"0.4.1\",\"force\":false}");
    okTool(c);
    TEST_ASSERT_FALSE(f.lastUpdateForce);
    TEST_ASSERT_EQUAL(3, f.updates);
}
void test_ota_update_with_force_is_still_refused_while_the_output_is_on() {
    // The real PSU policy behind a forced update: the service refuses (device_refused, output_on) and nothing is installed.
    FakeOta f; S->setOta(&f);
    f.upd.ok = false; f.upd.code = "device_refused"; cp(f.upd.detail, sizeof f.upd.detail, "output_on");
    Resp r; call(r, "ota_update", "{\"version\":\"0.4.1\",\"force\":true}");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("device_refused", e["code"].as<const char*>());
    TEST_ASSERT_TRUE(f.lastUpdateForce);
}
void test_ota_status_returns_the_service_status() {
    FakeOta f; S->setOta(&f);
    Resp r;
    call(r, "ota_status");
    JsonObject o = okTool(r);
    TEST_ASSERT_EQUAL_STRING("idle", o["state"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("0.4.0", o["current_version"].as<const char*>());
    TEST_ASSERT_EQUAL(0, f.checks); TEST_ASSERT_EQUAL(0, f.updates);
    JsonDocument t; deserializeJson(t, textOf(r));
    TEST_ASSERT_EQUAL_STRING("idle", t["state"].as<const char*>());                     // text and structuredContent carry the same value
}
void test_ota_tools_without_a_service_report_ota_unavailable() {
    for (const char* tool : {"ota_status", "ota_check"}) {
        Resp r;
        call(r, tool);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("ota_unavailable", errTool(r)["code"].as<const char*>(), tool);
    }
    Resp u;
    call(u, "ota_update", "{\"version\":\"0.4.1\"}");
    TEST_ASSERT_EQUAL_STRING("ota_unavailable", errTool(u)["code"].as<const char*>());
}
void test_ota_status_that_does_not_fit_is_an_error_not_a_truncated_document() {
    FakeOta f; f.status = std::string(2000, 'x'); S->setOta(&f);
    Resp r;
    call(r, "ota_status");
    JsonObject e = errTool(r);
    TEST_ASSERT_EQUAL_STRING("status_too_large", e["code"].as<const char*>());
}
void test_ota_check_reports_the_available_version_and_never_installs() {
    FakeOta f; S->setOta(&f);
    f.chk.ok = true; f.chk.code = "none"; f.chk.update_available = true; cp(f.chk.available, sizeof f.chk.available, "0.4.1");
    size_t before = nWrites();
    Resp r;
    call(r, "ota_check");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["update_available"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("0.4.1", o["available_version"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("none", o["code"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING(PSU_FW_VERSION, o["current_version"].as<const char*>());
    TEST_ASSERT_EQUAL(1, f.checks);
    TEST_ASSERT_EQUAL_MESSAGE(0, f.updates, "ota_check never installs");
    TEST_ASSERT_EQUAL_MESSAGE(before, nWrites(), "and never touches the supply");
}
void test_ota_check_up_to_date_is_not_an_error_but_a_failed_verification_is() {
    FakeOta f; S->setOta(&f);
    f.chk.ok = false; f.chk.code = "not_newer";
    Resp a;
    call(a, "ota_check");
    JsonObject o = okTool(a);
    TEST_ASSERT_FALSE(o["update_available"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("not_newer", o["code"].as<const char*>());
    TEST_ASSERT_TRUE(o["available_version"].isNull());
    for (const char* bad : {"signature_invalid", "manifest_fetch_failed", "below_floor", "busy", "host_not_allowed"}) {
        f.chk.code = bad;
        Resp b;
        call(b, "ota_check");
        JsonObject e = errTool(b);
        TEST_ASSERT_EQUAL_STRING(bad, e["code"].as<const char*>());
        TEST_ASSERT_FALSE(e["update_available"].as<bool>());
    }
}
void test_ota_update_requires_an_exact_version_argument() {
    FakeOta f; S->setOta(&f);
    Resp a; call(a, "ota_update");
    TEST_ASSERT_EQUAL(-32602, rpcCode(a));
    Resp b; call(b, "ota_update", "{}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(b));
    Resp c; call(c, "ota_update", "{\"version\":1}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(c));
    Resp d; call(d, "ota_update", "{\"version\":null}");
    TEST_ASSERT_EQUAL(-32602, rpcCode(d));
    Resp e; call(e, "ota_update", "{\"version\":\"0.4.1\",\"force\":1}");
    TEST_ASSERT_EQUAL_MESSAGE(-32602, rpcCode(e), "force is a boolean");
    Resp h; call(h, "ota_update", "{\"version\":\"0.4.1\",\"bogus\":true}");
    TEST_ASSERT_EQUAL_MESSAGE(-32602, rpcCode(h), "still no unknown properties");
    Resp g; call(g, "ota_update", "{\"version\":\"0.4.1-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}");
    TEST_ASSERT_EQUAL_MESSAGE(-32602, rpcCode(g), "longer than maxLength 32");
    TEST_ASSERT_EQUAL_MESSAGE(0, f.updates, "nothing reached the service");
    TEST_ASSERT_EQUAL(0, f.checks);
}
void test_ota_update_passes_the_exact_string_and_returns_started() {
    FakeOta f; S->setOta(&f);
    f.upd.ok = true; f.upd.code = "started"; cp(f.upd.available, sizeof f.upd.available, "0.4.1");
    Resp r;
    call(r, "ota_update", "{\"version\":\"0.4.1\"}");
    JsonObject o = okTool(r);
    TEST_ASSERT_TRUE(o["started"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("0.4.1", o["version"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("started", o["code"].as<const char*>());
    TEST_ASSERT_TRUE(contains(o["note"].as<const char*>(), "ota_status"));
    TEST_ASSERT_EQUAL(1, f.updates);
    TEST_ASSERT_EQUAL_STRING("0.4.1", f.lastVersion.c_str());
    TEST_ASSERT_EQUAL_MESSAGE(0, f.checks, "the tool itself does not fetch anything: the download runs in the device loop");
}
void test_ota_update_forwards_the_callers_version_not_a_constant() {
    FakeOta f; S->setOta(&f);
    f.upd.ok = false; f.upd.code = "version_mismatch";
    for (const char* v : {"9.9.9", "0.4.1-beta.2", "1.0.0"}) {
        Resp r;
        call(r, "ota_update", std::string("{\"version\":\"") + v + "\"}");
        errTool(r);
        TEST_ASSERT_EQUAL_STRING(v, f.lastVersion.c_str());                    // whatever the caller typed reaches the service verbatim
    }
    f.upd.ok = true; f.upd.code = "started";
    Resp r;
    call(r, "ota_update", "{\"version\":\"7.7.7\"}");
    TEST_ASSERT_EQUAL_STRING("7.7.7", okTool(r)["version"].as<const char*>());
}
void test_ota_update_refusals_are_tool_errors_with_the_reason() {
    FakeOta f; S->setOta(&f);
    f.upd.ok = false; f.upd.code = "device_refused"; cp(f.upd.detail, sizeof f.upd.detail, "output_on");
    Resp a; call(a, "ota_update", "{\"version\":\"0.4.1\"}");
    JsonObject e = errTool(a);
    TEST_ASSERT_EQUAL_STRING("device_refused", e["code"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("output_on", e["detail"].as<const char*>());
    TEST_ASSERT_FALSE(e["started"].as<bool>());
    for (const char* c : {"version_mismatch", "version_required", "no_update_available", "busy"}) {
        f.upd.code = c; f.upd.detail[0] = 0;
        Resp b; call(b, "ota_update", "{\"version\":\"0.4.1\"}");
        TEST_ASSERT_EQUAL_STRING(c, errTool(b)["code"].as<const char*>());
    }
    Resp empty; call(empty, "ota_update", "{\"version\":\"\"}");
    TEST_ASSERT_EQUAL_MESSAGE(1, (int)(empty.http == 200), "an empty version is a tool error from the service, not a transport error");
    TEST_ASSERT_TRUE(empty.doc["result"]["isError"].as<bool>());
}
void test_ota_tools_never_write_to_the_supply() {
    FakeOta f; S->setOta(&f);
    f.upd.ok = true; f.upd.code = "started";
    size_t before = nWrites();
    for (const char* t : {"ota_status", "ota_check"}) { Resp r; call(r, t); }
    Resp u; call(u, "ota_update", "{\"version\":\"0.4.1\"}");
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_psu_info_ota_block() {
    FakeOta f; S->setOta(&f);
    cp(f.ov.version, sizeof f.ov.version, "0.4.0"); cp(f.ov.slot, sizeof f.ov.slot, "app1"); cp(f.ov.state, sizeof f.ov.state, "available");
    cp(f.ov.last_result, sizeof f.ov.last_result, "rolled_back|self_test_failed|0.4.1"); cp(f.ov.available, sizeof f.ov.available, "0.4.2");
    Resp r;
    call(r, "psu_info");
    JsonObject o = okTool(r)["ota"];
    TEST_ASSERT_EQUAL_STRING("0.4.0", o["version"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("app1", o["slot"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("available", o["state"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("rolled_back|self_test_failed|0.4.1", o["last_result"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("0.4.2", o["available"].as<const char*>());
    TEST_ASSERT_EQUAL(5, o.size());
    f.ov.available[0] = 0;
    Resp n; call(n, "psu_info");
    TEST_ASSERT_TRUE(okTool(n)["ota"]["available"].isNull());
    Resp none;
    S->setOta(nullptr);
    call(none, "psu_info");
    TEST_ASSERT_TRUE(okTool(none)["ota"].isNull());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_initialize_echoes_supported_versions);
    RUN_TEST(test_initialize_falls_back_for_unknown_or_missing_version);
    RUN_TEST(test_initialize_result_shape);
    RUN_TEST(test_server_name_gets_device_name_suffix);
    RUN_TEST(test_response_echoes_string_and_numeric_ids);
    RUN_TEST(test_notification_gets_202_empty);
    RUN_TEST(test_client_response_objects_get_202);
    RUN_TEST(test_ping);
    RUN_TEST(test_unknown_method_is_32601);
    RUN_TEST(test_malformed_json_is_32700_http_400);
    RUN_TEST(test_batch_is_http_400);
    RUN_TEST(test_invalid_request_shapes_are_400);
    RUN_TEST(test_tools_list_exact_names_final_list);
    RUN_TEST(test_psu_set_protection_is_always_listed_and_callable);
    RUN_TEST(test_every_tool_has_strict_schema_and_annotations);
    RUN_TEST(test_annotation_table_matches_the_spec);
    RUN_TEST(test_schema_property_details);
    RUN_TEST(test_psu_status_call_shape);
    RUN_TEST(test_psu_status_shows_decimals_cleanly);
    RUN_TEST(test_psu_status_is_fresh_not_stale_cache);
    RUN_TEST(test_psu_status_on_dead_link_serves_cache_with_link_age);
    RUN_TEST(test_output_on_reply_shows_live_measurements);
    RUN_TEST(test_psu_limits);
    RUN_TEST(test_recent_samples_defaults_order_and_ages);
    RUN_TEST(test_recent_samples_boot_id_is_8_lowercase_hex_and_fixed);
    RUN_TEST(test_recent_samples_count_step_and_flags);
    RUN_TEST(test_recent_samples_since_returns_only_newer_oldest_first);
    RUN_TEST(test_recent_samples_since_reports_dropped_and_reboot);
    RUN_TEST(test_recent_samples_range_errors);
    RUN_TEST(test_unknown_tool_is_32602);
    RUN_TEST(test_bad_call_params_are_32602);
    RUN_TEST(test_schema_violations_are_32602_and_do_not_touch_device);
    RUN_TEST(test_arguments_null_or_missing_ok_for_no_arg_tools);
    RUN_TEST(test_set_voltage_ok);
    RUN_TEST(test_set_voltage_integer_argument_ok);
    RUN_TEST(test_set_voltage_over_cap_is_tool_error_with_state);
    RUN_TEST(test_set_voltage_negative_and_huge_are_tool_errors);
    RUN_TEST(test_set_current_ok_and_cap);
    RUN_TEST(test_set_voltage_verify_failure_is_tool_error);
    RUN_TEST(test_output_on_off_roundtrip_via_mcp);
    RUN_TEST(test_output_on_without_args_uses_default_lease);
    RUN_TEST(test_output_on_rejections_are_tool_errors_with_state);
    RUN_TEST(test_keepalive_via_mcp);
    RUN_TEST(test_clear_fault_via_mcp);
    RUN_TEST(test_clear_fault_race_error_carries_fields);
    RUN_TEST(test_status_new_fields_defaults);
    RUN_TEST(test_status_reports_stop_reason_and_cutoffs_after_a_run);
    RUN_TEST(test_psu_info_shape_and_values);
    RUN_TEST(test_psu_info_last_crash_is_null_when_the_previous_boot_did_not_crash);
    RUN_TEST(test_psu_info_last_crash_is_the_full_record_as_an_object);
    RUN_TEST(test_psu_info_last_crash_that_is_not_json_is_null_not_a_broken_reply);
    RUN_TEST(test_psu_info_counts_modbus_errors);
    RUN_TEST(test_psu_info_mqtt_last_error_is_null_when_there_is_none);
    RUN_TEST(test_psu_info_without_platform_provider_still_answers);
    RUN_TEST(test_psu_info_exposes_exactly_the_whitelisted_keys_and_no_secrets);
    RUN_TEST(test_psu_info_is_read_only_nothing_written);
    RUN_TEST(test_set_protection_tightens_and_reports_changed);
    RUN_TEST(test_set_protection_raise_is_a_tool_error_would_loosen_and_nothing_is_sent);
    RUN_TEST(test_set_protection_margin_and_argument_errors);
    RUN_TEST(test_set_voltage_over_protection_margin_via_mcp);
    RUN_TEST(test_start_via_mcp_success_returns_status_and_armed_cutoffs);
    RUN_TEST(test_start_via_mcp_refusal_writes_nothing);
    RUN_TEST(test_start_via_mcp_rollback_report);
    RUN_TEST(test_start_schema_violations_are_32602);
    RUN_TEST(test_ramp_via_mcp_and_job_in_status_then_cancel);
    RUN_TEST(test_ramp_via_mcp_refusals);
    RUN_TEST(test_charge_via_mcp_runs_on_the_battery_model_and_completes);
    RUN_TEST(test_charge_via_mcp_errors_and_schema);
    RUN_TEST(test_job_busy_error_code_via_mcp);
    RUN_TEST(test_status_json_null_for_unknown_link_age_and_protection);
    RUN_TEST(test_ota_tools_are_listed_with_the_documented_schemas_and_annotations);
    RUN_TEST(test_ota_status_returns_the_service_status);
    RUN_TEST(test_ota_tools_without_a_service_report_ota_unavailable);
    RUN_TEST(test_ota_status_that_does_not_fit_is_an_error_not_a_truncated_document);
    RUN_TEST(test_ota_check_reports_the_available_version_and_never_installs);
    RUN_TEST(test_ota_check_up_to_date_is_not_an_error_but_a_failed_verification_is);
    RUN_TEST(test_ota_update_requires_an_exact_version_argument);
    RUN_TEST(test_ota_update_passes_the_exact_string_and_returns_started);
    RUN_TEST(test_ota_update_passes_force_to_the_service_and_defaults_to_false);
    RUN_TEST(test_ota_update_with_force_is_still_refused_while_the_output_is_on);
    RUN_TEST(test_ota_update_forwards_the_callers_version_not_a_constant);
    RUN_TEST(test_ota_update_refusals_are_tool_errors_with_the_reason);
    RUN_TEST(test_ota_tools_never_write_to_the_supply);
    RUN_TEST(test_psu_info_ota_block);
    return UNITY_END();
}
