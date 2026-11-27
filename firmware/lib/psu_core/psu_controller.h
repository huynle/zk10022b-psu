// PsuController: polling, safety layer, lease (dead-man) and sample ring (spec sections 4-5).
// Every safety rule lives here, below the MCP layer, so no caller can bypass it.
// No Arduino headers.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include "modbus_rtu.h"
#include "psu_clock.h"
#include "psu_limits.h"
#include "sample_ring.h"

enum class Err : uint8_t {
    None,
    InvalidArgument,          // not a finite non-negative number / lease out of range / nothing to do
    OverCap,                  // above a compile-time hard cap (never clamped)
    LinkDown,                 // supply not answering
    Fault,                    // fault latched / appeared
    SetpointOverCap,          // device V-SET/I-SET above the cap as read now
    ProtectionBelowSetpoint,  // device OVP/OCP below the setpoint
    VerifyMismatch,           // readback did not match the written value
    NotConfirmed,             // output state change not confirmed
    NotOn,                    // keepalive while output is off / not under lease
    NotAllowed,               // feature disabled at build time / allow-list refusal
    OffFailed,                // could not confirm OFF: output may still be ON
    Unexpected,               // e.g. clear_fault raced and the output turned on
    WouldLoosen,              // set_protection would raise a limit: only possible on the front panel
    JobBusy,                  // a ramp/charge job is running (or the action conflicts with it)
    OutputOn,                 // psu_start / psu_charge need the output to be OFF
    LeaseTooShort,            // psu_ramp: duration exceeds the remaining lease
    ProtectionTooLoose,       // psu_charge: device OVP/OCP too far above the charge targets
    VinLimited,               // V-SET above 0.95 * Vin - 1 V (step-down converter, live input voltage)
    OverPower,                // V-SET * I-SET above the configured power cap
};
const char* errName(Err e);

// Cutoffs armed by psu_start / psu_charge (tools v2 section 3). Raw units for the compare, like the supply registers.
struct ArmedCutoffs {
    bool max_voltage = false;  uint16_t max_voltage_cv = 0;          // v_out > value (0.01 V) for 2 consecutive polls
    bool min_current = false;  uint16_t min_current_ca = 0;          // i_out < value (0.01 A), CV mode only
    uint32_t min_current_after_s = 30, min_current_hold_s = 30;
    bool max_time = false;     uint32_t max_time_s = 0;              // seconds since ON
    bool max_energy = false;   double max_energy_wh = 0;
    bool max_charge = false;   double max_charge_ah = 0;
    bool any() const { return max_voltage || min_current || max_time || max_energy || max_charge; }
};

enum class JobType : uint8_t { None, Ramp, Charge };
enum class JobState : uint8_t { Running, Done, Aborted };

struct JobStatus {
    JobType type = JobType::None;
    JobState state = JobState::Done;
    uint32_t elapsed_s = 0;
    std::string reason;                 // why a finished job ended ("completed", "taper_complete", "max_time", ...)
    // ramp
    double ramp_from_v = 0, ramp_to_v = 0, ramp_v_set = 0;
    uint32_t ramp_duration_s = 0, ramp_steps_done = 0, ramp_steps_total = 0;
    // charge
    const char* phase = "cc";           // "cc" | "cv" | "taper"
    double cv_v = 0, cc_a = 0, cutoff_a = 0, charge_ah = 0, energy_wh = 0;
    uint32_t max_time_s = 0;
};

struct PsuStatus {
    // numbers in engineering units
    double v_set = 0, i_set = 0, v_out = 0, i_out = 0, p_out = 0;
    bool output_on = false;
    const char* mode = "off";            // "off" | "CV" | "CC"
    int fault = 0;
    const char* fault_name = "none";     // "none" | "OVP" | "OCP" | "unknown"
    uint32_t on_time_s = 0;
    double v_in = 0, temp_c = 0;
    uint32_t charge_mah = 0, energy_mwh = 0;
    bool protection_known = false;
    double ovp_v = 0, ocp_a = 0;
    uint32_t lease_remaining_s = 0;
    bool link_ok = false;
    int64_t link_age_ms = -1;            // -1: never polled successfully
    uint32_t uptime_s = 0;
    int wifi_rssi = 0;
    const char* fw_version = "";
    // tools v2: on-device integration (since ON), last stop, armed cutoffs, job
    double energy_wh = 0, charge_ah = 0;
    const char* stop_reason = nullptr;   // last stop since boot (nullptr: none yet)
    uint32_t stop_uptime_s = 0;
    ArmedCutoffs cutoffs;
    JobStatus job;
    // raw values the safety logic works with (0.01 units)
    uint16_t v_set_raw = 0, i_set_raw = 0, v_out_raw = 0, i_out_raw = 0, p_out_raw = 0;
};

struct OpResult {
    bool ok = false;
    Err err = Err::None;
    std::string message;                 // human readable; for failures says why
    uint16_t value_raw = 0;              // verified readback for set_voltage / set_current
    uint32_t lease_remaining_s = 0;
    // clear_fault
    bool cleared = false;
    int fault_before = 0, fault_after = 0;
    bool output_on = false;
    // set_protection
    uint16_t ovp_raw = 0, ocp_raw = 0;
    bool ovp_changed = false, ocp_changed = false;
    // psu_start / psu_charge failure report ("always states the final state")
    bool rolled_back = false;
    bool rb_output_off = false, rb_vset_restored = false, rb_iset_restored = false, rb_protection_tightened = false;
    std::string rb_note;
    // psu_job_cancel
    bool cancelled = false;
    JobType job_type = JobType::None;
};

// Inputs of the run-control tools. Numbers are validated (finite, range) and rejected, never clamped.
struct CutoffRequest {
    std::optional<double> max_voltage_v, min_current_a, max_energy_wh, max_charge_ah;
    std::optional<int64_t> min_current_after_s, min_current_hold_s, max_time_s;
};
struct StartRequest {
    double volts = 0, amps = 0;
    std::optional<int64_t> lease_s;
    std::optional<double> ovp_v, ocp_a;
    CutoffRequest cutoffs;
};
struct ChargeRequest {
    double cv_volts = 0, cc_amps = 0, cutoff_amps = 0;
    int64_t max_time_s = 0;
    std::optional<int64_t> taper_hold_s;
    std::optional<double> max_charge_ah;
    bool set_protection = true;
};

class PsuController {
public:
    PsuController(ModbusMaster& master, IClock& clock, const PsuLimits& limits);

    // Initial poll + boot lease adoption. Never switches anything ON.
    void begin();
    // Call frequently from the main loop: polling, lease/dead-man, link-loss OFF, sampling.
    void tick();

    // Re-read the full status block from the device now (2 tries). Returns false if the link failed;
    // status() then keeps serving the last known values with a growing link_age_ms.
    bool refresh();
    PsuStatus status() const;
    const SampleRing& ring() const { return ring_; }
    const PsuLimits& limits() const { return limits_; }
    void setWifiRssi(int rssi) { wifiRssi_ = rssi; }
    uint64_t nowMs() const { return clock_.nowMs(); }
    // Highest V-SET the converter can deliver from the latest Vin reading (0.01 V); nullopt while the link is not OK.
    std::optional<uint16_t> vmaxNowRaw() const;
    // Random per-boot id (8 lowercase hex chars) so a recorder can detect reboots (seq restarts at 1).
    void setBootId(uint32_t id) { bootId_ = id; }
    std::string bootId() const;

    // ---- commands (all safety checks inside) ----
    OpResult setVoltage(double volts);
    OpResult setCurrent(double amps);
    OpResult outputOn(std::optional<int64_t> leaseS = std::nullopt);
    OpResult outputOff();
    OpResult keepalive(std::optional<int64_t> leaseS = std::nullopt);
    OpResult clearFault();
    OpResult setProtection(std::optional<double> ovpV, std::optional<double> ocpA);
    // ---- run control (tools v2 sections 3-5) ----
    OpResult start(const StartRequest& req);           // atomic: set-points + protection + cutoffs + ON, or rollback
    OpResult ramp(double toVolts, int64_t durationS);  // linear verified V-SET steps while the output is ON
    OpResult charge(const ChargeRequest& req);         // unattended CC-CV charge job
    OpResult jobCancel();
    const ModbusMaster& modbus() const { return m_; }

private:
    // device access
    bool readBlock(uint16_t addr, uint16_t count, int tries, uint16_t* out = nullptr);   // reads + absorbs into the cache
    void absorb(uint16_t addr, uint16_t count, const uint16_t* vals);
    bool pollSlow();
    bool pollFast();
    bool linkOk() const;
    // actions
    OpResult writeVerified(uint16_t addr, uint16_t value, const char* what);
    OpResult switchOff(int tries);           // write OFF + verify, used by output_off/lease/expiry
    bool quickOff();                         // single write + single readback (link-loss path)
    OpResult fail(Err e, std::string msg) const;
    // Shared by output_on and clear_fault (the clear write turns the output ON on a clean state):
    // checks the freshly read cache for set-points within the caps and OVP/OCP at or above the set-points.
    // `suffix` is appended to the refusal message.
    OpResult onPreconditions(const std::string& suffix) const;
    OpResult checkCap(double value, uint16_t capRaw, const char* what, const char* unit, uint16_t* raw) const;
    OpResult okResult() const;
    OpResult checkSetpointMargin(uint16_t raw, bool isVoltage);
    // Input-limit and power-cap checks on the cached registers (callers read them fresh first).
    OpResult checkVinLimit(uint16_t vRaw, const char* what) const;
    OpResult checkPowerCap(uint16_t vRaw, uint16_t iRaw) const;
    bool powerWithinCap(uint16_t vRaw, uint16_t iRaw) const { return (uint32_t)vRaw * iRaw <= (uint32_t)limits_.max_power_w * 10000u; }
    // set_voltage / set_current: fresh read of V-SET, I-SET and Vin, then the checks for the new value(s).
    OpResult checkLiveSetpoint(std::optional<uint16_t> newV, std::optional<uint16_t> newI);
    OpResult writeProtectionVerified(uint16_t addr, uint16_t value, uint16_t deviceRaw);
    bool validLease(std::optional<int64_t> in, uint32_t* out, OpResult* err) const;
    void setLease(uint32_t seconds, bool boot = false);
    void clearLease() { leaseActive_ = false; }
    bool outputOnCached() const { return regs_[0x12] == 1; }
    void sample();

    // ---- run control internals (psu_run.cpp) ----
    OpResult doOutputOn(uint32_t lease);                 // the verified ON sequence shared by outputOn/start/charge
    void noteReading();                                  // a fresh V/I reading was absorbed: integrate, count polls
    void markOn();                                       // output confirmed ON by us: start integration and the run clock
    void noteStop(const char* reason);                   // record the stop reason once per ON period
    void finishRun(const char* reason, bool done);       // disarm cutoffs, close the running job
    void triggerStop(const char* reason, bool done);     // record, verified OFF, close the run
    void serviceRun();                                   // cutoffs + job logic, once per tick
    bool evalCutoffs();                                  // true if a cutoff fired (output already switched off)
    void serviceRamp();
    void serviceCharge();
    bool jobRunning() const { return job_.state == JobState::Running && job_.type != JobType::None; }
    void jobFinish(JobState st, const char* reason);
    OpResult validateStartCommon(uint16_t vRaw, uint16_t iRaw, std::optional<uint16_t> ovpRaw, std::optional<uint16_t> ocpRaw);
    OpResult execStart(uint16_t vRaw, uint16_t iRaw, uint32_t leaseS, std::optional<uint16_t> ovpRaw,
                       std::optional<uint16_t> ocpRaw, const ArmedCutoffs& cut, bool charge);
    OpResult buildCutoffs(const CutoffRequest& in, uint16_t vRaw, uint16_t iRaw, ArmedCutoffs* out) const;
    OpResult checkProtectionRequest(const char* what, uint16_t req, uint16_t dev, uint16_t ceiling, const char* unit) const;

    ModbusMaster& m_;
    IClock& clock_;
    PsuLimits limits_;
    SampleRing ring_;
    uint16_t regs_[0x21] = {0};              // cache of 0x00-0x20
    uint16_t ovpRaw_ = 0, ocpRaw_ = 0;
    bool protKnown_ = false;
    bool everOk_ = false;
    uint64_t startMs_ = 0;
    uint64_t lastOkMs_ = 0;                  // last successful poll of any kind
    uint64_t lastFastMs_ = 0, lastSlowMs_ = 0, lastSampleMs_ = 0;
    uint64_t nextPollMs_ = 0;
    uint64_t lastOffAttemptMs_ = 0;
    bool haveSlow_ = false;
    bool bootChecked_ = false;
    bool leaseActive_ = false, leaseIsBoot_ = false;
    uint64_t leaseDeadlineMs_ = 0;
    bool offPending_ = false;
    int wifiRssi_ = 0;
    uint32_t bootId_ = 0;

    // on-device integration over the on-time (trapezoid on poll timestamps; NOT the inferred supply registers)
    bool accOn_ = false;
    uint64_t onSinceMs_ = 0, accPrevMs_ = 0;
    double accPrevV_ = 0, accPrevI_ = 0;     // volts / amps of the previous reading
    double energyWh_ = 0, chargeAh_ = 0;
    uint32_t readingSeq_ = 0;                // counts V/I readings so "N consecutive polls" counts polls, not ticks
    uint32_t lastEvalReading_ = 0;
    // stop record
    bool outputSeenOn_ = false;              // an ON period is open and no stop has been recorded for it yet
    bool stopRecorded_ = false;              // a stop was recorded for the current ON period (OFF may still be unconfirmed)
    const char* stopReason_ = nullptr;
    uint32_t stopUptimeS_ = 0;
    // cutoffs
    ArmedCutoffs cut_;
    bool cutArmed_ = false;
    int overVCount_ = 0;
    bool belowActive_ = false;
    uint64_t belowSinceMs_ = 0;
    // job
    struct JobRt {
        JobType type = JobType::None;
        JobState state = JobState::Done;
        uint64_t startMs = 0, endMs = 0;
        std::string reason;
        // ramp
        uint16_t fromRaw = 0, toRaw = 0, curRaw = 0;
        uint32_t steps = 0, stepIdx = 0, durationS = 0;
        // charge
        uint16_t cvRaw = 0, ccRaw = 0, cutoffRaw = 0;
        uint32_t maxTimeS = 0, holdS = 30;
        bool taperActive = false;
        uint64_t taperSinceMs = 0;
        const char* phase = "cc";
    } job_;
};
