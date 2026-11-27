#include "psu_controller.h"
#include <cmath>
#include <cstdio>
#include "psu_fmt.h"
#include "zk_regs.h"

using modbus::Status;

namespace {
constexpr uint32_t LINK_TIMEOUT_MS = 2000;       // link is OK if the last good poll is younger
constexpr uint32_t ON_VERIFY_WINDOW_MS = 1500;   // output_on must be confirmed within this
constexpr uint32_t ON_VERIFY_STEP_MS = 50;
constexpr uint32_t OFF_RETRY_MS = 1000;
constexpr uint32_t POLL_FAIL_BACKOFF_MS = 250;
constexpr int OFF_TRIES = 3;

} // namespace

const char* errName(Err e) {
    switch (e) {
        case Err::None: return "none";
        case Err::InvalidArgument: return "invalid_argument";
        case Err::OverCap: return "over_cap";
        case Err::LinkDown: return "link_down";
        case Err::Fault: return "fault";
        case Err::SetpointOverCap: return "setpoint_over_cap";
        case Err::ProtectionBelowSetpoint: return "protection_below_setpoint";
        case Err::VerifyMismatch: return "verify_mismatch";
        case Err::NotConfirmed: return "not_confirmed";
        case Err::NotOn: return "not_on";
        case Err::NotAllowed: return "not_allowed";
        case Err::OffFailed: return "off_failed";
        case Err::Unexpected: return "unexpected";
        case Err::WouldLoosen: return "would_loosen";
        case Err::JobBusy: return "job_busy";
        case Err::OutputOn: return "output_on";
        case Err::LeaseTooShort: return "lease_too_short";
        case Err::ProtectionTooLoose: return "protection_too_loose";
        case Err::VinLimited: return "vin_limited";
        case Err::OverPower: return "over_power";
    }
    return "unknown";
}

PsuController::PsuController(ModbusMaster& m, IClock& c, const PsuLimits& l)
    : m_(m), clock_(c), limits_(clampLimits(l)), ring_(limits_.ring_samples) {   // re-clamp: defense in depth
    startMs_ = clock_.nowMs();
}

// ---------------------------------------------------------------- device access / cache
void PsuController::absorb(uint16_t addr, uint16_t count, const uint16_t* vals) {
    for (uint16_t i = 0; i < count; i++) {
        uint16_t a = (uint16_t)(addr + i);
        if (a < sizeof regs_ / sizeof regs_[0]) {
            regs_[a] = vals[i];
            if (a == zk::REG_OUTPUT && vals[i] == 1 && !stopRecorded_) outputSeenOn_ = true;
            if (a == zk::REG_OUTPUT && vals[i] == 0) {   // output is off: nothing left to manage
                leaseActive_ = false;
                offPending_ = false;
                if (outputSeenOn_)                       // an ON->OFF we did not announce: trip or front panel
                    noteStop(regs_[zk::REG_FAULT] != 0 ? "fault" : "manual");
                stopRecorded_ = false;                   // the ON period is over
            }
        } else if (a == zk::REG_OVP) {
            ovpRaw_ = vals[i];
        } else if (a == zk::REG_OCP) {
            ocpRaw_ = vals[i];
        }
    }
    if (addr == zk::REG_OVP && count == 2) protKnown_ = true;
}

bool PsuController::readBlock(uint16_t addr, uint16_t count, int tries, uint16_t* out) {
    uint16_t buf[0x21];
    if (count > 0x21) return false;
    if (m_.readHolding(addr, count, buf, tries) != Status::Ok) return false;
    absorb(addr, count, buf);
    lastOkMs_ = clock_.nowMs();
    everOk_ = true;
    if (addr <= zk::REG_VOUT && addr + count > zk::REG_IOUT) noteReading();    // a fresh V/I reading
    if (out) for (uint16_t i = 0; i < count; i++) out[i] = buf[i];
    return true;
}

bool PsuController::pollSlow() {
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 1)) return false;
    readBlock(zk::REG_OVP, 2, 1);                 // protection limits; a miss here is not a link failure
    lastSlowMs_ = lastFastMs_ = clock_.nowMs();
    haveSlow_ = true;
    return true;
}

bool PsuController::refresh() {
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 2)) return false;
    readBlock(zk::REG_OVP, 2, 2);
    lastSlowMs_ = lastFastMs_ = clock_.nowMs();
    haveSlow_ = true;
    return true;
}

bool PsuController::pollFast() {
    if (!readBlock(zk::FAST_BLOCK_FIRST, zk::FAST_BLOCK_COUNT, 1)) return false;
    lastFastMs_ = clock_.nowMs();
    return true;
}

bool PsuController::linkOk() const {
    return everOk_ && (clock_.nowMs() - lastOkMs_) < LINK_TIMEOUT_MS;
}

// ---------------------------------------------------------------- results
OpResult PsuController::fail(Err e, std::string msg) const {
    OpResult r;
    r.ok = false;
    r.err = e;
    r.message = std::move(msg);
    r.output_on = outputOnCached();
    r.fault_after = r.fault_before = regs_[zk::REG_FAULT];
    r.lease_remaining_s = status().lease_remaining_s;
    return r;
}

OpResult PsuController::okResult() const {
    OpResult r;
    r.ok = true;
    r.output_on = outputOnCached();
    r.fault_after = r.fault_before = regs_[zk::REG_FAULT];
    r.lease_remaining_s = status().lease_remaining_s;
    return r;
}

bool PsuController::validLease(std::optional<int64_t> in, uint32_t* out, OpResult* err) const {
    int64_t v = in.has_value() ? *in : (int64_t)limits_.default_lease_s;
    if (v < (int64_t)limits_.min_lease_s || v > (int64_t)limits_.max_lease_s) {
        *err = fail(Err::InvalidArgument,
                    psuFmt("lease_s must be an integer between %.0f and %.0f seconds (got %.0f); not clamped",
                        (double)limits_.min_lease_s, (double)limits_.max_lease_s, (double)v));
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

void PsuController::setLease(uint32_t seconds, bool boot) {
    leaseActive_ = true;
    leaseIsBoot_ = boot;
    leaseDeadlineMs_ = clock_.nowMs() + (uint64_t)seconds * 1000;
}

std::string PsuController::bootId() const {
    char b[9];
    snprintf(b, sizeof b, "%08x", (unsigned)bootId_);
    return b;
}

PsuStatus PsuController::status() const {
    PsuStatus s;
    uint64_t now = clock_.nowMs();
    s.v_set_raw = regs_[zk::REG_VSET];
    s.i_set_raw = regs_[zk::REG_ISET];
    s.v_out_raw = regs_[zk::REG_VOUT];
    s.i_out_raw = regs_[zk::REG_IOUT];
    s.p_out_raw = regs_[zk::REG_POUT];
    s.v_set = s.v_set_raw / 100.0;
    s.i_set = s.i_set_raw / 100.0;
    s.v_out = s.v_out_raw / 100.0;
    s.i_out = s.i_out_raw / 100.0;
    s.p_out = s.p_out_raw / 10.0;
    s.output_on = outputOnCached();
    s.mode = !s.output_on ? "off" : (regs_[zk::REG_CC] == 1 ? "CC" : "CV");
    s.fault = regs_[zk::REG_FAULT];
    s.fault_name = faultName(s.fault);
    s.on_time_s = regs_[zk::REG_ON_TIME];
    s.v_in = regs_[zk::REG_VIN] / 100.0;
    s.temp_c = (int16_t)regs_[zk::REG_TEMP] / 10.0;
    s.charge_mah = ((uint32_t)regs_[zk::REG_CHARGE_HI] << 16) | regs_[zk::REG_CHARGE_LO];
    s.energy_mwh = ((uint32_t)regs_[zk::REG_ENERGY_HI] << 16) | regs_[zk::REG_ENERGY_LO];
    s.protection_known = protKnown_;
    s.ovp_v = ovpRaw_ / 100.0;
    s.ocp_a = ocpRaw_ / 100.0;
    if (leaseActive_ && leaseDeadlineMs_ > now)
        s.lease_remaining_s = (uint32_t)((leaseDeadlineMs_ - now + 999) / 1000);
    s.link_ok = linkOk();
    s.link_age_ms = everOk_ ? (int64_t)(now - lastOkMs_) : -1;
    s.uptime_s = (uint32_t)((now - startMs_) / 1000);
    s.wifi_rssi = wifiRssi_;
    s.fw_version = PSU_FW_VERSION;
    s.energy_wh = energyWh_;
    s.charge_ah = chargeAh_;
    s.stop_reason = stopReason_;
    s.stop_uptime_s = stopUptimeS_;
    s.cutoffs = cutArmed_ ? cut_ : ArmedCutoffs();
    if (job_.type != JobType::None) {
        JobStatus& j = s.job;
        j.type = job_.type;
        j.state = job_.state;
        j.reason = job_.reason;
        j.elapsed_s = (uint32_t)(((job_.state == JobState::Running ? now : job_.endMs) - job_.startMs) / 1000);
        if (job_.type == JobType::Ramp) {
            j.ramp_from_v = job_.fromRaw / 100.0;
            j.ramp_to_v = job_.toRaw / 100.0;
            j.ramp_v_set = regs_[zk::REG_VSET] / 100.0;
            j.ramp_duration_s = job_.durationS;
            j.ramp_steps_done = job_.stepIdx;
            j.ramp_steps_total = job_.steps;
        } else {
            j.phase = job_.phase;
            j.cv_v = job_.cvRaw / 100.0;
            j.cc_a = job_.ccRaw / 100.0;
            j.cutoff_a = job_.cutoffRaw / 100.0;
            j.max_time_s = job_.maxTimeS;
            j.charge_ah = chargeAh_;
            j.energy_wh = energyWh_;
        }
    }
    return s;
}

// ---------------------------------------------------------------- loop
void PsuController::begin() {
    nextPollMs_ = 0;
    pollSlow();
    tick();
}

void PsuController::tick() {
    uint64_t now = clock_.nowMs();

    // 1. polling (failed polls back off so a dead link does not monopolise the loop)
    if (now >= nextPollMs_) {
        bool ok = true;
        if (!haveSlow_ || now - lastSlowMs_ >= limits_.slow_poll_ms) ok = pollSlow();
        else if (now - lastFastMs_ >= limits_.poll_ms) ok = pollFast();
        nextPollMs_ = ok ? 0 : now + POLL_FAIL_BACKOFF_MS;
    }

    // 2. boot: adopt a found-ON output into a short lease. Never switches anything ON.
    if (!bootChecked_ && haveSlow_) {
        bootChecked_ = true;
        if (outputOnCached() && regs_[zk::REG_FAULT] == 0) setLease(limits_.boot_lease_s, true);
    }

    // 3. lease expiry (dead-man)
    now = clock_.nowMs();
    if (leaseActive_ && now >= leaseDeadlineMs_) {
        leaseActive_ = false;
        triggerStop(leaseIsBoot_ ? "boot_recovery" : "lease_expired", false);   // verified OFF; offPending_ if unconfirmed
    }

    // 4. link lost while on: latch an OFF request that is retried until confirmed; jobs/cutoffs end now
    if (!linkOk() && (leaseActive_ || outputOnCached())) {
        if (!offPending_) { noteStop("link_lost"); finishRun("link_lost", false); }
        offPending_ = true;
    }
    if (offPending_ && now - lastOffAttemptMs_ >= OFF_RETRY_MS) {
        lastOffAttemptMs_ = now;
        quickOff();
    }

    // 4b. cutoffs and jobs (only on a healthy link, never while an OFF is still pending)
    if (linkOk() && !offPending_) serviceRun();

    // 5. sample ring
    sample();
}

void PsuController::sample() {
    uint64_t now = clock_.nowMs();
    if (now - lastSampleMs_ < limits_.sample_ms) return;
    lastSampleMs_ = now;
    if (!linkOk()) return;
    Sample s;
    s.t_ms = (uint32_t)now;
    s.v_out = regs_[zk::REG_VOUT];
    s.i_out = regs_[zk::REG_IOUT];
    s.p_out = regs_[zk::REG_POUT];
    uint16_t f = regs_[zk::REG_FAULT];
    uint8_t fc = f == 0 ? 0 : f == 1 ? 1 : f == 2 ? 2 : 3;
    s.fault = (uint8_t)(f > 255 ? 255 : f);
    s.flags = (uint8_t)((outputOnCached() ? 1 : 0) | (regs_[zk::REG_CC] == 1 ? 2 : 0) | (fc << 2));
    ring_.push(s);
}

// ---------------------------------------------------------------- write helpers
OpResult PsuController::writeVerified(uint16_t addr, uint16_t value, const char* what) {
    OpResult last = fail(Err::LinkDown, std::string("no readback of ") + what);
    for (int attempt = 0; attempt < 2; attempt++) {          // write, verify, retry once
        Status ws = m_.writeRegister(addr, value);
        if (ws == Status::Refused)
            return fail(Err::NotAllowed, std::string("write of ") + what + " refused by register allow-list");
        uint16_t rb = 0;
        if (readBlock(addr, 1, 3, &rb)) {                    // read back even if the ack was lost
            if (rb == value) {
                OpResult ok = okResult();
                ok.value_raw = rb;
                return ok;
            }
            last = fail(Err::VerifyMismatch,
                        std::string("readback mismatch for ") + what + ": wrote " + v2(value) +
                            ", device reports " + v2(rb) + " (raw " + std::to_string(rb) + ")");
        } else {
            last = fail(Err::LinkDown, std::string("could not read back ") + what + " after write (" +
                                           modbus::statusName(ws) + " on write)");
        }
    }
    last.message += " [after 1 retry]";
    return last;
}

OpResult PsuController::switchOff(int tries) {
    for (int t = 0; t < tries; t++) {
        if (t > 0) clock_.sleepMs(50);
        m_.writeRegister(zk::REG_OUTPUT, 0);
        uint16_t b[3];
        if (readBlock(zk::REG_FAULT, 3, 3, b) && b[2] == 0) {
            leaseActive_ = false;
            offPending_ = false;
            return okResult();
        }
    }
    offPending_ = true;
    lastOffAttemptMs_ = clock_.nowMs();
    return fail(Err::OffFailed, "could not confirm output OFF after " + std::to_string(tries) +
                                    " attempts: output may still be ON; will keep retrying every second");
}

bool PsuController::quickOff() {
    m_.writeRegister(zk::REG_OUTPUT, 0);
    uint16_t b[3];
    if (readBlock(zk::REG_FAULT, 3, 1, b) && b[2] == 0) {
        leaseActive_ = false;
        offPending_ = false;
        return true;
    }
    return false;
}

OpResult PsuController::checkCap(double value, uint16_t capRaw, const char* what, const char* unit,
                                 uint16_t* raw) const {
    if (!std::isfinite(value) || value < 0)
        return fail(Err::InvalidArgument, std::string(what) + " must be a finite number >= 0");
    double scaled = value * 100.0;                       // resolution 0.01, round to nearest
    if (scaled > capRaw + 0.5)
        return fail(Err::OverCap, std::string(what) + " " + psuFmt("%.2f", value) + " " + unit +
                                      " exceeds the hard cap of " + v2(capRaw) + " " + unit +
                                      "; rejected (never clamped)");
    *raw = (uint16_t)std::llround(scaled);
    return okResult();
}

// ---------------------------------------------------------------- commands
// A set-point must never sit above (or within the margin of) its own protection limit. Always checked, against the
// device OVP/OCP read NOW (not the poll cache); if they cannot be read nothing is written.
OpResult PsuController::checkSetpointMargin(uint16_t raw, bool isVoltage) {
    if (!readBlock(zk::REG_OVP, 2, 3))
        return fail(Err::LinkDown, "could not read the device protection limits; refusing to change the set-point, nothing written");
    const uint16_t prot = isVoltage ? ovpRaw_ : ocpRaw_;
    const uint16_t margin = isVoltage ? limits_.prot_margin_v_cv : limits_.prot_margin_a_ca;
    if ((uint32_t)raw + margin > prot)
        return fail(Err::ProtectionBelowSetpoint,
                    std::string(isVoltage ? "V-SET " : "I-SET ") + v2(raw) + (isVoltage ? " V" : " A") +
                        " is above the device " + (isVoltage ? "OVP " : "OCP ") + v2(prot) + (isVoltage ? " V" : " A") +
                        " minus the " + v2(margin) + (isVoltage ? " V" : " A") +
                        " margin (a set-point must stay below its own protection); rejected, nothing written");
    return okResult();
}

std::optional<uint16_t> PsuController::vmaxNowRaw() const {
    if (!linkOk()) return std::nullopt;
    return vmaxFromVinRaw(regs_[zk::REG_VIN]);
}

// V-SET must not exceed what the step-down converter can deliver from its LIVE input: 0.95 * Vin - 1 V. Refused, never clamped.
OpResult PsuController::checkVinLimit(uint16_t vRaw, const char* what) const {
    const uint16_t vin = regs_[zk::REG_VIN], vmax = vmaxFromVinRaw(vin);
    if (vRaw > vmax)
        return fail(Err::VinLimited, std::string(what) + " " + v2(vRaw) + " V is above the input-limited maximum " + v2(vmax) +
                                         " V (0.95 x Vin " + v2(vin) + " V - 1.00 V); refused, nothing written");
    return okResult();
}

// The product of the two SET-POINTS (not a measurement) must not exceed the configured power cap.
OpResult PsuController::checkPowerCap(uint16_t vRaw, uint16_t iRaw) const {
    if (!powerWithinCap(vRaw, iRaw))
        return fail(Err::OverPower, "V-SET " + v2(vRaw) + " V x I-SET " + v2(iRaw) + " A = " + psuFmt("%.2f", (double)vRaw * iRaw / 10000.0) +
                                        " W exceeds the power cap of " + std::to_string(limits_.max_power_w) + " W (max_power_w); refused, nothing written");
    return okResult();
}

OpResult PsuController::checkLiveSetpoint(std::optional<uint16_t> newV, std::optional<uint16_t> newI) {
    if (!readBlock(zk::REG_VSET, 6, 3))        // V-SET, I-SET, Vout, Iout, Pout, Vin: all read NOW, not from the poll cache
        return fail(Err::LinkDown, "could not read the supply (V-SET, I-SET, input voltage); refusing to change the set-point, nothing written");
    const uint16_t v = newV ? *newV : regs_[zk::REG_VSET], i = newI ? *newI : regs_[zk::REG_ISET];
    if (newV) {
        OpResult r = checkVinLimit(v, "V-SET");
        if (!r.ok) return r;
    }
    return checkPowerCap(v, i);
}

OpResult PsuController::setVoltage(double volts) {
    if (jobRunning()) return fail(Err::JobBusy, "a job is running and owns the set-points (cancel it with psu_job_cancel first)");
    uint16_t raw = 0;
    OpResult c = checkCap(volts, limits_.max_vset_cv, "volts", "V", &raw);
    if (!c.ok) return c;
    OpResult m = checkSetpointMargin(raw, true);
    if (!m.ok) return m;
    OpResult lv = checkLiveSetpoint(raw, std::nullopt);
    if (!lv.ok) return lv;
    return writeVerified(zk::REG_VSET, raw, "V-SET");
}

OpResult PsuController::setCurrent(double amps) {
    if (jobRunning()) return fail(Err::JobBusy, "a job is running and owns the set-points (cancel it with psu_job_cancel first)");
    uint16_t raw = 0;
    OpResult c = checkCap(amps, limits_.max_iset_ca, "amps", "A", &raw);
    if (!c.ok) return c;
    OpResult m = checkSetpointMargin(raw, false);
    if (!m.ok) return m;
    OpResult lv = checkLiveSetpoint(std::nullopt, raw);
    if (!lv.ok) return lv;
    return writeVerified(zk::REG_ISET, raw, "I-SET");
}

OpResult PsuController::onPreconditions(const std::string& suffix) const {
    const uint16_t vset = regs_[zk::REG_VSET], iset = regs_[zk::REG_ISET];
    if (vset > limits_.max_vset_cv)
        return fail(Err::SetpointOverCap, "device V-SET " + v2(vset) + " V is above the cap " + v2(limits_.max_vset_cv) +
                                              " V; lower it with psu_set_voltage first" + suffix);
    if (iset > limits_.max_iset_ca)
        return fail(Err::SetpointOverCap, "device I-SET " + v2(iset) + " A is above the cap " + v2(limits_.max_iset_ca) +
                                              " A; lower it with psu_set_current first" + suffix);
    if (!powerWithinCap(vset, iset))
        return fail(Err::OverPower, "device V-SET " + v2(vset) + " V x I-SET " + v2(iset) + " A = " + psuFmt("%.2f", (double)vset * iset / 10000.0) +
                                        " W exceeds the power cap of " + std::to_string(limits_.max_power_w) + " W; lower a set-point first" + suffix);
    if (ovpRaw_ < vset)
        return fail(Err::ProtectionBelowSetpoint, "protection limit below setpoint: device OVP " + v2(ovpRaw_) + " V < V-SET " +
                                                      v2(vset) + " V" + suffix);
    if (ocpRaw_ < iset)
        return fail(Err::ProtectionBelowSetpoint, "protection limit below setpoint: device OCP " + v2(ocpRaw_) + " A < I-SET " +
                                                      v2(iset) + " A" + suffix);
    return okResult();
}

OpResult PsuController::outputOn(std::optional<int64_t> leaseS) {
    OpResult r;
    uint32_t lease = 0;
    if (!validLease(leaseS, &lease, &r)) return r;
    if (jobRunning())
        return fail(Err::JobBusy, "a job is running; its output is managed by the job (cancel it with psu_job_cancel first)");
    return doOutputOn(lease);
}

OpResult PsuController::doOutputOn(uint32_t lease) {
    if (!linkOk())
        return fail(Err::LinkDown, "supply link is not OK (no successful poll in the last 2 s); refusing to switch ON");
    // Everything below is read from the device NOW, not from the poll cache.
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 3) || !readBlock(zk::REG_OVP, 2, 3))
        return fail(Err::LinkDown, "could not read the supply state right before switching ON; refusing");
    uint16_t fault = regs_[zk::REG_FAULT];
    if (fault != 0)
        return fail(Err::Fault, "fault " + std::to_string(fault) + " (" + faultName(fault) +
                                    ") is latched; use psu_clear_fault first (output_on never clears faults)");
    OpResult pre = onPreconditions("");
    if (!pre.ok) return pre;
    const bool alreadyOn = outputOnCached();

    m_.writeRegister(zk::REG_OUTPUT, 1);   // ack status is irrelevant: only the read-back counts

    uint64_t start = clock_.nowMs();
    bool lastReadOk = false;
    for (;;) {
        uint16_t b[3];
        lastReadOk = readBlock(zk::REG_FAULT, 3, 2, b);
        if (lastReadOk) {
            if (b[0] != 0) {
                std::string msg = "fault " + std::to_string(b[0]) + " (" + faultName(b[0]) +
                                  ") appeared after the ON write";
                if (b[2] == 1) {
                    OpResult off = switchOff(OFF_TRIES);
                    msg += off.ok ? "; output switched OFF" : "; OFF NOT CONFIRMED, output may be ON";
                } else {
                    msg += "; output is OFF";
                }
                return fail(Err::Fault, msg);
            }
            if (b[2] == 1) {
                setLease(lease);
                if (!alreadyOn) markOn();
                return okResult();
            }
        }
        if (clock_.nowMs() - start >= ON_VERIFY_WINDOW_MS) break;
        clock_.sleepMs(ON_VERIFY_STEP_MS);
    }
    if (!lastReadOk) {   // state unknown and the write may have landed: fail safe
        OpResult off = switchOff(OFF_TRIES);
        return fail(Err::LinkDown, std::string("could not verify the ON write (link lost); OFF was issued") +
                                       (off.ok ? " and confirmed" : " but NOT confirmed, output may be ON"));
    }
    return fail(Err::NotConfirmed, "output did not turn on within 1.5 s (0x0012 still 0): the ON write had no effect");
}

OpResult PsuController::outputOff() {
    noteStop("manual");
    OpResult r = switchOff(OFF_TRIES);   // always allowed: no preconditions
    finishRun("manual", false);
    return r;
}

OpResult PsuController::keepalive(std::optional<int64_t> leaseS) {
    OpResult r;
    uint32_t lease = 0;
    if (!validLease(leaseS, &lease, &r)) return r;
    if (jobRunning() && job_.type == JobType::Charge)
        return fail(Err::JobBusy, "the charge job manages its own lease (it refreshes it every tick); nothing changed");
    if (!leaseActive_)
        return fail(Err::NotOn, "output is not under a lease (it is off, or it was not started with psu_output_on)");
    uint16_t b[3];
    if (!readBlock(zk::REG_FAULT, 3, 3, b))
        return fail(Err::LinkDown, "cannot confirm the output state; lease NOT extended");
    if (b[2] != 1) {
        leaseActive_ = false;
        return fail(Err::NotOn, "output is off; nothing to keep alive");
    }
    setLease(lease);
    return okResult();
}

OpResult PsuController::clearFault() {
    // The clear write is 0x0012=[1]: on a clean (or benign-fault) state that turns the output ON. So it needs
    // the same preconditions as output_on, checked against the device NOW, before anything is written.
    if (!linkOk())
        return fail(Err::LinkDown, "supply link is not OK (no successful poll in the last 2 s); the fault stays latched and nothing was written");
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 3) || !readBlock(zk::REG_OVP, 2, 3))
        return fail(Err::LinkDown, "cannot read the supply state; the fault stays latched and nothing was written");
    uint16_t b[3] = {regs_[zk::REG_FAULT], regs_[zk::REG_CC], regs_[zk::REG_OUTPUT]};
    int before = b[0];
    if (before == 0) {
        OpResult r = okResult();
        r.cleared = false;
        r.fault_before = r.fault_after = 0;
        r.message = "no fault latched; nothing written";
        return r;
    }
    OpResult pre = onPreconditions("; the fault stays latched and nothing was written (the clear write could switch the output ON)");
    if (!pre.ok) {
        pre.fault_before = pre.fault_after = before;
        return pre;
    }
    m_.writeRegister(zk::REG_OUTPUT, 1);   // exactly ONE write, never repeated
    if (!readBlock(zk::REG_FAULT, 3, 3, b)) {
        OpResult off = switchOff(OFF_TRIES);   // state unknown: fail safe
        OpResult r = fail(Err::LinkDown, std::string("could not read back after the clear write; OFF issued") +
                                             (off.ok ? " and confirmed" : " but NOT confirmed"));
        r.fault_before = before;
        return r;
    }
    int after = b[0];
    if (b[2] == 1) {   // race: the output turned on instead of staying off
        OpResult off = switchOff(OFF_TRIES);
        OpResult r = fail(Err::Unexpected, std::string("output turned ON during clear_fault; switched OFF immediately") +
                                               (off.ok ? "" : " - but OFF NOT confirmed, output may be ON"));
        r.fault_before = before;
        r.fault_after = after;
        r.cleared = after == 0;
        r.output_on = outputOnCached();
        return r;
    }
    OpResult r = after == 0 ? okResult() : fail(Err::NotConfirmed, "fault " + std::to_string(after) +
                                                       " still latched after one clear write; not retrying");
    r.fault_before = before;
    r.fault_after = after;
    r.cleared = after == 0;
    r.output_on = outputOnCached();
    return r;
}

// Protection write: the ONLY caller of ModbusMaster::writeProtection. Write, read back, retry once.
OpResult PsuController::writeProtectionVerified(uint16_t addr, uint16_t value, uint16_t deviceRaw) {
    const char* what = addr == zk::REG_OVP ? "OVP" : "OCP";
    const uint16_t ceiling = addr == zk::REG_OVP ? limits_.max_ovp_cv : limits_.max_ocp_ca;
    OpResult last = fail(Err::LinkDown, std::string("no readback of ") + what);
    for (int attempt = 0; attempt < 2; attempt++) {
        Status ws = m_.writeProtection(addr, value, deviceRaw, ceiling);
        if (ws == Status::Refused)
            return fail(Err::WouldLoosen, std::string("write of ") + what + " refused by the Modbus layer (tighten-only)");
        uint16_t rb = 0;
        if (readBlock(addr, 1, 3, &rb)) {
            if (rb == value) {
                OpResult ok = okResult();
                ok.value_raw = rb;
                return ok;
            }
            last = fail(Err::VerifyMismatch, std::string("readback mismatch for ") + what + ": wrote " + v2(value) +
                                                 ", device reports " + v2(rb) + " (raw " + std::to_string(rb) + ")");
        } else {
            last = fail(Err::LinkDown, std::string("could not read back ") + what + " after write (" +
                                           modbus::statusName(ws) + " on write)");
        }
    }
    last.message += " [after 1 retry]";
    return last;
}

// Tighten-only rule for one protection limit: a request above the device value is refused (WouldLoosen); a build with
// PSU_ALLOW_PROTECTION_RAISE=1 may raise it, but never above its ceiling. Equal-to-current and lower are fine here
// (the margin against the set-point is checked by the caller).
OpResult PsuController::checkProtectionRequest(const char* what, uint16_t req, uint16_t dev, uint16_t ceiling,
                                               const char* unit) const {
    if (req <= dev) return okResult();
    if (!limits_.allow_protection_raise)
        return fail(Err::WouldLoosen, std::string("raising a protection limit is not possible remotely: use the supply's front panel (") +
                                          what + " " + v2(req) + " " + unit + " requested, device has " + v2(dev) + " " + unit + ")");
    if (req > ceiling)
        return fail(Err::OverCap, std::string(what) + " " + v2(req) + " " + unit + " exceeds the build ceiling " + v2(ceiling) + " " + unit +
                                      "; rejected (never clamped)");
    return okResult();
}

OpResult PsuController::setProtection(std::optional<double> ovpV, std::optional<double> ocpA) {
    if (!ovpV && !ocpA) return fail(Err::InvalidArgument, "give ovp_v and/or ocp_a");
    uint16_t ovp = 0, ocp = 0;
    if (ovpV) { OpResult c = checkCap(*ovpV, 0xFFFF, "ovp_v", "V", &ovp); if (!c.ok) return c; }
    if (ocpA) { OpResult c = checkCap(*ocpA, 0xFFFF, "ocp_a", "A", &ocp); if (!c.ok) return c; }
    if (!linkOk())
        return fail(Err::LinkDown, "supply link is not OK; protection unchanged, nothing written");
    // Everything is judged against the device state read NOW.
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 3) || !readBlock(zk::REG_OVP, 2, 3))
        return fail(Err::LinkDown, "could not read the supply state; protection unchanged, nothing written");
    const uint16_t devOvp = ovpRaw_, devOcp = ocpRaw_;
    const uint16_t vset = regs_[zk::REG_VSET], iset = regs_[zk::REG_ISET];
    // 1. all validation first: a refusal of either field writes nothing at all
    if (ovpV) {
        OpResult r = checkProtectionRequest("ovp_v", ovp, devOvp, limits_.max_ovp_cv, "V");
        if (!r.ok) return r;
        if ((uint32_t)ovp < (uint32_t)vset + limits_.prot_margin_v_cv)
            return fail(Err::ProtectionBelowSetpoint, "ovp_v " + v2(ovp) + " V must be >= V-SET " + v2(vset) + " V + the " +
                                                          v2(limits_.prot_margin_v_cv) + " V margin; nothing written");
    }
    if (ocpA) {
        OpResult r = checkProtectionRequest("ocp_a", ocp, devOcp, limits_.max_ocp_ca, "A");
        if (!r.ok) return r;
        if ((uint32_t)ocp < (uint32_t)iset + limits_.prot_margin_a_ca)
            return fail(Err::ProtectionBelowSetpoint, "ocp_a " + v2(ocp) + " A must be >= I-SET " + v2(iset) + " A + the " +
                                                          v2(limits_.prot_margin_a_ca) + " A margin; nothing written");
    }
    // 2. write what changes (equal-to-current is a no-op), each verified
    bool ovpChanged = false, ocpChanged = false;
    if (ovpV && ovp != devOvp) {
        OpResult w = writeProtectionVerified(zk::REG_OVP, ovp, devOvp);
        if (!w.ok) return w;
        ovpChanged = true;
    }
    if (ocpA && ocp != devOcp) {
        OpResult w = writeProtectionVerified(zk::REG_OCP, ocp, devOcp);
        if (!w.ok) return w;     // an earlier tightening stays (safe)
        ocpChanged = true;
    }
    OpResult r = okResult();
    r.ovp_raw = ovpRaw_;
    r.ocp_raw = ocpRaw_;
    r.ovp_changed = ovpChanged;
    r.ocp_changed = ocpChanged;
    return r;
}
