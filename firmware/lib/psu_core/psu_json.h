// JSON shapes shared by MCP tool results and MQTT telemetry. No Arduino headers.
#pragma once
#include <ArduinoJson.h>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include "edc/ota_api.h"
#include "psu_controller.h"

// Armed cutoffs as {max_voltage_v, min_current_a, min_current_after_s, min_current_hold_s, max_time_s, max_energy_wh, max_charge_ah},
// every key present, null where not armed.
void cutoffsToJson(JsonObject out, const ArmedCutoffs& c);
// Job as {type:null} or {type, state, elapsed_s, reason?, ...type specific}.
void jobToJson(JsonObject out, const JobStatus& j);
// psu_start / psu_charge failure report.
void rollbackToJson(JsonObject out, const OpResult& r);
// Fills the psu_status object (spec section 7). Numbers are in V / A / W / C.
void statusToJson(JsonObject out, const PsuStatus& s);
// MQTT telemetry contract (esp32-design.md section 10), fixed-buffer, no per-publish heap string:
//   {"t":<epoch_ms>,"seq":N,"boot":"<boot_id>","v":V,"i":A,"p":W,"on":0|1,"cc":0|1,"fault":N}
// "t" is omitted when `tMs` is empty (time not synced). Returns the length (NUL terminated), or 0 if it does not fit.
// Allocation-free (hand formatted), byte-identical to what the ArduinoJson serialization produced.
size_t telemetryPayload(const Sample& s, const std::string& bootId, std::optional<uint64_t> tMs, char* out, size_t cap);
// The retained status document into a fixed buffer; 0 if it does not fit (never truncated). `alloc`: optional ArduinoJson allocator
// (tests pass a tracking one to measure the scratch document; default = malloc).
// `ota` (optional) adds {"ota":{"state":..,"last_result":..,"available":..}}: the retained MQTT status carries the OTA state.
size_t statusPayload(const PsuStatus& s, char* out, size_t cap, ArduinoJson::Allocator* alloc = nullptr, const OtaOverview* ota = nullptr);
// Compact full status document (retained MQTT status topic).
std::string statusJson(const PsuStatus& s);
