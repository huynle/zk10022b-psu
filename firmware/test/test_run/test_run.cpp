// Run control: energy/charge integration, stop reasons, cutoffs, atomic start, jobs (tools v2 sections 3-5).
// Every refusal asserts that NOTHING was written to the simulated supply (sim write log).
#include <unity.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <cstring>
#include <string>
#include "sim_rig.h"
#include "zk_regs.h"

// Legacy provisioned caps (20 V / 5 A, what units configured before v0.3.0 keep): this suite exercises the cap logic with them.
// The new 125 V / 22 A / 1500 W defaults and the input/power limits are covered in test_limits and test_memory.
static PsuLimits legacy() { PsuLimits l; l.max_vset_cv = 2000; l.max_iset_ca = 500; return l; }
static std::unique_ptr<SimRig> R;
static void fresh(const PsuLimits& l = legacy()) { R.reset(new SimRig(l)); }
void setUp() { fresh(); }
void tearDown() {}

static int writesTo(uint16_t addr, int value = -1) {
    int n = 0;
    for (auto& w : R->sim.writeLog())
        if (w.addr == addr && (value < 0 || w.value == value)) n++;
    return n;
}
static size_t nWrites() { return R->sim.writeLog().size(); }
static bool contains(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static void startOk() { R->ctl.begin(); R->run(1200); }
static void killLink() { R->sim.dropNext(1000000); }
static void restoreLink() { R->sim.dropNext(0); }
static const char* stopReason() { const char* r = R->ctl.status().stop_reason; return r ? r : "(null)"; }
static void noProtectionWrites() {
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OVP) + writesTo(zk::REG_OCP));
}

// ================================================================ A. integration + stop reasons on the existing tools
void test_status_defaults_no_stop_no_job_no_cutoffs() {
    startOk();
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_NULL(s.stop_reason);
    TEST_ASSERT_EQUAL(0, s.stop_uptime_s);
    TEST_ASSERT_FALSE(s.cutoffs.any());
    TEST_ASSERT_TRUE(s.job.type == JobType::None);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, s.energy_wh);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, s.charge_ah);
}
void test_energy_and_charge_integrate_on_device_over_the_on_time() {
    R->sim.loadOhm = 10; R->sim.vset = 500; R->sim.iset = 200;     // 5 V / 10 ohm = 0.5 A = 2.5 W
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    R->run(30000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_DOUBLE_WITHIN(0.0004, 2.5 * 30.0 / 3600.0, s.energy_wh);     // ~0.0208 Wh, +/-2 %
    TEST_ASSERT_DOUBLE_WITHIN(0.00008, 0.5 * 30.0 / 3600.0, s.charge_ah);    // ~0.00417 Ah
}
void test_integration_does_not_use_the_inferred_supply_registers() {
    R->sim.loadOhm = 10; R->sim.vset = 500; R->sim.iset = 200;
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    R->sim.setCounters(5.0e6, 5.0e6);                // the supply's own counters claim a huge amount
    R->run(10000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.energy_mwh > 1000000);        // still reported as the raw inferred registers...
    TEST_ASSERT_TRUE(s.energy_wh < 0.01);            // ...but the integrated value is ours
    TEST_ASSERT_TRUE(s.charge_ah < 0.005);
}
void test_integration_resets_on_every_on_and_survives_off_for_readout() {
    R->sim.loadOhm = 10; R->sim.vset = 500; R->sim.iset = 200;
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    R->run(20000, 50);
    TEST_ASSERT_TRUE(R->ctl.outputOff().ok);
    R->run(2000, 50);
    double kept = R->ctl.status().energy_wh;
    TEST_ASSERT_TRUE(kept > 0.01);                   // last run stays readable after OFF
    R->run(5000, 50);
    TEST_ASSERT_EQUAL_DOUBLE(kept, R->ctl.status().energy_wh);
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    R->run(1000, 50);
    TEST_ASSERT_TRUE(R->ctl.status().energy_wh < kept / 5);   // restarted from zero
}
void test_small_loads_below_50ma_are_undercounted_as_documented() {
    R->sim.loadOhm = 200; R->sim.vset = 500; R->sim.iset = 200;   // 25 mA: the supply reads 0
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    R->run(30000, 50);
    TEST_ASSERT_EQUAL_DOUBLE(0.0, R->ctl.status().charge_ah);
}
void test_integration_over_a_link_gap_is_conservative_not_zero() {
    R->sim.loadOhm = 10; R->sim.vset = 500; R->sim.iset = 200;
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    R->run(5000, 50);
    double e0 = R->ctl.status().energy_wh;
    killLink();
    R->run(1500, 50);                                // < 2 s: link still OK, no fresh readings
    restoreLink();
    R->run(1000, 50);
    TEST_ASSERT_TRUE(R->ctl.status().energy_wh > e0);   // the gap is counted (max of both ends), never dropped
}

void test_stop_reason_manual_for_output_off() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    R->run(3000, 50);
    R->ctl.outputOff();
    TEST_ASSERT_EQUAL_STRING("manual", stopReason());
    TEST_ASSERT_TRUE(R->ctl.status().stop_uptime_s >= 4);
}
void test_stop_reason_lease_expired() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(10).ok);
    R->run(11000, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("lease_expired", stopReason());
}
void test_stop_reason_boot_recovery_for_adopted_output() {
    R->sim.outputOn = true;
    R->ctl.begin();
    R->run(65000, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("boot_recovery", stopReason());
}
void test_stop_reason_fault_when_the_supply_trips() {
    R->sim.loadOhm = 2; R->sim.vset = 1200; R->sim.iset = 500; R->sim.ocp = 600;   // 6 A wanted by the load, CC limits to 5 A
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    R->run(500, 50);
    R->sim.ocp = 300;                                // lowered while on: 5 A now exceeds OCP -> trip
    R->run(1500, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(2, R->sim.fault);
    TEST_ASSERT_EQUAL_STRING("fault", stopReason());
}
void test_stop_reason_link_lost() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    R->run(1000, 50);
    killLink();
    R->run(4000, 50);
    TEST_ASSERT_EQUAL_STRING("link_lost", stopReason());
}
void test_stop_reason_manual_when_switched_off_at_the_front_panel() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    R->run(1000, 50);
    R->sim.outputOn = false;                         // front panel
    R->run(1500, 50);
    TEST_ASSERT_EQUAL_STRING("manual", stopReason());
}
void test_stop_reason_only_records_real_stops() {
    startOk();
    R->ctl.outputOff();                              // output was never on: not a stop
    TEST_ASSERT_NULL(R->ctl.status().stop_reason);
}
void test_stop_reason_is_the_last_stop_since_boot() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(10).ok);
    R->run(11000, 50);
    TEST_ASSERT_EQUAL_STRING("lease_expired", stopReason());
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    R->ctl.outputOff();
    TEST_ASSERT_EQUAL_STRING("manual", stopReason());
}

// ================================================================ B. psu_start: validation (nothing written on refusal)
static StartRequest sr(double v = 5.0, double a = 1.0) {
    StartRequest r; r.volts = v; r.amps = a; r.lease_s = 60; return r;
}
static void refuse(const StartRequest& r, Err want) {
    size_t before = nWrites();
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL_MESSAGE((int)want, (int)o.err, o.message.c_str());
    TEST_ASSERT_EQUAL_MESSAGE(before, nWrites(), "a refused psu_start must not write ANYTHING");
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
    TEST_ASSERT_FALSE(o.rolled_back);
}

void test_start_refuses_bad_setpoints_without_writing() {
    startOk();
    refuse(sr(20.01, 1), Err::OverCap);
    refuse(sr(5, 5.01), Err::OverCap);
    refuse(sr(-1, 1), Err::InvalidArgument);
    refuse(sr(5, NAN), Err::InvalidArgument);
    refuse(sr(INFINITY, 1), Err::InvalidArgument);
    StartRequest r = sr(); r.lease_s = 4; refuse(r, Err::InvalidArgument);
    r.lease_s = 3601; refuse(r, Err::InvalidArgument);
}
void test_start_refuses_bad_cutoffs_without_writing() {
    startOk();
    auto with = [](auto f) { StartRequest r = sr(5, 1); f(r.cutoffs); return r; };
    refuse(with([](CutoffRequest& c) { c.max_voltage_v = 4.99; }), Err::InvalidArgument);          // below volts
    refuse(with([](CutoffRequest& c) { c.max_voltage_v = 21.01; }), Err::InvalidArgument);         // above cap + 1 V
    refuse(with([](CutoffRequest& c) { c.max_voltage_v = NAN; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_voltage_v = -1; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.min_current_a = 0.04; }), Err::InvalidArgument);          // reads 0 below 0.05 A
    refuse(with([](CutoffRequest& c) { c.min_current_a = 1.01; }), Err::InvalidArgument);          // above I-SET
    refuse(with([](CutoffRequest& c) { c.min_current_a = INFINITY; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.min_current_after_s = 30; }), Err::InvalidArgument);      // without min_current_a
    refuse(with([](CutoffRequest& c) { c.min_current_hold_s = 30; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.min_current_a = 0.5; c.min_current_hold_s = 4; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.min_current_a = 0.5; c.min_current_hold_s = 601; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.min_current_a = 0.5; c.min_current_after_s = -1; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_time_s = 0; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_time_s = 86401; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_energy_wh = 0; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_energy_wh = NAN; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_charge_ah = -0.1; }), Err::InvalidArgument);
    refuse(with([](CutoffRequest& c) { c.max_charge_ah = INFINITY; }), Err::InvalidArgument);
}
void test_start_accepts_cutoff_boundaries() {
    startOk();
    StartRequest r = sr(5, 1);
    r.cutoffs.max_voltage_v = 5.0;            // == volts
    r.cutoffs.min_current_a = 0.05;
    r.cutoffs.min_current_after_s = 0;
    r.cutoffs.min_current_hold_s = 5;
    r.cutoffs.max_time_s = 86400;
    r.cutoffs.max_energy_wh = 0.001;
    r.cutoffs.max_charge_ah = 0.001;
    TEST_ASSERT_TRUE_MESSAGE(R->ctl.start(r).ok, "boundary values are valid");
}
void test_start_refuses_when_link_down() {
    startOk();
    killLink();
    R->run(2500, 50);
    refuse(sr(), Err::LinkDown);
}
void test_start_refuses_with_latched_fault() {
    startOk();
    R->sim.fault = 1;
    refuse(sr(), Err::Fault);
}
void test_start_refuses_when_output_already_on() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    size_t before = nWrites();
    OpResult o = R->ctl.start(sr());
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::OutputOn, (int)o.err);
    TEST_ASSERT_TRUE(contains(o.message, "psu_set_"));
    TEST_ASSERT_TRUE(contains(o.message, "psu_keepalive"));
    TEST_ASSERT_EQUAL(before, nWrites());
    TEST_ASSERT_TRUE(R->sim.outputOn);                // untouched
}
void test_start_checks_the_device_state_now_not_the_cache() {
    startOk();
    R->sim.outputOn = true;                           // switched on at the front panel since the last poll
    size_t before = nWrites();
    OpResult o = R->ctl.start(sr());
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::OutputOn, (int)o.err);
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_start_refuses_when_device_ovp_leaves_no_margin_for_the_new_voltage() {
    R->sim.ovp = 1000;                                // 10.00 V
    startOk();
    refuse(sr(9.6, 1), Err::ProtectionBelowSetpoint); // 9.6 + 0.5 > 10
    TEST_ASSERT_TRUE(R->ctl.start(sr(9.5, 1)).ok);    // exactly OVP - margin
}
void test_start_refuses_when_device_ocp_leaves_no_margin_for_the_new_current() {
    R->sim.ocp = 150;                                 // 1.50 A
    startOk();
    refuse(sr(5, 1.45), Err::ProtectionBelowSetpoint);
    TEST_ASSERT_TRUE(R->ctl.start(sr(5, 1.40)).ok);
}
void test_start_margin_uses_the_NEW_setpoints_not_the_old_ones() {
    R->sim.vset = 2000; R->sim.ovp = 2100;            // old V-SET 20 V would violate the margin; the new 5 V does not
    startOk();
    TEST_ASSERT_TRUE(R->ctl.start(sr(5, 1)).ok);
    TEST_ASSERT_EQUAL(500, R->sim.vset);
}
void test_start_protection_raise_is_refused_nothing_written() {
    startOk();
    StartRequest r = sr(); r.ovp_v = 131;
    refuse(r, Err::WouldLoosen);
    StartRequest q = sr(); q.ocp_a = 24;
    refuse(q, Err::WouldLoosen);
    StartRequest m = sr(); m.ovp_v = 14; m.ocp_a = 24;   // good + loosening: still nothing
    refuse(m, Err::WouldLoosen);
    TEST_ASSERT_EQUAL(13000, R->sim.ovp);
}
void test_start_protection_below_new_setpoint_margin_refused_nothing_written() {
    startOk();
    StartRequest r = sr(5, 1); r.ovp_v = 5.4;
    refuse(r, Err::ProtectionBelowSetpoint);
    StartRequest q = sr(5, 1); q.ocp_a = 1.09;
    refuse(q, Err::ProtectionBelowSetpoint);
}
void test_start_protection_invalid_numbers_refused() {
    startOk();
    StartRequest r = sr(); r.ovp_v = NAN;
    refuse(r, Err::InvalidArgument);
    StartRequest q = sr(); q.ocp_a = -1;
    refuse(q, Err::InvalidArgument);
}

// ================================================================ B. psu_start: success path
static long firstWrite(uint16_t addr, int value = -1) {
    long i = 0;
    for (auto& w : R->sim.writeLog()) { if (w.addr == addr && (value < 0 || w.value == value)) return i; i++; }
    return -1;
}
void test_start_success_sets_current_then_voltage_then_on() {
    startOk();
    StartRequest r = sr(5, 0.5); r.lease_s = 30;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_EQUAL(500, R->sim.vset);
    TEST_ASSERT_EQUAL(50, R->sim.iset);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    TEST_ASSERT_TRUE(R->ctl.status().lease_remaining_s > 25 && R->ctl.status().lease_remaining_s <= 30);
    // the spec order: I-SET, V-SET, ON (raising case)
    TEST_ASSERT_TRUE(firstWrite(zk::REG_ISET) < firstWrite(zk::REG_VSET));
    TEST_ASSERT_TRUE(firstWrite(zk::REG_VSET) < firstWrite(zk::REG_OUTPUT, 1));
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
    noProtectionWrites();                              // none requested, none written
}
void test_start_default_lease_is_60() {
    startOk();
    StartRequest r = sr(); r.lease_s.reset();
    TEST_ASSERT_TRUE(R->ctl.start(r).ok);
    TEST_ASSERT_TRUE(R->ctl.status().lease_remaining_s > 55);
}
void test_start_tightens_protection_first_when_raising_the_setpoints() {
    startOk();                                         // V-SET 12 / I-SET 1.0
    StartRequest r = sr(15, 2.0); r.ovp_v = 16; r.ocp_a = 3;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_EQUAL(1600, R->sim.ovp);
    TEST_ASSERT_EQUAL(300, R->sim.ocp);
    long ovp = firstWrite(zk::REG_OVP), ocp = firstWrite(zk::REG_OCP), isw = firstWrite(zk::REG_ISET), vsw = firstWrite(zk::REG_VSET);
    TEST_ASSERT_TRUE(ovp >= 0 && ocp >= 0);
    TEST_ASSERT_TRUE(ovp < isw && ocp < isw && isw < vsw);
}
void test_start_keeps_the_margin_invariant_after_every_single_write() {
    // old V-SET 18 V / I-SET 2 A, new 5 V / 0.5 A with OVP 6 V / OCP 0.7 A: lowering first, tightening second
    R->sim.vset = 1800; R->sim.iset = 200;
    startOk();
    StartRequest r = sr(5, 0.5); r.ovp_v = 6; r.ocp_a = 0.7;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    int vset = 1800, iset = 200, ovp = 13000, ocp = 2300;
    for (auto& w : R->sim.writeLog()) {
        if (w.addr == zk::REG_VSET) vset = w.value;
        if (w.addr == zk::REG_ISET) iset = w.value;
        if (w.addr == zk::REG_OVP) ovp = w.value;
        if (w.addr == zk::REG_OCP) ocp = w.value;
        if (w.addr == zk::REG_OUTPUT) continue;
        TEST_ASSERT_TRUE_MESSAGE(ovp >= vset + 50, "OVP must stay >= V-SET + margin after every write");
        TEST_ASSERT_TRUE_MESSAGE(ocp >= iset + 10, "OCP must stay >= I-SET + margin after every write");
    }
    TEST_ASSERT_EQUAL(600, R->sim.ovp);
    TEST_ASSERT_EQUAL(70, R->sim.ocp);
}
void test_start_arms_cutoffs_and_reports_them_in_status() {
    startOk();
    StartRequest r = sr(5, 1);
    r.cutoffs.max_voltage_v = 5.5; r.cutoffs.min_current_a = 0.2; r.cutoffs.max_time_s = 600;
    r.cutoffs.max_energy_wh = 1.5; r.cutoffs.max_charge_ah = 0.3;
    TEST_ASSERT_TRUE(R->ctl.start(r).ok);
    ArmedCutoffs c = R->ctl.status().cutoffs;
    TEST_ASSERT_TRUE(c.max_voltage && c.min_current && c.max_time && c.max_energy && c.max_charge);
    TEST_ASSERT_EQUAL(550, c.max_voltage_cv);
    TEST_ASSERT_EQUAL(20, c.min_current_ca);
    TEST_ASSERT_EQUAL(30, c.min_current_after_s);       // defaults
    TEST_ASSERT_EQUAL(30, c.min_current_hold_s);
    TEST_ASSERT_EQUAL(600, c.max_time_s);
}
void test_start_noop_setpoints_are_not_rewritten() {
    R->sim.vset = 500; R->sim.iset = 100;
    startOk();
    TEST_ASSERT_TRUE(R->ctl.start(sr(5, 1)).ok);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_VSET) + writesTo(zk::REG_ISET));
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
}
void test_start_tighten_equal_protection_is_not_rewritten() {
    startOk();
    StartRequest r = sr(); r.ovp_v = 130; r.ocp_a = 23;
    TEST_ASSERT_TRUE(R->ctl.start(r).ok);
    noProtectionWrites();
}

// ================================================================ B. psu_start: atomic rollback
static void expectOffAndDisarmed() {
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
}
void test_start_on_write_ignored_rolls_back_to_previous_setpoints() {
    startOk();                                         // previous 12 V / 1 A
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);          // the ON write is swallowed
    StartRequest r = sr(5, 0.5); r.cutoffs.max_time_s = 100;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL((int)Err::NotConfirmed, (int)o.err);
    expectOffAndDisarmed();
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 1);   // a verified OFF was issued
    TEST_ASSERT_EQUAL(1200, R->sim.vset);                 // restored
    TEST_ASSERT_EQUAL(100, R->sim.iset);
    TEST_ASSERT_TRUE(o.rb_output_off && o.rb_vset_restored && o.rb_iset_restored);
    TEST_ASSERT_TRUE(contains(o.message, "ROLLED BACK"));
}
void test_start_fault_on_turn_on_rolls_back() {
    startOk();
    R->sim.tripOnNextOn(1);
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL((int)Err::Fault, (int)o.err);
    TEST_ASSERT_EQUAL(1200, R->sim.vset);
    TEST_ASSERT_EQUAL(100, R->sim.iset);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
}
void test_start_vset_write_failure_rolls_back_iset_and_never_turns_on() {
    startOk();
    R->sim.ignoreWritesTo(zk::REG_VSET, 2);            // the verified V-SET write fails (write + 1 retry)
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL((int)Err::VerifyMismatch, (int)o.err);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT, 1));    // ON was never attempted
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 1);   // but a verified OFF was
    TEST_ASSERT_EQUAL(100, R->sim.iset);                  // I-SET was restored
    TEST_ASSERT_EQUAL(1200, R->sim.vset);
    expectOffAndDisarmed();
}
void test_start_protection_write_failure_aborts_before_any_setpoint_write() {
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OVP, 2);
    StartRequest r = sr(15, 2.0); r.ovp_v = 16;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_ISET) + writesTo(zk::REG_VSET));   // tighten comes first
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT, 1));
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 1);
    TEST_ASSERT_EQUAL(13000, R->sim.ovp);
}
void test_start_rollback_keeps_protection_tightened_and_says_so() {
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    StartRequest r = sr(5, 0.5); r.ovp_v = 8; r.ocp_a = 2;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL(800, R->sim.ovp);                // stays tightened (safe)
    TEST_ASSERT_EQUAL(200, R->sim.ocp);
    TEST_ASSERT_TRUE(o.rb_protection_tightened);
    TEST_ASSERT_TRUE(contains(o.message, "protection"));
}
void test_start_rollback_restore_failure_is_reported_not_hidden() {
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    R->sim.ignoreWritesTo(zk::REG_VSET, 100, 1);       // the new V-SET lands, every later write (the restore) is swallowed
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL(500, R->sim.vset);               // could not be restored
    TEST_ASSERT_FALSE(o.rb_vset_restored);
    TEST_ASSERT_TRUE(o.rb_iset_restored);
    TEST_ASSERT_TRUE(o.rb_output_off);
    TEST_ASSERT_TRUE(contains(o.message, "V-SET"));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_start_rollback_never_restores_a_setpoint_that_would_sit_above_its_own_protection() {
    R->sim.vset = 1800; R->sim.iset = 200;
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    StartRequest r = sr(5, 0.5); r.ovp_v = 6;           // OVP tightened to 6 V: restoring 18 V would be above it
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL(600, R->sim.ovp);
    TEST_ASSERT_EQUAL(500, R->sim.vset);                // left at the safe new value
    TEST_ASSERT_FALSE(o.rb_vset_restored);
    TEST_ASSERT_TRUE(contains(o.message, "not restored"));
}
void test_start_rollback_never_restores_a_setpoint_above_the_hard_cap() {
    R->sim.vset = 5000;                                 // 50 V left by the front panel, above the 20 V cap
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL(500, R->sim.vset);                // the remote side never writes above the cap, not even to "restore"
    TEST_ASSERT_FALSE(o.rb_vset_restored);
}
void test_start_after_failed_start_works_again() {
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    TEST_ASSERT_FALSE(R->ctl.start(sr(5, 0.5)).ok);
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
void test_start_rollback_off_failure_keeps_retrying_via_the_latch() {
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);           // ON swallowed
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_FALSE(o.ok);
    // now a second scenario: ON lands but a fault... covered; here: OFF swallowed 3x after a landed ON
    R->sim.outputOn = true;                              // pretend the ON did land after all
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 3);
    R->ctl.outputOff();                                  // 3 tries swallowed -> OffFailed, latch
    R->run(2500, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);                  // the retry latch got it
}

// ================================================================ B. cutoffs (device-side, tick-driven)
static void startWith(double v, double a, const CutoffRequest& c, int64_t lease = 600) {
    StartRequest r = sr(v, a); r.lease_s = lease; r.cutoffs = c;
    OpResult o = R->ctl.start(r);
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
// one 100 ms tick = exactly one poll
static void ticks(int n) { for (int i = 0; i < n; i++) { R->clock.advance(100); R->ctl.tick(); } }
static void expectStopped(const char* reason) {
    TEST_ASSERT_FALSE_MESSAGE(R->sim.outputOn, "output must be OFF");
    TEST_ASSERT_EQUAL_STRING(reason, stopReason());
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
    TEST_ASSERT_FALSE(R->ctl.status().output_on);
}

void test_cutoff_max_voltage_needs_two_consecutive_polls() {
    startOk();
    CutoffRequest c; c.max_voltage_v = 5.5;
    startWith(5, 1, c);
    ticks(15);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    R->sim.vset = 700;                     // 7 V, above 5.5 V
    ticks(1);                              // one poll over: not yet
    TEST_ASSERT_TRUE(R->sim.outputOn);
    R->sim.vset = 500;
    ticks(3);                              // back in range: the count restarts
    R->sim.vset = 700;
    ticks(1);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    ticks(1);                              // second consecutive reading over
    expectStopped("max_voltage");
}
void test_cutoff_max_voltage_is_strictly_greater_in_raw_hundredths() {
    startOk();
    CutoffRequest c; c.max_voltage_v = 5.5;
    startWith(5, 1, c);
    R->sim.vset = 550;                     // exactly equal: not over
    ticks(30);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    R->sim.vset = 551;
    ticks(5);
    expectStopped("max_voltage");
}
void test_cutoff_max_time_fires_at_the_deadline_not_before() {
    startOk();
    CutoffRequest c; c.max_time_s = 10;
    startWith(5, 1, c);
    ticks(95);
    TEST_ASSERT_TRUE_MESSAGE(R->sim.outputOn, "not before 10 s");
    ticks(10);
    expectStopped("max_time");
    TEST_ASSERT_TRUE(R->ctl.status().stop_uptime_s >= 11);
}
void test_cutoff_max_energy() {
    startOk();                             // 5 V / 18.3 ohm = 0.273 A = 1.37 W
    CutoffRequest c; c.max_energy_wh = 0.004;   // ~10.5 s
    startWith(5, 1, c);
    ticks(80);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    ticks(60);
    expectStopped("max_energy");
    double e = R->ctl.status().energy_wh;
    TEST_ASSERT_TRUE(e >= 0.004 && e < 0.0045);       // stops promptly after reaching it
}
void test_cutoff_max_charge() {
    startOk();                             // 0.273 A
    CutoffRequest c; c.max_charge_ah = 0.001;   // ~13 s
    startWith(5, 1, c);
    ticks(120);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    ticks(40);
    expectStopped("max_charge");
    double q = R->ctl.status().charge_ah;
    TEST_ASSERT_TRUE(q >= 0.001 && q < 0.00115);
}
void test_cutoff_min_current_after_and_hold_in_cv() {
    R->sim.loadOhm = 100;                  // 5 V / 100 ohm = 0.05 A
    startOk();
    CutoffRequest c; c.min_current_a = 0.3; c.min_current_after_s = 6; c.min_current_hold_s = 5;
    startWith(5, 1, c);
    ticks(100);                            // 10 s: current has been low from the start, but not for 5 s after the 6 s grace
    TEST_ASSERT_TRUE_MESSAGE(R->sim.outputOn, "grace period + hold not yet over");
    ticks(15);                             // > 6 + 5 s
    expectStopped("min_current");
    TEST_ASSERT_TRUE(R->ctl.status().stop_uptime_s >= 11);
}
void test_cutoff_min_current_hold_restarts_when_current_recovers() {
    R->sim.loadOhm = 100;
    startOk();
    CutoffRequest c; c.min_current_a = 0.3; c.min_current_after_s = 0; c.min_current_hold_s = 5;
    startWith(5, 1, c);
    ticks(40);                             // 4 s low
    R->sim.loadOhm = 10;                   // 0.5 A: above the threshold
    ticks(10);
    R->sim.loadOhm = 100;
    ticks(40);                             // 4 s low again (< 5 s)
    TEST_ASSERT_TRUE(R->sim.outputOn);
    ticks(20);
    expectStopped("min_current");
}
void test_cutoff_min_current_ignored_in_cc_mode() {
    R->sim.loadOhm = 4;                    // wants 1.25 A at 5 V
    startOk();
    CutoffRequest c; c.min_current_a = 0.4; c.min_current_after_s = 0; c.min_current_hold_s = 5;
    startWith(5, 1, c);                    // CC at 1 A, above the threshold
    TEST_ASSERT_TRUE(R->ctl.setCurrent(0.3).ok);   // the caller lowers I-SET: CC mode, i_out 0.3 A < 0.4 A
    ticks(15);
    TEST_ASSERT_EQUAL_STRING("CC", R->ctl.status().mode);
    TEST_ASSERT_TRUE(R->ctl.status().i_out < 0.4);
    ticks(120);
    TEST_ASSERT_TRUE_MESSAGE(R->sim.outputOn, "min_current applies in CV only");
}
void test_cutoff_triggers_verified_off_with_the_retry_latch() {
    startOk();
    CutoffRequest c; c.max_time_s = 5;
    startWith(5, 1, c);
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 3);          // the 3 OFF tries are swallowed
    ticks(70);
    TEST_ASSERT_EQUAL_STRING("max_time", stopReason());
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
    R->run(2500, 50);                                  // the one-per-second latch finishes the job
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_cutoffs_work_with_no_tool_calls_at_all() {
    startOk();
    CutoffRequest c; c.max_time_s = 20;
    startWith(5, 1, c);
    R->run(25000, 50);                                 // only tick(): no MCP, no gateway, no WiFi in the core
    expectStopped("max_time");
}
void test_lease_still_ends_a_run_with_cutoffs_armed() {
    startOk();
    CutoffRequest c; c.max_time_s = 3000;
    startWith(5, 1, c, 10);
    R->run(12000, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("lease_expired", stopReason());
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
}
void test_cutoffs_are_disarmed_when_the_run_is_ended_by_something_else() {
    startOk();
    CutoffRequest c; c.max_time_s = 5; c.max_energy_wh = 0.001;
    startWith(5, 1, c);
    R->ctl.outputOff();
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
    TEST_ASSERT_TRUE(R->ctl.outputOn(300).ok);         // a plain ON afterwards is not subject to the old cutoffs
    R->run(20000, 50);
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
void test_cutoffs_disarm_on_fault_and_front_panel_off_and_link_loss() {
    for (int scenario = 0; scenario < 3; scenario++) {
        fresh();
        startOk();
        CutoffRequest c; c.max_time_s = 3000;
        startWith(5, 1, c);
        ticks(5);
        if (scenario == 0) { R->sim.ocp = 10; }         // 0.27 A > 0.10 A -> OCP trip
        if (scenario == 1) { R->sim.outputOn = false; }
        if (scenario == 2) { killLink(); }
        R->run(4000, 50);
        TEST_ASSERT_FALSE_MESSAGE(R->ctl.status().cutoffs.any(), "cutoffs must not outlive the run");
    }
}
void test_nothing_is_armed_after_a_reboot() {
    R->sim.outputOn = true;                            // an output found ON at boot (e.g. after an ESP reset)
    R->ctl.begin();
    R->run(1500, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_FALSE(s.cutoffs.any());
    TEST_ASSERT_TRUE(s.job.type == JobType::None);
    TEST_ASSERT_TRUE(s.lease_remaining_s > 0 && s.lease_remaining_s <= 60);   // only the 60 s boot lease applies
}

// ================================================================ C. psu_ramp
static void onUnderLease(double v, double a, int lease) {
    R->sim.vset = (uint16_t)(v * 100 + 0.5); R->sim.iset = (uint16_t)(a * 100 + 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(lease).ok);
    R->run(500, 50);
}
static void refuseRamp(double to, int64_t dur, Err want) {
    size_t before = nWrites();
    OpResult o = R->ctl.ramp(to, dur);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL_MESSAGE((int)want, (int)o.err, o.message.c_str());
    TEST_ASSERT_EQUAL_MESSAGE(before, nWrites(), "a refused ramp must not write ANYTHING");
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
}

void test_ramp_refused_when_output_off_without_writing() {
    startOk();
    refuseRamp(10, 10, Err::NotOn);
}
void test_ramp_refused_when_output_is_on_without_a_lease() {
    R->sim.outputOn = true; R->sim.vset = 500;
    R->ctl.begin();                                    // adopted with a boot lease...
    R->run(1200, 50);
    R->sim.outputOn = false;                           // ...then off and on again at the front panel: no lease
    R->run(1200, 50);
    R->sim.outputOn = true;
    R->run(1200, 50);
    refuseRamp(10, 10, Err::NotOn);
}
void test_ramp_refused_on_bad_arguments_without_writing() {
    onUnderLease(5, 1, 600);
    refuseRamp(20.01, 10, Err::OverCap);
    refuseRamp(-1, 10, Err::InvalidArgument);
    refuseRamp(NAN, 10, Err::InvalidArgument);
    refuseRamp(INFINITY, 10, Err::InvalidArgument);
    refuseRamp(10, 0, Err::InvalidArgument);
    refuseRamp(10, 3601, Err::InvalidArgument);
    refuseRamp(10, -5, Err::InvalidArgument);
}
void test_ramp_refused_when_target_has_no_margin_below_device_ovp() {
    R->sim.ovp = 1000;
    onUnderLease(5, 1, 600);
    refuseRamp(9.6, 10, Err::ProtectionBelowSetpoint);
}
void test_ramp_refused_when_duration_exceeds_the_lease() {
    onUnderLease(5, 1, 30);
    size_t before = nWrites();
    OpResult o = R->ctl.ramp(10, 40);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::LeaseTooShort, (int)o.err);
    TEST_ASSERT_TRUE(contains(o.message, "extend the lease first with psu_keepalive"));
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_ramp_refused_when_link_down() {
    onUnderLease(5, 1, 600);
    killLink();
    R->run(500, 50);
    OpResult o = R->ctl.ramp(10, 10);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.err == Err::LinkDown);
}
void test_ramp_refused_above_the_armed_max_voltage_cutoff() {
    startOk();
    CutoffRequest c; c.max_voltage_v = 8;
    startWith(5, 1, c);
    refuseRamp(8.5, 20, Err::InvalidArgument);
    TEST_ASSERT_TRUE(R->ctl.ramp(8.0, 20).ok);         // up to the cutoff is fine
}
void test_ramp_steps_linearly_with_verified_writes() {
    onUnderLease(5, 1, 600);
    size_t before = writesTo(zk::REG_VSET);
    OpResult o = R->ctl.ramp(10, 10);                  // 500 steps of 0.01 V possible, but >= 200 ms/step: 50 steps of 0.10 V
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::Ramp);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Running);
    TEST_ASSERT_EQUAL(50, R->ctl.status().job.ramp_steps_total);
    R->run(5000, 50);                                  // halfway
    PsuStatus mid = R->ctl.status();
    TEST_ASSERT_TRUE(mid.v_set > 7.0 && mid.v_set < 8.0);
    TEST_ASSERT_TRUE(mid.job.state == JobState::Running);
    TEST_ASSERT_TRUE(mid.job.elapsed_s >= 4 && mid.job.elapsed_s <= 6);
    R->run(6000, 50);
    PsuStatus end = R->ctl.status();
    TEST_ASSERT_EQUAL(1000, R->sim.vset);
    TEST_ASSERT_TRUE(end.job.state == JobState::Done);
    TEST_ASSERT_EQUAL_STRING("completed", end.job.reason.c_str());
    TEST_ASSERT_TRUE(R->sim.outputOn);
    size_t vWrites = writesTo(zk::REG_VSET) - before;
    TEST_ASSERT_EQUAL(50, vWrites);                    // one verified write per step, no more
    // monotone and never above the target
    int prev = 500;
    size_t seen = 0;
    for (auto& w : R->sim.writeLog()) {
        if (w.addr != zk::REG_VSET) continue;
        if (++seen <= before) continue;
        TEST_ASSERT_TRUE(w.value >= prev && w.value <= 1000);
        prev = w.value;
    }
}
void test_ramp_step_count_is_limited_by_the_resolution() {
    onUnderLease(5, 1, 600);
    OpResult o = R->ctl.ramp(5.05, 60);                // |dv| = 0.05 V = 5 steps of 0.01 V (<< 300 possible)
    TEST_ASSERT_TRUE(o.ok);
    TEST_ASSERT_EQUAL(5, R->ctl.status().job.ramp_steps_total);
    R->run(61000, 50);
    TEST_ASSERT_EQUAL(505, R->sim.vset);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Done);
}
void test_ramp_downwards() {
    onUnderLease(10, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(4, 10).ok);
    R->run(11000, 50);
    TEST_ASSERT_EQUAL(400, R->sim.vset);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Done);
}
void test_ramp_to_the_current_value_is_done_immediately_without_writes() {
    onUnderLease(5, 1, 600);
    size_t before = nWrites();
    OpResult o = R->ctl.ramp(5, 10);
    TEST_ASSERT_TRUE(o.ok);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Done);
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_ramp_does_not_extend_the_lease() {
    onUnderLease(5, 1, 20);
    TEST_ASSERT_TRUE(R->ctl.ramp(8, 15).ok);
    R->run(25000, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);                // lease dead-man still applies
    TEST_ASSERT_EQUAL_STRING("lease_expired", stopReason());
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Done);   // it had finished before
}
void test_second_job_refused_with_job_busy_nothing_written() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 60).ok);
    size_t before = nWrites();
    OpResult o = R->ctl.ramp(8, 10);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)o.err);
    ChargeRequest ch; ch.cv_volts = 4.2; ch.cc_amps = 1; ch.cutoff_amps = 0.1; ch.max_time_s = 600;
    OpResult c = R->ctl.charge(ch);
    TEST_ASSERT_FALSE(c.ok);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)c.err);
    OpResult st = R->ctl.start(sr());
    TEST_ASSERT_FALSE(st.ok);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)st.err);
    TEST_ASSERT_EQUAL(before, nWrites());
}
void test_set_voltage_current_output_on_refused_while_a_job_runs() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 60).ok);
    size_t before = nWrites();
    OpResult v = R->ctl.setVoltage(3);
    OpResult i = R->ctl.setCurrent(0.5);
    OpResult on = R->ctl.outputOn(30);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)v.err);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)i.err);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)on.err);
    TEST_ASSERT_EQUAL(before, nWrites());
    TEST_ASSERT_TRUE(R->ctl.keepalive(300).ok);        // the ramp's lease can still be extended
}
void test_ramp_aborts_on_verify_mismatch_and_holds_a_known_safe_setpoint() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 10).ok);
    R->sim.ignoreWritesTo(zk::REG_VSET, 2, 10);        // 10 steps land, then the verified write fails (write + retry)
    R->run(6000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("verify_mismatch", s.job.reason.c_str());
    TEST_ASSERT_TRUE(R->sim.outputOn);                 // holds under its lease
    TEST_ASSERT_EQUAL(600, R->sim.vset);               // the last verified value, no more stepping
    R->run(5000, 50);
    TEST_ASSERT_EQUAL(600, R->sim.vset);
}
void test_ramp_aborts_when_output_is_switched_off() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 30).ok);
    R->run(3000, 50);
    R->ctl.outputOff();
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("manual", s.job.reason.c_str());
    int v = R->sim.vset;
    R->run(5000, 50);
    TEST_ASSERT_EQUAL(v, R->sim.vset);                 // stepping stopped
}
void test_ramp_aborts_on_fault() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 30).ok);
    R->run(2000, 50);
    R->sim.ocp = 5;                                    // load current now above the OCP: trip
    R->run(2000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("fault", s.job.reason.c_str());
}
void test_ramp_aborts_on_link_loss_and_output_goes_off() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 60).ok);
    R->run(2000, 50);
    killLink();
    R->run(4000, 50);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("link_lost", R->ctl.status().job.reason.c_str());
    restoreLink();
    R->run(2500, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);                // the OFF latch finished it
}
void test_ramp_aborts_when_a_cutoff_fires_and_cutoffs_still_apply() {
    startOk();
    CutoffRequest c; c.max_time_s = 8;
    startWith(5, 1, c);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 30).ok);
    R->run(10000, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("max_time", stopReason());
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("max_time", R->ctl.status().job.reason.c_str());
}
void test_ramp_aborts_when_the_lease_runs_out() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 100).ok);
    TEST_ASSERT_TRUE(R->ctl.keepalive(8).ok);          // lease shortened under the running job
    R->run(10000, 50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("lease_expired", R->ctl.status().job.reason.c_str());
}
void test_ramp_stops_before_a_step_that_would_cross_a_tightened_protection() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 20).ok);
    R->run(4000, 50);
    TEST_ASSERT_TRUE(R->ctl.setProtection(8.0, std::nullopt).ok);   // allowed: >= V-SET + margin right now
    R->run(21000, 50);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("protection", s.job.reason.c_str());
    TEST_ASSERT_TRUE(R->sim.vset + 50 <= R->sim.ovp);  // never above OVP - margin
    TEST_ASSERT_TRUE(R->sim.outputOn);
}

// ================================================================ C. psu_job_cancel
void test_cancel_ramp_holds_the_verified_setpoint_and_keeps_the_output_on() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 20).ok);
    R->run(5000, 50);
    OpResult o = R->ctl.jobCancel();
    TEST_ASSERT_TRUE(o.ok);
    TEST_ASSERT_TRUE(o.cancelled);
    TEST_ASSERT_TRUE(o.job_type == JobType::Ramp);
    int held = R->sim.vset;
    TEST_ASSERT_TRUE(held > 500 && held < 1000);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("job_cancelled", s.job.reason.c_str());
    TEST_ASSERT_TRUE(s.lease_remaining_s > 500);       // normal lease untouched
    size_t before = nWrites();
    R->run(20000, 50);
    TEST_ASSERT_EQUAL(held, R->sim.vset);
    TEST_ASSERT_EQUAL(before, nWrites());              // no further stepping
}
void test_cancel_without_a_job_is_a_noop_that_writes_nothing() {
    onUnderLease(5, 1, 600);
    size_t before = nWrites();
    OpResult o = R->ctl.jobCancel();
    TEST_ASSERT_TRUE(o.ok);
    TEST_ASSERT_FALSE(o.cancelled);
    TEST_ASSERT_EQUAL(before, nWrites());
    TEST_ASSERT_TRUE(R->sim.outputOn);
}
void test_cancel_twice_second_is_false() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(10, 20).ok);
    TEST_ASSERT_TRUE(R->ctl.jobCancel().cancelled);
    TEST_ASSERT_FALSE(R->ctl.jobCancel().cancelled);
}
void test_cancel_after_the_job_finished_is_false() {
    onUnderLease(5, 1, 600);
    TEST_ASSERT_TRUE(R->ctl.ramp(5.05, 5).ok);
    R->run(6000, 50);
    TEST_ASSERT_FALSE(R->ctl.jobCancel().cancelled);
}

// ================================================================ D. psu_charge on the battery model
static void battery(int cells, double capAh, double soc, double rint = 0.1) {
    R->sim.battery.enabled = true; R->sim.battery.connected = true;
    R->sim.battery.cells = cells; R->sim.battery.capacityAh = capAh; R->sim.battery.soc = soc; R->sim.battery.rIntOhm = rint;
}
static ChargeRequest cr(double cv = 4.2, double cc = 1.0, double cut = 0.1, int64_t maxT = 7200) {
    ChargeRequest r; r.cv_volts = cv; r.cc_amps = cc; r.cutoff_amps = cut; r.max_time_s = maxT; return r;
}
static void refuseCharge(const ChargeRequest& r, Err want) {
    size_t before = nWrites();
    OpResult o = R->ctl.charge(r);
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL_MESSAGE((int)want, (int)o.err, o.message.c_str());
    TEST_ASSERT_EQUAL_MESSAGE(before, nWrites(), "a refused charge must not write ANYTHING");
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_FALSE(o.rolled_back);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
}
static void runSeconds(int s) { R->run((uint32_t)s * 1000, 100); }

void test_charge_refuses_bad_arguments_without_writing() {
    battery(1, 0.5, 0.5);
    startOk();
    refuseCharge(cr(20.01), Err::OverCap);
    refuseCharge(cr(4.2, 5.01), Err::OverCap);
    refuseCharge(cr(-1), Err::InvalidArgument);
    refuseCharge(cr(NAN), Err::InvalidArgument);
    refuseCharge(cr(4.2, NAN), Err::InvalidArgument);
    refuseCharge(cr(4.2, 1, 0.04), Err::InvalidArgument);          // below 0.05 A
    refuseCharge(cr(4.2, 1, 1.01), Err::InvalidArgument);          // above cc
    refuseCharge(cr(4.2, 1, NAN), Err::InvalidArgument);
    refuseCharge(cr(4.2, 1, 0.1, 59), Err::InvalidArgument);
    refuseCharge(cr(4.2, 1, 0.1, 86401), Err::InvalidArgument);
    refuseCharge(cr(4.2, 1, 0.1, 0), Err::InvalidArgument);        // required
    ChargeRequest t = cr(); t.taper_hold_s = 9; refuseCharge(t, Err::InvalidArgument);
    t.taper_hold_s = 301; refuseCharge(t, Err::InvalidArgument);
    ChargeRequest q = cr(); q.max_charge_ah = 0; refuseCharge(q, Err::InvalidArgument);
    q.max_charge_ah = NAN; refuseCharge(q, Err::InvalidArgument);
}
void test_charge_accepts_range_boundaries() {
    battery(1, 0.5, 0.5);
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.05, 60); r.taper_hold_s = 10;
    TEST_ASSERT_TRUE_MESSAGE(R->ctl.charge(r).ok, "min boundaries");
    TEST_ASSERT_TRUE(R->ctl.jobCancel().cancelled);
    ChargeRequest r2 = cr(4.2, 1.0, 1.0, 86400); r2.taper_hold_s = 300;
    TEST_ASSERT_TRUE_MESSAGE(R->ctl.charge(r2).ok, "max boundaries (cutoff == cc)");
}
void test_charge_refuses_when_output_is_on_or_link_down_or_fault() {
    battery(1, 0.5, 0.5);
    startOk();
    R->sim.fault = 1;
    refuseCharge(cr(), Err::Fault);
    R->sim.fault = 0;
    R->run(1200, 50);
    TEST_ASSERT_TRUE(R->ctl.outputOn(60).ok);
    size_t before = nWrites();
    OpResult o = R->ctl.charge(cr());
    TEST_ASSERT_EQUAL((int)Err::OutputOn, (int)o.err);
    TEST_ASSERT_EQUAL(before, nWrites());
    R->ctl.outputOff();
    killLink();
    R->run(2500, 50);
    refuseCharge(cr(), Err::LinkDown);
}
void test_charge_protection_guard_without_set_protection() {
    battery(1, 0.5, 0.5);
    ChargeRequest r = cr(); r.set_protection = false;
    startOk();                                         // device OVP 130 V, OCP 23 A: far too loose
    refuseCharge(r, Err::ProtectionTooLoose);
    R->sim.ovp = 521; R->sim.ocp = 150;                // OVP 5.21 > cv + 1.0 V
    R->run(1200, 50);
    refuseCharge(r, Err::ProtectionTooLoose);
    R->sim.ovp = 520; R->sim.ocp = 201;                // OCP 2.01 A > cc + 1.0 A
    R->run(1200, 50);
    refuseCharge(r, Err::ProtectionTooLoose);
    R->sim.ocp = 200;                                  // both exactly at the guard
    R->run(1200, 50);
    OpResult o = R->ctl.charge(r);
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_EQUAL(520, R->sim.ovp);                // untouched: set_protection=false never writes protection
    noProtectionWrites();
}
void test_charge_set_protection_tightens_to_cv_plus_half_volt_and_cc_plus_half_amp() {
    battery(1, 0.5, 0.5);
    startOk();
    OpResult o = R->ctl.charge(cr());                  // set_protection defaults to true
    TEST_ASSERT_TRUE_MESSAGE(o.ok, o.message.c_str());
    TEST_ASSERT_EQUAL(470, R->sim.ovp);                // 4.2 + 0.5
    TEST_ASSERT_EQUAL(150, R->sim.ocp);                // 1.0 + 0.5
}
void test_charge_set_protection_never_raises_a_tighter_device_limit() {
    battery(1, 0.5, 0.5);
    R->sim.ovp = 480; R->sim.ocp = 120;                // already tighter than cv+0.5 / cc+0.5? ovp yes (4.8 > 4.7: tighten), ocp 1.2 < 1.5 keep
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr()).ok);
    TEST_ASSERT_EQUAL(470, R->sim.ovp);
    TEST_ASSERT_EQUAL(120, R->sim.ocp);                // kept: never raised
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OCP));
}
void test_charge_refused_when_tighter_device_limit_leaves_no_margin() {
    battery(1, 0.5, 0.5);
    R->sim.ovp = 460;                                  // 4.6 V < cv 4.2 + 0.5 margin
    startOk();
    refuseCharge(cr(), Err::ProtectionBelowSetpoint);
}
void test_charge_start_state_arms_cutoffs_and_job_bound_lease() {
    battery(1, 0.5, 0.5);
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.1, 7200); r.max_charge_ah = 0.9;
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_EQUAL(420, R->sim.vset);
    TEST_ASSERT_EQUAL(100, R->sim.iset);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    TEST_ASSERT_TRUE(s.job.type == JobType::Charge && s.job.state == JobState::Running);
    TEST_ASSERT_TRUE(s.cutoffs.max_voltage);
    TEST_ASSERT_EQUAL(450, s.cutoffs.max_voltage_cv);  // cv + 0.3 V
    TEST_ASSERT_TRUE(s.cutoffs.max_time && s.cutoffs.max_time_s == 7200);
    TEST_ASSERT_TRUE(s.cutoffs.max_charge);
    TEST_ASSERT_TRUE(s.lease_remaining_s >= 3600 && s.lease_remaining_s <= 3630);   // min(7200, 3600) + 30
    TEST_ASSERT_EQUAL_STRING("cc", s.job.phase);
}
void test_charge_lease_is_job_bound_no_keepalive_needed() {
    battery(1, 10.0, 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 7200)).ok);
    runSeconds(1200);                                  // 20 min, no keepalive: a 60 s lease would have ended it long ago
    TEST_ASSERT_TRUE(R->sim.outputOn);
    TEST_ASSERT_TRUE(R->ctl.status().lease_remaining_s >= 3600);
    runSeconds(5400);                                  // 110 min: remaining job time < 3600 s shortens the lease
    uint32_t rem = R->ctl.status().lease_remaining_s;
    TEST_ASSERT_TRUE(R->sim.outputOn);
    TEST_ASSERT_TRUE_MESSAGE(rem <= 600 + 31, "lease follows min(remaining job time, 3600) + 30");
}
void test_charge_lease_still_ends_the_output_if_the_job_logic_stops_running() {
    battery(1, 2.0, 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 120)).ok);
    runSeconds(10);
    R->clock.advance(200000);                          // the main loop stalls for 200 s (lease was ~150 s)
    R->ctl.tick();
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("lease_expired", stopReason());
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
}
void test_charge_runs_cc_then_cv_then_taper_complete_on_the_battery_model() {
    battery(1, 0.5, 0.5);
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.1, 7200); r.taper_hold_s = 30;
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    bool sawCc = false, sawCv = false, sawTaper = false;
    uint32_t t = 0;
    for (; t < 7200 && R->ctl.status().job.state == JobState::Running; t++) {
        runSeconds(1);
        const char* ph = R->ctl.status().job.phase;
        if (!strcmp(ph, "cc")) sawCc = true;
        if (!strcmp(ph, "cv")) sawCv = true;
        if (!strcmp(ph, "taper")) sawTaper = true;
    }
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(sawCc && sawCv && sawTaper);
    TEST_ASSERT_TRUE_MESSAGE(s.job.state == JobState::Done, "charge must complete");
    TEST_ASSERT_EQUAL_STRING("taper_complete", s.job.reason.c_str());
    TEST_ASSERT_EQUAL_STRING("taper_complete", stopReason());
    TEST_ASSERT_FALSE(R->sim.outputOn);                // verified OFF
    TEST_ASSERT_FALSE(s.cutoffs.any());
    TEST_ASSERT_TRUE(R->sim.battery.soc > 0.95);
    TEST_ASSERT_TRUE(s.charge_ah > 0.2 && s.charge_ah < 0.3);        // ~0.25 Ah into a 0.5 Ah pack from 50 %
    TEST_ASSERT_TRUE(s.job.charge_ah == s.charge_ah);
    TEST_ASSERT_TRUE(t > 600);                         // it took a realistic time (CC phase alone ~15 min)
}
void test_charge_never_completes_before_the_minimum_on_time() {
    battery(1, 0.5, 1.0);                              // already full: current is 0 from the start
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.1, 600); r.taper_hold_s = 10;
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    runSeconds(37);
    TEST_ASSERT_TRUE_MESSAGE(R->sim.outputOn, "30 s minimum on-time + 10 s hold");
    TEST_ASSERT_EQUAL_STRING("taper", R->ctl.status().job.phase);
    runSeconds(8);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("taper_complete", stopReason());
}
void test_charge_taper_hold_restarts_when_current_rises_again() {
    battery(1, 0.5, 1.0);
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.1, 600); r.taper_hold_s = 10;
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    runSeconds(35);                                    // taper timer running since 30 s
    R->sim.battery.soc = 0.9;                          // current jumps
    runSeconds(3);
    TEST_ASSERT_EQUAL_STRING("cc", R->ctl.status().job.phase);
    R->sim.battery.soc = 1.0;
    runSeconds(8);
    TEST_ASSERT_TRUE_MESSAGE(R->sim.outputOn, "the 10 s hold restarted");
    runSeconds(4);
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_charge_disconnected_battery_ends_the_charge() {
    battery(1, 2.0, 0.5);
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.1, 3600); r.taper_hold_s = 10;
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    runSeconds(60);
    TEST_ASSERT_EQUAL_STRING("cc", R->ctl.status().job.phase);
    R->sim.battery.connected = false;                  // cable pulled: i_out falls to 0, supply sits in CV at 4.2 V
    runSeconds(8);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    runSeconds(6);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_EQUAL_STRING("taper_complete", stopReason());
    TEST_ASSERT_TRUE(s.job.state == JobState::Done);
}
void test_charge_max_time_bounds_everything() {
    battery(1, 5.0, 0.2);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 90)).ok);
    runSeconds(100);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("max_time", stopReason());
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("max_time", R->ctl.status().job.reason.c_str());
}
void test_charge_max_charge_ah_cutoff() {
    battery(1, 5.0, 0.2);
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 0.1, 3600); r.max_charge_ah = 0.01;     // 36 s at 1 A
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    runSeconds(50);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("max_charge", stopReason());
}
void test_charge_max_voltage_cutoff_is_cv_plus_300mv_over_two_polls() {
    battery(1, 2.0, 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 3600)).ok);
    runSeconds(20);
    R->sim.battery.connected = false;                  // open circuit: the output now follows V-SET
    R->sim.vset = 460;                                 // and rises above 4.5 V (cv + 0.3 V)
    runSeconds(1);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("max_voltage", stopReason());
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
}
void test_charge_aborts_on_fault_manual_off_and_link_loss() {
    for (int sc = 0; sc < 3; sc++) {
        fresh();
        battery(1, 2.0, 0.5);
        startOk();
        TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 3600)).ok);
        runSeconds(10);
        if (sc == 0) R->sim.ocp = 50;                  // 1 A CC now above the OCP
        if (sc == 1) R->ctl.outputOff();
        if (sc == 2) killLink();
        runSeconds(5);
        PsuStatus s = R->ctl.status();
        TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
        TEST_ASSERT_EQUAL_STRING(sc == 0 ? "fault" : sc == 1 ? "manual" : "link_lost", s.job.reason.c_str());
        TEST_ASSERT_FALSE(s.cutoffs.any());
        if (sc == 2) { restoreLink(); runSeconds(3); }
        TEST_ASSERT_FALSE(R->sim.outputOn);
    }
}
void test_charge_refuses_keepalive_set_voltage_set_current_output_on_but_allows_off_and_tightening() {
    battery(1, 2.0, 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 3600)).ok);
    runSeconds(5);
    size_t before = nWrites();
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)R->ctl.keepalive(10).err);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)R->ctl.setVoltage(3).err);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)R->ctl.setCurrent(0.5).err);
    TEST_ASSERT_EQUAL((int)Err::JobBusy, (int)R->ctl.outputOn(30).err);
    TEST_ASSERT_EQUAL(before, nWrites());
    TEST_ASSERT_TRUE(R->ctl.status().lease_remaining_s > 3000);        // keepalive(10) did not shorten the job lease
    TEST_ASSERT_TRUE(R->ctl.setProtection(std::nullopt, 1.2).ok);      // tightening is still fine
    TEST_ASSERT_TRUE(R->ctl.outputOff().ok);
    TEST_ASSERT_TRUE(R->ctl.status().job.state == JobState::Aborted);
}
void test_cancel_charge_switches_off_verified_with_reason_job_cancelled() {
    battery(1, 2.0, 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 3600)).ok);
    runSeconds(20);
    OpResult o = R->ctl.jobCancel();
    TEST_ASSERT_TRUE(o.ok);
    TEST_ASSERT_TRUE(o.cancelled);
    TEST_ASSERT_TRUE(o.job_type == JobType::Charge);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL_STRING("job_cancelled", stopReason());
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.job.state == JobState::Aborted);
    TEST_ASSERT_EQUAL_STRING("job_cancelled", s.job.reason.c_str());
    TEST_ASSERT_FALSE(s.cutoffs.any());
    TEST_ASSERT_EQUAL(0, s.lease_remaining_s);
}
void test_cancel_charge_off_failure_is_reported_and_retried() {
    battery(1, 2.0, 0.5);
    startOk();
    TEST_ASSERT_TRUE(R->ctl.charge(cr(4.2, 1.0, 0.1, 3600)).ok);
    runSeconds(5);
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 3);
    OpResult o = R->ctl.jobCancel();
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_EQUAL((int)Err::OffFailed, (int)o.err);
    runSeconds(3);
    TEST_ASSERT_FALSE(R->sim.outputOn);                // the latch finishes it
    TEST_ASSERT_EQUAL_STRING("job_cancelled", stopReason());
}
void test_charge_start_rollback_leaves_no_job_and_previous_setpoints() {
    battery(1, 2.0, 0.5);
    startOk();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);          // the ON write is swallowed
    OpResult o = R->ctl.charge(cr());
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
    TEST_ASSERT_EQUAL(420, R->sim.vset);               // the previous 12 V would sit above the tightened 4.7 V OVP: NOT restored
    TEST_ASSERT_FALSE(o.rb_vset_restored);
    TEST_ASSERT_EQUAL(100, R->sim.iset);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(470, R->sim.ovp);                // protection stays tightened (safe) and the result says so
    TEST_ASSERT_TRUE(o.rb_protection_tightened);
}
void test_charge_boot_found_on_has_no_job_only_boot_lease() {
    R->sim.outputOn = true;
    R->ctl.begin();
    R->run(1500, 50);
    TEST_ASSERT_TRUE(R->ctl.status().job.type == JobType::None);
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
}

// ================================================================ E. defense in depth (regression tests for mutation checks)
void test_start_refuses_to_switch_on_if_the_protection_changed_mid_sequence() {
    startOk();
    // after the V-SET write lands, the OVP is lowered behind the firmware's back to within the margin of the new V-SET
    R->sim.onWrite = [](const ZkSim::WriteRecord& w) {
        if (w.addr == zk::REG_VSET) R->sim.ovp = (uint16_t)(w.value + 20);
    };
    OpResult o = R->ctl.start(sr(5, 0.5));
    TEST_ASSERT_FALSE(o.ok);
    TEST_ASSERT_TRUE(o.rolled_back);
    TEST_ASSERT_EQUAL((int)Err::ProtectionBelowSetpoint, (int)o.err);
    TEST_ASSERT_EQUAL_MESSAGE(0, writesTo(zk::REG_OUTPUT, 1), "ON must never be written when the margin is gone");
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_FALSE(R->ctl.status().cutoffs.any());
}
void test_charge_never_completes_while_still_in_cc_even_if_cutoff_equals_cc() {
    battery(1, 5.0, 0.2);                              // hours of CC ahead
    startOk();
    ChargeRequest r = cr(4.2, 1.0, 1.0, 600); r.taper_hold_s = 10;      // cutoff == cc: i_out == cutoff the whole time
    TEST_ASSERT_TRUE(R->ctl.charge(r).ok);
    runSeconds(80);
    TEST_ASSERT_TRUE_MESSAGE(R->sim.outputOn, "taper completion needs CV mode, not just a low current");
    TEST_ASSERT_EQUAL_STRING("cc", R->ctl.status().job.phase);
}
void test_cutoff_trigger_really_switches_the_output_off_not_just_disarms() {
    startOk();
    CutoffRequest c; c.max_time_s = 3;
    startWith(5, 1, c);
    ticks(40);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 1);
}
void test_ramp_never_writes_a_step_above_the_cap_even_if_the_device_vset_is_above() {
    R->sim.vset = 1900; R->sim.iset = 100;
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(600).ok);
    refuseRamp(20.01, 10, Err::OverCap);
}

void test_no_run_control_path_writes_the_protection_registers_unless_asked_to_tighten() {
    battery(1, 0.5, 0.5);
    R->sim.ovp = 520; R->sim.ocp = 200;                 // within the charge guard, so set_protection=false is accepted
    startOk();
    CutoffRequest c; c.max_time_s = 5;
    startWith(4.0, 0.5, c);                              // psu_start without ovp_v/ocp_a
    ticks(70);                                           // cutoff fires
    TEST_ASSERT_TRUE(R->ctl.outputOn(120).ok);
    TEST_ASSERT_TRUE(R->ctl.ramp(4.5, 10).ok);
    ticks(30);
    TEST_ASSERT_TRUE(R->ctl.jobCancel().cancelled);
    R->ctl.outputOff();
    R->sim.ignoreWritesTo(zk::REG_OUTPUT, 1);
    TEST_ASSERT_FALSE(R->ctl.start(sr(4.0, 0.5)).ok);    // rollback path
    ChargeRequest ch = cr(4.2, 1.0, 0.1, 600); ch.set_protection = false;
    TEST_ASSERT_TRUE(R->ctl.charge(ch).ok);
    R->ctl.jobCancel();
    TEST_ASSERT_TRUE(nWrites() > 20);
    noProtectionWrites();
    TEST_ASSERT_EQUAL(520, R->sim.ovp);
    TEST_ASSERT_EQUAL(200, R->sim.ocp);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_status_defaults_no_stop_no_job_no_cutoffs);
    RUN_TEST(test_energy_and_charge_integrate_on_device_over_the_on_time);
    RUN_TEST(test_integration_does_not_use_the_inferred_supply_registers);
    RUN_TEST(test_integration_resets_on_every_on_and_survives_off_for_readout);
    RUN_TEST(test_small_loads_below_50ma_are_undercounted_as_documented);
    RUN_TEST(test_integration_over_a_link_gap_is_conservative_not_zero);
    RUN_TEST(test_stop_reason_manual_for_output_off);
    RUN_TEST(test_stop_reason_lease_expired);
    RUN_TEST(test_stop_reason_boot_recovery_for_adopted_output);
    RUN_TEST(test_stop_reason_fault_when_the_supply_trips);
    RUN_TEST(test_stop_reason_link_lost);
    RUN_TEST(test_stop_reason_manual_when_switched_off_at_the_front_panel);
    RUN_TEST(test_stop_reason_only_records_real_stops);
    RUN_TEST(test_stop_reason_is_the_last_stop_since_boot);
    RUN_TEST(test_start_refuses_bad_setpoints_without_writing);
    RUN_TEST(test_start_refuses_bad_cutoffs_without_writing);
    RUN_TEST(test_start_accepts_cutoff_boundaries);
    RUN_TEST(test_start_refuses_when_link_down);
    RUN_TEST(test_start_refuses_with_latched_fault);
    RUN_TEST(test_start_refuses_when_output_already_on);
    RUN_TEST(test_start_checks_the_device_state_now_not_the_cache);
    RUN_TEST(test_start_refuses_when_device_ovp_leaves_no_margin_for_the_new_voltage);
    RUN_TEST(test_start_refuses_when_device_ocp_leaves_no_margin_for_the_new_current);
    RUN_TEST(test_start_margin_uses_the_NEW_setpoints_not_the_old_ones);
    RUN_TEST(test_start_protection_raise_is_refused_nothing_written);
    RUN_TEST(test_start_protection_below_new_setpoint_margin_refused_nothing_written);
    RUN_TEST(test_start_protection_invalid_numbers_refused);
    RUN_TEST(test_start_success_sets_current_then_voltage_then_on);
    RUN_TEST(test_start_default_lease_is_60);
    RUN_TEST(test_start_tightens_protection_first_when_raising_the_setpoints);
    RUN_TEST(test_start_keeps_the_margin_invariant_after_every_single_write);
    RUN_TEST(test_start_arms_cutoffs_and_reports_them_in_status);
    RUN_TEST(test_start_noop_setpoints_are_not_rewritten);
    RUN_TEST(test_start_tighten_equal_protection_is_not_rewritten);
    RUN_TEST(test_start_on_write_ignored_rolls_back_to_previous_setpoints);
    RUN_TEST(test_start_fault_on_turn_on_rolls_back);
    RUN_TEST(test_start_vset_write_failure_rolls_back_iset_and_never_turns_on);
    RUN_TEST(test_start_protection_write_failure_aborts_before_any_setpoint_write);
    RUN_TEST(test_start_rollback_keeps_protection_tightened_and_says_so);
    RUN_TEST(test_start_rollback_restore_failure_is_reported_not_hidden);
    RUN_TEST(test_start_rollback_never_restores_a_setpoint_that_would_sit_above_its_own_protection);
    RUN_TEST(test_start_rollback_never_restores_a_setpoint_above_the_hard_cap);
    RUN_TEST(test_start_after_failed_start_works_again);
    RUN_TEST(test_start_rollback_off_failure_keeps_retrying_via_the_latch);
    RUN_TEST(test_cutoff_max_voltage_needs_two_consecutive_polls);
    RUN_TEST(test_cutoff_max_voltage_is_strictly_greater_in_raw_hundredths);
    RUN_TEST(test_cutoff_max_time_fires_at_the_deadline_not_before);
    RUN_TEST(test_cutoff_max_energy);
    RUN_TEST(test_cutoff_max_charge);
    RUN_TEST(test_cutoff_min_current_after_and_hold_in_cv);
    RUN_TEST(test_cutoff_min_current_hold_restarts_when_current_recovers);
    RUN_TEST(test_cutoff_min_current_ignored_in_cc_mode);
    RUN_TEST(test_cutoff_triggers_verified_off_with_the_retry_latch);
    RUN_TEST(test_cutoffs_work_with_no_tool_calls_at_all);
    RUN_TEST(test_lease_still_ends_a_run_with_cutoffs_armed);
    RUN_TEST(test_cutoffs_are_disarmed_when_the_run_is_ended_by_something_else);
    RUN_TEST(test_cutoffs_disarm_on_fault_and_front_panel_off_and_link_loss);
    RUN_TEST(test_nothing_is_armed_after_a_reboot);
    RUN_TEST(test_ramp_refused_when_output_off_without_writing);
    RUN_TEST(test_ramp_refused_when_output_is_on_without_a_lease);
    RUN_TEST(test_ramp_refused_on_bad_arguments_without_writing);
    RUN_TEST(test_ramp_refused_when_target_has_no_margin_below_device_ovp);
    RUN_TEST(test_ramp_refused_when_duration_exceeds_the_lease);
    RUN_TEST(test_ramp_refused_when_link_down);
    RUN_TEST(test_ramp_refused_above_the_armed_max_voltage_cutoff);
    RUN_TEST(test_ramp_steps_linearly_with_verified_writes);
    RUN_TEST(test_ramp_step_count_is_limited_by_the_resolution);
    RUN_TEST(test_ramp_downwards);
    RUN_TEST(test_ramp_to_the_current_value_is_done_immediately_without_writes);
    RUN_TEST(test_ramp_does_not_extend_the_lease);
    RUN_TEST(test_second_job_refused_with_job_busy_nothing_written);
    RUN_TEST(test_set_voltage_current_output_on_refused_while_a_job_runs);
    RUN_TEST(test_ramp_aborts_on_verify_mismatch_and_holds_a_known_safe_setpoint);
    RUN_TEST(test_ramp_aborts_when_output_is_switched_off);
    RUN_TEST(test_ramp_aborts_on_fault);
    RUN_TEST(test_ramp_aborts_on_link_loss_and_output_goes_off);
    RUN_TEST(test_ramp_aborts_when_a_cutoff_fires_and_cutoffs_still_apply);
    RUN_TEST(test_ramp_aborts_when_the_lease_runs_out);
    RUN_TEST(test_ramp_stops_before_a_step_that_would_cross_a_tightened_protection);
    RUN_TEST(test_cancel_ramp_holds_the_verified_setpoint_and_keeps_the_output_on);
    RUN_TEST(test_cancel_without_a_job_is_a_noop_that_writes_nothing);
    RUN_TEST(test_cancel_twice_second_is_false);
    RUN_TEST(test_cancel_after_the_job_finished_is_false);
    RUN_TEST(test_charge_refuses_bad_arguments_without_writing);
    RUN_TEST(test_charge_accepts_range_boundaries);
    RUN_TEST(test_charge_refuses_when_output_is_on_or_link_down_or_fault);
    RUN_TEST(test_charge_protection_guard_without_set_protection);
    RUN_TEST(test_charge_set_protection_tightens_to_cv_plus_half_volt_and_cc_plus_half_amp);
    RUN_TEST(test_charge_set_protection_never_raises_a_tighter_device_limit);
    RUN_TEST(test_charge_refused_when_tighter_device_limit_leaves_no_margin);
    RUN_TEST(test_charge_start_state_arms_cutoffs_and_job_bound_lease);
    RUN_TEST(test_charge_lease_is_job_bound_no_keepalive_needed);
    RUN_TEST(test_charge_lease_still_ends_the_output_if_the_job_logic_stops_running);
    RUN_TEST(test_charge_runs_cc_then_cv_then_taper_complete_on_the_battery_model);
    RUN_TEST(test_charge_never_completes_before_the_minimum_on_time);
    RUN_TEST(test_charge_taper_hold_restarts_when_current_rises_again);
    RUN_TEST(test_charge_disconnected_battery_ends_the_charge);
    RUN_TEST(test_charge_max_time_bounds_everything);
    RUN_TEST(test_charge_max_charge_ah_cutoff);
    RUN_TEST(test_charge_max_voltage_cutoff_is_cv_plus_300mv_over_two_polls);
    RUN_TEST(test_charge_aborts_on_fault_manual_off_and_link_loss);
    RUN_TEST(test_charge_refuses_keepalive_set_voltage_set_current_output_on_but_allows_off_and_tightening);
    RUN_TEST(test_cancel_charge_switches_off_verified_with_reason_job_cancelled);
    RUN_TEST(test_cancel_charge_off_failure_is_reported_and_retried);
    RUN_TEST(test_charge_start_rollback_leaves_no_job_and_previous_setpoints);
    RUN_TEST(test_charge_boot_found_on_has_no_job_only_boot_lease);
    RUN_TEST(test_start_refuses_to_switch_on_if_the_protection_changed_mid_sequence);
    RUN_TEST(test_charge_never_completes_while_still_in_cc_even_if_cutoff_equals_cc);
    RUN_TEST(test_cutoff_trigger_really_switches_the_output_off_not_just_disarms);
    RUN_TEST(test_ramp_never_writes_a_step_above_the_cap_even_if_the_device_vset_is_above);
    RUN_TEST(test_no_run_control_path_writes_the_protection_registers_unless_asked_to_tighten);
    return UNITY_END();
}
