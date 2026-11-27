#include <unity.h>
#include <ArduinoJson.h>
#include <memory>
#include <string>
#include <vector>
#include "edc/base64.h"
#include "sim_rig.h"
#include "edc/tunnel_session.h"
#include "psu_mcp_server.h"

static std::unique_ptr<SimRig> R;
// Legacy provisioned caps (20 V / 5 A, what units configured before v0.3.0 keep): this suite exercises the cap logic with them.
// The new 125 V / 22 A / 1500 W defaults and the input/power limits are covered in test_limits and test_memory.
static PsuLimits legacy() { PsuLimits l; l.max_vset_cv = 2000; l.max_iset_ca = 500; return l; }
static std::unique_ptr<PsuMcpServer> S;
static std::unique_ptr<TunnelSession> T;
static std::vector<std::string> out;

static void build(size_t chunk = TunnelSession::kDefaultChunkBytes) {
    T.reset(); S.reset(); R.reset(new SimRig(legacy()));
    S.reset(new PsuMcpServer(R->ctl));
    out.clear();
    R->ctl.begin(); R->run(1200);
    T.reset(new TunnelSession(*S, [](const std::string& f) { out.push_back(f); }, chunk));
}
void setUp() { build(); }
void tearDown() {}

// ---- helpers ----
static std::string b64(const std::string& s) { return base64Encode((const uint8_t*)s.data(), s.size()); }
static std::string reqFrame(uint64_t id, const char* method, const char* path, const std::string* body) {
    JsonDocument d;
    d["t"] = "req"; d["id"] = id; d["m"] = method; d["p"] = path;
    d["h"]["Content-Type"][0] = "application/json";
    if (body) d["d"] = b64(*body);
    std::string s; serializeJson(d, s); return s;
}
static void send(const std::string& frame) { T->onFrame(frame.data(), frame.size()); }
static void post(uint64_t id, const std::string& jsonBody, const char* path = "/mcp") {
    send(reqFrame(id, "POST", path, &jsonBody));
}
static JsonDocument parse(const std::string& f) {
    JsonDocument d; DeserializationError e = deserializeJson(d, f);
    TEST_ASSERT_FALSE_MESSAGE(e, f.c_str());
    return d;
}
struct Reply {
    int status = 0;
    JsonDocument head;
    std::string body;
    int dataFrames = 0;
    bool ended = false;
    uint64_t id = 0;
};
// Collects frames for `id`, asserting the head -> data* -> end ordering.
static Reply collect(uint64_t id) {
    Reply r; r.id = id;
    TEST_ASSERT_TRUE_MESSAGE(out.size() >= 2, "need at least head + end");
    int state = 0;   // 0 expect head, 1 data/end
    for (auto& f : out) {
        JsonDocument d = parse(f);
        TEST_ASSERT_EQUAL_UINT64(id, d["id"].as<uint64_t>());
        const char* t = d["t"].as<const char*>();
        if (state == 0) {
            TEST_ASSERT_EQUAL_STRING("head", t);
            r.status = d["s"].as<int>();
            r.head = d;
            state = 1;
        } else if (strcmp(t, "data") == 0) {
            TEST_ASSERT_FALSE(r.ended);
            std::string chunk;
            TEST_ASSERT_TRUE(base64Decode(d["d"].as<const char*>(), strlen(d["d"].as<const char*>()), chunk));
            r.body += chunk;
            r.dataFrames++;
        } else {
            TEST_ASSERT_EQUAL_STRING("end", t);
            TEST_ASSERT_FALSE(r.ended);
            r.ended = true;
        }
        TEST_ASSERT_TRUE_MESSAGE(f.find('\n') == std::string::npos, "frame must be one line");
    }
    TEST_ASSERT_TRUE_MESSAGE(r.ended, "response must be terminated by an end frame");
    return r;
}

// ================================================================ base64
void test_b64_rfc4648_vectors() {
    struct { const char* in; const char* enc; } v[] = {{"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"},
                                                      {"foob", "Zm9vYg=="}, {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}};
    for (auto& c : v) {
        TEST_ASSERT_EQUAL_STRING(c.enc, b64(c.in).c_str());
        std::string dec;
        TEST_ASSERT_TRUE(base64Decode(c.enc, strlen(c.enc), dec));
        TEST_ASSERT_EQUAL_STRING(c.in, dec.c_str());
        TEST_ASSERT_EQUAL((long)strlen(c.in), (long)base64DecodedSize(c.enc, strlen(c.enc)));
    }
}
void test_b64_binary_roundtrip_and_alphabet() {
    std::string bin;
    for (int i = 0; i < 256; i++) bin.push_back((char)i);
    std::string e = b64(bin), d;
    TEST_ASSERT_TRUE(base64Decode(e.data(), e.size(), d));
    TEST_ASSERT_TRUE(d == bin);
    TEST_ASSERT_EQUAL_STRING("+/+/", b64(std::string("\xFB\xFF\xBF", 3)).c_str());   // standard alphabet, not URL-safe
}
void test_b64_rejects_malformed() {
    std::string d;
    TEST_ASSERT_FALSE(base64Decode("Zm9v!A==", 8, d));      // bad char
    TEST_ASSERT_FALSE(base64Decode("Zm9", 3, d));           // bad length
    TEST_ASSERT_FALSE(base64Decode("Zg=A", 4, d));          // data after padding
    TEST_ASSERT_FALSE(base64Decode("=Zg=", 4, d));          // leading padding
    TEST_ASSERT_FALSE(base64Decode("Zm9v-_8=", 8, d));      // url-safe alphabet not accepted
    TEST_ASSERT_FALSE(base64Decode("Zg==Zg==", 8, d));      // padding mid-string
    TEST_ASSERT_EQUAL((long)-1, (long)base64DecodedSize("Zm9", 3));
}

// ================================================================ routing
void test_post_mcp_ping_streams_head_data_end() {
    post(7, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
    Reply r = collect(7);
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL_STRING("application/json", r.head["h"]["Content-Type"][0].as<const char*>());
    TEST_ASSERT_EQUAL(1, r.dataFrames);
    JsonDocument b = parse(r.body);
    TEST_ASSERT_EQUAL_STRING("2.0", b["jsonrpc"].as<const char*>());
    TEST_ASSERT_EQUAL(1, b["id"].as<int>());
    TEST_ASSERT_TRUE(b["result"].is<JsonObject>());
    TEST_ASSERT_EQUAL(3, out.size());
}
void test_head_headers_are_map_of_arrays() {
    post(1, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
    JsonDocument h = parse(out[0]);
    TEST_ASSERT_TRUE(h["h"].is<JsonObject>());
    TEST_ASSERT_TRUE(h["h"]["Content-Type"].is<JsonArray>());
}
void test_query_string_and_subpath_routing() {
    for (const char* p : {"/mcp", "/mcp?session=1", "/mcp/", "/mcp/x"}) {
        out.clear();
        post(9, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}", p);
        TEST_ASSERT_EQUAL_MESSAGE(200, collect(9).status, p);
    }
}
void test_other_paths_are_404() {
    for (const char* p : {"/", "/mcpx", "/health", "/MCP", "/foo/mcp", ""}) {
        out.clear();
        post(4, "{}", p);
        TEST_ASSERT_EQUAL_MESSAGE(404, collect(4).status, p);
    }
}
void test_tool_call_through_tunnel() {
    post(11, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"psu_status\"}}");
    Reply r = collect(11);
    TEST_ASSERT_EQUAL(200, r.status);
    JsonDocument b = parse(r.body);
    TEST_ASSERT_FALSE(b["result"]["isError"].as<bool>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 12.0, b["result"]["structuredContent"]["v_set"].as<double>());
}
void test_safety_rejection_through_tunnel_is_http_200_iserror() {
    post(12, "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"psu_set_voltage\",\"arguments\":{\"volts\":21}}}");
    Reply r = collect(12);
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_TRUE(parse(r.body)["result"]["isError"].as<bool>());
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_notification_is_202_no_data() {
    post(21, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    Reply r = collect(21);
    TEST_ASSERT_EQUAL(202, r.status);
    TEST_ASSERT_EQUAL(0, r.dataFrames);
    TEST_ASSERT_EQUAL(2, out.size());
}
void test_get_is_405_with_allow_post() {
    send(reqFrame(31, "GET", "/mcp", nullptr));
    Reply r = collect(31);
    TEST_ASSERT_EQUAL(405, r.status);
    TEST_ASSERT_EQUAL_STRING("POST", r.head["h"]["Allow"][0].as<const char*>());
    TEST_ASSERT_EQUAL(0, r.dataFrames);
}
void test_delete_is_200_empty() {
    send(reqFrame(32, "DELETE", "/mcp", nullptr));
    Reply r = collect(32);
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL(0, r.dataFrames);
    TEST_ASSERT_EQUAL(0, r.body.size());
}
void test_other_methods_and_get_other_path_are_404() {
    send(reqFrame(33, "PUT", "/mcp", nullptr));
    TEST_ASSERT_EQUAL(404, collect(33).status);
    out.clear();
    send(reqFrame(34, "GET", "/other", nullptr));
    TEST_ASSERT_EQUAL(404, collect(34).status);
}
void test_bad_json_is_400_with_jsonrpc_error() {
    post(41, "{not json");
    Reply r = collect(41);
    TEST_ASSERT_EQUAL(400, r.status);
    TEST_ASSERT_EQUAL(-32700, parse(r.body)["error"]["code"].as<int>());
}
void test_missing_body_is_400() {
    send(reqFrame(42, "POST", "/mcp", nullptr));
    TEST_ASSERT_EQUAL(400, collect(42).status);
}
void test_invalid_base64_is_400() {
    send("{\"t\":\"req\",\"id\":43,\"m\":\"POST\",\"p\":\"/mcp\",\"h\":{},\"d\":\"!!!notbase64!!!\"}");
    TEST_ASSERT_EQUAL(400, collect(43).status);
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_oversized_body_is_413_exactly_above_16kib() {
    std::string big(16 * 1024 + 1, 'a');
    post(51, big);
    TEST_ASSERT_EQUAL(413, collect(51).status);
    out.clear();
    std::string edge(16 * 1024, ' ');                       // exactly 16 KiB: accepted by the size gate, then 400 (not JSON)
    post(52, edge);
    TEST_ASSERT_EQUAL(400, collect(52).status);
}
void test_large_response_is_chunked_in_order() {
    build(64);                                              // tiny chunks so a normal reply spans many frames
    R->run(20000);
    out.clear();
    post(61, "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{\"name\":\"psu_recent_samples\",\"arguments\":{\"count\":100}}}");
    Reply r = collect(61);
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_TRUE(r.dataFrames >= 5);
    for (size_t i = 1; i + 1 < out.size(); i++) {
        JsonDocument d = parse(out[i]);
        std::string chunk;
        TEST_ASSERT_TRUE(base64Decode(d["d"].as<const char*>(), strlen(d["d"].as<const char*>()), chunk));
        TEST_ASSERT_TRUE(chunk.size() <= 64);
        if (i + 2 < out.size()) TEST_ASSERT_EQUAL(64, chunk.size());   // all but the last chunk are full
    }
    JsonDocument b = parse(r.body);                         // reassembled body is the complete valid JSON-RPC reply
    TEST_ASSERT_EQUAL(100, b["result"]["structuredContent"]["samples"].size());
}
void test_default_chunk_size_is_small_for_the_esp32_heap() {
    // was 32 KiB; 1536 raw bytes = 2048 base64 chars per data frame (wire allows up to 32 KiB, many small frames are valid)
    TEST_ASSERT_EQUAL(1536, TunnelSession::kDefaultChunkBytes);
    TEST_ASSERT_EQUAL(16384, TunnelSession::kMaxBodyBytes);
}
void test_unknown_cancel_and_garbage_frames_are_ignored() {
    send("{\"t\":\"cancel\",\"id\":5}");
    send("{\"t\":\"something-new\",\"id\":5}");
    send("not json at all");
    send("{\"t\":\"req\"}");                                // no id: nothing to answer
    send("[]");
    send("");
    send("{\"t\":\"req\",\"id\":\"x\",\"m\":\"POST\",\"p\":\"/mcp\"}");   // id not an integer
    TEST_ASSERT_EQUAL(0, out.size());
}
void test_id_above_2_pow_53_is_preserved_exactly() {
    uint64_t id = 9007199254740993ULL;
    post(id, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
    Reply r = collect(id);
    TEST_ASSERT_EQUAL_UINT64(id, r.id);
    TEST_ASSERT_TRUE(out[0].find("9007199254740993") != std::string::npos);
}
void test_interleaved_requests_keep_their_ids() {
    post(100, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}");
    size_t n1 = out.size();
    post(101, "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    TEST_ASSERT_EQUAL(3, n1);
    TEST_ASSERT_EQUAL(5, out.size());
    TEST_ASSERT_EQUAL_UINT64(100, parse(out[0])["id"].as<uint64_t>());
    TEST_ASSERT_EQUAL_UINT64(101, parse(out[3])["id"].as<uint64_t>());
}
void test_gateway_style_frame_with_extra_headers_and_utf8_body() {
    // request headers are accepted and ignored; body contains non-ASCII text
    std::string body = "{\"jsonrpc\":\"2.0\",\"id\":\"\xC3\xA9\",\"method\":\"ping\"}";
    std::string frame = "{\"t\":\"req\",\"id\":77,\"m\":\"POST\",\"p\":\"/mcp\",\"h\":{\"Accept\":[\"application/json\",\"text/event-stream\"],\"X-Forwarded-For\":[\"1.2.3.4\"]},\"d\":\"" + b64(body) + "\"}";
    send(frame);
    Reply r = collect(77);
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL_STRING("\xC3\xA9", parse(r.body)["id"].as<const char*>());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_b64_rfc4648_vectors);
    RUN_TEST(test_b64_binary_roundtrip_and_alphabet);
    RUN_TEST(test_b64_rejects_malformed);
    RUN_TEST(test_post_mcp_ping_streams_head_data_end);
    RUN_TEST(test_head_headers_are_map_of_arrays);
    RUN_TEST(test_query_string_and_subpath_routing);
    RUN_TEST(test_other_paths_are_404);
    RUN_TEST(test_tool_call_through_tunnel);
    RUN_TEST(test_safety_rejection_through_tunnel_is_http_200_iserror);
    RUN_TEST(test_notification_is_202_no_data);
    RUN_TEST(test_get_is_405_with_allow_post);
    RUN_TEST(test_delete_is_200_empty);
    RUN_TEST(test_other_methods_and_get_other_path_are_404);
    RUN_TEST(test_bad_json_is_400_with_jsonrpc_error);
    RUN_TEST(test_missing_body_is_400);
    RUN_TEST(test_invalid_base64_is_400);
    RUN_TEST(test_oversized_body_is_413_exactly_above_16kib);
    RUN_TEST(test_large_response_is_chunked_in_order);
    RUN_TEST(test_default_chunk_size_is_small_for_the_esp32_heap);
    RUN_TEST(test_unknown_cancel_and_garbage_frames_are_ignored);
    RUN_TEST(test_id_above_2_pow_53_is_preserved_exactly);
    RUN_TEST(test_interleaved_requests_keep_their_ids);
    RUN_TEST(test_gateway_style_frame_with_extra_headers_and_utf8_body);
    return UNITY_END();
}
