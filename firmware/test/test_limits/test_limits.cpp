// Firmware v3 / P1: the module's full range (0-125 V, 0-22 A, 1500 W), the live input-limited voltage
// (V-SET <= 0.95 * Vin - 1 V) and the set-point power cap. Every refusal asserts that NOTHING was written to the
// simulated supply (sim write log). Owner decision: no 60 V guard, no artificial clamp.
#include <unity.h>
#include <ArduinoJson.h>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include "psu_mcp_server.h"
#include "sim_rig.h"
#include "zk_regs.h"

static std::unique_ptr<SimRig> R;
static std::unique_ptr<PsuMcpServer> S;

// vinRaw: supply input voltage in 0.01 V (the bench supply runs from 19.56 V). Set BEFORE the first poll.
static void rig(uint16_t vinRaw, const PsuLimits& l = PsuLimits()) {
    S.reset();
    R.reset(new SimRig(l));
    R->sim.vinRaw = vinRaw;
    S.reset(new PsuMcpServer(R->ctl));
    R->ctl.begin();
    R->run(1200);
}
void setUp() { rig(14000); }       // 140 V input: the cap (125 V), not the input, is the binding limit
void tearDown() {}

static size_t nWrites() { return R->sim.writeLog().size(); }
static bool contains(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static void killLink() { R->sim.dropNext(1000000); }
static int writesTo(uint16_t addr, int value = -1) {
    int n = 0;
    for (auto& w : R->sim.writeLog()) if (w.addr == addr && (value < 0 || w.value == value)) n++;
    return n;
}
static void expectRefused(const OpResult& o, Err want, size_t writesBefore) {
    TEST_ASSERT_FALSE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_EQUAL_MESSAGE((int)want, (int)o.err, o.message.c_str());
    TEST_ASSERT_EQUAL_MESSAGE(writesBefore, nWrites(), "a refusal must not write ANYTHING");
    TEST_ASSERT_FALSE(o.message.empty());
}

// ================================================================ vmax_now formula
void test_vmax_from_vin_formula_floor_0p95_vin_minus_1V() {
    TEST_ASSERT_EQUAL(1758, vmaxFromVinRaw(1956));      // 19.56 V -> 17.58 V
    TEST_ASSERT_EQUAL(1752, vmaxFromVinRaw(1950));      // 19.50 V -> 17.525 -> floor 17.52 V
    TEST_ASSERT_EQUAL(13200, vmaxFromVinRaw(14000));    // 140 V -> 132 V (above the 125 V ceiling)
    TEST_ASSERT_EQUAL(0, vmaxFromVinRaw(0));
    TEST_ASSERT_EQUAL(0, vmaxFromVinRaw(105));          // 0.9975 V - 1 V < 0 -> 0, never negative / wrapped
    TEST_ASSERT_EQUAL(0, vmaxFromVinRaw(100));
    TEST_ASSERT_EQUAL(0, vmaxFromVinRaw(1));
    TEST_ASSERT_EQUAL(62158, vmaxFromVinRaw(65535));    // no overflow in the 16-bit path (655.35 V input)
}
void test_default_limits_equal_the_ceilings() {
    PsuLimits l;
    TEST_ASSERT_EQUAL(12500, l.max_vset_cv);
    TEST_ASSERT_EQUAL(2200, l.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, l.max_power_w);
    TEST_ASSERT_EQUAL(12500, PSU_ABS_MAX_VSET_CV);
    TEST_ASSERT_EQUAL(2200, PSU_ABS_MAX_ISET_CA);
    TEST_ASSERT_EQUAL(1500, PSU_ABS_MAX_POWER_W);
}
void test_clamp_limits_enforces_the_ceilings_and_a_sane_power_range() {
    PsuLimits l;
    l.max_vset_cv = 65535; l.max_iset_ca = 65535; l.max_power_w = 65535;
    PsuLimits c = clampLimits(l);
    TEST_ASSERT_EQUAL(12500, c.max_vset_cv);
    TEST_ASSERT_EQUAL(2200, c.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, c.max_power_w);
    l.max_power_w = 0;
    TEST_ASSERT_EQUAL(1, clampLimits(l).max_power_w);
}
void test_controller_reclamps_hostile_limits() {
    PsuLimits l;
    l.max_vset_cv = 65535; l.max_iset_ca = 65535; l.max_power_w = 65535;
    rig(14000, l);
    TEST_ASSERT_EQUAL(12500, R->ctl.limits().max_vset_cv);
    TEST_ASSERT_EQUAL(2200, R->ctl.limits().max_iset_ca);
    TEST_ASSERT_EQUAL(1500, R->ctl.limits().max_power_w);
}

// ================================================================ ceilings 125.00 V / 22.00 A
void test_set_voltage_125_00_accepted_and_125_01_rejected_never_clamped() {
    OpResult ok = R->ctl.setVoltage(125.00);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    TEST_ASSERT_EQUAL(12500, R->sim.vset);
    size_t before = nWrites();
    OpResult over = R->ctl.setVoltage(125.01);
    expectRefused(over, Err::OverCap, before);
    TEST_ASSERT_EQUAL(12500, R->sim.vset);
    expectRefused(R->ctl.setVoltage(300.0), Err::OverCap, before);
}
void test_set_current_22_00_accepted_and_22_01_rejected_never_clamped() {
    OpResult ok = R->ctl.setCurrent(22.00);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());      // 12 V * 22 A = 264 W
    TEST_ASSERT_EQUAL(2200, R->sim.iset);
    size_t before = nWrites();
    expectRefused(R->ctl.setCurrent(22.01), Err::OverCap, before);
    TEST_ASSERT_EQUAL(2200, R->sim.iset);
}
void test_old_5a_20v_values_are_just_numbers_now() {
    TEST_ASSERT_TRUE(R->ctl.setVoltage(20.01).ok);
    TEST_ASSERT_TRUE(R->ctl.setCurrent(5.01).ok);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(60.0).ok);               // no 60 V guard (owner decision)
}
void test_protection_margins_keep_working_at_the_ceilings() {
    // device defaults: OVP 130 V, OCP 23 A: 125.00 V / 22.00 A leave 5 V / 1 A, far above the 0.5 V / 0.1 A margin
    TEST_ASSERT_TRUE(R->ctl.setVoltage(125.0).ok);
    TEST_ASSERT_TRUE(R->ctl.setCurrent(10.0).ok);
    R->sim.ovp = 12540;                                          // front panel: 125.40 V leaves only 0.40 V
    size_t before = nWrites();
    expectRefused(R->ctl.setVoltage(125.0), Err::ProtectionBelowSetpoint, before);
    R->sim.ovp = 12550;                                          // exactly the 0.50 V margin
    TEST_ASSERT_TRUE(R->ctl.setVoltage(125.0).ok);
    R->sim.ocp = 2205;
    before = nWrites();
    expectRefused(R->ctl.setCurrent(22.0), Err::ProtectionBelowSetpoint, before);
}
void test_protection_can_be_tightened_to_130_and_stays_tighten_only() {
    TEST_ASSERT_TRUE(R->ctl.setProtection(128.0, 22.5).ok);      // tighten from the 130 V / 23 A defaults
    TEST_ASSERT_EQUAL(12800, R->sim.ovp);
    size_t before = nWrites();
    expectRefused(R->ctl.setProtection(130.0, std::nullopt), Err::WouldLoosen, before);   // raising is still refused
}

// ================================================================ live input limit (vin_limited)
void test_vin_19_56_allows_17_58_and_refuses_17_59() {
    rig(1956);
    OpResult ok = R->ctl.setVoltage(17.58);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    TEST_ASSERT_EQUAL(1758, R->sim.vset);
    size_t before = nWrites();
    OpResult o = R->ctl.setVoltage(17.59);
    expectRefused(o, Err::VinLimited, before);
    TEST_ASSERT_TRUE_MESSAGE(contains(o.message, "17.58"), o.message.c_str());   // both numbers: the limit ...
    TEST_ASSERT_TRUE_MESSAGE(contains(o.message, "17.59"), o.message.c_str());   // ... and the request
    TEST_ASSERT_TRUE_MESSAGE(contains(o.message, "19.56"), o.message.c_str());   // ... and the input voltage
    TEST_ASSERT_EQUAL(1758, R->sim.vset);                                        // refused, never clamped
    TEST_ASSERT_EQUAL_STRING("vin_limited", errName(Err::VinLimited));
}
void test_vin_140_the_125_v_cap_is_the_binding_limit() {
    rig(14000);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(125.0).ok);
    size_t before = nWrites();
    OpResult o = R->ctl.setVoltage(125.01);
    expectRefused(o, Err::OverCap, before);                      // not vin_limited: 132 V would be allowed by the input
}
void test_vin_decides_when_it_is_lower_than_the_cap() {
    rig(14000);
    TEST_ASSERT_EQUAL(13200, *R->ctl.vmaxNowRaw());
    rig(10000);                                                  // 100 V in: 0.95*100-1 = 94 V
    TEST_ASSERT_TRUE(R->ctl.setVoltage(94.0).ok);
    size_t before = nWrites();
    expectRefused(R->ctl.setVoltage(94.01), Err::VinLimited, before);
}
void test_vin_is_read_fresh_not_from_the_poll_cache() {
    rig(1956);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(12.0).ok);
    R->sim.vinRaw = 1000;                                        // the input sags: 10 V -> 8.50 V, no poll in between
    size_t before = nWrites();
    OpResult o = R->ctl.setVoltage(12.0);
    expectRefused(o, Err::VinLimited, before);
    TEST_ASSERT_TRUE(contains(o.message, "8.50"));
    TEST_ASSERT_TRUE(contains(o.message, "10.00"));
    R->sim.vinRaw = 1956;                                        // and recovers: allowed again
    TEST_ASSERT_TRUE(R->ctl.setVoltage(12.0).ok);
}
void test_vin_stale_link_gives_the_existing_link_error_and_writes_nothing() {
    rig(1956);
    killLink();
    size_t before = nWrites();
    OpResult o = R->ctl.setVoltage(5.0);
    expectRefused(o, Err::LinkDown, before);
}
void test_vin_zero_reading_refuses_every_positive_voltage() {
    rig(0);
    size_t before = nWrites();
    expectRefused(R->ctl.setVoltage(0.01), Err::VinLimited, before);
}
void test_set_current_is_not_blocked_by_the_input_limit() {
    rig(1956);
    R->sim.vset = 3000;                                          // 30 V set at the panel while the input allows 17.58 V
    R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.setCurrent(1.0).ok);                 // only V-SET writes are input limited
}
void test_start_refuses_a_voltage_above_the_input_limit_nothing_written() {
    rig(1956);
    StartRequest r; r.volts = 17.59; r.amps = 1.0; r.lease_s = 60;
    size_t before = nWrites();
    OpResult o = R->ctl.start(r);
    expectRefused(o, Err::VinLimited, before);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_FALSE(o.rolled_back);
    r.volts = 17.58;
    OpResult ok = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
void test_start_rechecks_the_input_before_switching_on_and_rolls_back() {
    rig(1956);
    R->sim.onWrite = [](const ZkSim::WriteRecord& w) {
        if (w.addr == zk::REG_VSET && w.value == 1500) R->sim.vinRaw = 1500;   // the input collapses after the V-SET write
    };
    StartRequest r; r.volts = 15.0; r.amps = 1.0; r.lease_s = 60;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::VinLimited, (int)o.err);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL_MESSAGE(0, writesTo(zk::REG_OUTPUT, 1), "ON must never be written once the input limit is violated");
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_start_rollback_does_not_restore_a_previous_voltage_above_the_input_limit() {
    rig(1956);
    R->sim.vset = 2000;                                          // 20 V left at the panel; the input only allows 17.58 V
    R->run(1200);
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);                    // the ON write is swallowed -> rollback
    StartRequest r; r.volts = 10.0; r.amps = 0.5; r.lease_s = 60;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL(1000, R->sim.vset);                        // left at the new, safe value
    TEST_ASSERT_FALSE(o.rb_vset_restored);
    TEST_ASSERT_TRUE(contains(o.message, "not restored"));
    TEST_ASSERT_EQUAL(100, R->sim.iset);                         // the current was restored
}
void test_charge_refuses_cv_above_the_input_limit_nothing_written() {
    rig(1956);
    ChargeRequest c; c.cv_volts = 17.59; c.cc_amps = 1.0; c.cutoff_amps = 0.1; c.max_time_s = 600;
    size_t before = nWrites();
    expectRefused(R->ctl.charge(c), Err::VinLimited, before);
    c.cv_volts = 17.58;
    OpResult ok = R->ctl.charge(c);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    R->ctl.jobCancel();
}
void test_ramp_target_above_the_input_limit_is_refused_up_front() {
    rig(1956);
    R->sim.vset = 1000;
    R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    size_t before = nWrites();
    expectRefused(R->ctl.ramp(17.59, 10), Err::VinLimited, before);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
    OpResult ok = R->ctl.ramp(17.58, 10);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
}
void test_ramp_aborts_at_the_last_good_vset_when_the_input_drops_mid_ramp() {
    rig(1956);
    R->sim.vset = 1000;
    R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    TEST_ASSERT_TRUE(R->ctl.ramp(15.0, 20).ok);                  // 100 steps of 0.05 V
    R->run(5000, 50);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Running);
    R->sim.vinRaw = 1300;                                        // 13 V in -> 11.35 V maximum
    R->run(20000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("vin_limited", s.job.reason.c_str());
    TEST_ASSERT_TRUE_MESSAGE(R->sim.vset <= 1135 && R->sim.vset >= 1000, "holds at the last V-SET that was within the limit");
    TEST_ASSERT_TRUE_MESSAGE(R->sim.vset > 1050, "it did ramp for a while first");
    TEST_ASSERT_TRUE(R->sim.outputOn);                           // holds under its lease, like a cancelled ramp
    int held = R->sim.vset;
    R->run(5000, 50);
    TEST_ASSERT_EQUAL(held, R->sim.vset);                        // no further stepping
}
void test_ramp_aborts_when_the_input_cannot_be_read() {
    rig(1956);
    R->sim.vset = 1000;
    R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    TEST_ASSERT_TRUE(R->ctl.ramp(15.0, 20).ok);
    R->run(3000, 50);
    R->sim.dropNext(1000000);
    R->run(1900, 50);                                            // link still "ok" (< 2 s) but the VIN read fails
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
}
void test_vin_does_not_block_lowering_when_the_target_is_within_the_limit() {
    rig(1956);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(17.0).ok);
    R->sim.vinRaw = 1500;                                        // limit now 13.25 V, V-SET sits at 17 V
    TEST_ASSERT_TRUE(R->ctl.setVoltage(13.0).ok);
}

// ================================================================ power cap (set-point check)
static void panelCurrent(double amps) { R->sim.iset = (uint16_t)std::lround(amps * 100.0); R->run(1200); }
static void panelVoltage(double volts) { R->sim.vset = (uint16_t)std::lround(volts * 100.0); R->run(1200); }

void test_over_power_set_voltage_100v_15a_is_exactly_1500w_allowed_above_refused() {
    panelCurrent(15.0);
    OpResult ok = R->ctl.setVoltage(100.0);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());         // 1500.00 W: equal is not "exceeds"
    size_t before = nWrites();
    OpResult o = R->ctl.setVoltage(100.01);                      // 1500.15 W
    expectRefused(o, Err::OverPower, before);
    TEST_ASSERT_TRUE_MESSAGE(contains(o.message, "1500"), o.message.c_str());
    TEST_ASSERT_EQUAL(10000, R->sim.vset);
    TEST_ASSERT_EQUAL_STRING("over_power", errName(Err::OverPower));
}
void test_over_power_set_current_100v_15_01a_refused() {
    panelVoltage(100.0);
    TEST_ASSERT_TRUE(R->ctl.setCurrent(15.0).ok);
    size_t before = nWrites();
    expectRefused(R->ctl.setCurrent(15.01), Err::OverPower, before);
    TEST_ASSERT_EQUAL(1500, R->sim.iset);
}
void test_over_power_boundaries_at_22a() {
    panelCurrent(22.0);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(60.0).ok);                // 1320 W
    TEST_ASSERT_TRUE(R->ctl.setVoltage(68.18).ok);               // 1499.96 W
    size_t before = nWrites();
    expectRefused(R->ctl.setVoltage(68.19), Err::OverPower, before);   // 1500.18 W
    expectRefused(R->ctl.setVoltage(125.0), Err::OverPower, before);
}
void test_over_power_uses_the_device_setpoint_read_now_not_the_cache() {
    TEST_ASSERT_TRUE(R->ctl.setVoltage(100.0).ok);               // cache: I-SET 1 A
    R->sim.iset = 1600;                                          // the panel raised I-SET to 16 A since the last poll
    size_t before = nWrites();
    expectRefused(R->ctl.setVoltage(100.0), Err::OverPower, before);
    R->sim.iset = 100;
    TEST_ASSERT_TRUE(R->ctl.setVoltage(100.0).ok);
}
void test_over_power_a_lower_configured_cap() {
    PsuLimits l; l.max_power_w = 1000;
    rig(14000, l);
    panelCurrent(22.0);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(45.45).ok);               // 999.90 W
    size_t before = nWrites();
    expectRefused(R->ctl.setVoltage(60.0), Err::OverPower, before);   // 1320 W would pass at 1500 W but not at 1000 W
    TEST_ASSERT_EQUAL(1000, R->ctl.limits().max_power_w);
    panelVoltage(60.0);
    before = nWrites();
    expectRefused(R->ctl.setCurrent(22.0), Err::OverPower, before);
    TEST_ASSERT_TRUE(R->ctl.setCurrent(16.66).ok);               // 999.6 W
}
void test_over_power_start_checks_the_new_pair_nothing_written() {
    StartRequest r; r.volts = 100.0; r.amps = 15.01; r.lease_s = 60;
    size_t before = nWrites();
    OpResult o = R->ctl.start(r);
    expectRefused(o, Err::OverPower, before);
    TEST_ASSERT_FALSE(o.rolled_back);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    r.amps = 15.0;
    OpResult ok = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
void test_over_power_start_ignores_the_old_setpoints() {
    panelVoltage(125.0);
    panelCurrent(22.0);                                          // old pair is 2750 W (set at the panel)
    StartRequest r; r.volts = 10.0; r.amps = 1.0; r.lease_s = 60;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());           // judged by the NEW pair only
}
void test_over_power_charge_cv_times_cc() {
    ChargeRequest c; c.cv_volts = 100.0; c.cc_amps = 15.01; c.cutoff_amps = 0.5; c.max_time_s = 600;
    size_t before = nWrites();
    expectRefused(R->ctl.charge(c), Err::OverPower, before);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
    c.cc_amps = 15.0;
    OpResult ok = R->ctl.charge(c);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    R->ctl.jobCancel();
}
void test_over_power_ramp_target_uses_the_current_isetpoint() {
    panelCurrent(15.0);
    R->sim.vset = 9000; R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    size_t before = nWrites();
    OpResult o = R->ctl.ramp(100.01, 10);
    expectRefused(o, Err::OverPower, before);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
    TEST_ASSERT_TRUE(R->ctl.ramp(100.0, 10).ok);
}
void test_over_power_ramp_aborts_when_the_current_limit_is_raised_mid_ramp() {
    panelCurrent(15.0);
    R->sim.vset = 9000; R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    TEST_ASSERT_TRUE(R->ctl.ramp(100.0, 20).ok);
    R->run(3000, 50);
    R->sim.iset = 1600;                                          // 16 A at the panel: steps above 93.75 V now exceed 1500 W
    R->run(20000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("over_power", s.job.reason.c_str());
    TEST_ASSERT_TRUE(R->sim.vset <= 9375);
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
void test_over_power_output_on_refuses_a_panel_setpoint_pair_above_the_cap() {
    R->sim.vset = 10000; R->sim.iset = 1600;                     // 1600 W set at the panel
    R->run(1200);
    OpResult o = R->ctl.outputOn(30);
    expectRefused(o, Err::OverPower, nWrites());
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_over_power_clear_fault_applies_the_same_precondition() {
    R->sim.vset = 10000; R->sim.iset = 1600; R->sim.fault = 1;
    R->run(1200);
    OpResult o = R->ctl.clearFault();
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::OverPower, (int)o.err);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL(1, R->sim.fault);
}
void test_over_power_does_not_use_a_measurement() {
    // a set-point check: the measured output is irrelevant, only V-SET * I-SET counts
    panelCurrent(15.0);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(100.0).ok);
    TEST_ASSERT_FALSE(R->sim.outputOn);                          // output off, nothing measured, still judged at 1500 W
    expectRefused(R->ctl.setVoltage(101.0), Err::OverPower, nWrites());
}

// ================================================================ MCP surface: schemas, psu_limits, error codes
struct Resp { int http = 0; JsonDocument doc; };
static void post(Resp& r, const std::string& body) {
    McpHttpResponse h = S->handlePost(body);
    r.http = h.status;
    if (!h.body.empty()) deserializeJson(r.doc, h.body);
}
static void call(Resp& r, const char* tool, const std::string& args = "{}") {
    post(r, std::string("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{\"name\":\"") + tool + "\",\"arguments\":" + args + "}}");
}
static JsonObject structured(Resp& r) { return r.doc["result"]["structuredContent"].as<JsonObject>(); }
static JsonObject toolSchema(Resp& list, const char* name) {
    for (JsonObject t : list.doc["result"]["tools"].as<JsonArray>())
        if (!strcmp(t["name"].as<const char*>(), name)) return t["inputSchema"].as<JsonObject>();
    return JsonObject();
}
static double maxOf(JsonObject schema, const char* prop) { return schema["properties"][prop]["maximum"].as<double>(); }

void test_schemas_follow_the_effective_caps_default_125v_22a() {
    Resp l; post(l, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, maxOf(toolSchema(l, "psu_set_voltage"), "volts"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, maxOf(toolSchema(l, "psu_set_current"), "amps"));
    JsonObject st = toolSchema(l, "psu_start");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, maxOf(st, "volts"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, maxOf(st, "amps"));
    JsonObject c = st["properties"]["cutoffs"].as<JsonObject>();
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 126.0, maxOf(c, "max_voltage_v"));      // cap + 1 V
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, maxOf(c, "min_current_a"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, maxOf(toolSchema(l, "psu_ramp"), "to_volts"));
    JsonObject ch = toolSchema(l, "psu_charge");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, maxOf(ch, "cv_volts"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, maxOf(ch, "cc_amps"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, maxOf(ch, "cutoff_amps"));
}
void test_schemas_follow_a_lower_configured_cap() {
    PsuLimits lim; lim.max_vset_cv = 4000; lim.max_iset_ca = 800;
    rig(14000, lim);
    Resp l; post(l, "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/list\"}");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 40.0, maxOf(toolSchema(l, "psu_set_voltage"), "volts"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 8.0, maxOf(toolSchema(l, "psu_set_current"), "amps"));
    JsonObject st = toolSchema(l, "psu_start");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 40.0, maxOf(st, "volts"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 41.0, maxOf(st["properties"]["cutoffs"].as<JsonObject>(), "max_voltage_v"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 8.0, maxOf(st["properties"]["cutoffs"].as<JsonObject>(), "min_current_a"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 40.0, maxOf(toolSchema(l, "psu_ramp"), "to_volts"));
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 8.0, maxOf(toolSchema(l, "psu_charge"), "cc_amps"));
}
void test_psu_limits_reports_vin_vmax_now_power_cap_and_the_ceilings() {
    rig(1956);
    Resp r; call(r, "psu_limits");
    JsonObject o = structured(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, o["max_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, o["max_i_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, o["ceiling_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, o["ceiling_i_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 19.56, o["vin_v"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 17.58, o["vmax_now_v"].as<double>());
    TEST_ASSERT_EQUAL(1500, o["power_cap_w"].as<int>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 126.0, o["cutoffs"]["max_voltage_v"]["max"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, o["cutoffs"]["min_current_a"]["max"].as<double>());
}
void test_psu_limits_shows_effective_caps_below_the_ceilings() {
    PsuLimits lim; lim.max_vset_cv = 2000; lim.max_iset_ca = 500; lim.max_power_w = 100;    // an owner's old stored config
    rig(14000, lim);
    Resp r; call(r, "psu_limits");
    JsonObject o = structured(r);
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 20.0, o["max_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 5.0, o["max_i_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, o["ceiling_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, o["ceiling_i_set"].as<double>());
    TEST_ASSERT_EQUAL(100, o["power_cap_w"].as<int>());
}
void test_psu_limits_is_live_and_null_when_the_link_is_down() {
    rig(1956);
    R->sim.vinRaw = 1500;                                        // changed since the last poll
    Resp r; call(r, "psu_limits");
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 15.0, structured(r)["vin_v"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 13.25, structured(r)["vmax_now_v"].as<double>());
    killLink();
    R->run(3000);
    Resp d; call(d, "psu_limits");
    TEST_ASSERT_TRUE(structured(d)["vin_v"].isNull());
    TEST_ASSERT_TRUE(structured(d)["vmax_now_v"].isNull());
}
void test_mcp_error_codes_vin_limited_and_over_power_and_nothing_written() {
    rig(1956);
    size_t before = nWrites();
    Resp a; call(a, "psu_set_voltage", "{\"volts\":17.59}");
    TEST_ASSERT_TRUE(a.doc["result"]["isError"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("vin_limited", structured(a)["code"].as<const char*>());
    TEST_ASSERT_TRUE(contains(structured(a)["error"].as<const char*>(), "17.58"));
    TEST_ASSERT_TRUE(contains(structured(a)["error"].as<const char*>(), "19.56"));
    Resp b; call(b, "psu_set_voltage", "{\"volts\":125.01}");
    TEST_ASSERT_EQUAL_STRING("over_cap", structured(b)["code"].as<const char*>());
    TEST_ASSERT_EQUAL(before, nWrites());
    rig(14000);
    panelCurrent(15.0);
    before = nWrites();
    Resp c; call(c, "psu_set_voltage", "{\"volts\":100.01}");
    TEST_ASSERT_EQUAL_STRING("over_power", structured(c)["code"].as<const char*>());
    Resp d; call(d, "psu_start", "{\"volts\":100,\"amps\":15.01}");
    TEST_ASSERT_EQUAL_STRING("over_power", structured(d)["code"].as<const char*>());
    Resp e; call(e, "psu_charge", "{\"cv_volts\":100,\"cc_amps\":15.01,\"cutoff_amps\":0.5,\"max_time_s\":600}");
    TEST_ASSERT_EQUAL_STRING("over_power", structured(e)["code"].as<const char*>());
    TEST_ASSERT_EQUAL(before, nWrites());
    Resp f; call(f, "psu_set_voltage", "{\"volts\":125.0}");
    TEST_ASSERT_EQUAL_STRING("over_power", structured(f)["code"].as<const char*>());    // 125 V * 15 A
}
void test_psu_info_caps_include_the_power_cap() {
    Resp r; call(r, "psu_info");
    TEST_ASSERT_EQUAL(1500, structured(r)["config"]["caps"]["max_power_w"].as<int>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 125.0, structured(r)["config"]["caps"]["max_v_set"].as<double>());
    TEST_ASSERT_DOUBLE_WITHIN(1e-4, 22.0, structured(r)["config"]["caps"]["max_i_set"].as<double>());
}
void test_firmware_version_is_0_4_2() { TEST_ASSERT_EQUAL_STRING("0.4.2", PSU_FW_VERSION); }

// ---- regression tests added from mutation checks (M17, M29, M30b)
void test_ramp_step_with_an_unreadable_vin_ends_the_run_with_a_verified_off() {
    rig(1956);
    R->sim.vset = 1000;
    R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    TEST_ASSERT_TRUE(R->ctl.ramp(15.0, 20).ok);
    R->run(2000, 50);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Running);
    R->sim.dropSingleReadsOf(zk::REG_VIN);                       // ONLY the per-step Vin read fails; polls and writes still work
    R->run(1000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE_MESSAGE(s.job.state == JobState::Aborted, "a step must not be written on a stale input voltage");
    TEST_ASSERT_EQUAL_STRING("link_lost", s.job.reason.c_str());
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_start_cutoff_max_voltage_range_follows_the_cap_plus_one_volt() {
    rig(14000);
    StartRequest r; r.volts = 100.0; r.amps = 1.0; r.lease_s = 60;
    r.cutoffs.max_voltage_v = 126.0;                            // cap + 1 V
    size_t before = nWrites();
    OpResult ok = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(ok.ok, ok.message.c_str());
    R->ctl.outputOff();
    R->clock.advance(1000);
    before = nWrites();
    r.cutoffs.max_voltage_v = 126.01;
    expectRefused(R->ctl.start(r), Err::InvalidArgument, before);
}
void test_charge_vin_and_power_are_checked_after_the_protection_tightening_too() {
    // cv 100 V x cc 15.01 A is over_power; the second validation (with the tightened protection) must also judge it
    rig(14000);
    ChargeRequest c; c.cv_volts = 90.0; c.cc_amps = 16.67; c.cutoff_amps = 0.5; c.max_time_s = 600;
    size_t before = nWrites();
    expectRefused(R->ctl.charge(c), Err::OverPower, before);
    rig(1956);
    c.cv_volts = 17.59; c.cc_amps = 1.0;
    before = nWrites();
    expectRefused(R->ctl.charge(c), Err::VinLimited, before);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OVP) + writesTo(zk::REG_OCP));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_vmax_from_vin_formula_floor_0p95_vin_minus_1V);
    RUN_TEST(test_default_limits_equal_the_ceilings);
    RUN_TEST(test_clamp_limits_enforces_the_ceilings_and_a_sane_power_range);
    RUN_TEST(test_controller_reclamps_hostile_limits);
    RUN_TEST(test_set_voltage_125_00_accepted_and_125_01_rejected_never_clamped);
    RUN_TEST(test_set_current_22_00_accepted_and_22_01_rejected_never_clamped);
    RUN_TEST(test_old_5a_20v_values_are_just_numbers_now);
    RUN_TEST(test_protection_margins_keep_working_at_the_ceilings);
    RUN_TEST(test_protection_can_be_tightened_to_130_and_stays_tighten_only);
    RUN_TEST(test_vin_19_56_allows_17_58_and_refuses_17_59);
    RUN_TEST(test_vin_140_the_125_v_cap_is_the_binding_limit);
    RUN_TEST(test_vin_decides_when_it_is_lower_than_the_cap);
    RUN_TEST(test_vin_is_read_fresh_not_from_the_poll_cache);
    RUN_TEST(test_vin_stale_link_gives_the_existing_link_error_and_writes_nothing);
    RUN_TEST(test_vin_zero_reading_refuses_every_positive_voltage);
    RUN_TEST(test_set_current_is_not_blocked_by_the_input_limit);
    RUN_TEST(test_start_refuses_a_voltage_above_the_input_limit_nothing_written);
    RUN_TEST(test_start_rechecks_the_input_before_switching_on_and_rolls_back);
    RUN_TEST(test_start_rollback_does_not_restore_a_previous_voltage_above_the_input_limit);
    RUN_TEST(test_charge_refuses_cv_above_the_input_limit_nothing_written);
    RUN_TEST(test_ramp_target_above_the_input_limit_is_refused_up_front);
    RUN_TEST(test_ramp_aborts_at_the_last_good_vset_when_the_input_drops_mid_ramp);
    RUN_TEST(test_ramp_aborts_when_the_input_cannot_be_read);
    RUN_TEST(test_vin_does_not_block_lowering_when_the_target_is_within_the_limit);
    RUN_TEST(test_over_power_set_voltage_100v_15a_is_exactly_1500w_allowed_above_refused);
    RUN_TEST(test_over_power_set_current_100v_15_01a_refused);
    RUN_TEST(test_over_power_boundaries_at_22a);
    RUN_TEST(test_over_power_uses_the_device_setpoint_read_now_not_the_cache);
    RUN_TEST(test_over_power_a_lower_configured_cap);
    RUN_TEST(test_over_power_start_checks_the_new_pair_nothing_written);
    RUN_TEST(test_over_power_start_ignores_the_old_setpoints);
    RUN_TEST(test_over_power_charge_cv_times_cc);
    RUN_TEST(test_over_power_ramp_target_uses_the_current_isetpoint);
    RUN_TEST(test_over_power_ramp_aborts_when_the_current_limit_is_raised_mid_ramp);
    RUN_TEST(test_over_power_output_on_refuses_a_panel_setpoint_pair_above_the_cap);
    RUN_TEST(test_over_power_clear_fault_applies_the_same_precondition);
    RUN_TEST(test_over_power_does_not_use_a_measurement);
    RUN_TEST(test_schemas_follow_the_effective_caps_default_125v_22a);
    RUN_TEST(test_schemas_follow_a_lower_configured_cap);
    RUN_TEST(test_psu_limits_reports_vin_vmax_now_power_cap_and_the_ceilings);
    RUN_TEST(test_psu_limits_shows_effective_caps_below_the_ceilings);
    RUN_TEST(test_psu_limits_is_live_and_null_when_the_link_is_down);
    RUN_TEST(test_mcp_error_codes_vin_limited_and_over_power_and_nothing_written);
    RUN_TEST(test_psu_info_caps_include_the_power_cap);
    RUN_TEST(test_firmware_version_is_0_4_2);
    RUN_TEST(test_ramp_step_with_an_unreadable_vin_ends_the_run_with_a_verified_off);
    RUN_TEST(test_start_cutoff_max_voltage_range_follows_the_cap_plus_one_volt);
    RUN_TEST(test_charge_vin_and_power_are_checked_after_the_protection_tightening_too);
    return UNITY_END();
}
