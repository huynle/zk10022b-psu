// The PSU's MQTT telemetry: esp-device-core's MQTT logic (transport plan, heap guard, backoff session) plus the PSU's payload, which is a
// view of the sample ring. The telemetry contract is documented in docs/esp32-design.md section 10. No Arduino headers.
#pragma once
#include <string>
#include "edc/mqtt_logic.h"
#include "sample_ring.h"

// The newest ring sample, formatted by telemetryPayload() (psu_json.h).
class RingTelemetrySource : public ITelemetrySource {
public:
    explicit RingTelemetrySource(const SampleRing& ring) : ring_(ring) {}
    uint32_t latestSeq() const override { return ring_.latestSeq(); }
    uint32_t sampleTimeMs(uint32_t seq) const override { return ring_.bySeq(seq).t_ms; }
    size_t format(uint32_t seq, std::optional<uint64_t> epochMs, const std::string& bootId, char* out, size_t cap) const override;
private:
    const SampleRing& ring_;
};

// Same call shape as before the extraction: publisher.nextTelemetry(ring, ...).
class MqttPublisher : public TelemetryPublisher {
public:
    size_t nextTelemetry(const SampleRing& ring, const std::string& bootId, std::optional<uint64_t> epochNowMs, uint32_t now32Ms, char* out, size_t cap) {
        RingTelemetrySource src(ring);
        return TelemetryPublisher::nextTelemetry(src, bootId, epochNowMs, now32Ms, out, cap);
    }
};
