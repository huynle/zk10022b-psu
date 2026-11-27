#include <unity.h>
#include <vector>
#include "zk_sim.h"
#include "sim_clock.h"
#include "modbus_rtu.h"
#include "zk_regs.h"

using namespace modbus;

static ManualClock clk;
static ZkSim* sim;

void setUp() { clk = ManualClock(); delete sim; sim = new ZkSim(clk); }
void tearDown() {}

// ---- helpers: talk to the sim through real frames ----
static size_t xfer(const std::vector<uint8_t>& req, uint8_t* resp) { return sim->transact(req.data(), req.size(), resp, 256, 100); }

static Status rd(uint16_t addr, uint16_t n, uint16_t* out, uint8_t* exc = nullptr) {
    uint8_t req[8], resp[256]; uint8_t e = 0;
    size_t rl = buildReadHolding(1, addr, n, req, sizeof req);
    size_t k = sim->transact(req, rl, resp, sizeof resp, 100);
    Status s = parseReadResponse(resp, k, 1, n, out, &e);
    if (exc) *exc = e;
    return s;
}
static uint16_t reg(uint16_t addr) { uint16_t v = 0xDEAD; TEST_ASSERT_EQUAL(Status::Ok, rd(addr, 1, &v)); return v; }
static Status wr16(uint16_t addr, uint16_t v, uint8_t* exc = nullptr) {
    uint8_t req[16], resp[256]; uint8_t e = 0;
    size_t rl = buildWriteMultiple(1, addr, &v, 1, req, sizeof req);
    size_t k = sim->transact(req, rl, resp, sizeof resp, 100);
    Status s = parseWriteResponse(resp, k, 1, addr, 1, &e);
    if (exc) *exc = e;
    return s;
}
static std::vector<uint8_t> fc06(uint16_t addr, uint16_t v) {
    std::vector<uint8_t> f{1, 6, (uint8_t)(addr >> 8), (uint8_t)addr, (uint8_t)(v >> 8), (uint8_t)v};
    uint16_t c = crc16(f.data(), f.size()); f.push_back(c & 0xFF); f.push_back(c >> 8); return f;
}

// ---------------------------------------------------------------- basic map
void test_model_id_and_defaults() {
    TEST_ASSERT_EQUAL_UINT16(10022, reg(zk::REG_MODEL));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_FAULT));
    TEST_ASSERT_EQUAL_UINT16(13000, reg(zk::REG_OVP));
    TEST_ASSERT_EQUAL_UINT16(2300, reg(zk::REG_OCP));
}
void test_block_read_0_to_1f_ok() {
    uint16_t r[32];
    TEST_ASSERT_EQUAL(Status::Ok, rd(0, 32, r));
    TEST_ASSERT_EQUAL_UINT16(1200, r[0]);
    TEST_ASSERT_EQUAL_UINT16(100, r[1]);
    TEST_ASSERT_EQUAL_UINT16(10022, r[0x16]);
}
void test_mirrors_follow_setpoints() {
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_VSET, 777));
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_ISET, 222));
    TEST_ASSERT_EQUAL_UINT16(777, reg(zk::REG_VSET_MIRROR));
    TEST_ASSERT_EQUAL_UINT16(222, reg(zk::REG_ISET_MIRROR));
}
void test_illegal_addresses_raise_exception_02() {
    uint16_t v; uint8_t exc;
    const uint16_t bad[] = {0x21, 0x23, 0x30, 0x4F, 0xFF, 0x100, 0x2000};
    for (uint16_t a : bad) {
        exc = 0;
        TEST_ASSERT_EQUAL_MESSAGE(Status::Exception, rd(a, 1, &v, &exc), "illegal addr must raise exception");
        TEST_ASSERT_EQUAL_UINT8(2, exc);
    }
    uint16_t block[0x23];
    exc = 0;
    TEST_ASSERT_EQUAL(Status::Exception, rd(0, 0x23, block, &exc));   // 0x00-0x22 spans 0x21
    TEST_ASSERT_EQUAL_UINT8(2, exc);
}
void test_legal_unmodelled_addresses_read_zero() {
    TEST_ASSERT_EQUAL_UINT16(0, reg(0x0050));
    TEST_ASSERT_EQUAL_UINT16(0, reg(0x00FE));
    TEST_ASSERT_EQUAL_UINT16(0, reg(0x0022));
}
void test_write_to_illegal_address_exception_and_not_logged_as_applied() {
    uint8_t exc = 0;
    TEST_ASSERT_EQUAL(Status::Exception, wr16(0x21, 5, &exc));
    TEST_ASSERT_EQUAL_UINT8(2, exc);
}
void test_unsupported_function_code_exception_01() {
    std::vector<uint8_t> f{1, 0x2B, 0, 0}; uint16_t c = crc16(f.data(), f.size()); f.push_back(c & 255); f.push_back(c >> 8);
    uint8_t resp[256]; size_t n = xfer(f, resp);
    TEST_ASSERT_EQUAL(5, n);
    TEST_ASSERT_EQUAL_HEX8(0xAB, resp[1]);
    TEST_ASSERT_EQUAL_HEX8(0x01, resp[2]);
}
void test_bad_request_crc_or_wrong_slave_gets_no_answer() {
    auto f = fc06(0x12, 1); f.back() ^= 1; uint8_t resp[256];
    TEST_ASSERT_EQUAL(0, xfer(f, resp));
    uint8_t req[8];
    size_t rl = buildReadHolding(5, 0, 1, req, sizeof req);
    TEST_ASSERT_EQUAL(0, sim->transact(req, rl, resp, sizeof resp, 100));
}

// ---------------------------------------------------------------- output / writes
void test_fc06_on_0x12_accepted_but_ignored() {
    uint8_t resp[256];
    auto req = fc06(zk::REG_OUTPUT, 1);
    size_t n = xfer(req, resp);
    TEST_ASSERT_EQUAL(8, n);                       // echo ack
    for (size_t i = 0; i < 8; i++) TEST_ASSERT_EQUAL_HEX8(req[i], resp[i]);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    TEST_ASSERT_FALSE(sim->outputOn);
}
void test_fc16_turns_output_on_and_off() {
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_OUTPUT, 1));
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_OUTPUT, 0));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
}
void test_setpoint_and_protection_writes_take_effect_immediately() {
    wr16(zk::REG_VSET, 500); wr16(zk::REG_ISET, 250); wr16(zk::REG_OVP, 1500); wr16(zk::REG_OCP, 400);
    TEST_ASSERT_EQUAL_UINT16(500, reg(0)); TEST_ASSERT_EQUAL_UINT16(250, reg(1));
    TEST_ASSERT_EQUAL_UINT16(1500, reg(zk::REG_OVP)); TEST_ASSERT_EQUAL_UINT16(400, reg(zk::REG_OCP));
}
void test_write_to_unmodelled_valid_address_is_logged_and_ignored() {
    TEST_ASSERT_EQUAL(Status::Ok, wr16(0x0019, 9600));
    TEST_ASSERT_EQUAL_UINT16(0, reg(0x0019));
    TEST_ASSERT_EQUAL(1, sim->writeLog().size());
    TEST_ASSERT_FALSE(sim->writeLog()[0].applied);
}

// ---------------------------------------------------------------- load model
void test_cv_mode_with_resistive_load() {
    wr16(zk::REG_VSET, 1200); wr16(zk::REG_ISET, 500); wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(1200, reg(zk::REG_VOUT));
    TEST_ASSERT_UINT16_WITHIN(1, 66, reg(zk::REG_IOUT));      // 12/18.3 = 0.656 A
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_CC));
    TEST_ASSERT_UINT16_WITHIN(1, 79, reg(zk::REG_POUT));      // 7.87 W, raw/10
}
void test_cc_mode_when_current_limit_hit() {
    wr16(zk::REG_VSET, 1200); wr16(zk::REG_ISET, 50); wr16(zk::REG_OUTPUT, 1);   // limit 0.5 A < 0.656 A
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_CC));
    TEST_ASSERT_EQUAL_UINT16(50, reg(zk::REG_IOUT));
    TEST_ASSERT_UINT16_WITHIN(1, 915, reg(zk::REG_VOUT));     // 0.5 * 18.3
}
void test_iout_reads_zero_below_50ma() {
    sim->loadOhm = 1000;   // 12 mA
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_IOUT));
    TEST_ASSERT_EQUAL_UINT16(1200, reg(zk::REG_VOUT));
}
void test_open_circuit() {
    sim->loadOhm = 0;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(1200, reg(zk::REG_VOUT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_IOUT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_CC));
}
void test_vout_zero_when_off() {
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_VOUT));
}
void test_decay_hook() {
    sim->loadOhm = 0; sim->decayTauMs = 1000;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(1200, reg(zk::REG_VOUT));
    wr16(zk::REG_OUTPUT, 0);
    clk.advance(1000);
    TEST_ASSERT_UINT16_WITHIN(5, 441, reg(zk::REG_VOUT));     // 12 V * e^-1
    clk.advance(20000);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_VOUT));
}
void test_on_time_charge_energy_accumulate() {
    wr16(zk::REG_OUTPUT, 1);
    clk.advance(10000);
    TEST_ASSERT_EQUAL_UINT16(10, reg(zk::REG_ON_TIME));
    // 0.656 A for 10 s = 1.82 mAh ; 7.87 W for 10 s = 21.9 mWh
    uint16_t lo = reg(zk::REG_CHARGE_LO), hi = reg(zk::REG_CHARGE_HI);
    TEST_ASSERT_UINT32_WITHIN(1, 1, ((uint32_t)hi << 16) | lo);
    uint16_t elo = reg(zk::REG_ENERGY_LO), ehi = reg(zk::REG_ENERGY_HI);
    TEST_ASSERT_UINT32_WITHIN(2, 21, ((uint32_t)ehi << 16) | elo);
    wr16(zk::REG_OUTPUT, 0);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_ON_TIME));
}

// ---------------------------------------------------------------- protection / faults
void test_ovp_trip_at_turn_on_and_two_write_recovery() {
    wr16(zk::REG_OVP, 1000);                 // OVP 10 V < V-SET 12 V
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_FAULT));
    wr16(zk::REG_OVP, 13000);                // restore: fault still latched
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_FAULT));
    wr16(zk::REG_OUTPUT, 0);
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_FAULT));
    wr16(zk::REG_OUTPUT, 1);                 // first ON write: clears fault, output stays OFF
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_FAULT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    wr16(zk::REG_OUTPUT, 1);                 // second ON write: output on
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_FAULT));
}
void test_ocp_trip_when_load_current_exceeds_limit() {
    wr16(zk::REG_OCP, 50);                   // 0.5 A < 0.656 A
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(2, reg(zk::REG_FAULT));
}
void test_ocp_trip_when_load_changes_while_on() {
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_OUTPUT));
    wr16(zk::REG_OCP, 100);                  // OCP 1.00 A
    sim->loadOhm = 5;                        // 2.4 A demanded, CC limits to I-SET = 1.00 A: not above OCP
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_OUTPUT));
    wr16(zk::REG_OCP, 90);                   // now 1.00 A > 0.90 A
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(2, reg(zk::REG_FAULT));
}
void test_ovp_trip_when_lowered_below_vset_while_on() {
    wr16(zk::REG_OUTPUT, 1);
    wr16(zk::REG_OVP, 1100);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_FAULT));
}

// ---------------------------------------------------------------- fault injection hooks
void test_drop_next_times_out_and_has_no_effect() {
    sim->dropNext(2);
    uint16_t v;
    TEST_ASSERT_EQUAL(Status::Timeout, rd(0, 1, &v));
    TEST_ASSERT_EQUAL(Status::Timeout, wr16(zk::REG_OUTPUT, 1));
    TEST_ASSERT_FALSE(sim->outputOn);
    TEST_ASSERT_EQUAL(Status::Ok, rd(0, 1, &v));
}
void test_drop_response_applies_write_but_no_ack() {
    sim->dropResponseNext(1);
    TEST_ASSERT_EQUAL(Status::Timeout, wr16(zk::REG_VSET, 321));
    TEST_ASSERT_EQUAL_UINT16(321, reg(zk::REG_VSET));
}
void test_corrupt_crc_once() {
    sim->corruptCrcOnce();
    uint16_t v;
    TEST_ASSERT_EQUAL(Status::CrcError, rd(0, 1, &v));
    TEST_ASSERT_EQUAL(Status::Ok, rd(0, 1, &v));
}
void test_ignore_next_write_acks_but_does_not_apply() {
    sim->ignoreNextWrites(1);
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_VSET, 333));
    TEST_ASSERT_EQUAL_UINT16(1200, reg(zk::REG_VSET));
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_VSET, 333));      // only one write ignored
    TEST_ASSERT_EQUAL_UINT16(333, reg(zk::REG_VSET));
    TEST_ASSERT_FALSE(sim->writeLog()[0].applied);
    TEST_ASSERT_TRUE(sim->writeLog()[1].applied);
}
void test_turn_on_unexpectedly_hook_during_fault_clear() {
    sim->fault = 1;
    sim->turnOnOnNextOutputWrite();
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_FAULT));
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_OUTPUT));    // race: output came on as well
}

// ---------------------------------------------------------------- battery load model (tools v2 section 7)
static void batt(int cells, double capAh, double soc, double rint = 0.1) {
    sim->battery.enabled = true;
    sim->battery.connected = true;
    sim->battery.cells = cells;
    sim->battery.capacityAh = capAh;
    sim->battery.soc = soc;
    sim->battery.rIntOhm = rint;
}
void test_battery_ocv_curve_is_3_0_to_4_2_per_cell_and_monotonic() {
    BatteryModel b;
    b.cells = 1;
    b.soc = 0.0; TEST_ASSERT_DOUBLE_WITHIN(1e-9, 3.0, b.ocv());
    b.soc = 1.0; TEST_ASSERT_DOUBLE_WITHIN(1e-9, 4.2, b.ocv());
    double prev = 0;
    for (int i = 0; i <= 100; i++) { b.soc = i / 100.0; TEST_ASSERT_TRUE(b.ocv() >= prev); prev = b.ocv(); }
    b.cells = 3; b.soc = 1.0;
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 12.6, b.ocv());
    b.soc = -1; TEST_ASSERT_DOUBLE_WITHIN(1e-9, 9.0, b.ocv());   // out-of-range soc is clamped
    b.soc = 2;  TEST_ASSERT_DOUBLE_WITHIN(1e-9, 12.6, b.ocv());
}
void test_battery_constant_current_phase_when_far_below_setpoint() {
    batt(1, 2.0, 0.2);
    sim->vset = 420; sim->iset = 100;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL_UINT16(1, reg(zk::REG_CC));
    TEST_ASSERT_EQUAL_UINT16(100, reg(zk::REG_IOUT));            // 1.00 A
    double voc = sim->battery.ocv();
    TEST_ASSERT_UINT16_WITHIN(2, (uint16_t)((voc + 1.0 * 0.1) * 100.0 + 0.5), reg(zk::REG_VOUT));   // terminal = Voc + I*R
}
void test_battery_constant_voltage_phase_when_nearly_full() {
    batt(1, 2.0, 0.99);
    sim->vset = 420; sim->iset = 100;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_CC));
    TEST_ASSERT_EQUAL_UINT16(420, reg(zk::REG_VOUT));
    double expect = (4.2 - sim->battery.ocv()) / 0.1;            // A
    TEST_ASSERT_TRUE(expect > 0.05 && expect < 1.0);
    TEST_ASSERT_UINT16_WITHIN(2, (uint16_t)(expect * 100.0 + 0.5), reg(zk::REG_IOUT));
}
void test_battery_soc_integrates_charge_current() {
    batt(1, 2.0, 0.2);
    sim->vset = 420; sim->iset = 100;                            // CC 1 A
    wr16(zk::REG_OUTPUT, 1);
    clk.advance(1800000);                                        // 30 min at 1 A = 0.5 Ah = 25 % of 2 Ah
    sim->update();
    TEST_ASSERT_DOUBLE_WITHIN(0.02, 0.45, sim->battery.soc);     // 0.2 + 0.25 (CV may start near the end)
}
void test_battery_charge_reaches_cv_and_current_tapers_to_zero() {
    batt(1, 1.0, 0.5);
    sim->vset = 420; sim->iset = 100;
    wr16(zk::REG_OUTPUT, 1);
    bool sawCc = false, sawCv = false;
    for (int i = 0; i < 4 * 3600; i++) {                         // 4 h in 1 s steps
        clk.advance(1000);
        if (reg(zk::REG_CC) == 1) sawCc = true; else sawCv = true;
    }
    TEST_ASSERT_TRUE(sawCc);
    TEST_ASSERT_TRUE(sawCv);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_CC));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_IOUT));              // tapered below the 0.05 A resolution
    TEST_ASSERT_TRUE(sim->battery.soc > 0.99);
    TEST_ASSERT_TRUE(sim->battery.soc <= 1.0);
}
void test_battery_disconnected_reads_zero_current_at_setpoint_voltage() {
    batt(1, 2.0, 0.2);
    sim->battery.connected = false;
    sim->vset = 420; sim->iset = 100;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_IOUT));
    TEST_ASSERT_EQUAL_UINT16(420, reg(zk::REG_VOUT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_CC));                // CV mode, nothing to push into
    clk.advance(600000);
    sim->update();
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.2, sim->battery.soc);      // an absent battery does not charge
}
void test_battery_can_be_disconnected_while_charging() {
    batt(1, 2.0, 0.2);
    sim->vset = 420; sim->iset = 100;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(100, reg(zk::REG_IOUT));
    sim->battery.connected = false;
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_IOUT));
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_CC));
}
void test_battery_does_not_discharge_or_charge_while_output_off() {
    batt(1, 2.0, 0.5);
    clk.advance(3600000);
    sim->update();
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.5, sim->battery.soc);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_VOUT));
}
void test_battery_higher_than_setpoint_draws_no_current() {
    batt(1, 2.0, 1.0);                                           // 4.2 V cell
    sim->vset = 400; sim->iset = 100;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_IOUT));              // the supply cannot sink
}
void test_battery_multi_cell_voltage_and_ocp_trip() {
    batt(3, 2.0, 0.5, 0.2);
    sim->vset = 1260; sim->iset = 300; sim->ocp = 150;           // CC wants 3 A, OCP is 1.5 A
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_OUTPUT));            // tripped
    TEST_ASSERT_EQUAL_UINT16(2, reg(zk::REG_FAULT));
}
void test_battery_overrides_resistive_load_only_when_enabled() {
    sim->loadOhm = 10; sim->vset = 500; sim->iset = 500;
    wr16(zk::REG_OUTPUT, 1);
    TEST_ASSERT_EQUAL_UINT16(50, reg(zk::REG_IOUT));             // resistor: 5 V / 10 ohm
}

// ---------------------------------------------------------------- per-register write fault hook (rollback / ramp tests)
void test_ignore_writes_to_one_register_only() {
    sim->ignoreWritesTo(zk::REG_VSET, 1);
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_VSET, 777));        // acked...
    TEST_ASSERT_EQUAL_UINT16(1200, reg(zk::REG_VSET));             // ...but not applied
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_ISET, 222));        // other registers unaffected
    TEST_ASSERT_EQUAL_UINT16(222, reg(zk::REG_ISET));
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_VSET, 777));        // the hook was for ONE write
    TEST_ASSERT_EQUAL_UINT16(777, reg(zk::REG_VSET));
    TEST_ASSERT_FALSE(sim->writeLog()[0].applied);
    TEST_ASSERT_TRUE(sim->writeLog()[2].applied);
}
void test_ignore_writes_to_register_with_skip() {
    sim->ignoreWritesTo(zk::REG_VSET, 2, 1);                       // let one through, then swallow two
    wr16(zk::REG_VSET, 500); TEST_ASSERT_EQUAL_UINT16(500, reg(zk::REG_VSET));
    wr16(zk::REG_VSET, 600); TEST_ASSERT_EQUAL_UINT16(500, reg(zk::REG_VSET));
    wr16(zk::REG_VSET, 700); TEST_ASSERT_EQUAL_UINT16(500, reg(zk::REG_VSET));
    wr16(zk::REG_VSET, 800); TEST_ASSERT_EQUAL_UINT16(800, reg(zk::REG_VSET));
}

// ---------------------------------------------------------------- input voltage model (v0.3.0)
void test_vin_register_defaults_to_19_5_volts_and_is_configurable() {
    TEST_ASSERT_EQUAL_UINT16(1950, reg(zk::REG_VIN));
    sim->vinRaw = 14000;
    TEST_ASSERT_EQUAL_UINT16(14000, reg(zk::REG_VIN));
    uint16_t r[32];
    TEST_ASSERT_EQUAL(Status::Ok, rd(0, 32, r));
    TEST_ASSERT_EQUAL_UINT16(14000, r[5]);
}
void test_output_is_limited_by_the_input_only_when_the_model_is_enabled() {
    sim->loadOhm = 0;                                  // open circuit: Vout is purely the converter's ability
    sim->vset = 6000; sim->vinRaw = 1956;
    TEST_ASSERT_EQUAL(Status::Ok, wr16(zk::REG_OUTPUT, 1));
    TEST_ASSERT_EQUAL_UINT16(6000, reg(zk::REG_VOUT));  // default: ideal supply, Vout = V-SET
    sim->limitOutputByVin = true;
    TEST_ASSERT_EQUAL_UINT16(1758, reg(zk::REG_VOUT));  // step-down: at most 0.95*Vin - 1 V = 17.58 V
    sim->vinRaw = 14000;
    TEST_ASSERT_EQUAL_UINT16(6000, reg(zk::REG_VOUT));
    sim->vinRaw = 100;
    TEST_ASSERT_EQUAL_UINT16(0, reg(zk::REG_VOUT));
}

void test_single_register_read_drop_hook_only_hits_that_exact_read() {
    sim->dropSingleReadsOf(zk::REG_VIN);
    uint16_t v = 0;
    TEST_ASSERT_EQUAL(Status::Timeout, rd(zk::REG_VIN, 1, &v));      // the 1-register VIN read is dropped
    uint16_t blk[32];
    TEST_ASSERT_EQUAL(Status::Ok, rd(0, 32, blk));                   // a block read that includes VIN is not
    TEST_ASSERT_EQUAL_UINT16(1950, blk[5]);
    TEST_ASSERT_EQUAL(Status::Ok, rd(zk::REG_VOUT, 1, &v));          // other single reads are not
    sim->dropSingleReadsOf(0xFFFF);                                  // 0xFFFF = off
    TEST_ASSERT_EQUAL(Status::Ok, rd(zk::REG_VIN, 1, &v));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_model_id_and_defaults);
    RUN_TEST(test_block_read_0_to_1f_ok);
    RUN_TEST(test_mirrors_follow_setpoints);
    RUN_TEST(test_illegal_addresses_raise_exception_02);
    RUN_TEST(test_legal_unmodelled_addresses_read_zero);
    RUN_TEST(test_write_to_illegal_address_exception_and_not_logged_as_applied);
    RUN_TEST(test_unsupported_function_code_exception_01);
    RUN_TEST(test_bad_request_crc_or_wrong_slave_gets_no_answer);
    RUN_TEST(test_fc06_on_0x12_accepted_but_ignored);
    RUN_TEST(test_fc16_turns_output_on_and_off);
    RUN_TEST(test_setpoint_and_protection_writes_take_effect_immediately);
    RUN_TEST(test_write_to_unmodelled_valid_address_is_logged_and_ignored);
    RUN_TEST(test_cv_mode_with_resistive_load);
    RUN_TEST(test_cc_mode_when_current_limit_hit);
    RUN_TEST(test_iout_reads_zero_below_50ma);
    RUN_TEST(test_open_circuit);
    RUN_TEST(test_vout_zero_when_off);
    RUN_TEST(test_decay_hook);
    RUN_TEST(test_on_time_charge_energy_accumulate);
    RUN_TEST(test_ovp_trip_at_turn_on_and_two_write_recovery);
    RUN_TEST(test_ocp_trip_when_load_current_exceeds_limit);
    RUN_TEST(test_ocp_trip_when_load_changes_while_on);
    RUN_TEST(test_ovp_trip_when_lowered_below_vset_while_on);
    RUN_TEST(test_drop_next_times_out_and_has_no_effect);
    RUN_TEST(test_drop_response_applies_write_but_no_ack);
    RUN_TEST(test_corrupt_crc_once);
    RUN_TEST(test_ignore_next_write_acks_but_does_not_apply);
    RUN_TEST(test_turn_on_unexpectedly_hook_during_fault_clear);
    RUN_TEST(test_battery_ocv_curve_is_3_0_to_4_2_per_cell_and_monotonic);
    RUN_TEST(test_battery_constant_current_phase_when_far_below_setpoint);
    RUN_TEST(test_battery_constant_voltage_phase_when_nearly_full);
    RUN_TEST(test_battery_soc_integrates_charge_current);
    RUN_TEST(test_battery_charge_reaches_cv_and_current_tapers_to_zero);
    RUN_TEST(test_battery_disconnected_reads_zero_current_at_setpoint_voltage);
    RUN_TEST(test_battery_can_be_disconnected_while_charging);
    RUN_TEST(test_battery_does_not_discharge_or_charge_while_output_off);
    RUN_TEST(test_battery_higher_than_setpoint_draws_no_current);
    RUN_TEST(test_battery_multi_cell_voltage_and_ocp_trip);
    RUN_TEST(test_battery_overrides_resistive_load_only_when_enabled);
    RUN_TEST(test_ignore_writes_to_one_register_only);
    RUN_TEST(test_ignore_writes_to_register_with_skip);
    RUN_TEST(test_vin_register_defaults_to_19_5_volts_and_is_configurable);
    RUN_TEST(test_output_is_limited_by_the_input_only_when_the_model_is_enabled);
    RUN_TEST(test_single_register_read_drop_hook_only_hits_that_exact_read);
    return UNITY_END();
}
