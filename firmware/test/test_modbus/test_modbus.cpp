#include <unity.h>
#include <cstring>
#include <deque>
#include <vector>
#include "modbus_rtu.h"
#include "zk_regs.h"

using namespace modbus;

// ---- independent bitwise CRC16/Modbus reference (so the table-free impl is cross-checked) ----
static uint16_t refCrc(const std::vector<uint8_t>& d) {
    uint16_t crc = 0xFFFF;
    for (uint8_t b : d) {
        crc ^= b;
        for (int i = 0; i < 8; i++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return crc;
}
static std::vector<uint8_t> withCrc(std::vector<uint8_t> d) {
    uint16_t c = refCrc(d);
    d.push_back(c & 0xFF);
    d.push_back(c >> 8);
    return d;
}

struct FakeClock : IClock {
    uint64_t t = 0;
    std::vector<uint32_t> sleeps;
    uint64_t nowMs() override { return t; }
    void sleepMs(uint32_t ms) override { t += ms; sleeps.push_back(ms); }
};

// Scripted transport: replays queued responses; empty vector = timeout.
struct ScriptedTransport : IModbusTransport {
    std::deque<std::vector<uint8_t>> responses;
    std::vector<std::vector<uint8_t>> requests;
    size_t transact(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t cap, uint32_t) override {
        requests.emplace_back(req, req + reqLen);
        if (responses.empty()) return 0;
        auto r = responses.front();
        responses.pop_front();
        if (r.size() > cap) r.resize(cap);
        memcpy(resp, r.data(), r.size());
        return r.size();
    }
};

static std::vector<uint8_t> readResp(std::vector<uint16_t> regs) {
    std::vector<uint8_t> d{1, 3, (uint8_t)(regs.size() * 2)};
    for (uint16_t r : regs) { d.push_back(r >> 8); d.push_back(r & 0xFF); }
    return withCrc(d);
}

void setUp() {}
void tearDown() {}

// ---------------------------------------------------------------- CRC / frames
void test_crc16_check_string() {
    const uint8_t s[] = {'1','2','3','4','5','6','7','8','9'};
    TEST_ASSERT_EQUAL_HEX16(0x4B37, crc16(s, 9));   // standard CRC-16/MODBUS check value
}
void test_crc16_matches_reference() {
    std::vector<uint8_t> d{1, 0x10, 0, 0x12, 0, 1, 2, 0, 1};
    TEST_ASSERT_EQUAL_HEX16(refCrc(d), crc16(d.data(), d.size()));
}
void test_build_read_vector() {
    uint8_t f[16];
    size_t n = buildReadHolding(1, 0x0000, 1, f, sizeof f);
    const uint8_t exp[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x01, 0x84, 0x0A};
    TEST_ASSERT_EQUAL(8, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(exp, f, 8);
}
void test_build_read_rejects_small_buffer_and_bad_count() {
    uint8_t f[4];
    TEST_ASSERT_EQUAL(0, buildReadHolding(1, 0, 1, f, sizeof f));
    uint8_t g[16];
    TEST_ASSERT_EQUAL(0, buildReadHolding(1, 0, 0, g, sizeof g));
    TEST_ASSERT_EQUAL(0, buildReadHolding(1, 0, 126, g, sizeof g));
}
void test_build_fc16_write_0x12() {
    uint8_t f[16];
    uint16_t v = 1;
    size_t n = buildWriteMultiple(1, zk::REG_OUTPUT, &v, 1, f, sizeof f);
    auto exp = withCrc({0x01, 0x10, 0x00, 0x12, 0x00, 0x01, 0x02, 0x00, 0x01});
    TEST_ASSERT_EQUAL(11, n);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(exp.data(), f, 11);
}
void test_parse_read_value_1200() {
    auto r = readResp({1200});
    TEST_ASSERT_EQUAL_HEX8(0x04, r[3]);
    TEST_ASSERT_EQUAL_HEX8(0xB0, r[4]);
    uint16_t out = 0; uint8_t exc = 0;
    TEST_ASSERT_EQUAL(Status::Ok, parseReadResponse(r.data(), r.size(), 1, 1, &out, &exc));
    TEST_ASSERT_EQUAL_UINT16(1200, out);
}
void test_parse_read_multi() {
    auto r = readResp({1, 2, 0xFFFF});
    uint16_t out[3]; uint8_t exc;
    TEST_ASSERT_EQUAL(Status::Ok, parseReadResponse(r.data(), r.size(), 1, 3, out, &exc));
    TEST_ASSERT_EQUAL_UINT16(0xFFFF, out[2]);
}
void test_parse_exception() {
    auto r = withCrc({0x01, 0x83, 0x02});
    uint16_t out; uint8_t exc = 0;
    TEST_ASSERT_EQUAL(Status::Exception, parseReadResponse(r.data(), r.size(), 1, 1, &out, &exc));
    TEST_ASSERT_EQUAL_UINT8(2, exc);
}
void test_parse_crc_error() {
    auto r = readResp({1200});
    r[r.size() - 1] ^= 0x55;
    uint16_t out; uint8_t exc;
    TEST_ASSERT_EQUAL(Status::CrcError, parseReadResponse(r.data(), r.size(), 1, 1, &out, &exc));
}
void test_parse_wrong_slave_function_length() {
    uint16_t out[2]; uint8_t exc;
    auto wrongSlave = withCrc({2, 3, 2, 4, 0xB0});
    TEST_ASSERT_EQUAL(Status::BadResponse, parseReadResponse(wrongSlave.data(), wrongSlave.size(), 1, 1, out, &exc));
    auto wrongFc = withCrc({1, 4, 2, 4, 0xB0});
    TEST_ASSERT_EQUAL(Status::BadResponse, parseReadResponse(wrongFc.data(), wrongFc.size(), 1, 1, out, &exc));
    auto r = readResp({1});
    TEST_ASSERT_EQUAL(Status::BadResponse, parseReadResponse(r.data(), r.size(), 1, 2, out, &exc)); // asked for 2
    TEST_ASSERT_EQUAL(Status::BadResponse, parseReadResponse(r.data(), 3, 1, 1, out, &exc));         // truncated
    TEST_ASSERT_EQUAL(Status::Timeout, parseReadResponse(r.data(), 0, 1, 1, out, &exc));
}
void test_parse_write_response() {
    auto ok = withCrc({1, 0x10, 0x00, 0x12, 0x00, 0x01});
    uint8_t exc = 0;
    TEST_ASSERT_EQUAL(Status::Ok, parseWriteResponse(ok.data(), ok.size(), 1, 0x12, 1, &exc));
    TEST_ASSERT_EQUAL(Status::BadResponse, parseWriteResponse(ok.data(), ok.size(), 1, 0x13, 1, &exc));
    auto ex = withCrc({1, 0x90, 0x02});
    TEST_ASSERT_EQUAL(Status::Exception, parseWriteResponse(ex.data(), ex.size(), 1, 0x12, 1, &exc));
    TEST_ASSERT_EQUAL_UINT8(2, exc);
}

// ---------------------------------------------------------------- master
static ModbusMaster mk(ScriptedTransport& t, FakeClock& c, bool prot = false) {
    return ModbusMaster(t, c, 1, 100, 30, prot);
}
void test_master_read_ok() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    t.responses.push_back(readResp({1200}));
    uint16_t v = 0;
    TEST_ASSERT_EQUAL(Status::Ok, m.readHolding(0, 1, &v));
    TEST_ASSERT_EQUAL_UINT16(1200, v);
    TEST_ASSERT_EQUAL(1, t.requests.size());
    const uint8_t exp[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x01, 0x84, 0x0A};
    TEST_ASSERT_EQUAL_HEX8_ARRAY(exp, t.requests[0].data(), 8);
}
void test_master_retries_crc_error_then_succeeds() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    auto bad = readResp({1200}); bad.back() ^= 1;
    t.responses = {bad, readResp({1200})};
    uint16_t v = 0;
    TEST_ASSERT_EQUAL(Status::Ok, m.readHolding(0, 1, &v));
    TEST_ASSERT_EQUAL_UINT16(1200, v);
    TEST_ASSERT_EQUAL(2, t.requests.size());
    TEST_ASSERT_EQUAL(1, m.crcErrors());
    TEST_ASSERT_EQUAL(1, c.sleeps.size());
    TEST_ASSERT_TRUE(c.sleeps[0] <= 100);   // spec: retries at most 100 ms apart
}
void test_master_retries_timeout_three_tries_then_fails() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    uint16_t v = 0;
    TEST_ASSERT_EQUAL(Status::Timeout, m.readHolding(0, 1, &v));
    TEST_ASSERT_EQUAL(3, t.requests.size());
    TEST_ASSERT_EQUAL(3, m.timeouts());
    TEST_ASSERT_EQUAL(2, c.sleeps.size());
    for (auto s : c.sleeps) TEST_ASSERT_TRUE(s <= 100);
}
void test_master_single_try_option() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    uint16_t v;
    TEST_ASSERT_EQUAL(Status::Timeout, m.readHolding(0, 1, &v, 1));
    TEST_ASSERT_EQUAL(1, t.requests.size());
    TEST_ASSERT_EQUAL(0, c.sleeps.size());
}
void test_master_exception_not_retried() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    t.responses = {withCrc({1, 0x83, 2}), readResp({5})};
    uint16_t v;
    TEST_ASSERT_EQUAL(Status::Exception, m.readHolding(0x21, 1, &v));
    TEST_ASSERT_EQUAL(2, m.lastException());
    TEST_ASSERT_EQUAL(1, t.requests.size());
}
void test_master_write_sends_fc16_and_checks_ack() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    t.responses = {withCrc({1, 0x10, 0x00, 0x12, 0x00, 0x01})};
    TEST_ASSERT_EQUAL(Status::Ok, m.writeRegister(zk::REG_OUTPUT, 1));
    TEST_ASSERT_EQUAL(1, t.requests.size());
    TEST_ASSERT_EQUAL_HEX8(0x10, t.requests[0][1]);      // FC16, never FC06
    auto exp = withCrc({0x01, 0x10, 0x00, 0x12, 0x00, 0x01, 0x02, 0x00, 0x01});
    TEST_ASSERT_TRUE(exp == t.requests[0]);
}
void test_master_write_single_attempt_no_retry() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);   // no response -> timeout
    TEST_ASSERT_EQUAL(Status::Timeout, m.writeRegister(zk::REG_VSET, 500));
    TEST_ASSERT_EQUAL(1, t.requests.size());
}
void test_allowlist_permits_setpoints_and_output() {
    uint16_t v = 1;
    TEST_ASSERT_TRUE(ModbusMaster::isWriteAllowed(0x0000, &v, 1));
    TEST_ASSERT_TRUE(ModbusMaster::isWriteAllowed(0x0001, &v, 1));
    TEST_ASSERT_TRUE(ModbusMaster::isWriteAllowed(0x0012, &v, 1));
    uint16_t two[2] = {500, 100};
    TEST_ASSERT_TRUE(ModbusMaster::isWriteAllowed(0x0000, two, 2));
}
void test_allowlist_blocks_everything_else() {
    uint16_t v = 1;
    // every address in the 16-bit space except the three allowed ones is refused
    for (uint32_t a = 0; a <= 0xFFFF; a++) {
        bool expectAllowed = (a == 0 || a == 1 || a == 0x12);
        TEST_ASSERT_EQUAL_MESSAGE(expectAllowed, ModbusMaster::isWriteAllowed((uint16_t)a, &v, 1), "addr");
    }
}
void test_allowlist_never_contains_protection_regs() {
    uint16_t v = 1300;
    // 0x53/0x54 are NOT reachable through the generic write path, in any configuration
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(zk::REG_OVP, &v, 1));
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(zk::REG_OCP, &v, 1));
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0055, &v, 1));
    ScriptedTransport t; FakeClock c;
    for (bool raise : {false, true}) {
        ModbusMaster m(t, c, 1, 100, 30, raise);
        TEST_ASSERT_EQUAL(Status::Refused, m.writeRegister(zk::REG_OVP, 100));
        TEST_ASSERT_EQUAL(Status::Refused, m.writeRegister(zk::REG_OCP, 100));
        uint16_t both[2] = {100, 100};
        TEST_ASSERT_EQUAL(Status::Refused, m.writeMultiple(zk::REG_OVP, both, 2));
    }
    TEST_ASSERT_EQUAL(0, t.requests.size());
}
void test_allowlist_blocks_spanning_ranges_zero_count_and_bad_output_value() {
    uint16_t buf[0x20] = {0};
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0000, buf, 0x13));  // spans 0x00..0x12
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0001, buf, 2));     // 0x01,0x02
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0012, buf, 2));     // 0x12,0x13
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0012, buf, 0));
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0012, nullptr, 1));
    uint16_t two = 2;
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0x0012, &two, 1));    // output reg only 0/1
    TEST_ASSERT_FALSE(ModbusMaster::isWriteAllowed(0xFFFF, buf, 2));     // wraparound
}
void test_master_refuses_disallowed_write_without_sending() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    TEST_ASSERT_EQUAL(Status::Refused, m.writeRegister(0x0019, 1));   // address/baud area
    TEST_ASSERT_EQUAL(Status::Refused, m.writeRegister(zk::REG_OVP, 100));
    TEST_ASSERT_EQUAL(0, t.requests.size());
    TEST_ASSERT_EQUAL(0, m.transactions());
}

// ---------------------------------------------------------------- protection path (tighten-only, defense in depth)
void test_write_protection_tighten_sends_fc16_to_0x53() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    t.responses = {withCrc({1, 0x10, 0x00, 0x53, 0x00, 0x01})};
    TEST_ASSERT_EQUAL(Status::Ok, m.writeProtection(zk::REG_OVP, 1500, 13000, 2500));
    TEST_ASSERT_EQUAL(1, t.requests.size());
    auto exp = withCrc({0x01, 0x10, 0x00, 0x53, 0x00, 0x01, 0x02, 0x05, 0xDC});
    TEST_ASSERT_TRUE(exp == t.requests[0]);
}
void test_write_protection_equal_is_allowed() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    t.responses = {withCrc({1, 0x10, 0x00, 0x54, 0x00, 0x01})};
    TEST_ASSERT_EQUAL(Status::Ok, m.writeProtection(zk::REG_OCP, 2300, 2300, 600));
}
void test_write_protection_raise_refused_without_sending() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c, false);
    TEST_ASSERT_EQUAL(Status::Refused, m.writeProtection(zk::REG_OVP, 1301, 1300, 2500));
    TEST_ASSERT_EQUAL(Status::Refused, m.writeProtection(zk::REG_OCP, 301, 300, 600));
    TEST_ASSERT_EQUAL(0, t.requests.size());
    TEST_ASSERT_EQUAL(0, m.transactions());
}
void test_write_protection_raise_refused_even_below_raise_ceiling_when_disabled() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c, false);
    TEST_ASSERT_EQUAL(Status::Refused, m.writeProtection(zk::REG_OVP, 500, 400, 2500));
    TEST_ASSERT_EQUAL(0, t.requests.size());
}
void test_write_protection_raise_allowed_only_when_enabled_and_within_ceiling() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c, true);
    t.responses = {withCrc({1, 0x10, 0x00, 0x53, 0x00, 0x01})};
    TEST_ASSERT_EQUAL(Status::Ok, m.writeProtection(zk::REG_OVP, 2500, 1500, 2500));
    TEST_ASSERT_EQUAL(Status::Refused, m.writeProtection(zk::REG_OVP, 2501, 1500, 2500));
    TEST_ASSERT_EQUAL(1, t.requests.size());
}
void test_write_protection_only_for_0x53_0x54() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c, true);
    for (uint16_t a : {(uint16_t)0, (uint16_t)1, (uint16_t)0x12, (uint16_t)0x55, (uint16_t)0x19})
        TEST_ASSERT_EQUAL(Status::Refused, m.writeProtection(a, 100, 200, 300));
    TEST_ASSERT_EQUAL(0, t.requests.size());
}
void test_counters_requests_ok_timeouts_crc_exceptions_retries() {
    ScriptedTransport t; FakeClock c; auto m = mk(t, c);
    auto bad = readResp({1200}); bad.back() ^= 1;
    t.responses = {bad, readResp({1200}),          // 1 crc error, 1 retry, ok
                   withCrc({1, 0x83, 2}),          // exception
                   };
    uint16_t v;
    TEST_ASSERT_EQUAL(Status::Ok, m.readHolding(0, 1, &v));
    TEST_ASSERT_EQUAL(Status::Exception, m.readHolding(0x21, 1, &v));
    TEST_ASSERT_EQUAL(Status::Timeout, m.readHolding(0, 1, &v, 2));   // 2 timeouts, 1 retry
    TEST_ASSERT_EQUAL(5, m.transactions());
    TEST_ASSERT_EQUAL(1, m.crcErrors());
    TEST_ASSERT_EQUAL(1, m.exceptions());
    TEST_ASSERT_EQUAL(2, m.timeouts());
    TEST_ASSERT_EQUAL(2, m.retries());
    TEST_ASSERT_EQUAL(1, m.okCount());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_crc16_check_string);
    RUN_TEST(test_crc16_matches_reference);
    RUN_TEST(test_build_read_vector);
    RUN_TEST(test_build_read_rejects_small_buffer_and_bad_count);
    RUN_TEST(test_build_fc16_write_0x12);
    RUN_TEST(test_parse_read_value_1200);
    RUN_TEST(test_parse_read_multi);
    RUN_TEST(test_parse_exception);
    RUN_TEST(test_parse_crc_error);
    RUN_TEST(test_parse_wrong_slave_function_length);
    RUN_TEST(test_parse_write_response);
    RUN_TEST(test_master_read_ok);
    RUN_TEST(test_master_retries_crc_error_then_succeeds);
    RUN_TEST(test_master_retries_timeout_three_tries_then_fails);
    RUN_TEST(test_master_single_try_option);
    RUN_TEST(test_master_exception_not_retried);
    RUN_TEST(test_master_write_sends_fc16_and_checks_ack);
    RUN_TEST(test_master_write_single_attempt_no_retry);
    RUN_TEST(test_allowlist_permits_setpoints_and_output);
    RUN_TEST(test_allowlist_blocks_everything_else);
    RUN_TEST(test_allowlist_never_contains_protection_regs);
    RUN_TEST(test_allowlist_blocks_spanning_ranges_zero_count_and_bad_output_value);
    RUN_TEST(test_master_refuses_disallowed_write_without_sending);
    RUN_TEST(test_write_protection_tighten_sends_fc16_to_0x53);
    RUN_TEST(test_write_protection_equal_is_allowed);
    RUN_TEST(test_write_protection_raise_refused_without_sending);
    RUN_TEST(test_write_protection_raise_refused_even_below_raise_ceiling_when_disabled);
    RUN_TEST(test_write_protection_raise_allowed_only_when_enabled_and_within_ceiling);
    RUN_TEST(test_write_protection_only_for_0x53_0x54);
    RUN_TEST(test_counters_requests_ok_timeouts_crc_exceptions_retries);
    return UNITY_END();
}
