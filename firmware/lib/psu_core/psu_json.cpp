#include "psu_json.h"
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {
double roundTo(double x, double step) { return std::round(x / step) * step; }
const char* jobStateName(JobState s) { return s == JobState::Running ? "running" : s == JobState::Done ? "done" : "aborted"; }
} // namespace

void cutoffsToJson(JsonObject o, const ArmedCutoffs& c) {
    if (c.max_voltage) o["max_voltage_v"] = c.max_voltage_cv / 100.0; else o["max_voltage_v"] = nullptr;
    if (c.min_current) {
        o["min_current_a"] = c.min_current_ca / 100.0;
        o["min_current_after_s"] = c.min_current_after_s;
        o["min_current_hold_s"] = c.min_current_hold_s;
    } else {
        o["min_current_a"] = nullptr;
        o["min_current_after_s"] = nullptr;
        o["min_current_hold_s"] = nullptr;
    }
    if (c.max_time) o["max_time_s"] = c.max_time_s; else o["max_time_s"] = nullptr;
    if (c.max_energy) o["max_energy_wh"] = c.max_energy_wh; else o["max_energy_wh"] = nullptr;
    if (c.max_charge) o["max_charge_ah"] = c.max_charge_ah; else o["max_charge_ah"] = nullptr;
}

void jobToJson(JsonObject o, const JobStatus& j) {
    if (j.type == JobType::None) { o["type"] = nullptr; return; }
    o["type"] = j.type == JobType::Ramp ? "ramp" : "charge";
    o["state"] = jobStateName(j.state);
    o["elapsed_s"] = j.elapsed_s;
    if (j.state != JobState::Running) o["reason"] = j.reason;
    if (j.type == JobType::Ramp) {
        o["from_v"] = j.ramp_from_v;
        o["to_v"] = j.ramp_to_v;
        o["v_set"] = j.ramp_v_set;
        o["duration_s"] = j.ramp_duration_s;
        o["steps_done"] = j.ramp_steps_done;
        o["steps_total"] = j.ramp_steps_total;
    } else {
        o["phase"] = j.phase;
        o["charge_ah"] = roundTo(j.charge_ah, 1e-5);
        o["energy_wh"] = roundTo(j.energy_wh, 1e-5);
        o["cutoff_amps"] = j.cutoff_a;
        o["cv_volts"] = j.cv_v;
        o["cc_amps"] = j.cc_a;
        o["max_time_s"] = j.max_time_s;
    }
}

void rollbackToJson(JsonObject o, const OpResult& r) {
    o["output_off"] = r.rb_output_off;
    o["v_set_restored"] = r.rb_vset_restored;
    o["i_set_restored"] = r.rb_iset_restored;
    o["protection_tightened"] = r.rb_protection_tightened;
    o["cutoffs_armed"] = false;
}

void statusToJson(JsonObject o, const PsuStatus& s) {
    o["v_set"] = s.v_set;
    o["i_set"] = s.i_set;
    o["v_out"] = s.v_out;
    o["i_out"] = s.i_out;
    o["p_out"] = s.p_out;
    o["output_on"] = s.output_on;
    o["mode"] = s.mode;
    o["fault"] = s.fault;
    o["fault_name"] = s.fault_name;
    o["on_time_s"] = s.on_time_s;
    o["v_in"] = s.v_in;
    o["temp_c"] = s.temp_c;
    o["charge_mah"] = s.charge_mah;
    o["energy_mwh"] = s.energy_mwh;
    if (s.protection_known) {
        o["ovp_v"] = s.ovp_v;
        o["ocp_a"] = s.ocp_a;
    } else {
        o["ovp_v"] = nullptr;
        o["ocp_a"] = nullptr;
    }
    o["lease_remaining_s"] = s.lease_remaining_s;
    o["link_ok"] = s.link_ok;
    if (s.link_age_ms >= 0) o["link_age_ms"] = (int64_t)s.link_age_ms;
    else o["link_age_ms"] = nullptr;
    o["uptime_s"] = s.uptime_s;
    o["wifi_rssi"] = s.wifi_rssi;
    o["fw_version"] = s.fw_version;
    o["energy_wh"] = roundTo(s.energy_wh, 1e-5);
    o["charge_ah"] = roundTo(s.charge_ah, 1e-5);
    if (s.stop_reason) o["stop_reason"] = s.stop_reason; else o["stop_reason"] = nullptr;
    o["stop_uptime_s"] = s.stop_uptime_s;
    cutoffsToJson(o["cutoffs"].to<JsonObject>(), s.cutoffs);
    jobToJson(o["job"].to<JsonObject>(), s.job);
}

std::string statusJson(const PsuStatus& s) {
    JsonDocument d;
    statusToJson(d.to<JsonObject>(), s);
    std::string out;
    serializeJson(d, out);
    return out;
}

namespace {
// Serializes into a caller buffer; 0 if it would not fit (with the NUL). Never truncates.
size_t serializeFixed(const JsonDocument& d, char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    const size_t need = measureJson(d);
    if (need + 1 > cap) return 0;
    return serializeJson(d, out, cap);
}
} // namespace

namespace {
// raw / div (div = 10 or 100) as a JSON number with the shortest decimal form: 1234/100 -> "12.34", 50/100 -> "0.5", 12500/100 -> "125".
int putScaled(char* p, size_t cap, uint32_t raw, uint32_t div) {
    const uint32_t whole = raw / div, frac = raw % div;
    if (frac == 0) return snprintf(p, cap, "%u", (unsigned)whole);
    if (div == 100) return frac % 10 == 0 ? snprintf(p, cap, "%u.%u", (unsigned)whole, (unsigned)(frac / 10))
                                          : snprintf(p, cap, "%u.%02u", (unsigned)whole, (unsigned)frac);
    return snprintf(p, cap, "%u.%u", (unsigned)whole, (unsigned)frac);
}
} // namespace

// Hand-formatted on purpose: telemetry is published 5 times a second, and an ArduinoJson document costs a pool allocation every time.
// This function never touches the heap. The output is byte-identical to the former ArduinoJson serialization of the same fields.
size_t telemetryPayload(const Sample& s, const std::string& bootId, std::optional<uint64_t> tMs, char* out, size_t cap) {
    if (!out || cap == 0) return 0;
    char boot[24];                                            // the boot id is 8 hex chars; anything else is neutralised, never escaped
    size_t bn = 0;
    for (unsigned char ch : bootId) {
        if (bn + 1 >= sizeof boot) break;
        boot[bn++] = (isalnum(ch) || ch == '-' || ch == '_') ? (char)ch : '?';
    }
    boot[bn] = 0;
    char v[16], i[16], p[16], t[40];
    putScaled(v, sizeof v, s.v_out, 100);
    putScaled(i, sizeof i, s.i_out, 100);
    putScaled(p, sizeof p, s.p_out, 10);
    t[0] = 0;
    if (tMs) snprintf(t, sizeof t, "\"t\":%llu,", (unsigned long long)*tMs);
    const bool on = (s.flags & 1) != 0;
    const int n = snprintf(out, cap, "{%s\"seq\":%u,\"boot\":\"%s\",\"v\":%s,\"i\":%s,\"p\":%s,\"on\":%d,\"cc\":%d,\"fault\":%u}", t,
                           (unsigned)s.seq, boot, v, i, p, on ? 1 : 0, (on && (s.flags & 2)) ? 1 : 0, (unsigned)s.fault);
    if (n < 0 || (size_t)n >= cap) { out[0] = 0; return 0; }    // would have been truncated: reported, never sent
    return (size_t)n;
}

size_t statusPayload(const PsuStatus& s, char* out, size_t cap, ArduinoJson::Allocator* alloc, const OtaOverview* ota) {
    JsonDocument d(alloc ? alloc : ArduinoJson::detail::DefaultAllocator::instance());
    statusToJson(d.to<JsonObject>(), s);
    if (ota) {
        JsonObject o = d["ota"].to<JsonObject>();
        o["state"] = ota->state;
        o["last_result"] = ota->last_result;
        if (ota->available[0]) o["available"] = ota->available; else o["available"] = nullptr;
    }
    return serializeFixed(d, out, cap);
}
