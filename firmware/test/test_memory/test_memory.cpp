// Memory budget of the response paths (tools-list-oom fix).
//
// Why this suite exists: on the real ESP32-C3 the gateway's tools/list (12.6 KB of JSON) aborted the firmware with
// std::bad_alloc, because ~96 KB of free heap is fragmented and the response path held several whole-body copies and grew
// std::strings by doubling. The other host tests have no heap limit, so they could not see it. Here the global
// operator new/delete are replaced by a tracking allocator (this suite is its own executable) and every response path is
// measured: largest single allocation and peak extra live bytes while a request is handled through TunnelSession.
#include <unity.h>
#include <ArduinoJson.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>
#include "edc/base64.h"
#include "psu_mcp_server.h"
#include "mqtt_logic.h"
#include "psu_json.h"
#include "edc/platform_info.h"
#include "edc/device_status.h"
#include "device_config.h"
#include "sim_rig.h"
#include "edc/tunnel_session.h"
#include "edc/ws_codec.h"

#define EDC_MEM_TRACKER_REPLACE_NEW
#include "edc/testing/memory_budget.h"

static Collector C;

class FakePlatform : public IPlatformInfo {
public:
    PlatformInfo get() override {
        PlatformInfo p;
        p.device_name = "psu-bench"; p.build = "0.2.1 test"; p.reset_reason = "power-on";
        p.heap_free = 96580; p.heap_min_free = 91000; p.heap_largest_block = 54321;
        p.wifi_connected = true; p.wifi_rssi = -57; p.wifi_ip = "10.0.2.3"; p.wifi_ssid = "labnet";
        p.tunnel_up = true; p.tunnel_reconnects = 3; p.tunnel_last_close_code = 1006;
        p.gateway_host = "gateway.example.org"; p.mqtt_enabled = true;
        return p;
    }
};

// The OTA service behind ota_status / ota_check / ota_update, with the longest values the real one can produce.
class FakeOta : public IOtaApi {
public:
    OtaCallResult check(bool) override {
        OtaCallResult c; c.ok = true; c.code = "none"; c.update_available = true; strcpy(c.available, "10.20.30-rollbacktest.1234567890"); return c;
    }
    OtaCallResult update(const char*, bool) override { OtaCallResult c; c.ok = true; c.code = "started"; strcpy(c.available, "10.20.30-rollbacktest.1234567890"); return c; }
    size_t statusJson(char* out, size_t cap) const override {
        static const char kWorst[] =
            "{\"current_version\":\"10.20.30-rollbacktest.1234567890\",\"running_slot\":\"app1\",\"state\":\"pending_verify\","
            "\"last_result\":{\"kind\":\"rolled_back\",\"reason\":\"crypto_self_check_failed\",\"version\":\"10.20.30-rollbacktest.1234567890\"},"
            "\"available_version\":\"10.20.30-rollbacktest.1234567890\",\"last_check\":\"crypto_self_check_failed\",\"progress\":1966080,\"total\":1966080,"
            "\"channel\":\"stable\",\"auto\":{\"mode\":\"install\",\"interval_h\":8760},\"update_queued\":false,\"self_test_waiting\":\"supply_link\"}";
        if (sizeof kWorst > cap) return 0;
        memcpy(out, kWorst, sizeof kWorst);
        return sizeof kWorst - 1;
    }
    OtaOverview overview() const override {
        OtaOverview o;
        strcpy(o.version, "10.20.30-rollbacktest.1234567890"); strcpy(o.slot, "app1"); strcpy(o.state, "pending_verify");
        strcpy(o.last_result, "rolled_back|crypto_self_check_failed|10.20.30-rollbacktest.1234567890"); strcpy(o.available, "10.20.30-rollbacktest.1234567890");
        return o;
    }
};
static FakeOta FO;

static std::unique_ptr<SimRig> R;
static std::unique_ptr<PsuMcpServer> S;
static std::unique_ptr<TunnelSession> T;
static FakePlatform FP;

static void build(size_t chunk = TunnelSession::kDefaultChunkBytes) {
    mem::Pause p;
    T.reset(); S.reset(); R.reset(new SimRig());
    S.reset(new PsuMcpServer(R->ctl));
    S->setPlatform(&FP);
    S->setOta(&FO);
    R->ctl.setBootId(0x1234abcdu);
    R->ctl.begin(); R->run(1200);
    R->ctl.outputOn(600);
    R->run(60000);                                  // > 200 samples, some with output on
    C.reset();
    T.reset(new TunnelSession(*S, [](const std::string& f) { C.onFrame(f); }, chunk));
}
void setUp() { build(); }
void tearDown() { mem::failAt = -1; mem::failFromThere = false; }

static std::string reqFrame(uint64_t id, const std::string& jsonBody) {
    mem::Pause p;
    std::string b64 = base64Encode((const uint8_t*)jsonBody.data(), jsonBody.size());
    return "{\"t\":\"req\",\"id\":" + std::to_string(id) + ",\"m\":\"POST\",\"p\":\"/mcp\",\"h\":{},\"d\":\"" + b64 + "\"}";
}
static std::string rpc(const char* method, const char* params = nullptr) {
    std::string s = std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"") + method + "\"";
    if (params) s += std::string(",\"params\":") + params;
    return s + "}";
}
static std::string callReq(const char* tool, const char* args = "{}") {
    return rpc("tools/call", (std::string("{\"name\":\"") + tool + "\",\"arguments\":" + args + "}").c_str());
}

struct Measured { size_t maxSingle, peakExtra; };
// Handles one request through TunnelSession and measures only the tracked allocations of that call.
static Measured handle(const std::string& jsonBody, uint64_t id = 7) {
    std::string frame = reqFrame(id, jsonBody);
    C.reset();
    mem::resetWindow();
    const size_t baseline = mem::live;
    T->onFrame(frame.data(), frame.size());
    Measured m{mem::maxSingle, mem::peak - baseline};
    return m;
}
static uint64_t fnv1a(const std::string& s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}

static const size_t MAX_SINGLE = 4096, MAX_PEAK_EXTRA = 16384;

static void expectBudget(const char* what, const std::string& jsonBody, size_t minBody) {
    handle(jsonBody);                               // warm-up (lazy statics, allocator pools)
    Measured m = handle(jsonBody);
    char msg[160];
    snprintf(msg, sizeof msg, "%s: max single allocation %zu B (limit %zu), peak extra live %zu B (limit %zu)", what, m.maxSingle,
             MAX_SINGLE, m.peakExtra, MAX_PEAK_EXTRA);
    TEST_MESSAGE(msg);
    TEST_ASSERT_TRUE_MESSAGE(C.orderOk && C.ended && !C.endedWithError && C.status == 200, what);
    TEST_ASSERT_TRUE_MESSAGE(C.body.size() >= minBody, what);
    TEST_ASSERT_TRUE_MESSAGE(m.maxSingle <= MAX_SINGLE, msg);
    TEST_ASSERT_TRUE_MESSAGE(m.peakExtra <= MAX_PEAK_EXTRA, msg);
    JsonDocument v;                                 // the reassembled bytes are one valid JSON-RPC reply
    mem::Pause p;
    TEST_ASSERT_FALSE_MESSAGE(deserializeJson(v, C.body), what);
    TEST_ASSERT_EQUAL_STRING("2.0", v["jsonrpc"].as<const char*>());
}

// ================================================================ the memory budget (the bug)
void test_budget_tools_list() { expectBudget("tools/list", rpc("tools/list"), 10000); }
void test_budget_recent_samples_200_rows() { expectBudget("psu_recent_samples count=200", callReq("psu_recent_samples", "{\"count\":200}"), 8000); }
void test_budget_psu_info() { expectBudget("psu_info", callReq("psu_info"), 500); }
// The previous boot crashed: psu_info also carries the full crash record (the longest esp-device-core produces is 352 B).
void test_budget_psu_info_with_a_worst_case_crash_record() {
    class Crashed : public FakePlatform {
    public:
        PlatformInfo get() override {
            PlatformInfo p = FakePlatform::get();
            p.last_crash = "{\"reason\":\"interrupt-watchdog\",\"exc\":\"Interrupt wdt timeout on CPU0\",\"core\":0,\"arch\":\"riscv\",\"pc\":\"0x42001234\","
                           "\"addr\":\"0x3fc91234\",\"cause\":2147483669,\"bt\":[\"0x42001234\",\"0x42005678\",\"0x4200abcd\",\"0x4200ef01\","
                           "\"0x42011111\",\"0x42022222\",\"0x42033333\",\"0x42044444\"],\"bt_more\":true,\"uptime_s\":4294967295,\"fw\":\"10.20.30-rollbacktest.1234567890\"}";
            return p;
        }
    } cp;
    S->setPlatform(&cp);
    expectBudget("psu_info with last_crash", callReq("psu_info"), 800);
    TEST_ASSERT_TRUE(C.body.find("Interrupt wdt timeout on CPU0") != std::string::npos);
    S->setPlatform(&FP);
}
void test_budget_psu_status() { expectBudget("psu_status", callReq("psu_status"), 500); }
void test_budget_psu_limits() { expectBudget("psu_limits", callReq("psu_limits"), 500); }
void test_budget_ota_tools() {
    expectBudget("ota_status", callReq("ota_status"), 200);
    expectBudget("ota_check", callReq("ota_check"), 100);
    expectBudget("ota_update", callReq("ota_update", "{\"version\":\"10.20.30-rollbacktest.1234567890\"}"), 50);
}
void test_budget_initialize() { expectBudget("initialize", rpc("initialize", "{\"protocolVersion\":\"2025-06-18\"}"), 100); }

// ================================================================ byte-identity with the pre-fix output (golden)
// Golden values: tools-list-oom fix captured them from the pre-fix code (main 15f05a8). Firmware v0.3.0 (limits 125 V / 22 A /
// 1500 W) deliberately changed FOUR of them, verified field by field against the 917b1da output (structural diff of the sim's JSON):
//   tools/list  : schema maxima (20->125, 5->22, cutoff 21->126, ...) and the descriptions of psu_limits/set_voltage/set_current/start/ramp
//   psu_limits  : + ceiling_v_set, ceiling_i_set, power_cap_w, vin_v, vmax_now_v; max_v_set/max_i_set/cutoff maxima
//   psu_status  : fw_version 0.2.0 -> 0.3.0, v_in (this rig supplies 140 V instead of 12 V; +2 bytes)
//   tool error  : the embedded state (same two fields as psu_status)
// UNCHANGED (still the pre-fix hashes): samples200 and the RPC error with escapes.
// fw 0.3.2 (ring halved to 1200 samples) changed TWO goldens, same lengths, verified with a structural JSON diff against the 0.3.1 sim:
//   tools/list : the psu_recent_samples description says "4 minutes" instead of "8 minutes"
//   psu_limits : ring_samples 2400 -> 1200
// everything else is unchanged (psu_status differs only by the version string, which is normalised above).
// fw 0.4.0 (signed pull OTA) changed ONE golden: tools/list gained ota_status, ota_check and ota_update (13258 -> 15536 B). Verified with a
// structural JSON diff of the sim's tools/list against main 31fe1be (fw 0.3.2): the first 15 tools are identical, in the same order and
// byte for byte; the only difference is the 3 appended tools. psu_status / psu_limits / samples / errors are unchanged (psu_info is not
// hashed here; its new "ota" key is pinned in test_mcp).
// fw 0.4.2 changed ONE golden: tools/list, where only the descriptions of ota_status, ota_check and ota_update grew (they explain the
// `rejected` versions, esp-fleet-ota D23; 15536 -> 15856 B). Verified with a structural JSON diff of the sim's tools/list against main 5edf133
// (fw 0.4.1): same tools, order, schemas and annotations; device_logs is added by the device runtime, not by this server, so it is not here.
// fw 0.4.3 changed ONE golden: tools/list (15856 -> 16176 B): ota_update gained the optional boolean `force` (default false, esp-device-core
// 0.5.0) and the PSU's ota_check / ota_update descriptions explain it. Verified with a structural JSON diff of the sim's tools/list against main
// ee09cdf (fw 0.4.2): same tools, order, annotations and other schemas. identify (like device_logs) is added by the device runtime, not here.
static const size_t TOOLS_LIST_BYTES = 16176;
// The goldens pin everything EXCEPT the firmware version string: it is normalised to the version the goldens were captured
// with ("0.3.0"), so a version bump does not need new hashes while any other change still does.
static std::string normaliseVersion(std::string b) {
    // the version appears twice in a tool result: in structuredContent and, backslash-escaped, inside the `text` string
    for (const char* q : {"\"", "\\\""}) {
        const std::string cur = std::string(q) + "fw_version" + q + ":" + q + PSU_FW_VERSION + q;
        const std::string old = std::string(q) + "fw_version" + q + ":" + q + "0.3.0" + q;
        size_t at;
        while ((at = b.find(cur)) != std::string::npos) b.replace(at, cur.size(), old);
    }
    return b;
}
static void expectGolden(const char* name, const std::string& req, size_t len, uint64_t hash) {
    handle(req);
    const std::string body = normaliseVersion(C.body);
    char msg[200];
    snprintf(msg, sizeof msg, "%s: len=%zu fnv1a=0x%016llx (golden len=%zu fnv1a=0x%016llx)", name, body.size(), (unsigned long long)fnv1a(body),
             len, (unsigned long long)hash);
    TEST_MESSAGE(msg);
    TEST_ASSERT_EQUAL_MESSAGE(len, body.size(), msg);
    TEST_ASSERT_TRUE_MESSAGE(fnv1a(body) == hash, msg);
}
void test_golden_tools_list() { expectGolden("tools/list", rpc("tools/list"), 16176, 0xc00a1cdf86f35415ull); }
void test_golden_recent_samples() { expectGolden("samples200", callReq("psu_recent_samples", "{\"count\":200}"), 10598, 0x08497443013c7e95ull); }
void test_golden_status() { expectGolden("status", callReq("psu_status"), 1350, 0x0fcb8cc68e79859dull); }
void test_golden_limits() { expectGolden("limits", callReq("psu_limits"), 2206, 0xb8e1a1b3c7e12229ull); }
void test_golden_tool_error_with_state() { expectGolden("tool error", callReq("psu_set_protection", "{\"ovp_v\":131}"), 1703, 0xac4972c216348e2eull); }
void test_golden_rpc_error_with_escapes() {
    expectGolden("rpc error", "{\"jsonrpc\":\"2.0\",\"id\":\"a\\\"b\\\\c\",\"method\":\"tools/call\",\"params\":{\"name\":\"x\\\"y\\nz\"}}", 90, 0x851a3dd88ec48ba4ull);
}

// ================================================================ chunking contract
void test_default_chunk_is_small_and_a_multiple_of_three() {
    TEST_ASSERT_TRUE(TunnelSession::kDefaultChunkBytes <= 2048);
    TEST_ASSERT_TRUE(TunnelSession::kDefaultChunkBytes >= 512);
    TEST_ASSERT_EQUAL(0, TunnelSession::kDefaultChunkBytes % 3);       // only the last frame carries base64 padding
}
void test_every_frame_of_a_big_reply_is_small() {
    handle(rpc("tools/list"));
    TEST_ASSERT_TRUE(C.orderOk && C.ended);
    TEST_ASSERT_TRUE_MESSAGE(C.dataFrames >= 7, "12.6 KB must span many small data frames");
    TEST_ASSERT_TRUE_MESSAGE(C.maxFrame <= 3072, "one wire frame (base64 of a chunk plus envelope) stays under 3 KiB");
}

// ================================================================ graceful out-of-memory (std::bad_alloc)
// The firmware is built with C++ exceptions (CONFIG_CXX_EXCEPTIONS=y, -fexceptions), so an allocation failure is a
// catchable std::bad_alloc: the request must fail with an error response, never terminate the program.
static void sweepFailures(const std::string& req, bool failFromThere, int* gotError500, int* gotMidStreamError, int* gotDropped) {
    handle(req);                                                    // warm-up and allocation count
    size_t total = mem::count;
    TEST_ASSERT_TRUE(total > 3);
    for (size_t n = 1; n <= total + 2; n++) {
        std::string frame = reqFrame(7, req);
        C.reset();
        const size_t baseline = mem::live;
        mem::resetWindow();
        mem::failAt = (long)n;
        mem::failFromThere = failFromThere;
        bool escaped = false;
        try { T->onFrame(frame.data(), frame.size()); } catch (...) { escaped = true; }
        mem::failAt = -1;
        mem::failFromThere = false;
        char msg[120];
        snprintf(msg, sizeof msg, "failing allocation #%zu of %zu%s", n, total, failFromThere ? " (and all after)" : "");
        TEST_ASSERT_FALSE_MESSAGE(escaped, msg);                    // std::bad_alloc must never leave onFrame()
        TEST_ASSERT_EQUAL_MESSAGE(baseline, mem::live, msg);        // and nothing leaks
        TEST_ASSERT_TRUE_MESSAGE(C.orderOk, msg);
        if (!C.sawHead) { (*gotDropped)++; TEST_ASSERT_FALSE_MESSAGE(C.ended, msg); continue; }
        TEST_ASSERT_TRUE_MESSAGE(C.ended, msg);                     // a started response is always terminated
        if (C.endedWithError) { (*gotMidStreamError)++; continue; }
        mem::Pause p;
        JsonDocument v;
        TEST_ASSERT_FALSE_MESSAGE(deserializeJson(v, C.body), msg); // otherwise the body is complete valid JSON
        if (C.status == 500) (*gotError500)++;
        else TEST_ASSERT_EQUAL_MESSAGE(200, C.status, msg);
    }
}
void test_bad_alloc_one_shot_never_escapes_tools_list() {
    int e500 = 0, mid = 0, dropped = 0;
    sweepFailures(rpc("tools/list"), false, &e500, &mid, &dropped);
    TEST_ASSERT_TRUE_MESSAGE(e500 > 0, "some failures must produce a graceful 500 response");
    TEST_ASSERT_TRUE_MESSAGE(mid > 0, "some failures hit after the head was sent: end frame with an error class");
}
void test_bad_alloc_one_shot_never_escapes_samples() {
    int e500 = 0, mid = 0, dropped = 0;
    sweepFailures(callReq("psu_recent_samples", "{\"count\":200}"), false, &e500, &mid, &dropped);
    TEST_ASSERT_TRUE(e500 + mid + dropped > 0);
}
void test_bad_alloc_persistent_never_escapes() {
    int e500 = 0, mid = 0, dropped = 0;
    sweepFailures(rpc("tools/list"), true, &e500, &mid, &dropped);   // memory stays exhausted: even the error reply may not fit
    TEST_ASSERT_TRUE(e500 + mid + dropped > 0);
}
void test_bad_alloc_does_not_poison_the_session() {
    int e500 = 0, mid = 0, dropped = 0;
    sweepFailures(callReq("psu_status"), false, &e500, &mid, &dropped);
    handle(rpc("tools/list"));
    TEST_ASSERT_TRUE(C.orderOk && C.ended && !C.endedWithError);
    TEST_ASSERT_EQUAL(TOOLS_LIST_BYTES, C.body.size());
}
void test_bad_alloc_while_executing_a_write_tool_does_not_escape() {
    // psu_output_off must still work after any failure, and a failing reply must not leave the output on
    for (long n = 1; n <= 40; n++) {
        R->ctl.outputOn(600);
        std::string frame = reqFrame(7, callReq("psu_output_off"));
        C.reset();
        mem::resetWindow();
        mem::failAt = n;
        bool escaped = false;
        try { T->onFrame(frame.data(), frame.size()); } catch (...) { escaped = true; }
        mem::failAt = -1;
        TEST_ASSERT_FALSE(escaped);
    }
    handle(callReq("psu_output_off"));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}

// ================================================================ heap guard (pre-check with a platform hook)
void test_low_memory_guard_refuses_big_requests_with_503_and_writes_nothing() {
    size_t largest = 1000;
    S->setHeapGuard([&largest]() { return largest; }, 8192);
    const size_t writes = R->sim.writeLog().size();
    handle(rpc("tools/list"));
    TEST_ASSERT_EQUAL(503, C.status);
    TEST_ASSERT_TRUE(C.ended && C.orderOk);
    {
        mem::Pause p;
        JsonDocument v;
        TEST_ASSERT_FALSE(deserializeJson(v, C.body));
        TEST_ASSERT_EQUAL(-32000, v["error"]["code"].as<int>());
        TEST_ASSERT_TRUE(strstr(v["error"]["message"].as<const char*>(), "memory") != nullptr);
        TEST_ASSERT_EQUAL(1, v["id"].as<int>());
    }
    handle(callReq("psu_recent_samples", "{\"count\":200}"));
    TEST_ASSERT_EQUAL(503, C.status);
    handle(callReq("psu_set_voltage", "{\"volts\":5}"));
    TEST_ASSERT_EQUAL(503, C.status);
    TEST_ASSERT_EQUAL_MESSAGE(writes, R->sim.writeLog().size(), "a refused request must not touch the supply");
    largest = 9000;                                                 // memory recovered
    handle(rpc("tools/list"));
    TEST_ASSERT_EQUAL(200, C.status);
    TEST_ASSERT_EQUAL(TOOLS_LIST_BYTES, C.body.size());
}
void test_low_memory_guard_never_blocks_output_off() {
    S->setHeapGuard([]() { return (size_t)10; }, 8192);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    handle(callReq("psu_output_off"));
    TEST_ASSERT_EQUAL(200, C.status);
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_low_memory_guard_does_not_answer_notifications() {
    S->setHeapGuard([]() { return (size_t)10; }, 8192);
    handle("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    TEST_ASSERT_EQUAL(202, C.status);
}
void test_no_guard_by_default_and_guard_at_threshold_is_ok() {
    handle(rpc("tools/list"));
    TEST_ASSERT_EQUAL(200, C.status);
    S->setHeapGuard([]() { return (size_t)8192; }, 8192);
    handle(rpc("tools/list"));
    TEST_ASSERT_EQUAL(200, C.status);
}

// ================================================================ platform info: largest free block
void test_psu_info_reports_largest_free_block() {
    FakePlatform fp;
    handle(callReq("psu_info"));
    mem::Pause p;
    JsonDocument v;
    TEST_ASSERT_FALSE(deserializeJson(v, C.body));
    TEST_ASSERT_EQUAL(54321, v["result"]["structuredContent"]["heap_largest_block"].as<int>());
}

// ================================================================ allocation-free WebSocket framing + base64 append
void test_ws_masked_frame_written_in_pieces_equals_encodeFrame_without_allocating() {
    const uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    for (size_t len : {(size_t)0, (size_t)1, (size_t)125, (size_t)126, (size_t)511, (size_t)512, (size_t)513, (size_t)1500, (size_t)65535, (size_t)70000}) {
        std::string payload, want, got;
        {
            mem::Pause p;
            payload.resize(len);
            for (size_t i = 0; i < len; i++) payload[i] = (char)(i * 31 + 7);
            want = ws::encodeFrame(ws::OP_TEXT, (const uint8_t*)payload.data(), len, mask);
            got.reserve(want.size());
        }
        mem::resetWindow();
        size_t maxPiece = 0;
        ws::writeMaskedFrame(ws::OP_TEXT, (const uint8_t*)payload.data(), len, mask, [&](const uint8_t* p, size_t n) {
            if (n > maxPiece) maxPiece = n;
            got.append((const char*)p, n);                          // capacity reserved above: no allocation
        });
        TEST_ASSERT_EQUAL_MESSAGE(0, mem::count, "writeMaskedFrame must not allocate");
        TEST_ASSERT_TRUE_MESSAGE(want == got, "bytes must equal encodeFrame");
        TEST_ASSERT_TRUE(maxPiece <= 1024);
    }
}
void test_base64_append_equals_base64_encode() {
    for (size_t len = 0; len < 20; len++) {
        uint8_t d[20];
        for (size_t i = 0; i < len; i++) d[i] = (uint8_t)(i * 37 + 11);
        std::string a = "x";
        base64Append(a, d, len);
        TEST_ASSERT_TRUE(a == "x" + base64Encode(d, len));
    }
}

// ================================================================ the streamed `text` field is the escaped structuredContent
class NastyPlatform : public FakePlatform {
public:
    PlatformInfo get() override {
        PlatformInfo p = FakePlatform::get();
        p.wifi_ssid = "lab\"net\\x\ny\tz\r\b\f/end";          // quote, backslash, newline, tab, CR, BS, FF, slash
        return p;
    }
};
void test_text_field_equals_the_compact_structured_content_for_nasty_strings() {
    NastyPlatform np;
    S->setPlatform(&np);
    handle(callReq("psu_info"));
    mem::Pause p;
    JsonDocument v;
    TEST_ASSERT_FALSE(deserializeJson(v, C.body));
    std::string compact;
    serializeJson(v["result"]["structuredContent"], compact);
    TEST_ASSERT_EQUAL_STRING(compact.c_str(), v["result"]["content"][0]["text"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("lab\"net\\x\ny\tz\r\b\f/end", v["result"]["structuredContent"]["wifi"]["ssid"].as<const char*>());
    // and byte-identical to what the old implementation produced for this document: text = serialize(structured) as a string value
    JsonDocument old;
    old["text"] = compact;
    std::string oldText;
    serializeJson(old["text"], oldText);                        // the JSON string literal of `compact`
    TEST_ASSERT_TRUE(C.body.find(oldText) != std::string::npos);
}

// ================================================================ MQTT publish path (P1b): payload sizes and allocations
// The largest status document the controller can produce: a finished charge job (all job fields) with EVERY cutoff armed (psu_start
// arms all five while psu_charge arms three, so this is a superset of both), 125 V / 22 A values, longest strings, widest numbers.
static PsuStatus worstCaseStatus() {
    PsuStatus s;
    s.v_set = 125.0; s.i_set = 22.0; s.v_out = 124.99; s.i_out = 21.99; s.p_out = 1499.9;
    s.output_on = true; s.mode = "CV"; s.fault = 6; s.fault_name = "unknown"; s.on_time_s = 4294967295u;
    s.v_in = 140.0; s.temp_c = -12.3; s.charge_mah = 4294967295u; s.energy_mwh = 4294967295u;
    s.protection_known = true; s.ovp_v = 130.0; s.ocp_a = 23.0; s.lease_remaining_s = 3630; s.link_ok = true; s.link_age_ms = 1999;
    s.uptime_s = 4294967295u; s.wifi_rssi = -100; s.fw_version = "0.3.1";
    s.energy_wh = 99999.12345; s.charge_ah = 99999.12345; s.stop_reason = "taper_complete"; s.stop_uptime_s = 4294967295u;
    ArmedCutoffs& c = s.cutoffs;
    c.max_voltage = true; c.max_voltage_cv = 12600; c.min_current = true; c.min_current_ca = 2200;
    c.min_current_after_s = 86400; c.min_current_hold_s = 600; c.max_time = true; c.max_time_s = 86400;
    c.max_energy = true; c.max_energy_wh = 123456.789; c.max_charge = true; c.max_charge_ah = 12345.6789;
    JobStatus& j = s.job;
    j.type = JobType::Charge; j.state = JobState::Aborted; j.elapsed_s = 86400; j.reason = "max_voltage_cutoff"; j.phase = "taper";
    j.cv_v = 125.0; j.cc_a = 22.0; j.cutoff_a = 22.0; j.charge_ah = 99999.12345; j.energy_wh = 99999.12345; j.max_time_s = 86400;
    return s;
}
void test_worst_case_status_fits_the_mqtt_buffer_with_margin() {
    PsuStatus s = worstCaseStatus();
    char big[4096];
    size_t n = statusPayload(s, big, sizeof big);
    TEST_ASSERT_TRUE(n > 0);
    char msg[160];
    snprintf(msg, sizeof msg, "worst-case status = %zu B, buffer %zu B, longest topic %zu B", n, (size_t)MQTT_BUFFER_BYTES, (size_t)MQTT_MAX_TOPIC_BYTES);
    TEST_MESSAGE(msg);
    TEST_ASSERT_TRUE_MESSAGE(n > 800, "the worst case must really be bigger than an idle status");
    TEST_ASSERT_TRUE_MESSAGE(mqttPacketFits(MQTT_MAX_TOPIC_BYTES, n), msg);
    TEST_ASSERT_TRUE_MESSAGE(MQTT_MAX_TOPIC_BYTES + n + 7 <= MQTT_BUFFER_BYTES * 3 / 4, "at least 25 % margin over the measured worst case");
    TEST_ASSERT_TRUE_MESSAGE(n > 768, "the old 768 B buffer could not carry it (this is the bug being fixed)");
}
void test_the_retained_status_carries_the_ota_state_and_still_fits_with_margin() {
    PsuStatus s = worstCaseStatus();
    OtaOverview ov = FO.overview();
    char big[4096], plain[4096];
    size_t withOta = statusPayload(s, big, sizeof big, nullptr, &ov);
    size_t without = statusPayload(s, plain, sizeof plain);
    char msg[160];
    snprintf(msg, sizeof msg, "worst-case status with OTA = %zu B (without %zu B), buffer %zu B", withOta, without, (size_t)MQTT_BUFFER_BYTES);
    TEST_MESSAGE(msg);
    TEST_ASSERT_TRUE(withOta > without);
    TEST_ASSERT_TRUE_MESSAGE(MQTT_MAX_TOPIC_BYTES + withOta + 7 <= MQTT_BUFFER_BYTES * 3 / 4, msg);
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, std::string(big, withOta)));
    TEST_ASSERT_EQUAL_STRING("pending_verify", d["ota"]["state"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("10.20.30-rollbacktest.1234567890", d["ota"]["available"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("rolled_back|crypto_self_check_failed|10.20.30-rollbacktest.1234567890", d["ota"]["last_result"].as<const char*>());
    TEST_ASSERT_EQUAL_MESSAGE(3, d["ota"].size(), "state, last_result, available: the retained status stays small");
    JsonDocument q; deserializeJson(q, std::string(plain, without));
    TEST_ASSERT_TRUE_MESSAGE(q["ota"].isNull(), "no OTA service: the status document is byte-identical to before");
    OtaOverview idle; strcpy(idle.state, "idle");
    size_t n = statusPayload(s, big, sizeof big, nullptr, &idle);
    JsonDocument e; deserializeJson(e, std::string(big, n));
    TEST_ASSERT_TRUE(e["ota"]["available"].isNull());
}
// esp-device-core 0.3.0 appends the identity (device_id, device_name, product, chip, board, rssi, config_hash, last_crash) to this document,
// but only when the result fits one packet: the product's document must stay within MQTT_STATUS_PRODUCT_BUDGET (1537 B) in the worst case.
void test_worst_case_status_stays_within_the_product_budget_so_the_identity_is_always_added() {
    PsuStatus s = worstCaseStatus();
    s.fw_version = "10.20.30-rollbacktest.1234567890";
    OtaOverview ov = FO.overview();
    static char buf[MQTT_BUFFER_BYTES];
    size_t n = statusPayload(s, buf, sizeof buf, nullptr, &ov);
    char msg[160];
    snprintf(msg, sizeof msg, "worst-case status %zu B, product budget %zu B", n, (size_t)MQTT_STATUS_PRODUCT_BUDGET);
    TEST_MESSAGE(msg);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL(1537, (int)MQTT_STATUS_PRODUCT_BUDGET);
    TEST_ASSERT_TRUE_MESSAGE(n <= MQTT_STATUS_PRODUCT_BUDGET, msg);
    // and the identity really goes on, with the longest values the library allows and this product's names
    PlatformInfo p;
    for (int i = 0; i < 6; i++) p.wifi_mac[i] = 0xab;
    p.wifi_mac_valid = true; p.chip = "esp32c3"; p.config_hash = std::string(64, 'f'); p.wifi_rssi = -100;
    p.device_name = std::string(32, 'n');
    p.last_crash_summary = "{\"reason\":\"interrupt-watchdog\",\"exc\":\"Interrupt wdt timeout on CPU0\",\"pc\":\"0x42001234\"}";
    registerPsuProduct();                               // what the firmware does first in setup()
    StatusIdentity id = statusIdentity(p, deviceRegistry().profile());
    size_t m = statusAppendIdentity(buf, n, sizeof buf, id);
    TEST_ASSERT_TRUE_MESSAGE(m > n, "identity appended");
    TEST_ASSERT_TRUE(mqttPacketFits(MQTT_MAX_TOPIC_BYTES, m));
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, std::string(buf, m)));
    TEST_ASSERT_EQUAL_STRING("zk10022b-psu", d["product"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("esp32-c3-devkitm-1", d["board"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("esp32c3", d["chip"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("ab:ab:ab:ab:ab:ab", d["device_id"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("interrupt-watchdog", d["last_crash"]["reason"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("pending_verify", d["ota"]["state"].as<const char*>());   // the product's keys are untouched
}
void test_a_real_idle_status_fits_comfortably() {
    R->ctl.refresh();
    char buf[4096];
    size_t n = statusPayload(R->ctl.status(), buf, sizeof buf);
    TEST_ASSERT_TRUE(n > 400 && n < MQTT_BUFFER_BYTES);
}
void test_status_too_big_for_the_buffer_is_reported_as_zero_not_truncated() {
    PsuStatus s = worstCaseStatus();
    char small[300];
    TEST_ASSERT_EQUAL(0, statusPayload(s, small, sizeof small));
}
// NOTE: the tracking operator new above does not see ArduinoJson, which allocates with malloc. The publish-path scratch documents are
// therefore measured by handing them an explicit tracking ArduinoJson allocator (the payload functions take an optional one).
class TrackedJsonAlloc : public ArduinoJson::Allocator {
public:
    void* allocate(size_t n) override { return mem::alloc(n); }
    void deallocate(void* p) override { mem::release(p); }
    void* reallocate(void* p, size_t n) override {
        void* q = mem::alloc(n);
        if (p) {
            size_t old = ((mem::Hdr*)p - 1)->size;
            memcpy(q, p, old < n ? old : n);
            mem::release(p);
        }
        return q;
    }
};
void test_publish_path_allocations_are_small_and_bounded() {
    PsuStatus s = worstCaseStatus();
    static char out[MQTT_BUFFER_BYTES];                  // the fixed buffer the glue owns: allocated once, outside the measurement
    Sample smp; smp.seq = 99; smp.t_ms = 1000; smp.v_out = 12500; smp.i_out = 2200; smp.p_out = 15000; smp.flags = 1; smp.fault = 0;
    TrackedJsonAlloc ta;
    mem::resetWindow();
    const size_t base = mem::live;
    size_t n = statusPayload(s, out, sizeof out, &ta);
    size_t statusMax = mem::maxSingle, statusPeak = mem::peak - base;
    TEST_ASSERT_EQUAL_MESSAGE(base, mem::live, "the scratch document must be freed");
    // the same publish with the OTA object (fw 0.4.0): still one small document, freed afterwards
    const OtaOverview ov = FO.overview();
    mem::resetWindow();
    size_t nOta = statusPayload(s, out, sizeof out, &ta, &ov);
    size_t otaMax = mem::maxSingle, otaPeak = mem::peak - base;
    TEST_ASSERT_EQUAL_MESSAGE(base, mem::live, "the scratch document (with ota) must be freed");
    char otaMsg[160];
    snprintf(otaMsg, sizeof otaMsg, "status with ota %zu B: max single alloc %zu, peak %zu", nOta, otaMax, otaPeak);
    TEST_MESSAGE(otaMsg);
    TEST_ASSERT_TRUE(nOta > n);
    TEST_ASSERT_TRUE_MESSAGE(otaMax <= 4096, otaMsg);
    TEST_ASSERT_TRUE_MESSAGE(otaPeak <= 8192, otaMsg);
    mem::resetWindow();
    size_t m = telemetryPayload(smp, "1234abcd", 1700000000000ULL, out, sizeof out);
    size_t teleMax = mem::maxSingle, telePeak = mem::peak - base;
    char msg[200];
    snprintf(msg, sizeof msg, "status %zu B: max single alloc %zu, peak %zu; telemetry %zu B: max single %zu, peak %zu", n, statusMax, statusPeak, m, teleMax, telePeak);
    TEST_MESSAGE(msg);
    TEST_ASSERT_TRUE(n > 0 && m > 0);
    TEST_ASSERT_TRUE_MESSAGE(statusMax > 0, "the tracking allocator must really see the document (else this test proves nothing)");
    TEST_ASSERT_TRUE_MESSAGE(statusMax <= 4096, msg);
    TEST_ASSERT_TRUE_MESSAGE(statusPeak <= 8192, msg);
    // On the 64-bit host an ArduinoJson pool is 4096 B (128 slots x 32 B); on the 32-bit ESP32-C3 it is 1024 B (128 x 8 B).
    TEST_ASSERT_EQUAL_MESSAGE(0, mem::count, "telemetry is hand formatted: no allocation at all per sample");
    TEST_ASSERT_EQUAL(0, teleMax);
    TEST_ASSERT_EQUAL(0, telePeak);
}
void test_publisher_itself_never_allocates() {
    static char out[MQTT_BUFFER_BYTES];
    MqttPublisher pub;
    pub.nextTelemetry(R->ctl.ring(), "1234abcd", 1700000000000ULL, (uint32_t)R->ctl.nowMs(), out, sizeof out);   // warm-up, consumes the seq
    R->run(1000);
    mem::resetWindow();
    size_t n = pub.nextTelemetry(R->ctl.ring(), "1234abcd", 1700000000000ULL, (uint32_t)R->ctl.nowMs(), out, sizeof out);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_MESSAGE(0, mem::count, "operator new must not be used per publish (the JSON scratch is measured above)");
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_budget_tools_list);
    RUN_TEST(test_budget_recent_samples_200_rows);
    RUN_TEST(test_budget_psu_info);
    RUN_TEST(test_budget_psu_info_with_a_worst_case_crash_record);
    RUN_TEST(test_budget_psu_status);
    RUN_TEST(test_budget_psu_limits);
    RUN_TEST(test_budget_initialize);
    RUN_TEST(test_budget_ota_tools);
    RUN_TEST(test_the_retained_status_carries_the_ota_state_and_still_fits_with_margin);
    RUN_TEST(test_golden_tools_list);
    RUN_TEST(test_golden_recent_samples);
    RUN_TEST(test_golden_status);
    RUN_TEST(test_golden_limits);
    RUN_TEST(test_golden_tool_error_with_state);
    RUN_TEST(test_golden_rpc_error_with_escapes);
    RUN_TEST(test_default_chunk_is_small_and_a_multiple_of_three);
    RUN_TEST(test_every_frame_of_a_big_reply_is_small);
    RUN_TEST(test_bad_alloc_one_shot_never_escapes_tools_list);
    RUN_TEST(test_bad_alloc_one_shot_never_escapes_samples);
    RUN_TEST(test_bad_alloc_persistent_never_escapes);
    RUN_TEST(test_bad_alloc_does_not_poison_the_session);
    RUN_TEST(test_bad_alloc_while_executing_a_write_tool_does_not_escape);
    RUN_TEST(test_low_memory_guard_refuses_big_requests_with_503_and_writes_nothing);
    RUN_TEST(test_low_memory_guard_never_blocks_output_off);
    RUN_TEST(test_low_memory_guard_does_not_answer_notifications);
    RUN_TEST(test_no_guard_by_default_and_guard_at_threshold_is_ok);
    RUN_TEST(test_psu_info_reports_largest_free_block);
    RUN_TEST(test_ws_masked_frame_written_in_pieces_equals_encodeFrame_without_allocating);
    RUN_TEST(test_base64_append_equals_base64_encode);
    RUN_TEST(test_text_field_equals_the_compact_structured_content_for_nasty_strings);
    RUN_TEST(test_worst_case_status_fits_the_mqtt_buffer_with_margin);
    RUN_TEST(test_worst_case_status_stays_within_the_product_budget_so_the_identity_is_always_added);
    RUN_TEST(test_a_real_idle_status_fits_comfortably);
    RUN_TEST(test_status_too_big_for_the_buffer_is_reported_as_zero_not_truncated);
    RUN_TEST(test_publish_path_allocations_are_small_and_bounded);
    RUN_TEST(test_publisher_itself_never_allocates);
    return UNITY_END();
}
