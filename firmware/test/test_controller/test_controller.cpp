#include <unity.h>
#include <algorithm>
#include <cmath>
#include <memory>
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

// ---- helpers ----
static int writesTo(uint16_t addr, int value = -1) {
    int n = 0;
    for (auto& w : R->sim.writeLog())
        if (w.addr == addr && (value < 0 || w.value == value)) n++;
    return n;
}
static bool contains(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static void startOk() { R->ctl.begin(); R->run(1200); }
// make the link unusable for a long time (every transaction times out)
static void killLink() { R->sim.dropNext(1000000); }
static void restoreLink() { R->sim.dropNext(0); }

// ================================================================ defaults / status
void test_default_limits_match_spec() {
    PsuLimits l;
    TEST_ASSERT_EQUAL(12500, l.max_vset_cv);        // v0.3.0: the module's full range
    TEST_ASSERT_EQUAL(2200, l.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, l.max_power_w);
    TEST_ASSERT_EQUAL(60, l.default_lease_s);
    TEST_ASSERT_EQUAL(3600, l.max_lease_s);
    TEST_ASSERT_EQUAL(5, l.min_lease_s);
    TEST_ASSERT_EQUAL(60, l.boot_lease_s);
    TEST_ASSERT_EQUAL(100, l.poll_ms);
    TEST_ASSERT_EQUAL(1000, l.slow_poll_ms);
    TEST_ASSERT_EQUAL(1200, l.ring_samples);       // fw 0.3.2: halved (4 minutes) to free 18.75 KB of heap
    TEST_ASSERT_EQUAL(200, l.sample_ms);
    TEST_ASSERT_FALSE(l.allow_protection_raise);
}
void test_status_scaling_and_fields() {
    R->sim.setCounters(70000.0, 70000.0);       // > 16 bit to prove the 32-bit low-word-first decode
    R->sim.vset = 1234; R->sim.iset = 250; R->sim.loadOhm = 10;
    R->sim.outputOn = true;
    R->ctl.setWifiRssi(-55);
    R->ctl.begin();
    R->clock.advance(5000); R->ctl.tick();
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.link_ok);
    TEST_ASSERT_EQUAL_DOUBLE(12.34, s.v_set);
    TEST_ASSERT_EQUAL_DOUBLE(2.5, s.i_set);
    TEST_ASSERT_TRUE(s.output_on);
    TEST_ASSERT_EQUAL_STRING("CV", s.mode);
    TEST_ASSERT_DOUBLE_WITHIN(0.01, 12.34, s.v_out);
    TEST_ASSERT_DOUBLE_WITHIN(0.011, 1.23, s.i_out);
    TEST_ASSERT_DOUBLE_WITHIN(0.2, 15.2, s.p_out);
    TEST_ASSERT_EQUAL_DOUBLE(140.0, s.v_in);       // the test rig supplies the converter from 140 V
    TEST_ASSERT_EQUAL_DOUBLE(28.5, s.temp_c);
    TEST_ASSERT_TRUE(s.charge_mah >= 70000 && s.charge_mah < 70100);
    TEST_ASSERT_TRUE(s.energy_mwh >= 70000);
    TEST_ASSERT_TRUE(s.protection_known);
    TEST_ASSERT_EQUAL_DOUBLE(130.0, s.ovp_v);
    TEST_ASSERT_EQUAL_DOUBLE(23.0, s.ocp_a);
    TEST_ASSERT_EQUAL(0, s.fault);
    TEST_ASSERT_EQUAL_STRING("none", s.fault_name);
    TEST_ASSERT_EQUAL(-55, s.wifi_rssi);
    TEST_ASSERT_TRUE(s.uptime_s >= 5);
}
void test_status_cc_mode_and_fault_names() {
    R->sim.vset = 1200; R->sim.iset = 50; R->sim.outputOn = true;   // 0.5 A limit into 18.3 ohm -> CC
    R->ctl.begin(); R->run(1200);
    TEST_ASSERT_EQUAL_STRING("CC", R->ctl.status().mode);
    R->sim.outputOn = false; R->sim.fault = 1; R->run(1200);
    TEST_ASSERT_EQUAL_STRING("OVP", R->ctl.status().fault_name);
    R->sim.fault = 2; R->run(1200);
    TEST_ASSERT_EQUAL_STRING("OCP", R->ctl.status().fault_name);
    R->sim.fault = 6; R->run(1200);
    TEST_ASSERT_EQUAL_STRING("unknown", R->ctl.status().fault_name);
    TEST_ASSERT_EQUAL(6, R->ctl.status().fault);
}
void test_link_goes_down_after_2s_of_failures_and_recovers() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.status().link_ok);
    killLink();
    R->run(1500);
    TEST_ASSERT_TRUE(R->ctl.status().link_ok);       // < 2 s since last good poll
    R->run(1500);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_FALSE(s.link_ok);
    TEST_ASSERT_TRUE(s.link_age_ms >= 2000);
    restoreLink();
    R->run(1200);
    TEST_ASSERT_TRUE(R->ctl.status().link_ok);
}
void test_single_crc_error_is_not_a_fault() {
    startOk();
    R->sim.corruptCrcOnce();
    R->run(300);
    TEST_ASSERT_TRUE(R->ctl.status().link_ok);
    TEST_ASSERT_EQUAL(0, R->ctl.status().fault);
}
void test_poll_cadence() {
    R->ctl.begin();
    uint32_t t0 = R->sim.transactionCount();
    R->run(1000, 10);
    uint32_t n = R->sim.transactionCount() - t0;
    TEST_ASSERT_TRUE_MESSAGE(n >= 10 && n <= 16, "about 9 fast + 1 slow (+prot) polls per second");
}
void test_never_polled_status_is_safe() {
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_FALSE(s.link_ok);
    TEST_ASSERT_EQUAL(-1, (long)s.link_age_ms);
    TEST_ASSERT_FALSE(s.protection_known);
}

// ================================================================ set_voltage / set_current
void test_set_voltage_ok_verified() {
    startOk();
    OpResult r = R->ctl.setVoltage(12.34);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(1234, r.value_raw);
    TEST_ASSERT_EQUAL(1234, R->sim.vset);
    TEST_ASSERT_EQUAL_DOUBLE(12.34, R->ctl.status().v_set);
}
void test_set_voltage_rounds_to_resolution() {
    startOk();
    TEST_ASSERT_EQUAL(500, R->ctl.setVoltage(5.004).value_raw);
    TEST_ASSERT_EQUAL(501, R->ctl.setVoltage(5.006).value_raw);
}
void test_set_voltage_cap_boundary() {
    startOk();
    OpResult ok = R->ctl.setVoltage(20.0);
    TEST_ASSERT_TRUE(ok.ok);
    TEST_ASSERT_EQUAL(2000, R->sim.vset);
}
void test_set_voltage_rejects_above_cap_without_clamping_or_writing() {
    startOk();
    R->sim.vset = 1200;
    OpResult r = R->ctl.setVoltage(20.01);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::OverCap, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "20"));
    TEST_ASSERT_EQUAL(1200, R->sim.vset);            // not clamped to 20.00
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());  // nothing even sent
    TEST_ASSERT_FALSE(R->ctl.setVoltage(125.0).ok);
    TEST_ASSERT_FALSE(R->ctl.setVoltage(1e300).ok);
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_set_voltage_rejects_negative_nan_inf() {
    startOk();
    const double bad[] = {-0.01, -5.0, NAN, INFINITY, -INFINITY};
    for (double v : bad) {
        OpResult r = R->ctl.setVoltage(v);
        TEST_ASSERT_FALSE(r.ok);
        TEST_ASSERT_EQUAL(Err::InvalidArgument, r.err);
    }
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_set_current_cap_and_invalid() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.setCurrent(5.0).ok);
    TEST_ASSERT_EQUAL(500, R->sim.iset);
    R->sim.writeLog();
    size_t before = R->sim.writeLog().size();
    OpResult r = R->ctl.setCurrent(5.01);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::OverCap, r.err);
    TEST_ASSERT_FALSE(R->ctl.setCurrent(-1).ok);
    TEST_ASSERT_FALSE(R->ctl.setCurrent(NAN).ok);
    TEST_ASSERT_FALSE(R->ctl.setCurrent(INFINITY).ok);
    TEST_ASSERT_EQUAL(500, R->sim.iset);
    TEST_ASSERT_EQUAL(before, R->sim.writeLog().size());
}
void test_set_voltage_readback_mismatch_retries_once_then_succeeds() {
    startOk();
    R->sim.ignoreNextWrites(1);
    OpResult r = R->ctl.setVoltage(7.5);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(750, R->sim.vset);
    TEST_ASSERT_EQUAL(2, writesTo(zk::REG_VSET));
}
void test_set_voltage_persistent_mismatch_is_error_not_success() {
    startOk();
    R->sim.ignoreNextWrites(2);
    OpResult r = R->ctl.setVoltage(7.5);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::VerifyMismatch, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "1200"));   // says what the device actually holds
    TEST_ASSERT_EQUAL(1200, R->sim.vset);
    TEST_ASSERT_EQUAL(2, writesTo(zk::REG_VSET));    // exactly one retry, no loop
}
void test_set_voltage_write_ack_lost_but_applied_is_verified_by_readback() {
    startOk();
    R->sim.dropResponseNext(1);
    OpResult r = R->ctl.setVoltage(9.0);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_VSET));
}
void test_set_voltage_dead_link_is_error() {
    startOk();
    killLink();
    OpResult r = R->ctl.setVoltage(5.0);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_TRUE(r.err == Err::LinkDown || r.err == Err::VerifyMismatch);
    TEST_ASSERT_FALSE(r.message.empty());
}
void test_set_voltage_while_on_refuses_above_device_ovp() {
    R->sim.ovp = 1500;
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn().ok);
    OpResult r = R->ctl.setVoltage(16.0);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(1200, R->sim.vset);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(14.0).ok);     // below OVP: fine, live change allowed
}

// ================================================================ output_on
void test_output_on_success_sets_default_lease() {
    startOk();
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    PsuStatus s = R->ctl.status();
    TEST_ASSERT_TRUE(s.output_on);
    TEST_ASSERT_EQUAL(60, s.lease_remaining_s);
    TEST_ASSERT_EQUAL(60, r.lease_remaining_s);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
}
void test_output_on_custom_lease() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(5).ok);
    TEST_ASSERT_EQUAL(5, R->ctl.status().lease_remaining_s);
    R->ctl.outputOff();
    TEST_ASSERT_TRUE(R->ctl.outputOn(3600).ok);
    TEST_ASSERT_EQUAL(3600, R->ctl.status().lease_remaining_s);
}
void test_output_on_lease_out_of_range_rejected_no_write() {
    startOk();
    for (int64_t bad : {(int64_t)4, (int64_t)0, (int64_t)-1, (int64_t)3601, (int64_t)100000}) {
        OpResult r = R->ctl.outputOn(bad);
        TEST_ASSERT_FALSE(r.ok);
        TEST_ASSERT_EQUAL(Err::InvalidArgument, r.err);
    }
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_output_on_refused_when_link_down() {
    startOk();
    killLink();
    R->run(3000);
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::LinkDown, r.err);
    restoreLink();
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT, 1));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_output_on_refused_with_latched_fault_and_points_to_clear_fault() {
    startOk();
    R->sim.fault = 1;
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::Fault, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "clear_fault"));
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL(1, R->sim.fault);   // untouched: output_on must not clear faults implicitly
}
void test_output_on_refused_when_device_vset_above_cap() {
    startOk();
    R->sim.vset = 2001;
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::SetpointOverCap, r.err);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
}
void test_output_on_refused_when_device_iset_above_cap() {
    startOk();
    R->sim.iset = 501;
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::SetpointOverCap, r.err);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
}
void test_output_on_refused_when_ovp_below_vset() {
    startOk();
    R->sim.ovp = 1100;   // < V-SET 12.00
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "protection limit below setpoint"));
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL(0, R->sim.fault);   // never even attempted the trip
}
void test_output_on_refused_when_ocp_below_iset() {
    startOk();
    R->sim.ocp = 50;     // < I-SET 1.00
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
}
void test_output_on_checks_device_state_now_not_cache() {
    startOk();                 // cache says V-SET 12.00
    R->sim.vset = 2500;        // changed behind our back (front panel) after the last poll
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::SetpointOverCap, r.err);
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
}
void test_output_on_write_ignored_is_reported_not_assumed() {
    startOk();
    R->sim.ignoreNextWrites(1);
    uint64_t t0 = R->clock.nowMs();
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::NotConfirmed, r.err);
    uint64_t dt = R->clock.nowMs() - t0;
    TEST_ASSERT_TRUE(dt >= 1500 && dt < 2500);        // waited the full 1.5 s verification window
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_FALSE(R->ctl.status().output_on);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1)); // no blind re-write of ON
}
void test_output_on_reports_fault_that_appears() {
    startOk();
    R->sim.tripOnNextOn(2);
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::Fault, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "OCP"));
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_EQUAL(2, R->ctl.status().fault);
}
void test_output_on_ack_lost_but_output_on_is_success() {
    startOk();
    R->sim.dropNextWriteAck();          // the ON write executes but its reply is lost
    OpResult r = R->ctl.outputOn();
    TEST_ASSERT_TRUE(r.ok);             // verified by readback, not by the ack
    TEST_ASSERT_TRUE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
}
void test_output_on_when_link_dies_during_verification_attempts_off() {
    startOk();
    // The ON write is ignored/late, then the link dies (replies lost, requests still arrive):
    // state is unknown, so the controller must fail safe and issue OFF.
    static SimRig* rig; rig = R.get();
    R->sim.ignoreNextWrites(1);
    R->clock.onSleep = [](uint32_t) { rig->sim.dropResponseNext(1000000); };
    OpResult r = R->ctl.outputOn();
    R->clock.onSleep = nullptr;
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::LinkDown, r.err);
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 1);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
}
void test_output_on_when_already_on_renews_lease() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(10).ok);
    R->run(5000);
    TEST_ASSERT_TRUE(R->ctl.outputOn(30).ok);
    TEST_ASSERT_EQUAL(30, R->ctl.status().lease_remaining_s);
}
void test_two_write_recovery_then_output_on() {
    startOk();
    R->sim.fault = 1;
    OpResult c = R->ctl.clearFault();
    TEST_ASSERT_TRUE(c.ok);
    TEST_ASSERT_TRUE(R->ctl.outputOn().ok);
    TEST_ASSERT_TRUE(R->sim.outputOn);
}

// ================================================================ lease / dead-man
void test_lease_expiry_switches_off() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(10).ok);
    R->run(9500);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    TEST_ASSERT_TRUE(R->ctl.status().lease_remaining_s <= 1);
    R->run(1500);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_FALSE(R->ctl.status().output_on);
}
void test_lease_expiry_retries_off_when_writes_are_ignored() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(5).ok);
    R->sim.ignoreNextWrites(4);    // first 3 verified attempts fail, plus one retry on the next second
    R->run(5200);
    R->run(1100);
    R->run(3000);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 4);
}
void test_keepalive_extends_lease() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(10).ok);
    R->run(8000);
    OpResult k = R->ctl.keepalive(10);
    TEST_ASSERT_TRUE(k.ok);
    TEST_ASSERT_EQUAL(10, k.lease_remaining_s);
    R->run(8000);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    R->run(3000);
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_keepalive_default_lease_and_range() {
    startOk();
    R->ctl.outputOn(10);
    TEST_ASSERT_EQUAL(60, R->ctl.keepalive().lease_remaining_s);
    OpResult bad = R->ctl.keepalive(4);
    TEST_ASSERT_FALSE(bad.ok);
    TEST_ASSERT_EQUAL(Err::InvalidArgument, bad.err);
    TEST_ASSERT_FALSE(R->ctl.keepalive(3601).ok);
    TEST_ASSERT_EQUAL(60, R->ctl.status().lease_remaining_s);   // rejected requests do not change the lease
}
void test_keepalive_when_off_is_error_and_creates_no_lease() {
    startOk();
    OpResult k = R->ctl.keepalive(30);
    TEST_ASSERT_FALSE(k.ok);
    TEST_ASSERT_EQUAL(Err::NotOn, k.err);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
}
void test_keepalive_when_output_on_but_not_ours_is_refused() {
    // Output turned on at the front panel AFTER boot: no lease, keepalive must not adopt it.
    startOk();
    R->sim.outputOn = true;
    R->run(1200);
    OpResult k = R->ctl.keepalive(30);
    TEST_ASSERT_FALSE(k.ok);
    TEST_ASSERT_EQUAL(Err::NotOn, k.err);
}
void test_keepalive_with_dead_link_does_not_extend() {
    startOk();
    R->ctl.outputOn(10);
    killLink();
    OpResult k = R->ctl.keepalive(100);
    TEST_ASSERT_FALSE(k.ok);
    TEST_ASSERT_TRUE(R->ctl.status().lease_remaining_s <= 10);
}
void test_external_off_clears_lease() {
    startOk();
    R->ctl.outputOn(60);
    R->sim.ocp = 50; R->sim.loadOhm = 18.3;   // trips on next update: OCP
    R->run(1200);
    TEST_ASSERT_FALSE(R->ctl.status().output_on);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_EQUAL(2, R->ctl.status().fault);
}

// ================================================================ boot behaviour
void test_boot_with_output_off_writes_nothing_ever() {
    R->ctl.begin();
    R->run(30000);
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_boot_adopts_lease_when_output_found_on() {
    R->sim.outputOn = true;
    R->ctl.begin();
    TEST_ASSERT_EQUAL(60, R->ctl.status().lease_remaining_s);
    R->run(59000);
    TEST_ASSERT_TRUE(R->sim.outputOn);
    R->run(3000);
    TEST_ASSERT_FALSE(R->sim.outputOn);               // a reset ESP cannot leave an unmanaged output on
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
}
void test_boot_adoption_deferred_until_link_up() {
    R->sim.outputOn = true;
    R->sim.dropNext(40);
    R->ctl.begin();
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    R->sim.dropNext(0);
    R->run(1500);
    TEST_ASSERT_EQUAL(true, R->ctl.status().lease_remaining_s > 0);
    R->run(62000);
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_boot_does_not_adopt_when_output_off() {
    R->ctl.begin();
    R->run(2000);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
}

// ================================================================ link loss while on
void test_link_loss_while_on_keeps_trying_off_each_second() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn(3600).ok);
    killLink();
    R->run(5000);                                  // link is down: attempts fail silently
    uint32_t t0 = R->sim.transactionCount();
    R->run(3000);
    TEST_ASSERT_TRUE_MESSAGE(R->sim.transactionCount() - t0 >= 3, "should attempt OFF about every second");
    TEST_ASSERT_TRUE(R->sim.outputOn);
    restoreLink();
    R->run(1500);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_TRUE(writesTo(zk::REG_OUTPUT, 0) >= 1);
}

// ================================================================ output_off
void test_output_off_ok_and_verified() {
    startOk();
    R->ctl.outputOn();
    OpResult r = R->ctl.outputOff();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
    TEST_ASSERT_FALSE(R->ctl.status().output_on);
}
void test_output_off_allowed_with_latched_fault() {
    startOk();
    R->sim.fault = 2;
    R->run(1200);
    OpResult r = R->ctl.outputOff();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 0));
    TEST_ASSERT_EQUAL(2, R->sim.fault);             // does not touch the latch
}
void test_output_off_allowed_with_stale_link_and_violated_preconditions() {
    startOk();
    R->ctl.outputOn();
    R->sim.vset = 2500; R->sim.ovp = 100; R->sim.outputOn = true;   // preconditions all broken
    OpResult r = R->ctl.outputOff();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_output_off_retries_up_to_three_times() {
    startOk();
    R->ctl.outputOn();
    R->sim.ignoreNextWrites(2);
    OpResult r = R->ctl.outputOff();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(3, writesTo(zk::REG_OUTPUT, 0));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_output_off_failure_is_loud_and_retried_by_tick() {
    startOk();
    R->ctl.outputOn();
    R->sim.ignoreNextWrites(3);
    OpResult r = R->ctl.outputOff();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::OffFailed, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "may still be ON"));
    TEST_ASSERT_EQUAL(3, writesTo(zk::REG_OUTPUT, 0));
    TEST_ASSERT_TRUE(R->sim.outputOn);
    R->run(1500);                                   // tick keeps trying until it is confirmed OFF
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_output_off_dead_link_reports_failure() {
    startOk();
    R->ctl.outputOn();
    killLink();
    OpResult r = R->ctl.outputOff();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::OffFailed, r.err);
}

// ================================================================ clear_fault
void test_clear_fault_noop_when_no_fault() {
    startOk();
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_FALSE(r.cleared);
    TEST_ASSERT_EQUAL(0, r.fault_before);
    TEST_ASSERT_EQUAL(0, r.fault_after);
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}
void test_clear_fault_writes_once_and_leaves_output_off() {
    startOk();
    R->sim.fault = 1;
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_TRUE(r.cleared);
    TEST_ASSERT_EQUAL(1, r.fault_before);
    TEST_ASSERT_EQUAL(0, r.fault_after);
    TEST_ASSERT_FALSE(r.output_on);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(1, R->sim.writeLog().size());
    TEST_ASSERT_EQUAL(zk::REG_OUTPUT, R->sim.writeLog()[0].addr);
    TEST_ASSERT_EQUAL(1, R->sim.writeLog()[0].value);
}
void test_clear_fault_race_output_turned_on_is_switched_off_immediately() {
    startOk();
    R->sim.fault = 2;
    R->sim.turnOnOnNextOutputWrite();
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::Unexpected, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "switched"));
    TEST_ASSERT_FALSE(r.output_on);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 0));
    TEST_ASSERT_EQUAL(0, R->ctl.status().lease_remaining_s);
}
void test_clear_fault_never_loops_when_write_has_no_effect() {
    startOk();
    R->sim.fault = 1;
    R->sim.ignoreNextWrites(5);
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_FALSE(r.cleared);
    TEST_ASSERT_EQUAL(1, r.fault_after);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT));   // exactly ONE write
}
void test_clear_fault_dead_link_is_error() {
    startOk();
    killLink();
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::LinkDown, r.err);
}


// ---- clear_fault applies the same preconditions as output_on (the clear write can turn the output ON) ----
static void expectClearRefused(Err expected, const char* what) {
    int fault = R->sim.fault;
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_FALSE_MESSAGE(r.ok, what);
    TEST_ASSERT_TRUE_MESSAGE(r.err == expected, what);
    TEST_ASSERT_FALSE_MESSAGE(r.cleared, what);
    TEST_ASSERT_TRUE_MESSAGE(contains(r.message, "stays latched"), what);
    TEST_ASSERT_EQUAL_MESSAGE(0, writesTo(zk::REG_OUTPUT), what);      // NOTHING reached 0x0012
    TEST_ASSERT_EQUAL_MESSAGE(0, R->sim.writeLog().size(), what);
    TEST_ASSERT_EQUAL_MESSAGE(fault, R->sim.fault, what);               // fault untouched
    TEST_ASSERT_FALSE_MESSAGE(R->sim.outputOn, what);
}
void test_clear_fault_refused_when_vset_above_cap() {
    startOk();
    R->sim.fault = 1; R->sim.vset = 5000;                               // 50 V set on the front panel
    expectClearRefused(Err::SetpointOverCap, "vset above cap");
    TEST_ASSERT_TRUE(contains(R->ctl.clearFault().message, "V-SET"));
}
void test_clear_fault_refused_when_iset_above_cap() {
    startOk();
    R->sim.fault = 2; R->sim.iset = 501;
    expectClearRefused(Err::SetpointOverCap, "iset above cap");
}
void test_clear_fault_refused_when_ovp_below_vset() {
    startOk();
    R->sim.fault = 1; R->sim.ovp = 1100;                                // OVP 11 V < V-SET 12 V
    expectClearRefused(Err::ProtectionBelowSetpoint, "ovp below vset");
}
void test_clear_fault_refused_when_ocp_below_iset() {
    startOk();
    R->sim.fault = 2; R->sim.ocp = 50;
    expectClearRefused(Err::ProtectionBelowSetpoint, "ocp below iset");
}
void test_clear_fault_refused_when_link_down() {
    startOk();
    R->sim.fault = 1;
    killLink();
    R->run(3000);                                                       // stale link: > 2 s without a good poll
    restoreLink();
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_TRUE(r.err == Err::LinkDown);
    TEST_ASSERT_TRUE(contains(r.message, "stays latched"));
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OUTPUT));
    TEST_ASSERT_EQUAL(1, R->sim.fault);
}
void test_clear_fault_checks_device_state_now_not_cache() {
    startOk();                                                          // cache: V-SET 12 V
    R->sim.fault = 1; R->sim.vset = 5000;                               // changed behind the cache, no tick in between
    expectClearRefused(Err::SetpointOverCap, "stale cache");
}
void test_clear_fault_refusal_then_fix_setpoint_then_clear_works() {
    startOk();
    R->sim.fault = 1; R->sim.vset = 5000;
    TEST_ASSERT_FALSE(R->ctl.clearFault().ok);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(12.0).ok);                       // "lower V-SET first"
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_TRUE(r.cleared);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
    TEST_ASSERT_FALSE(R->sim.outputOn);
}
void test_clear_fault_other_code_6_within_limits_one_write_cleared_output_off() {
    startOk();
    R->sim.fault = 6;                                                   // seen on the real supply with no OVP/OCP present
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_TRUE(r.cleared);
    TEST_ASSERT_EQUAL(6, r.fault_before);
    TEST_ASSERT_EQUAL(0, r.fault_after);
    TEST_ASSERT_FALSE(r.output_on);
    TEST_ASSERT_FALSE(R->sim.outputOn);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT));                     // exactly one write
    TEST_ASSERT_EQUAL(1, R->sim.writeLog().size());
}
void test_clear_fault_setpoints_exactly_at_cap_are_allowed() {
    startOk();
    R->sim.fault = 1; R->sim.vset = 2000; R->sim.iset = 500;
    TEST_ASSERT_TRUE(R->ctl.clearFault().ok);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OUTPUT, 1));
}
void test_clear_fault_no_fault_with_bad_setpoints_is_still_a_harmless_noop() {
    startOk();
    R->sim.vset = 5000;                                                 // no fault latched: nothing would be written anyway
    OpResult r = R->ctl.clearFault();
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_FALSE(r.cleared);
    TEST_ASSERT_EQUAL(0, R->sim.writeLog().size());
}

// ================================================================ protection writes

// ================================================================ set-point margins (tools v2 section 2)
static size_t nWrites() { return R->sim.writeLog().size(); }
static int protWrites() { return writesTo(zk::REG_OVP) + writesTo(zk::REG_OCP); }

void test_set_voltage_refused_above_device_ovp_minus_margin_even_when_off() {
    R->sim.ovp = 1000;                                   // 10.00 V
    startOk();
    OpResult r = R->ctl.setVoltage(9.51);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());                     // nothing written
    TEST_ASSERT_EQUAL(1200, R->sim.vset);
    TEST_ASSERT_TRUE(R->ctl.setVoltage(9.50).ok);        // exactly OVP - 0.5 V is allowed
    TEST_ASSERT_EQUAL(950, R->sim.vset);
}
void test_set_current_refused_above_device_ocp_minus_margin_even_when_off() {
    R->sim.ocp = 300;                                    // 3.00 A
    startOk();
    OpResult r = R->ctl.setCurrent(2.91);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
    TEST_ASSERT_TRUE(R->ctl.setCurrent(2.90).ok);
    TEST_ASSERT_EQUAL(290, R->sim.iset);
}
void test_set_voltage_margin_uses_device_ovp_read_now_not_the_poll_cache() {
    startOk();                                           // cache says OVP 130 V
    R->sim.ovp = 1000;                                   // changed on the front panel since
    OpResult r = R->ctl.setVoltage(9.6);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_set_current_margin_uses_device_ocp_read_now_not_the_poll_cache() {
    startOk();
    R->sim.ocp = 300;
    OpResult r = R->ctl.setCurrent(2.95);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_set_voltage_refused_when_protection_cannot_be_read_nothing_written() {
    startOk();
    killLink();
    OpResult r = R->ctl.setVoltage(5.0);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::LinkDown, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
}

// ================================================================ psu_set_protection: tighten-only
void test_protection_tighten_ovp_writes_once_verified() {
    startOk();
    OpResult r = R->ctl.setProtection(15.0, std::nullopt);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(1500, R->sim.ovp);
    TEST_ASSERT_EQUAL(1500, r.ovp_raw);
    TEST_ASSERT_EQUAL(2300, r.ocp_raw);                  // other limit reported as it is
    TEST_ASSERT_TRUE(r.ovp_changed);
    TEST_ASSERT_FALSE(r.ocp_changed);
    TEST_ASSERT_EQUAL(1, writesTo(zk::REG_OVP));
    TEST_ASSERT_EQUAL(0, writesTo(zk::REG_OCP));
    TEST_ASSERT_EQUAL(1, nWrites());
}
void test_protection_tighten_both() {
    startOk();
    OpResult r = R->ctl.setProtection(14.0, 2.0);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(1400, R->sim.ovp);
    TEST_ASSERT_EQUAL(200, R->sim.ocp);
    TEST_ASSERT_TRUE(r.ovp_changed && r.ocp_changed);
    TEST_ASSERT_EQUAL(1400, R->ctl.status().ovp_v * 100 + 0.5);
}
void test_protection_equal_to_current_is_a_noop_without_writes() {
    startOk();
    OpResult r = R->ctl.setProtection(130.0, 23.0);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_FALSE(r.ovp_changed);
    TEST_ASSERT_FALSE(r.ocp_changed);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_protection_raise_ovp_refused_would_loosen_nothing_written() {
    startOk();
    OpResult r = R->ctl.setProtection(130.01, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::WouldLoosen, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "raising a protection limit is not possible remotely: use the supply's front panel"));
    TEST_ASSERT_EQUAL(0, nWrites());
    TEST_ASSERT_EQUAL(13000, R->sim.ovp);
}
void test_protection_raise_ocp_refused_would_loosen_nothing_written() {
    startOk();
    OpResult r = R->ctl.setProtection(std::nullopt, 23.01);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::WouldLoosen, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
    TEST_ASSERT_EQUAL(2300, R->sim.ocp);
}
void test_protection_raise_after_a_tighten_is_refused() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.setProtection(15.0, std::nullopt).ok);
    size_t before = nWrites();
    OpResult r = R->ctl.setProtection(16.0, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::WouldLoosen, r.err);
    TEST_ASSERT_EQUAL(before, nWrites());
    TEST_ASSERT_EQUAL(1500, R->sim.ovp);
}
void test_protection_raise_compared_with_device_value_read_now() {
    startOk();                                           // cache OVP 130
    R->sim.ovp = 1500;                                   // front panel lowered it since
    OpResult r = R->ctl.setProtection(20.0, std::nullopt);   // would be a raise relative to the device
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::WouldLoosen, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_protection_mixed_one_ok_one_loosening_writes_nothing_at_all() {
    startOk();
    OpResult r = R->ctl.setProtection(15.0, 24.0);       // ovp tightens, ocp loosens
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::WouldLoosen, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());                     // not even the valid half
    TEST_ASSERT_EQUAL(13000, R->sim.ovp);
}
void test_protection_ovp_below_vset_plus_margin_refused() {
    startOk();                                           // V-SET 12.00
    OpResult r = R->ctl.setProtection(12.49, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
    TEST_ASSERT_TRUE(R->ctl.setProtection(12.50, std::nullopt).ok);   // exactly V-SET + 0.5 V
    TEST_ASSERT_EQUAL(1250, R->sim.ovp);
}
void test_protection_ocp_below_iset_plus_margin_refused() {
    startOk();                                           // I-SET 1.00
    OpResult r = R->ctl.setProtection(std::nullopt, 1.09);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::ProtectionBelowSetpoint, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
    TEST_ASSERT_TRUE(R->ctl.setProtection(std::nullopt, 1.10).ok);
    TEST_ASSERT_EQUAL(110, R->sim.ocp);
}
void test_protection_margin_checked_against_device_setpoint_read_now() {
    startOk();
    R->sim.vset = 1500;                                  // changed since the last poll
    OpResult r = R->ctl.setProtection(15.4, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_protection_invalid_arguments_nothing_written() {
    startOk();
    TEST_ASSERT_EQUAL(Err::InvalidArgument, R->ctl.setProtection(std::nullopt, std::nullopt).err);
    for (double bad : std::initializer_list<double>{-1.0, (double)NAN, (double)INFINITY, -(double)INFINITY}) {
        TEST_ASSERT_EQUAL(Err::InvalidArgument, R->ctl.setProtection(bad, std::nullopt).err);
        TEST_ASSERT_EQUAL(Err::InvalidArgument, R->ctl.setProtection(std::nullopt, bad).err);
    }
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_protection_refused_when_link_down_nothing_written() {
    startOk();
    killLink();
    OpResult r = R->ctl.setProtection(15.0, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::LinkDown, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_protection_readback_mismatch_is_an_error_with_state() {
    startOk();
    R->sim.ignoreNextWrites(2);
    OpResult r = R->ctl.setProtection(15.0, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::VerifyMismatch, r.err);
    TEST_ASSERT_TRUE(contains(r.message, "13000") || contains(r.message, "130.00"));
    TEST_ASSERT_EQUAL(13000, R->sim.ovp);
    TEST_ASSERT_EQUAL(2, writesTo(zk::REG_OVP));         // one retry, no loop
}
void test_protection_second_write_failure_keeps_first_tightened() {
    startOk();
    R->sim.ignoreNextWrites(0);
    OpResult ok1 = R->ctl.setProtection(15.0, std::nullopt);
    TEST_ASSERT_TRUE(ok1.ok);
    R->sim.ignoreNextWrites(2);                          // ocp write ignored twice
    OpResult r = R->ctl.setProtection(std::nullopt, 2.0);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(1500, R->sim.ovp);                 // the safe earlier tightening is kept
    TEST_ASSERT_EQUAL(2300, R->sim.ocp);
}
void test_protection_allowed_while_output_on_when_it_tightens() {
    startOk();
    TEST_ASSERT_TRUE(R->ctl.outputOn().ok);
    OpResult r = R->ctl.setProtection(14.0, 3.0);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(1400, R->sim.ovp);
    TEST_ASSERT_TRUE(R->sim.outputOn);                   // tightening never switches anything
}
void test_protection_raise_enabled_build_allows_raise_up_to_ceiling_only() {
    PsuLimits l; l.allow_protection_raise = true;
    fresh(l);
    R->sim.ovp = 1500; R->sim.ocp = 300;
    startOk();
    OpResult up = R->ctl.setProtection(25.0, 6.0);       // exactly the ceilings
    TEST_ASSERT_TRUE(up.ok);
    TEST_ASSERT_EQUAL(2500, R->sim.ovp);
    TEST_ASSERT_EQUAL(600, R->sim.ocp);
    size_t before = nWrites();
    OpResult over = R->ctl.setProtection(25.01, std::nullopt);
    TEST_ASSERT_FALSE(over.ok);
    TEST_ASSERT_EQUAL(Err::OverCap, over.err);
    TEST_ASSERT_EQUAL(before, nWrites());
    TEST_ASSERT_FALSE(R->ctl.setProtection(std::nullopt, 6.01).ok);
}
void test_protection_default_build_cannot_raise_even_below_the_dev_ceiling() {
    R->sim.ovp = 1500;                                   // 15 V: below PSU_MAX_OVP_CV (25 V)
    startOk();
    OpResult r = R->ctl.setProtection(20.0, std::nullopt);
    TEST_ASSERT_FALSE(r.ok);
    TEST_ASSERT_EQUAL(Err::WouldLoosen, r.err);
    TEST_ASSERT_EQUAL(0, nWrites());
}
void test_no_other_command_ever_writes_the_protection_registers() {
    startOk();
    R->ctl.setVoltage(5.0); R->ctl.setCurrent(1.0);
    R->ctl.outputOn(30); R->ctl.keepalive(30); R->run(31000);   // lease expiry -> OFF
    R->sim.fault = 1; R->ctl.clearFault();
    R->ctl.outputOff();
    R->sim.outputOn = true; R->ctl.begin(); R->run(70000);       // boot adoption + expiry
    TEST_ASSERT_TRUE(nWrites() > 5);
    TEST_ASSERT_EQUAL(0, protWrites());
}

// ================================================================ sample ring
void test_samples_are_collected_every_200ms() {
    R->ctl.begin();
    R->run(2000, 50);
    size_t n = R->ctl.ring().size();
    TEST_ASSERT_TRUE_MESSAGE(n >= 9 && n <= 11, "2 s / 200 ms");
}
void test_sample_contents_and_flags() {
    R->sim.vset = 1200; R->sim.iset = 50; R->sim.outputOn = true;   // CC
    R->ctl.begin();
    R->run(2000, 50);
    const Sample& s = R->ctl.ring().fromNewest(0);
    TEST_ASSERT_EQUAL(50, s.i_out);
    TEST_ASSERT_UINT16_WITHIN(1, 915, s.v_out);
    TEST_ASSERT_EQUAL(0b011, s.flags & 0b11);         // bit0 on, bit1 CC
    R->sim.outputOn = false; R->sim.fault = 2; R->run(1500, 50);
    TEST_ASSERT_EQUAL(2, (R->ctl.ring().fromNewest(0).flags >> 2) & 3);
    R->sim.fault = 6; R->run(1500, 50);
    TEST_ASSERT_EQUAL(3, (R->ctl.ring().fromNewest(0).flags >> 2) & 3);   // "other" fault code
}
void test_ring_wraps_at_capacity() {
    PsuLimits l; l.ring_samples = 5;
    fresh(l);
    R->ctl.begin();
    R->run(5000, 50);
    TEST_ASSERT_EQUAL(5, R->ctl.ring().size());
    TEST_ASSERT_TRUE(R->ctl.ring().fromNewest(0).t_ms > R->ctl.ring().fromNewest(4).t_ms);
}
void test_sample_seq_starts_at_one_and_link_gaps_consume_no_seq() {
    R->ctl.begin(); R->run(2000, 50);
    uint32_t before = R->ctl.ring().latestSeq();
    TEST_ASSERT_TRUE(before >= 9);
    TEST_ASSERT_EQUAL(1, R->ctl.ring().fromNewest(R->ctl.ring().size() - 1).seq);
    killLink();
    R->run(8000, 50);
    uint32_t during = R->ctl.ring().latestSeq();
    TEST_ASSERT_TRUE(during <= before + 11);          // only the first ~2 s of staleness may still sample
    restoreLink();
    R->run(1000, 50);
    uint32_t after = R->ctl.ring().latestSeq();
    TEST_ASSERT_TRUE(after > during);
    // seq stays gap-free for every stored sample: gaps in time show up only through t_ms
    const SampleRing& ring = R->ctl.ring();
    for (size_t i = 1; i < ring.size(); i++) TEST_ASSERT_EQUAL(ring.fromNewest(i).seq + 1, ring.fromNewest(i - 1).seq);
    uint32_t maxGap = 0;                              // the outage is visible as a time gap between consecutive seqs
    for (size_t i = 1; i < ring.size(); i++) maxGap = std::max<uint32_t>(maxGap, ring.fromNewest(i - 1).t_ms - ring.fromNewest(i).t_ms);
    TEST_ASSERT_TRUE_MESSAGE(maxGap >= 4000, "link outage must appear as a t_ms gap, not as missing seqs");
}
void test_boot_id_is_8_lowercase_hex_and_stable() {
    R->ctl.setBootId(0x1A2B3C4Du);
    TEST_ASSERT_EQUAL_STRING("1a2b3c4d", R->ctl.bootId().c_str());
    R->ctl.begin(); R->run(3000);
    TEST_ASSERT_EQUAL_STRING("1a2b3c4d", R->ctl.bootId().c_str());
    R->ctl.setBootId(0xF);
    TEST_ASSERT_EQUAL_STRING("0000000f", R->ctl.bootId().c_str());
}
void test_no_samples_while_link_down() {
    R->ctl.begin(); R->run(1000);
    size_t n = R->ctl.ring().size();
    killLink();
    R->run(6000);
    TEST_ASSERT_TRUE(R->ctl.ring().size() <= n + 11);   // only the first ~2 s of staleness may still sample
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_default_limits_match_spec);
    RUN_TEST(test_status_scaling_and_fields);
    RUN_TEST(test_status_cc_mode_and_fault_names);
    RUN_TEST(test_link_goes_down_after_2s_of_failures_and_recovers);
    RUN_TEST(test_single_crc_error_is_not_a_fault);
    RUN_TEST(test_poll_cadence);
    RUN_TEST(test_never_polled_status_is_safe);
    RUN_TEST(test_set_voltage_ok_verified);
    RUN_TEST(test_set_voltage_rounds_to_resolution);
    RUN_TEST(test_set_voltage_cap_boundary);
    RUN_TEST(test_set_voltage_rejects_above_cap_without_clamping_or_writing);
    RUN_TEST(test_set_voltage_rejects_negative_nan_inf);
    RUN_TEST(test_set_current_cap_and_invalid);
    RUN_TEST(test_set_voltage_readback_mismatch_retries_once_then_succeeds);
    RUN_TEST(test_set_voltage_persistent_mismatch_is_error_not_success);
    RUN_TEST(test_set_voltage_write_ack_lost_but_applied_is_verified_by_readback);
    RUN_TEST(test_set_voltage_dead_link_is_error);
    RUN_TEST(test_set_voltage_while_on_refuses_above_device_ovp);
    RUN_TEST(test_output_on_success_sets_default_lease);
    RUN_TEST(test_output_on_custom_lease);
    RUN_TEST(test_output_on_lease_out_of_range_rejected_no_write);
    RUN_TEST(test_output_on_refused_when_link_down);
    RUN_TEST(test_output_on_refused_with_latched_fault_and_points_to_clear_fault);
    RUN_TEST(test_output_on_refused_when_device_vset_above_cap);
    RUN_TEST(test_output_on_refused_when_device_iset_above_cap);
    RUN_TEST(test_output_on_refused_when_ovp_below_vset);
    RUN_TEST(test_output_on_refused_when_ocp_below_iset);
    RUN_TEST(test_output_on_checks_device_state_now_not_cache);
    RUN_TEST(test_output_on_write_ignored_is_reported_not_assumed);
    RUN_TEST(test_output_on_reports_fault_that_appears);
    RUN_TEST(test_output_on_ack_lost_but_output_on_is_success);
    RUN_TEST(test_output_on_when_link_dies_during_verification_attempts_off);
    RUN_TEST(test_output_on_when_already_on_renews_lease);
    RUN_TEST(test_two_write_recovery_then_output_on);
    RUN_TEST(test_lease_expiry_switches_off);
    RUN_TEST(test_lease_expiry_retries_off_when_writes_are_ignored);
    RUN_TEST(test_keepalive_extends_lease);
    RUN_TEST(test_keepalive_default_lease_and_range);
    RUN_TEST(test_keepalive_when_off_is_error_and_creates_no_lease);
    RUN_TEST(test_keepalive_when_output_on_but_not_ours_is_refused);
    RUN_TEST(test_keepalive_with_dead_link_does_not_extend);
    RUN_TEST(test_external_off_clears_lease);
    RUN_TEST(test_boot_with_output_off_writes_nothing_ever);
    RUN_TEST(test_boot_adopts_lease_when_output_found_on);
    RUN_TEST(test_boot_adoption_deferred_until_link_up);
    RUN_TEST(test_boot_does_not_adopt_when_output_off);
    RUN_TEST(test_link_loss_while_on_keeps_trying_off_each_second);
    RUN_TEST(test_output_off_ok_and_verified);
    RUN_TEST(test_output_off_allowed_with_latched_fault);
    RUN_TEST(test_output_off_allowed_with_stale_link_and_violated_preconditions);
    RUN_TEST(test_output_off_retries_up_to_three_times);
    RUN_TEST(test_output_off_failure_is_loud_and_retried_by_tick);
    RUN_TEST(test_output_off_dead_link_reports_failure);
    RUN_TEST(test_clear_fault_noop_when_no_fault);
    RUN_TEST(test_clear_fault_writes_once_and_leaves_output_off);
    RUN_TEST(test_clear_fault_race_output_turned_on_is_switched_off_immediately);
    RUN_TEST(test_clear_fault_never_loops_when_write_has_no_effect);
    RUN_TEST(test_clear_fault_dead_link_is_error);
    RUN_TEST(test_clear_fault_refused_when_vset_above_cap);
    RUN_TEST(test_clear_fault_refused_when_iset_above_cap);
    RUN_TEST(test_clear_fault_refused_when_ovp_below_vset);
    RUN_TEST(test_clear_fault_refused_when_ocp_below_iset);
    RUN_TEST(test_clear_fault_refused_when_link_down);
    RUN_TEST(test_clear_fault_checks_device_state_now_not_cache);
    RUN_TEST(test_clear_fault_refusal_then_fix_setpoint_then_clear_works);
    RUN_TEST(test_clear_fault_other_code_6_within_limits_one_write_cleared_output_off);
    RUN_TEST(test_clear_fault_setpoints_exactly_at_cap_are_allowed);
    RUN_TEST(test_clear_fault_no_fault_with_bad_setpoints_is_still_a_harmless_noop);
    RUN_TEST(test_set_voltage_refused_above_device_ovp_minus_margin_even_when_off);
    RUN_TEST(test_set_current_refused_above_device_ocp_minus_margin_even_when_off);
    RUN_TEST(test_set_voltage_margin_uses_device_ovp_read_now_not_the_poll_cache);
    RUN_TEST(test_set_current_margin_uses_device_ocp_read_now_not_the_poll_cache);
    RUN_TEST(test_set_voltage_refused_when_protection_cannot_be_read_nothing_written);
    RUN_TEST(test_protection_tighten_ovp_writes_once_verified);
    RUN_TEST(test_protection_tighten_both);
    RUN_TEST(test_protection_equal_to_current_is_a_noop_without_writes);
    RUN_TEST(test_protection_raise_ovp_refused_would_loosen_nothing_written);
    RUN_TEST(test_protection_raise_ocp_refused_would_loosen_nothing_written);
    RUN_TEST(test_protection_raise_after_a_tighten_is_refused);
    RUN_TEST(test_protection_raise_compared_with_device_value_read_now);
    RUN_TEST(test_protection_mixed_one_ok_one_loosening_writes_nothing_at_all);
    RUN_TEST(test_protection_ovp_below_vset_plus_margin_refused);
    RUN_TEST(test_protection_ocp_below_iset_plus_margin_refused);
    RUN_TEST(test_protection_margin_checked_against_device_setpoint_read_now);
    RUN_TEST(test_protection_invalid_arguments_nothing_written);
    RUN_TEST(test_protection_refused_when_link_down_nothing_written);
    RUN_TEST(test_protection_readback_mismatch_is_an_error_with_state);
    RUN_TEST(test_protection_second_write_failure_keeps_first_tightened);
    RUN_TEST(test_protection_allowed_while_output_on_when_it_tightens);
    RUN_TEST(test_protection_raise_enabled_build_allows_raise_up_to_ceiling_only);
    RUN_TEST(test_protection_default_build_cannot_raise_even_below_the_dev_ceiling);
    RUN_TEST(test_no_other_command_ever_writes_the_protection_registers);
    RUN_TEST(test_samples_are_collected_every_200ms);
    RUN_TEST(test_sample_contents_and_flags);
    RUN_TEST(test_ring_wraps_at_capacity);
    RUN_TEST(test_sample_seq_starts_at_one_and_link_gaps_consume_no_seq);
    RUN_TEST(test_boot_id_is_8_lowercase_hex_and_stable);
    RUN_TEST(test_no_samples_while_link_down);
    return UNITY_END();
}
