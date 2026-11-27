#include "psu_mcp_server.h"
#include <ArduinoJson.h>
#include <cmath>
#include <cstring>
#include <vector>
#include "psu_json.h"

namespace {

// ---------------------------------------------------------------- tool table (single source of truth
// for tools/list and for argument validation)
enum class ToolId { Status, Samples, Limits, Info, SetV, SetI, SetProt, Start, Ramp, Charge, JobCancel, On, Off, Keepalive, Clear };

struct Tool {
    ToolId id;
    const char* name;
    const char* title;
    const char* desc;
    bool readOnly, destructive, idempotent;
    std::vector<Prop> props;
};

// property builders (min/max always given for numbers: "schemas carry minimum/maximum")
Prop num(const char* n, bool req, const char* d, double mn, double mx) { return propNum(n, req, d, mn, mx); }
Prop integer(const char* n, bool req, const char* d, double mn, double mx) { return propInt(n, req, d, mn, mx); }
Prop integerDef(const char* n, bool req, const char* d, double mn, double mx, double def) { return propIntDef(n, req, d, mn, mx, def); }
Prop integerMin(const char* n, bool req, const char* d, double mn) { return propIntMin(n, req, d, mn); }
Prop boolDef(const char* n, const char* d, bool def) { return propBoolDef(n, d, def); }
Prop object(const char* n, const char* d, std::vector<Prop> sub) { return propObject(n, d, std::move(sub)); }
using Gen = ToolGen;

std::vector<Tool> buildTools(const PsuLimits& L) {
    const double maxV = L.max_vset_cv / 100.0, maxI = L.max_iset_ca / 100.0;
    const double maxLease = (double)L.max_lease_s, minLease = (double)L.min_lease_s, defLease = (double)L.default_lease_s;
    const double chargeMaxT = (double)L.charge_max_time_s, cutMaxT = (double)L.cutoff_max_time_s;
    const std::vector<Prop> cutoffProps = {
        num("max_voltage_v", false, "Stop (OFF) if the measured output voltage exceeds this for 2 consecutive polls. Must be >= volts.", 0, maxV + 1.0),
        num("min_current_a", false, "Stop if the output current stays below this for min_current_hold_s while in CV mode (never in CC). The supply reads 0 below 0.05 A.", 0.05, maxI),
        integerDef("min_current_after_s", false, "Ignore min_current_a until this many seconds after switch-on (needs min_current_a).", 0, 86400, 30),
        integerDef("min_current_hold_s", false, "How long the current must stay below min_current_a (needs min_current_a).", 5, 600, 30),
        integer("max_time_s", false, "Stop this many seconds after switch-on.", 1, cutMaxT),
        num("max_energy_wh", false, "Stop when the on-device integral of v_out*i_out since switch-on reaches this (Wh).", 0.000001, 1.0e6),
        num("max_charge_ah", false, "Stop when the on-device integral of i_out since switch-on reaches this (Ah).", 0.000001, 1.0e5)};
    std::vector<Tool> t;
    t.push_back({ToolId::Status, "psu_status", "Power supply status",
                 "Read the current state of the ZK10022B bench supply: set-points, measured output, mode (off/CV/CC), fault, "
                 "protection limits, lease, link health, on-device energy/charge since switch-on, the last stop reason, armed cutoffs and the running job.",
                 true, false, false, {}});
    t.push_back({ToolId::Samples, "psu_recent_samples", "Recent output samples",
                 "Return V/I/P samples from the on-device ring buffer (200 ms resolution, 4 minutes), oldest first. "
                 "Each row is [seq, age_ms, v_out, i_out, p_out, flags]: seq counts up from 1 at each boot (boot_id changes on reboot); "
                 "flags bit0 output_on, bit1 CC, bits2-3 fault code. With since=N only samples with seq > N are returned (step ignored) and "
                 "dropped counts those already overwritten: poll with since=<last seq> to record without gaps.",
                 true, false, false,
                 {integerDef("count", false, "Number of samples to return (1..200).", 1, 200, 50),
                  integerMin("step", false, "Return every step-th sample (>=1); ignored with since.", 1),
                  integerMin("since", false, "Only samples with seq greater than this (>=0).", 0)}});
    t.push_back({ToolId::Limits, "psu_limits", "Safety limits",
                 "Return the safety limits enforced by the firmware (caps, lease limits, protection margins, cutoff and job ranges, ring size) "
                 "the power cap, the ceilings, the live input voltage vin_v and the input-limited maximum V-SET vmax_now_v (0.95 x Vin - 1 V), "
                 "plus the supply's own OVP/OCP.",
                 true, false, false, {}});
    t.push_back({ToolId::Info, "psu_info", "Device diagnostics",
                 "Read-only diagnostics: firmware build, reset reason, uptime, heap, WiFi and tunnel state, Modbus counters (requests, ok, "
                 "CRC errors, timeouts, exceptions, retries) and the effective caps. Never includes secrets.",
                 true, false, false, {}});
    t.push_back({ToolId::SetV, "psu_set_voltage", "Set output voltage",
                 "Set V-SET in volts (0.01 V resolution). Values above the firmware cap (psu_limits.max_v_set), above the input-limited maximum "
                 "0.95 x Vin - 1 V (vin_limited), within 0.5 V of the supply's own OVP, or making V-SET x I-SET exceed the power cap (over_power) "
                 "are rejected, never clamped. The write is verified by reading the register back.",
                 false, false, true, {num("volts", true, "Target voltage in volts.", 0, maxV)}});
    t.push_back({ToolId::SetI, "psu_set_current", "Set current limit",
                 "Set I-SET (constant-current limit) in amps (0.01 A resolution). Values above the firmware cap, within 0.1 A of the supply's "
                 "own OCP, or making V-SET x I-SET exceed the power cap (over_power) are rejected, never clamped. "
                 "The write is verified by reading the register back.",
                 false, false, true, {num("amps", true, "Current limit in amps.", 0, maxI)}});
    t.push_back({ToolId::SetProt, "psu_set_protection", "Tighten protection limits",
                 "TIGHTEN the supply's OVP and/or OCP (at least one). A limit can only go down or stay: raising one is refused "
                 "(would_loosen) and has to be done on the supply's front panel. Each must stay at least 0.5 V / 0.1 A above V-SET / I-SET. "
                 "The new limits persist in the supply (active group M0) across power cycles.",
                 false, true, true,
                 {num("ovp_v", false, "Over-voltage protection in volts (not above the device's current OVP).", 0, 655.35),
                  num("ocp_a", false, "Over-current protection in amps (not above the device's current OCP).", 0, 655.35)}});
    t.push_back({ToolId::Start, "psu_start", "Start a run atomically",
                 "From OFF: optionally tighten OVP/OCP, set I-SET and V-SET, arm device-side cutoffs and switch ON under a lease, as ONE verified "
                 "operation. Everything is validated first (nothing is written on refusal). If any step fails the output is switched OFF (verified), "
                 "the previous set-points are restored when that is safe, the cutoffs are disarmed and the result states the final state "
                 "(protection stays tightened). volts above 0.95 x Vin - 1 V (vin_limited) or volts x amps above the power cap (over_power) are "
                 "refused. Cutoffs run on the device and keep working if WiFi, the tunnel or the gateway drop.",
                 false, true, false,
                 {num("volts", true, "V-SET in volts.", 0, maxV), num("amps", true, "I-SET in amps.", 0, maxI),
                  integerDef("lease_s", false, "Lease in seconds; the output is switched off automatically when it expires.", minLease, maxLease, defLease),
                  num("ovp_v", false, "Tighten the OVP to this value first (never raises).", 0, 655.35),
                  num("ocp_a", false, "Tighten the OCP to this value first (never raises).", 0, 655.35),
                  object("cutoffs", "Device-side stop conditions.", cutoffProps)}});
    t.push_back({ToolId::Ramp, "psu_ramp", "Ramp the voltage",
                 "While the output is ON under a lease, step V-SET linearly from its current value to to_volts over duration_s (steps of at least "
                 "0.01 V and 200 ms, each verified by readback). duration_s must not exceed the remaining lease (extend it with psu_keepalive). "
                 "to_volts above 0.95 x Vin - 1 V (vin_limited) or to_volts x I-SET above the power cap (over_power) is refused up front; every step is "
                 "re-checked and a Vin that drops mid-ramp aborts it (reason vin_limited) at the last good V-SET. Armed cutoffs still apply. A failed verify, a fault, a link loss or any switch-off aborts the ramp.",
                 false, true, false,
                 {num("to_volts", true, "Target voltage in volts.", 0, maxV), integer("duration_s", true, "Ramp duration in seconds.", 1, 3600)}});
    t.push_back({ToolId::Charge, "psu_charge", "Unattended CC-CV charge",
                 "Device-side CC-CV charge job for a lithium pack: sets V-SET=cv_volts / I-SET=cc_amps, arms max_voltage (cv+0.3 V) and max_time, "
                 "switches ON and lets the supply do CC then CV. Completes (taper_complete, verified OFF) when in CV the current stays <= cutoff_amps "
                 "for taper_hold_s after at least 30 s on; a disconnected battery ends it the same way. Refreshes its own lease, so no keepalive is "
                 "needed; the lease still ends the output if the job logic stops. A running charge does NOT stop when WiFi/the gateway drops; losing "
                 "the supply link, a fault, a cutoff or psu_job_cancel does. With set_protection (default) OVP/OCP are first tightened to "
                 "cv_volts+0.5 V / cc_amps+0.5 A; otherwise they must already be within +1 V / +1 A.",
                 false, true, false,
                 {num("cv_volts", true, "Constant-voltage level in volts.", 0, maxV), num("cc_amps", true, "Constant-current level in amps.", 0, maxI),
                  num("cutoff_amps", true, "Taper end current in amps (the supply reads 0 below 0.05 A).", 0.05, maxI),
                  integer("max_time_s", true, "Hard time limit for the whole charge in seconds.", 60, chargeMaxT),
                  integerDef("taper_hold_s", false, "How long the current must stay <= cutoff_amps in CV.", 10, 300, 30),
                  num("max_charge_ah", false, "Optional charge limit in Ah.", 0.000001, 1.0e5),
                  boolDef("set_protection", "Tighten OVP/OCP to cv_volts+0.5 V / cc_amps+0.5 A first.", true)}});
    t.push_back({ToolId::JobCancel, "psu_job_cancel", "Cancel the running job",
                 "Cancel the running job: a ramp stops at the current verified V-SET and the output stays on under its lease; a charge switches "
                 "the output OFF (verified, reason job_cancelled). Returns cancelled:false when no job is running.",
                 false, false, true, {}});
    t.push_back({ToolId::On, "psu_output_on", "Switch output ON (with lease)",
                 "Switch the output ON after checking link, fault, set-point caps and protection limits. The output is "
                 "switched OFF automatically when the lease expires; extend it with psu_keepalive.",
                 false, true, false,
                 {integerDef("lease_s", false, "Lease in seconds before the output is switched off automatically.", minLease, maxLease, defLease)}});
    t.push_back({ToolId::Off, "psu_output_off", "Switch output OFF",
                 "Switch the output OFF and verify. Always allowed, even with a latched fault; retries up to 3 times. Ends any running job.",
                 false, false, true, {}});
    t.push_back({ToolId::Keepalive, "psu_keepalive", "Extend the output lease",
                 "Extend the dead-man lease of an output that was switched on with psu_output_on / psu_start. Errors if the output is off.",
                 false, false, false,
                 {integerDef("lease_s", false, "New lease in seconds, counted from now.", minLease, maxLease, defLease)}});
    t.push_back({ToolId::Clear, "psu_clear_fault", "Clear a latched fault",
                 "Clear a latched fault with exactly one write. Because that write can switch the output ON, it first applies the "
                 "same preconditions as psu_output_on (link, set-point caps, OVP/OCP at or above the set-points) and refuses, "
                 "leaving the fault latched, if one fails. The output stays OFF; use psu_output_on afterwards. "
                 "Does nothing if no fault is latched.",
                 false, false, true, {}});
    return t;
}

// ---------------------------------------------------------------- tool execution
void failure(JsonDocument& s, PsuController& ctl, const OpResult& r) {
    s["error"] = r.message;
    s["code"] = errName(r.err);
    statusToJson(s["state"].to<JsonObject>(), ctl.status());
    if (r.rolled_back) rollbackToJson(s["rollback"].to<JsonObject>(), r);
}

// Output of psu_start / psu_charge: the status plus the armed cutoffs.
void startedToJson(JsonDocument& s, PsuController& ctl) {
    ctl.refresh();
    PsuStatus st = ctl.status();
    statusToJson(s.to<JsonObject>(), st);
    cutoffsToJson(s["armed"].to<JsonObject>(), st.cutoffs);
}

std::optional<double> optNum(JsonObjectConst a, const char* k) {
    if (a[k].isNull()) return std::nullopt;
    return a[k].as<double>();
}
std::optional<int64_t> optInt(JsonObjectConst a, const char* k) {
    if (a[k].isNull()) return std::nullopt;
    return a[k].as<int64_t>();
}

void runTool(ToolCall& call, PsuController& ctl, IPlatformInfo* platform, IOtaApi* ota, const std::string& instance, ToolId toolId) {
    JsonDocument& s = call.doc();
    JsonObjectConst args = call.args;
    const PsuLimits& L = ctl.limits();
    auto invalid = [&](const std::string& msg) {
        OpResult r;
        r.err = Err::InvalidArgument;
        r.message = msg;
        failure(s, ctl, r);
        return call.reply(true);
    };
    auto done = [&](const OpResult& r) {
        if (!r.ok) { failure(s, ctl, r); return call.reply(true); }
        return call.reply(false);
    };
    auto optLease = [&]() -> std::optional<int64_t> { return optInt(args, "lease_s"); };

    switch (toolId) {
        case ToolId::Status:
            ctl.refresh();     // live values; on a dead link the cached ones are served with link_ok=false
            statusToJson(s.to<JsonObject>(), ctl.status());
            return call.reply(false);

        case ToolId::Limits: {
            ctl.refresh();                                  // live: vin_v / vmax_now_v must not be a stale cache
            PsuStatus st = ctl.status();
            JsonObject o = s.to<JsonObject>();
            o["max_v_set"] = L.max_vset_cv / 100.0;
            o["max_i_set"] = L.max_iset_ca / 100.0;
            o["ceiling_v_set"] = PSU_ABS_MAX_VSET_CV / 100.0;
            o["ceiling_i_set"] = PSU_ABS_MAX_ISET_CA / 100.0;
            o["power_cap_w"] = L.max_power_w;
            if (auto vmax = ctl.vmaxNowRaw()) { o["vin_v"] = st.v_in; o["vmax_now_v"] = *vmax / 100.0; }
            else { o["vin_v"] = nullptr; o["vmax_now_v"] = nullptr; }
            o["max_lease_s"] = L.max_lease_s;
            o["default_lease_s"] = L.default_lease_s;
            o["min_lease_s"] = L.min_lease_s;
            o["protection_raise_enabled"] = L.allow_protection_raise;
            o["prot_margin_v"] = L.prot_margin_v_cv / 100.0;
            o["prot_margin_a"] = L.prot_margin_a_ca / 100.0;
            o["charge_max_time_s"] = L.charge_max_time_s;
            o["ring_samples"] = L.ring_samples;
            o["sample_period_ms"] = L.sample_ms;
            JsonObject c = o["cutoffs"].to<JsonObject>();
            c["max_voltage_v"]["min"] = 0.0; c["max_voltage_v"]["max"] = L.max_vset_cv / 100.0 + 1.0;
            c["min_current_a"]["min"] = 0.05; c["min_current_a"]["max"] = L.max_iset_ca / 100.0;
            c["min_current_after_s"]["min"] = 0; c["min_current_after_s"]["max"] = 86400; c["min_current_after_s"]["default"] = 30;
            c["min_current_hold_s"]["min"] = 5; c["min_current_hold_s"]["max"] = 600; c["min_current_hold_s"]["default"] = 30;
            c["max_time_s"]["min"] = 1; c["max_time_s"]["max"] = L.cutoff_max_time_s;
            c["max_energy_wh"]["min"] = 0.000001; c["max_energy_wh"]["max"] = 1.0e6;
            c["max_charge_ah"]["min"] = 0.000001; c["max_charge_ah"]["max"] = 1.0e5;
            JsonObject ch = o["charge"].to<JsonObject>();
            ch["max_time_s"]["min"] = 60; ch["max_time_s"]["max"] = L.charge_max_time_s;
            ch["taper_hold_s"]["min"] = 10; ch["taper_hold_s"]["max"] = 300; ch["taper_hold_s"]["default"] = 30;
            ch["cutoff_amps"]["min"] = 0.05;
            ch["min_on_s"] = L.charge_min_on_s;
            ch["protection_guard_v"] = 1.0; ch["protection_guard_a"] = 1.0;
            ch["protection_target_v"] = 0.5; ch["protection_target_a"] = 0.5;
            JsonObject rp = o["ramp"].to<JsonObject>();
            rp["duration_s"]["min"] = 1; rp["duration_s"]["max"] = 3600;
            rp["min_step_ms"] = 200; rp["min_step_v"] = 0.01;
            if (st.protection_known) { o["device_ovp_v"] = st.ovp_v; o["device_ocp_a"] = st.ocp_a; }
            else { o["device_ovp_v"] = nullptr; o["device_ocp_a"] = nullptr; }
            return call.reply(false);
        }

        case ToolId::Info: {
            PlatformInfo p = platform ? platform->get() : PlatformInfo();
            const ModbusMaster& mb = ctl.modbus();
            PsuStatus st = ctl.status();
            JsonObject o = s.to<JsonObject>();
            o["device_name"] = p.device_name.empty() ? instance : p.device_name;
            o["fw_version"] = PSU_FW_VERSION;
            o["build"] = p.build;
            o["reset_reason"] = p.reset_reason;
            // The full crash record of the previous boot (esp-device-core crashReportJson, <= 352 B), null when it did not crash. Parsed rather
            // than inserted raw, so a malformed record can never break the reply: it is reported as null.
            if (!p.last_crash.empty() && p.last_crash != "null") {
                JsonDocument crash;
                if (!deserializeJson(crash, p.last_crash) && crash.is<JsonObject>()) o["last_crash"] = crash.as<JsonObjectConst>();
                else o["last_crash"] = nullptr;
            } else {
                o["last_crash"] = nullptr;
            }
            o["uptime_s"] = st.uptime_s;
            o["heap_free"] = p.heap_free;
            o["heap_min_free"] = p.heap_min_free;
            o["heap_largest_block"] = p.heap_largest_block;
            o["heap_min_largest_block"] = p.heap_min_largest_block;
            JsonObject w = o["wifi"].to<JsonObject>();
            w["connected"] = p.wifi_connected;
            w["rssi"] = p.wifi_rssi;
            w["ip"] = p.wifi_ip;
            w["ssid"] = p.wifi_ssid;
            JsonObject t = o["tunnel"].to<JsonObject>();
            t["up"] = p.tunnel_up;
            t["reconnects"] = p.tunnel_reconnects;
            if (p.tunnel_last_close_code) t["last_close_code"] = p.tunnel_last_close_code; else t["last_close_code"] = nullptr;
            JsonObject m = o["modbus"].to<JsonObject>();
            m["requests"] = mb.transactions();
            m["ok"] = mb.okCount();
            m["crc_errors"] = mb.crcErrors();
            m["timeouts"] = mb.timeouts();
            m["exceptions"] = mb.exceptions();
            m["retries"] = mb.retries();
            JsonObject mq = o["mqtt"].to<JsonObject>();
            mq["enabled"] = p.mqtt.enabled;
            mq["tls"] = p.mqtt.tls;
            mq["connected"] = p.mqtt.connected;
            mq["reconnects"] = p.mqtt.reconnects;
            mq["sheds"] = p.mqtt.sheds;
            if (p.mqtt.last_error.empty()) mq["last_error"] = nullptr; else mq["last_error"] = p.mqtt.last_error;
            mq["published"] = p.mqtt.published;
            mq["dropped"] = p.mqtt.dropped;
            if (ota) {
                const OtaOverview ov = ota->overview();
                JsonObject oo = o["ota"].to<JsonObject>();
                oo["version"] = ov.version;
                oo["slot"] = ov.slot;
                oo["state"] = ov.state;
                oo["last_result"] = ov.last_result;
                if (ov.available[0]) oo["available"] = ov.available; else oo["available"] = nullptr;
            } else {
                o["ota"] = nullptr;
            }
            JsonObject c = o["config"].to<JsonObject>();
            c["gateway_host"] = p.gateway_host;
            c["mqtt_enabled"] = p.mqtt_enabled;
            c["protection_raise_enabled"] = L.allow_protection_raise;
            JsonObject caps = c["caps"].to<JsonObject>();
            caps["max_v_set"] = L.max_vset_cv / 100.0;
            caps["max_i_set"] = L.max_iset_ca / 100.0;
            caps["max_power_w"] = L.max_power_w;
            caps["max_lease_s"] = L.max_lease_s;
            caps["default_lease_s"] = L.default_lease_s;
            caps["min_lease_s"] = L.min_lease_s;
            caps["prot_margin_v"] = L.prot_margin_v_cv / 100.0;
            caps["prot_margin_a"] = L.prot_margin_a_ca / 100.0;
            return call.reply(false);
        }

        case ToolId::Samples: {
            int64_t count = args["count"].isNull() ? 50 : args["count"].as<int64_t>();
            int64_t step = args["step"].isNull() ? 1 : args["step"].as<int64_t>();
            bool hasSince = !args["since"].isNull();
            int64_t since = hasSince ? args["since"].as<int64_t>() : 0;
            if (count < 1 || count > 200) return invalid("count must be between 1 and 200");
            if (step < 1) return invalid("step must be >= 1");
            if (hasSince && (since < 0 || since > 4294967295LL)) return invalid("since must be between 0 and 4294967295");
            const SampleRing& ring = ctl.ring();
            SampleQuery q = ring.query((size_t)count, (size_t)step, hasSince, (uint32_t)since);
            const uint32_t now32 = (uint32_t)ctl.nowMs();
            // Streamed: the header fields and then one row at a time; never a document with all rows.
            const std::string bootId = ctl.bootId();
            const uint64_t periodMs = (uint64_t)L.sample_ms * (uint64_t)(hasSince ? 1 : step);
            Gen gen = [&](ByteOut& out) {
                {
                    JsonDocument h;
                    JsonObject o = h.to<JsonObject>();
                    o["boot_id"] = bootId;
                    o["period_ms"] = periodMs;
                    o["latest_seq"] = q.latest_seq;
                    o["oldest_seq"] = q.oldest_seq;
                    o["dropped"] = q.dropped;
                    std::string head;                       // '{"boot_id":..,"dropped":N' without the closing brace
                    serializeJson(h, head);
                    head.pop_back();
                    out.raw(head);
                }
                out.raw(",\"samples\":[");
                bool first = true;
                for (uint32_t seq : q.seqs) {               // oldest first
                    const Sample& sm = ring.bySeq(seq);
                    JsonDocument rowDoc;
                    JsonArray row = rowDoc.to<JsonArray>();
                    row.add(sm.seq);
                    row.add((uint32_t)(now32 - sm.t_ms));
                    row.add(sm.v_out / 100.0);
                    row.add(sm.i_out / 100.0);
                    row.add(sm.p_out / 10.0);
                    row.add(sm.flags);
                    if (!first) out.raw(",");
                    first = false;
                    serializeJson(rowDoc, out);
                }
                out.raw("]}");
            };
            return call.replyStream(gen, false);
        }

        case ToolId::SetV: {
            OpResult r = ctl.setVoltage(args["volts"].as<double>());
            if (r.ok) { s["v_set"] = r.value_raw / 100.0; s["verified"] = true; }
            return done(r);
        }
        case ToolId::SetI: {
            OpResult r = ctl.setCurrent(args["amps"].as<double>());
            if (r.ok) { s["i_set"] = r.value_raw / 100.0; s["verified"] = true; }
            return done(r);
        }
        case ToolId::SetProt: {
            OpResult r = ctl.setProtection(optNum(args, "ovp_v"), optNum(args, "ocp_a"));
            if (r.ok) {
                s["ovp_v"] = r.ovp_raw / 100.0;
                s["ocp_a"] = r.ocp_raw / 100.0;
                s["changed"]["ovp"] = r.ovp_changed;
                s["changed"]["ocp"] = r.ocp_changed;
            }
            return done(r);
        }
        case ToolId::Start: {
            StartRequest rq;
            rq.volts = args["volts"].as<double>();
            rq.amps = args["amps"].as<double>();
            rq.lease_s = optLease();
            rq.ovp_v = optNum(args, "ovp_v");
            rq.ocp_a = optNum(args, "ocp_a");
            if (!args["cutoffs"].isNull()) {
                JsonObjectConst c = args["cutoffs"].as<JsonObjectConst>();
                rq.cutoffs.max_voltage_v = optNum(c, "max_voltage_v");
                rq.cutoffs.min_current_a = optNum(c, "min_current_a");
                rq.cutoffs.min_current_after_s = optInt(c, "min_current_after_s");
                rq.cutoffs.min_current_hold_s = optInt(c, "min_current_hold_s");
                rq.cutoffs.max_time_s = optInt(c, "max_time_s");
                rq.cutoffs.max_energy_wh = optNum(c, "max_energy_wh");
                rq.cutoffs.max_charge_ah = optNum(c, "max_charge_ah");
            }
            OpResult r = ctl.start(rq);
            if (r.ok) startedToJson(s, ctl);
            return done(r);
        }
        case ToolId::Charge: {
            ChargeRequest rq;
            rq.cv_volts = args["cv_volts"].as<double>();
            rq.cc_amps = args["cc_amps"].as<double>();
            rq.cutoff_amps = args["cutoff_amps"].as<double>();
            rq.max_time_s = args["max_time_s"].as<int64_t>();
            rq.taper_hold_s = optInt(args, "taper_hold_s");
            rq.max_charge_ah = optNum(args, "max_charge_ah");
            if (!args["set_protection"].isNull()) rq.set_protection = args["set_protection"].as<bool>();
            OpResult r = ctl.charge(rq);
            if (r.ok) startedToJson(s, ctl);
            return done(r);
        }
        case ToolId::Ramp: {
            OpResult r = ctl.ramp(args["to_volts"].as<double>(), args["duration_s"].as<int64_t>());
            if (r.ok) {
                s["started"] = true;
                jobToJson(s["job"].to<JsonObject>(), ctl.status().job);
            }
            return done(r);
        }
        case ToolId::JobCancel: {
            OpResult r = ctl.jobCancel();
            if (r.ok) {
                s["cancelled"] = r.cancelled;
                if (r.cancelled) s["job_type"] = r.job_type == JobType::Ramp ? "ramp" : "charge";
                s["output_on"] = ctl.status().output_on;
                jobToJson(s["job"].to<JsonObject>(), ctl.status().job);
                return call.reply(false);
            }
            failure(s, ctl, r);
            s["cancelled"] = r.cancelled;
            return call.reply(true);
        }
        case ToolId::On: {
            OpResult r = ctl.outputOn(optLease());
            if (r.ok) ctl.refresh();
            if (r.ok) statusToJson(s.to<JsonObject>(), ctl.status());
            return done(r);
        }
        case ToolId::Off: {
            OpResult r = ctl.outputOff();
            if (r.ok) ctl.refresh();
            if (r.ok) statusToJson(s.to<JsonObject>(), ctl.status());
            return done(r);
        }
        case ToolId::Keepalive: {
            OpResult r = ctl.keepalive(optLease());
            if (r.ok) s["lease_remaining_s"] = r.lease_remaining_s;
            return done(r);
        }
        case ToolId::Clear: {
            OpResult r = ctl.clearFault();
            if (r.ok) {
                s["cleared"] = r.cleared;
                s["fault_before"] = r.fault_before;
                s["fault_after"] = r.fault_after;
                s["output_on"] = r.output_on;
                if (!r.message.empty()) s["note"] = r.message;
                return call.reply(false);
            }
            failure(s, ctl, r);
            s["cleared"] = r.cleared;
            s["fault_before"] = r.fault_before;
            s["fault_after"] = r.fault_after;
            s["output_on"] = r.output_on;
            return call.reply(true);
        }
    }
}


// ---------------------------------------------------------------- registration
// What the PSU's OTA tools say about THIS device (the library's defaults are generic).
const char* const kOtaStatusDesc =
                 "Read the signed over-the-air update state: running version and slot, state (idle, checking, available, downloading, verifying, "
                 "rebooting, pending_verify, ok, failed), progress while downloading, the last result (ok / rolled_back / refused / failed with a reason code), "
                 "the available version found by the last check, the release channel and the auto-check settings, and `rejected` (only when not empty): "
                 "the versions that failed their self-test or rolled back on this unit, which are not installed again. Never contacts the network.";
const char* const kOtaCheckDesc =
                 "Fetch the release manifest for this device's channel from the firmware server, verify its signature and the policy checks "
                 "(product, chip, board, channel, newer, anti-downgrade, https, allowed host) and report whether an update is available. "
                 "Installs nothing and does not touch the supply. Blocks for up to about 30 s; MQTT is closed during the call. "
                 "Code `rejected`: the offered version already failed (rolled back) on this unit, so it is not offered again; wait for a newer release, "
                 "or retry it on purpose with ota_update force: true.";
const char* const kOtaUpdateDesc =
                 "Install the update that ota_check found. `version` must equal that verified available version exactly (no 'latest'). "
                 "Refused while the supply output is ON, a job runs or a lease is active (switch it off first). Returns immediately with started; the "
                 "device then closes MQTT, re-verifies the manifest, downloads and verifies the image in its main loop, and reboots by itself. "
                 "Follow progress with ota_status; the tunnel drops during the reboot. If the new image cannot bring WiFi, the tunnel and the supply "
                 "link up within 180 s it rolls back to the previous image automatically, and that version is then refused (`rejected`). "
                 "`force: true` retries such a version on purpose; it skips only that refusal (the output must still be off, no job, no lease).";
const char* const kInstructions =
    "ZK10022B bench power supply. Safety is enforced on the device: voltage/current caps are rejected (not clamped), "
    "psu_output_on needs a lease and switches off automatically unless extended with psu_keepalive. "
    "Tool failures come back as isError results with the device state.";

} // namespace

// The tool's schema depends on the live limits: rebuilt on demand (like before), never held between requests.
static std::vector<Prop> psuProps(void* ctx) {
    PsuToolBinding* b = (PsuToolBinding*)ctx;
    for (Tool& t : buildTools(b->srv->controller().limits())) if ((int)t.id == b->id) return std::move(t.props);
    return {};
}

static void psuRun(void* ctx, ToolCall& call) {
    PsuToolBinding* b = (PsuToolBinding*)ctx;
    runTool(call, b->srv->controller(), b->srv->platform(), b->srv->otaApi(), b->srv->instanceName(), (ToolId)b->id);
}

PsuMcpServer::PsuMcpServer(PsuController& ctl)
    : ctl_(ctl), otaTools_(PSU_FW_VERSION, OtaToolText{kOtaStatusDesc, kOtaCheckDesc, kOtaUpdateDesc}) {
    setServerInfo(PSU_MCP_NAME, PSU_FW_VERSION, kInstructions);
    const std::vector<Tool> tools = buildTools(ctl.limits());
    bindings_ = new PsuToolBinding[tools.size()];
    nBindings_ = tools.size();
    for (size_t i = 0; i < tools.size(); i++) {
        const Tool& t = tools[i];
        bindings_[i] = PsuToolBinding{this, (int)t.id};
        // psu_output_off is never refused by the low-memory guard: switching OFF is always allowed.
        addTool({t.name, t.title, t.desc, t.readOnly, t.destructive, t.idempotent, false, &psuProps, &psuRun, &bindings_[i], t.id == ToolId::Off});
    }
    otaTools_.registerWith(*this);               // ota_status, ota_check, ota_update after the PSU tools
}

PsuMcpServer::~PsuMcpServer() { delete[] bindings_; }
