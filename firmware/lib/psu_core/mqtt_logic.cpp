#include "mqtt_logic.h"
#include "psu_json.h"

size_t RingTelemetrySource::format(uint32_t seq, std::optional<uint64_t> epochMs, const std::string& bootId, char* out, size_t cap) const {
    return telemetryPayload(ring_.bySeq(seq), bootId, epochMs, out, cap);
}
