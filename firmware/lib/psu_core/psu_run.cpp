// Run control: integration, cutoffs, atomic start, jobs (tools v2 sections 3-5).
#include <algorithm>
#include <cmath>
#include "psu_controller.h"
#include "psu_fmt.h"
#include "zk_regs.h"

namespace { constexpr uint32_t GAP_MS = 2000; }   // readings further apart than this are a link gap

void PsuController::markOn() {
    accOn_ = true;
    onSinceMs_ = accPrevMs_ = clock_.nowMs();
    accPrevV_ = accPrevI_ = 0;
    energyWh_ = chargeAh_ = 0;
    outputSeenOn_ = true;
    stopRecorded_ = false;
    overVCount_ = 0;
    belowActive_ = false;
}

// A fresh V/I reading was absorbed (every fast poll, status poll and refresh). Trapezoid integration of v*i and i over
// the poll timestamps, independent of the supply's own (inferred) counters.
void PsuController::noteReading() {
    const uint64_t now = clock_.nowMs();
    readingSeq_++;
    if (!outputOnCached()) {
        accOn_ = false;
        overVCount_ = 0;
        return;
    }
    const double v = regs_[zk::REG_VOUT] / 100.0, i = regs_[zk::REG_IOUT] / 100.0;
    if (!accOn_) {               // first sighting of an ON output that we did not switch on (front panel / found at boot)
        accOn_ = true;
        onSinceMs_ = now;
        energyWh_ = chargeAh_ = 0;
    } else {
        const double dtH = (double)(now - accPrevMs_) / 3600000.0;
        const bool gap = now - accPrevMs_ > GAP_MS;     // no readings for a while: assume the worse of both ends
        const double p0 = accPrevV_ * accPrevI_, p1 = v * i;
        energyWh_ += (gap ? std::max(p0, p1) : (p0 + p1) / 2.0) * dtH;
        chargeAh_ += (gap ? std::max(accPrevI_, i) : (accPrevI_ + i) / 2.0) * dtH;
    }
    accPrevMs_ = now;
    accPrevV_ = v;
    accPrevI_ = i;
    if (cutArmed_ && cut_.max_voltage && regs_[zk::REG_VOUT] > cut_.max_voltage_cv) overVCount_++;
    else overVCount_ = 0;
}

// Remember why the output stopped (last stop since boot). Only meaningful if the output was ON; once per ON period.
void PsuController::noteStop(const char* reason) {
    if (!outputSeenOn_) return;
    outputSeenOn_ = false;
    stopRecorded_ = true;
    stopReason_ = reason;
    stopUptimeS_ = (uint32_t)((clock_.nowMs() - startMs_) / 1000);
}

// The run (cutoffs + job) is over: disarm everything. A running job is closed with the reason.
void PsuController::finishRun(const char* reason, bool done) {
    cutArmed_ = false;
    cut_ = ArmedCutoffs();
    overVCount_ = 0;
    belowActive_ = false;
    if (jobRunning()) jobFinish(done ? JobState::Done : JobState::Aborted, reason);
}

void PsuController::jobFinish(JobState st, const char* reason) {
    job_.state = st;
    job_.reason = reason;
    job_.endMs = clock_.nowMs();
}

// Cutoff or job end: record, verified OFF (3 tries, retry latch), close the run.
void PsuController::triggerStop(const char* reason, bool done) {
    noteStop(reason);
    switchOff(3);
    finishRun(reason, done);
}

// ---------------------------------------------------------------- cutoffs (tools v2 section 3)
bool PsuController::evalCutoffs() {
    const uint64_t now = clock_.nowMs();
    const uint64_t onMs = now - onSinceMs_;
    if (cut_.max_voltage && overVCount_ >= 2) { triggerStop("max_voltage", false); return true; }
    if (cut_.max_time && onMs >= (uint64_t)cut_.max_time_s * 1000) { triggerStop("max_time", false); return true; }
    if (cut_.max_energy && energyWh_ >= cut_.max_energy_wh) { triggerStop("max_energy", false); return true; }
    if (cut_.max_charge && chargeAh_ >= cut_.max_charge_ah) { triggerStop("max_charge", false); return true; }
    if (cut_.min_current) {
        // CV only (in CC the current sits at I-SET by design), and only after the grace period
        const bool low = regs_[zk::REG_CC] != 1 && onMs >= (uint64_t)cut_.min_current_after_s * 1000 &&
                         regs_[zk::REG_IOUT] < cut_.min_current_ca;
        if (!low) belowActive_ = false;
        else if (!belowActive_) { belowActive_ = true; belowSinceMs_ = now; }
        else if (now - belowSinceMs_ >= (uint64_t)cut_.min_current_hold_s * 1000) { triggerStop("min_current", false); return true; }
    }
    return false;
}

void PsuController::serviceRun() {
    if (!cutArmed_ && !jobRunning()) return;
    if (!outputOnCached()) {                    // went off under us (trip, front panel): the run is over
        finishRun(stopReason_ ? stopReason_ : "manual", false);
        return;
    }
    if (cutArmed_ && evalCutoffs()) return;
    if (jobRunning()) {
        if (job_.type == JobType::Ramp) serviceRamp();
        else serviceCharge();
    }
}

OpResult PsuController::buildCutoffs(const CutoffRequest& in, uint16_t vRaw, uint16_t iRaw, ArmedCutoffs* out) const {
    ArmedCutoffs c;
    auto bad = [&](const std::string& m) { return fail(Err::InvalidArgument, m); };
    if (in.max_voltage_v) {
        double x = *in.max_voltage_v;
        if (!std::isfinite(x) || x < 0) return bad("max_voltage_v must be a finite number >= 0");
        long raw = std::lround(x * 100.0);
        if (raw < vRaw || raw > (long)limits_.max_vset_cv + 100)
            return bad("max_voltage_v must be between volts (" + v2(vRaw) + " V) and the cap + 1 V (" + v2((uint16_t)(limits_.max_vset_cv + 100)) + " V); not clamped");
        c.max_voltage = true;
        c.max_voltage_cv = (uint16_t)raw;
    }
    if (in.min_current_a) {
        double x = *in.min_current_a;
        if (!std::isfinite(x)) return bad("min_current_a must be a finite number");
        long raw = std::lround(x * 100.0);
        if (raw < 5 || raw > iRaw)
            return bad("min_current_a must be between 0.05 A (the supply reads 0 below that) and amps (" + v2(iRaw) + " A); not clamped");
        c.min_current = true;
        c.min_current_ca = (uint16_t)raw;
        if (in.min_current_after_s) {
            if (*in.min_current_after_s < 0 || *in.min_current_after_s > 86400) return bad("min_current_after_s must be between 0 and 86400");
            c.min_current_after_s = (uint32_t)*in.min_current_after_s;
        }
        if (in.min_current_hold_s) {
            if (*in.min_current_hold_s < 5 || *in.min_current_hold_s > 600) return bad("min_current_hold_s must be between 5 and 600");
            c.min_current_hold_s = (uint32_t)*in.min_current_hold_s;
        }
    } else if (in.min_current_after_s || in.min_current_hold_s) {
        return bad("min_current_after_s / min_current_hold_s need min_current_a");
    }
    if (in.max_time_s) {
        if (*in.max_time_s < 1 || *in.max_time_s > (int64_t)limits_.cutoff_max_time_s)
            return bad("max_time_s must be between 1 and " + std::to_string(limits_.cutoff_max_time_s));
        c.max_time = true;
        c.max_time_s = (uint32_t)*in.max_time_s;
    }
    if (in.max_energy_wh) {
        double x = *in.max_energy_wh;
        if (!std::isfinite(x) || x <= 0 || x > 1.0e6) return bad("max_energy_wh must be a finite number > 0 (and <= 1e6)");
        c.max_energy = true;
        c.max_energy_wh = x;
    }
    if (in.max_charge_ah) {
        double x = *in.max_charge_ah;
        if (!std::isfinite(x) || x <= 0 || x > 1.0e5) return bad("max_charge_ah must be a finite number > 0 (and <= 1e5)");
        c.max_charge = true;
        c.max_charge_ah = x;
    }
    *out = c;
    return okResult();
}

// ---------------------------------------------------------------- psu_start (tools v2 section 4)
// Everything is validated BEFORE the first write; a refusal writes nothing.
OpResult PsuController::validateStartCommon(uint16_t vRaw, uint16_t iRaw, std::optional<uint16_t> ovpRaw,
                                            std::optional<uint16_t> ocpRaw) {
    if (jobRunning()) return fail(Err::JobBusy, "a job is already running; cancel it with psu_job_cancel first");
    if (!linkOk()) return fail(Err::LinkDown, "supply link is not OK (no successful poll in the last 2 s); nothing written");
    // everything below is judged against the device state read NOW
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 3) || !readBlock(zk::REG_OVP, 2, 3))
        return fail(Err::LinkDown, "could not read the supply state; nothing written");
    if (regs_[zk::REG_FAULT] != 0)
        return fail(Err::Fault, "fault " + std::to_string(regs_[zk::REG_FAULT]) + " (" + faultName(regs_[zk::REG_FAULT]) +
                                    ") is latched; use psu_clear_fault first; nothing written");
    if (outputOnCached())
        return fail(Err::OutputOn, "the output is already ON: use psu_set_voltage / psu_set_current to adjust it and psu_keepalive "
                                   "to extend its lease (this tool starts a run from OFF); nothing written");
    // input limit and power cap on the NEW set-point pair (the status block above includes a fresh Vin)
    {
        OpResult r = checkVinLimit(vRaw, "volts");
        if (!r.ok) return r;
        r = checkPowerCap(vRaw, iRaw);
        if (!r.ok) return r;
    }
    const uint16_t mv = limits_.prot_margin_v_cv, ma = limits_.prot_margin_a_ca;
    if (ovpRaw) {
        OpResult r = checkProtectionRequest("ovp_v", *ovpRaw, ovpRaw_, limits_.max_ovp_cv, "V");
        if (!r.ok) return r;
    }
    if (ocpRaw) {
        OpResult r = checkProtectionRequest("ocp_a", *ocpRaw, ocpRaw_, limits_.max_ocp_ca, "A");
        if (!r.ok) return r;
    }
    // margins use the NEW set-points and the protection as it will be after the requested tightening
    const uint16_t effOvp = ovpRaw ? *ovpRaw : ovpRaw_, effOcp = ocpRaw ? *ocpRaw : ocpRaw_;
    if ((uint32_t)vRaw + mv > effOvp)
        return fail(Err::ProtectionBelowSetpoint, "volts " + v2(vRaw) + " V needs an OVP of at least " + v2((uint16_t)(vRaw + mv)) + " V (" +
                                                      v2(mv) + " V margin) but it would be " + v2(effOvp) +
                                                      " V (limits can only be tightened remotely); nothing written");
    if ((uint32_t)iRaw + ma > effOcp)
        return fail(Err::ProtectionBelowSetpoint, "amps " + v2(iRaw) + " A needs an OCP of at least " + v2((uint16_t)(iRaw + ma)) + " A (" +
                                                      v2(ma) + " A margin) but it would be " + v2(effOcp) +
                                                      " A (limits can only be tightened remotely); nothing written");
    return okResult();
}

OpResult PsuController::execStart(uint16_t vRaw, uint16_t iRaw, uint32_t leaseS, std::optional<uint16_t> ovpRaw,
                                  std::optional<uint16_t> ocpRaw, const ArmedCutoffs& cut, bool charge) {
    (void)charge;
    const uint16_t prevV = regs_[zk::REG_VSET], prevI = regs_[zk::REG_ISET], prevOvp = ovpRaw_, prevOcp = ocpRaw_;
    OpResult cause = okResult();
    bool ok = true;
    auto run = [&](const OpResult& r) {
        if (ok && !r.ok) { ok = false; cause = r; }
        return ok;
    };
    auto setV = [&]() { return vRaw == regs_[zk::REG_VSET] ? ok : run(writeVerified(zk::REG_VSET, vRaw, "V-SET")); };
    auto setI = [&]() { return iRaw == regs_[zk::REG_ISET] ? ok : run(writeVerified(zk::REG_ISET, iRaw, "I-SET")); };
    auto tighten = [&]() {
        if (ovpRaw && *ovpRaw != ovpRaw_ && !run(writeProtectionVerified(zk::REG_OVP, *ovpRaw, ovpRaw_))) return false;
        if (ocpRaw && *ocpRaw != ocpRaw_ && !run(writeProtectionVerified(zk::REG_OCP, *ocpRaw, ocpRaw_))) return false;
        return ok;
    };

    // Order: tighten protection, I-SET, V-SET (spec). Writes that LOWER a set-point go before the tightening so the
    // invariant "OVP >= V-SET + margin, OCP >= I-SET + margin" holds after every single write.
    const bool tightening = (ovpRaw && *ovpRaw != ovpRaw_) || (ocpRaw && *ocpRaw != ocpRaw_);
    if (!tightening) {
        setI();
        setV();
    } else {
        if (iRaw < prevI) setI();
        if (ok && vRaw < prevV) setV();
        if (ok) tighten();
        if (ok && iRaw > prevI) setI();
        if (ok && vRaw > prevV) setV();
    }

    // last look before arming/ON: the device must still show margins around what is now written
    if (ok) {
        if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 3) || !readBlock(zk::REG_OVP, 2, 3))
            run(fail(Err::LinkDown, "could not read the supply state after writing the set-points"));
        else if ((uint32_t)regs_[zk::REG_VSET] + limits_.prot_margin_v_cv > ovpRaw_ || (uint32_t)regs_[zk::REG_ISET] + limits_.prot_margin_a_ca > ocpRaw_)
            run(fail(Err::ProtectionBelowSetpoint, "after writing, a set-point is within the margin of its protection limit (OVP " + v2(ovpRaw_) +
                                                       " V, OCP " + v2(ocpRaw_) + " A); refusing to switch ON"));
    }
    if (ok) {                       // the input may have sagged while the writes were going on
        OpResult r = checkVinLimit(regs_[zk::REG_VSET], "V-SET");
        if (!r.ok) { r.message += "; refusing to switch ON"; run(r); }
    }
    if (ok) {
        cut_ = cut;
        cutArmed_ = cut.any();
        overVCount_ = 0;
        belowActive_ = false;
        run(doOutputOn(leaseS));
    }
    if (ok) return okResult();

    // ---- atomic rollback: verified OFF, restore the previous set-points (best effort), disarm; protection stays tightened
    cutArmed_ = false;
    cut_ = ArmedCutoffs();
    noteStop("start_failed");
    OpResult off = switchOff(3);
    const bool protKnown = readBlock(zk::REG_OVP, 2, 3);
    const bool vinKnown = readBlock(zk::REG_VIN, 1, 3);       // fresh input voltage: a previous V-SET above 0.95*Vin-1 V is not restored
    auto restore = [&](uint16_t addr, uint16_t prev, uint16_t cap, uint16_t margin, uint16_t prot, const char* what, bool extraOk) {
        if (regs_[addr] == prev) return true;
        const bool safe = protKnown && extraOk && prev <= cap && (uint32_t)prev + margin <= prot;   // never recreate an unsafe set-point
        if (!safe) return false;
        return writeVerified(addr, prev, what).ok && regs_[addr] == prev;
    };
    const bool vBack = restore(zk::REG_VSET, prevV, limits_.max_vset_cv, limits_.prot_margin_v_cv, ovpRaw_, "V-SET",
                               vinKnown && prevV <= vmaxFromVinRaw(regs_[zk::REG_VIN]) && powerWithinCap(prevV, prevI));
    const bool iBack = restore(zk::REG_ISET, prevI, limits_.max_iset_ca, limits_.prot_margin_a_ca, ocpRaw_, "I-SET",
                               powerWithinCap(regs_[zk::REG_VSET], prevI));
    OpResult res = cause;
    res.rolled_back = true;
    res.rb_output_off = off.ok;
    res.rb_vset_restored = vBack;
    res.rb_iset_restored = iBack;
    res.rb_protection_tightened = protKnown ? (ovpRaw_ < prevOvp || ocpRaw_ < prevOcp) : (ovpRaw.has_value() || ocpRaw.has_value());
    res.output_on = outputOnCached();
    res.message = cause.message + " | ROLLED BACK: " +
                  (off.ok ? "output OFF (verified)" : "output OFF NOT CONFIRMED - it may be ON, retrying every second") + "; V-SET " +
                  (vBack ? "back at " : "not restored, now ") + v2(regs_[zk::REG_VSET]) + " V; I-SET " +
                  (iBack ? "back at " : "not restored, now ") + v2(regs_[zk::REG_ISET]) + " A; cutoffs disarmed" +
                  (res.rb_protection_tightened ? "; protection stays tightened (safe): OVP " + v2(ovpRaw_) + " V, OCP " + v2(ocpRaw_) + " A" : "");
    res.rb_note = res.message;
    return res;
}

OpResult PsuController::start(const StartRequest& rq) {
    uint16_t vRaw = 0, iRaw = 0, ovp = 0, ocp = 0;
    OpResult c = checkCap(rq.volts, limits_.max_vset_cv, "volts", "V", &vRaw);
    if (!c.ok) return c;
    c = checkCap(rq.amps, limits_.max_iset_ca, "amps", "A", &iRaw);
    if (!c.ok) return c;
    uint32_t lease = 0;
    OpResult le;
    if (!validLease(rq.lease_s, &lease, &le)) return le;
    std::optional<uint16_t> ovpO, ocpO;
    if (rq.ovp_v) { c = checkCap(*rq.ovp_v, 0xFFFF, "ovp_v", "V", &ovp); if (!c.ok) return c; ovpO = ovp; }
    if (rq.ocp_a) { c = checkCap(*rq.ocp_a, 0xFFFF, "ocp_a", "A", &ocp); if (!c.ok) return c; ocpO = ocp; }
    ArmedCutoffs cut;
    OpResult b = buildCutoffs(rq.cutoffs, vRaw, iRaw, &cut);
    if (!b.ok) return b;
    OpResult v = validateStartCommon(vRaw, iRaw, ovpO, ocpO);
    if (!v.ok) return v;
    return execStart(vRaw, iRaw, lease, ovpO, ocpO, cut, false);
}

// ---------------------------------------------------------------- psu_ramp (tools v2 section 5.1)
OpResult PsuController::ramp(double toVolts, int64_t durationS) {
    uint16_t toRaw = 0;
    OpResult c = checkCap(toVolts, limits_.max_vset_cv, "to_volts", "V", &toRaw);
    if (!c.ok) return c;
    if (durationS < 1 || durationS > 3600)
        return fail(Err::InvalidArgument, "duration_s must be an integer between 1 and 3600 (got " + std::to_string(durationS) + "); not clamped");
    if (jobRunning()) return fail(Err::JobBusy, "a job is already running; cancel it with psu_job_cancel first");
    if (!linkOk()) return fail(Err::LinkDown, "supply link is not OK; nothing written");
    if (!readBlock(zk::STATUS_BLOCK_FIRST, zk::STATUS_BLOCK_COUNT, 3) || !readBlock(zk::REG_OVP, 2, 3))
        return fail(Err::LinkDown, "could not read the supply state; nothing written");
    if (regs_[zk::REG_FAULT] != 0)
        return fail(Err::Fault, "fault " + std::to_string(regs_[zk::REG_FAULT]) + " is latched; nothing written");
    if (!outputOnCached() || !leaseActive_)
        return fail(Err::NotOn, "psu_ramp needs the output ON under a lease (psu_output_on or psu_start first); nothing written");
    if ((uint32_t)toRaw + limits_.prot_margin_v_cv > ovpRaw_)
        return fail(Err::ProtectionBelowSetpoint, "to_volts " + v2(toRaw) + " V is above the device OVP " + v2(ovpRaw_) + " V minus the " +
                                                      v2(limits_.prot_margin_v_cv) + " V margin; nothing written");
    if (cutArmed_ && cut_.max_voltage && toRaw > cut_.max_voltage_cv)
        return fail(Err::InvalidArgument, "to_volts " + v2(toRaw) + " V is above the armed max_voltage cutoff " + v2(cut_.max_voltage_cv) +
                                              " V (the cutoff would stop the run); nothing written");
    {
        OpResult r = checkVinLimit(toRaw, "to_volts");                 // the status block above included a fresh Vin
        if (!r.ok) return r;
        r = checkPowerCap(toRaw, regs_[zk::REG_ISET]);
        if (!r.ok) return r;
    }
    const uint32_t leaseLeft = status().lease_remaining_s;
    if ((uint64_t)durationS > leaseLeft)
        return fail(Err::LeaseTooShort, "duration_s " + std::to_string(durationS) + " exceeds the remaining lease (" + std::to_string(leaseLeft) +
                                            " s): extend the lease first with psu_keepalive; nothing written");

    const uint16_t from = regs_[zk::REG_VSET];
    const uint32_t dRaw = (uint32_t)(from > toRaw ? from - toRaw : toRaw - from);
    const uint32_t steps = std::min<uint32_t>((uint32_t)durationS * 5, dRaw);    // >= 200 ms per step, >= 0.01 V per step
    job_ = JobRt();
    job_.type = JobType::Ramp;
    job_.startMs = job_.endMs = clock_.nowMs();
    job_.fromRaw = job_.curRaw = from;
    job_.toRaw = toRaw;
    job_.steps = steps;
    job_.durationS = (uint32_t)durationS;
    if (steps == 0) {
        job_.state = JobState::Done;
        job_.reason = "completed";
    } else {
        job_.state = JobState::Running;
    }
    return okResult();
}

void PsuController::serviceRamp() {
    const uint64_t now = clock_.nowMs();
    const uint32_t k = job_.stepIdx + 1;
    if (now < job_.startMs + (uint64_t)k * job_.durationS * 1000 / job_.steps) return;
    long target = job_.toRaw;
    if (k < job_.steps) target = (long)job_.fromRaw + std::lround(((double)job_.toRaw - (double)job_.fromRaw) * k / job_.steps);
    // every step re-checks the live limits: cap, protection margin (it may have been tightened meanwhile), armed max_voltage
    const char* stop = nullptr;
    if (target > limits_.max_vset_cv) stop = "cap";
    else if ((uint32_t)target + limits_.prot_margin_v_cv > ovpRaw_) stop = "protection";
    else if (cutArmed_ && cut_.max_voltage && target > cut_.max_voltage_cv) stop = "max_voltage_cutoff";
    if (!stop) {                                                    // live input and set-point power, read for THIS step
        if (!readBlock(zk::REG_VIN, 1, 3)) { triggerStop("link_lost", false); return; }   // the supply stopped answering: same as a failed step write
        if ((uint16_t)target > vmaxFromVinRaw(regs_[zk::REG_VIN])) stop = "vin_limited";
        else if (!powerWithinCap((uint16_t)target, regs_[zk::REG_ISET])) stop = "over_power";
    }
    if (stop) { jobFinish(JobState::Aborted, stop); return; }       // holds at the last verified value
    OpResult w = writeVerified(zk::REG_VSET, (uint16_t)target, "V-SET");
    if (!w.ok) {
        // Hold under the normal lease only if the device value is KNOWN (read back) and safe; otherwise a verified OFF.
        const bool known = w.err == Err::VerifyMismatch;
        const bool safe = known && regs_[zk::REG_VSET] <= limits_.max_vset_cv &&
                          (uint32_t)regs_[zk::REG_VSET] + limits_.prot_margin_v_cv <= ovpRaw_;
        if (safe) jobFinish(JobState::Aborted, "verify_mismatch");
        else triggerStop(w.err == Err::LinkDown ? "link_lost" : "job_aborted", false);
        return;
    }
    job_.stepIdx = k;
    job_.curRaw = (uint16_t)target;
    if (k >= job_.steps) jobFinish(JobState::Done, "completed");
}

// ---------------------------------------------------------------- psu_charge (tools v2 section 5.2)
OpResult PsuController::charge(const ChargeRequest& rq) {
    uint16_t cvRaw = 0, ccRaw = 0;
    OpResult c = checkCap(rq.cv_volts, limits_.max_vset_cv, "cv_volts", "V", &cvRaw);
    if (!c.ok) return c;
    c = checkCap(rq.cc_amps, limits_.max_iset_ca, "cc_amps", "A", &ccRaw);
    if (!c.ok) return c;
    auto bad = [&](const std::string& m) { return fail(Err::InvalidArgument, m); };
    if (!std::isfinite(rq.cutoff_amps)) return bad("cutoff_amps must be a finite number");
    const long cutRaw = std::lround(rq.cutoff_amps * 100.0);
    if (cutRaw < 5 || cutRaw > ccRaw)
        return bad("cutoff_amps must be between 0.05 A (the supply reads 0 below that) and cc_amps (" + v2(ccRaw) + " A); not clamped");
    if (rq.max_time_s < 60 || rq.max_time_s > (int64_t)limits_.charge_max_time_s)
        return bad("max_time_s is required and must be between 60 and " + std::to_string(limits_.charge_max_time_s) + " (got " +
                   std::to_string(rq.max_time_s) + "); not clamped");
    int64_t hold = rq.taper_hold_s ? *rq.taper_hold_s : 30;
    if (hold < 10 || hold > 300) return bad("taper_hold_s must be between 10 and 300 (got " + std::to_string(hold) + "); not clamped");
    ArmedCutoffs cut;
    cut.max_voltage = true;
    cut.max_voltage_cv = (uint16_t)(cvRaw + 30);                 // cv + 0.3 V
    cut.max_time = true;
    cut.max_time_s = (uint32_t)rq.max_time_s;
    if (rq.max_charge_ah) {
        const double x = *rq.max_charge_ah;
        if (!std::isfinite(x) || x <= 0 || x > 1.0e5) return bad("max_charge_ah must be a finite number > 0 (and <= 1e5)");
        cut.max_charge = true;
        cut.max_charge_ah = x;
    }

    // 1. link / fault / output off / no job, device state read NOW
    OpResult v = validateStartCommon(cvRaw, ccRaw, std::nullopt, std::nullopt);
    if (!v.ok) return v;
    // 2. protection guard: the device limits must be close to the charge targets (cv + 1 V, cc + 1 A)
    std::optional<uint16_t> ovpReq, ocpReq;
    const uint16_t ovpTarget = (uint16_t)(cvRaw + 50), ocpTarget = (uint16_t)(ccRaw + 50);   // cv + 0.5 V, cc + 0.5 A
    if (rq.set_protection) {
        if (ovpRaw_ > ovpTarget) ovpReq = ovpTarget;            // tighten only; a tighter device limit is kept
        if (ocpRaw_ > ocpTarget) ocpReq = ocpTarget;
    } else {
        if ((uint32_t)ovpRaw_ > (uint32_t)cvRaw + 100)
            return fail(Err::ProtectionTooLoose, "device OVP " + v2(ovpRaw_) + " V is above cv_volts + 1.0 V (" + v2((uint16_t)(cvRaw + 100)) +
                                                     " V) and set_protection is false; tighten it first (psu_set_protection) or use set_protection:true; nothing written");
        if ((uint32_t)ocpRaw_ > (uint32_t)ccRaw + 100)
            return fail(Err::ProtectionTooLoose, "device OCP " + v2(ocpRaw_) + " A is above cc_amps + 1.0 A (" + v2((uint16_t)(ccRaw + 100)) +
                                                     " A) and set_protection is false; tighten it first (psu_set_protection) or use set_protection:true; nothing written");
    }
    v = validateStartCommon(cvRaw, ccRaw, ovpReq, ocpReq);       // margins with the tightened limits
    if (!v.ok) return v;
    // 3. job-bound lease: min(remaining job time, 3600) + 30 s, refreshed by the job every tick
    const uint32_t lease = (uint32_t)std::min<int64_t>(rq.max_time_s, 3600) + 30;
    OpResult r = execStart(cvRaw, ccRaw, lease, ovpReq, ocpReq, cut, true);
    if (!r.ok) return r;
    job_ = JobRt();
    job_.type = JobType::Charge;
    job_.state = JobState::Running;
    job_.startMs = onSinceMs_;
    job_.cvRaw = cvRaw;
    job_.ccRaw = ccRaw;
    job_.cutoffRaw = (uint16_t)cutRaw;
    job_.maxTimeS = (uint32_t)rq.max_time_s;
    job_.holdS = (uint32_t)hold;
    job_.phase = "cc";
    return okResult();
}

void PsuController::serviceCharge() {
    const uint64_t now = clock_.nowMs();
    const uint64_t elapsedMs = now - onSinceMs_;
    // job-bound lease: the job itself keeps the output alive; if this logic stops running the lease still ends it
    const uint64_t maxMs = (uint64_t)job_.maxTimeS * 1000;
    const uint32_t remainingS = elapsedMs >= maxMs ? 0 : (uint32_t)((maxMs - elapsedMs + 999) / 1000);
    setLease(std::min<uint32_t>(remainingS, 3600) + 30);

    const bool cc = regs_[zk::REG_CC] == 1;
    const bool low = !cc && regs_[zk::REG_IOUT] <= job_.cutoffRaw;
    job_.phase = cc ? "cc" : (low ? "taper" : "cv");
    const bool eligible = low && elapsedMs >= (uint64_t)limits_.charge_min_on_s * 1000;
    if (!eligible) {
        job_.taperActive = false;
    } else if (!job_.taperActive) {
        job_.taperActive = true;
        job_.taperSinceMs = now;
    } else if (now - job_.taperSinceMs >= (uint64_t)job_.holdS * 1000) {
        triggerStop("taper_complete", true);
    }
}

// ---------------------------------------------------------------- psu_job_cancel (tools v2 section 5)
OpResult PsuController::jobCancel() {
    if (!jobRunning()) {
        OpResult r = okResult();
        r.cancelled = false;
        return r;
    }
    const JobType type = job_.type;
    if (type == JobType::Ramp) {                    // stop stepping; the verified V-SET and the lease stay as they are
        jobFinish(JobState::Aborted, "job_cancelled");
        OpResult r = okResult();
        r.cancelled = true;
        r.job_type = type;
        return r;
    }
    noteStop("job_cancelled");                      // charge: verified OFF
    OpResult off = switchOff(3);
    finishRun("job_cancelled", false);
    OpResult r = off;
    r.cancelled = true;
    r.job_type = type;
    return r;
}
