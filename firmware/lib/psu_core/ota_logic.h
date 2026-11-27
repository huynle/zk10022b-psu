// PSU side of the signed pull OTA (esp-fleet-ota, docs/ota.md): the device policy hooks (output off, no job, no lease, self-test needs the
// supply link) and the PSU's identity (product, host, trusted keys). The scheduler, queue, status and console formatting are the generic
// OtaService of esp-device-core. Pure logic, no Arduino headers; the ESP glue (main.cpp) implements IOtaDevice.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include "config.h"
#include "edc/ota_service.h"
#include "fota_rejected.h"

// ---- identity / settings -------------------------------------------------------------------------------------------------
#define OTA_PRODUCT PSU_PRODUCT   // "zk10022b-psu" (config.h)
#define OTA_HOST "fw.huynle.com"
std::string otaManifestUrl(const char* chip, const char* channel);   // "" for an unknown channel
const char* const* otaAllowedHosts();
size_t otaAllowedHostCount();
// Library config for this device. `urlBuf` holds the manifest URL (must outlive the result). Auto-check stays OFF: the PSU's own
// scheduler (OtaService) runs it so MQTT can be closed first.
fota::OtaConfig otaMakeConfig(const char* chip, const char* channel, char* urlBuf, size_t urlCap);
const OtaProduct& psuOtaProduct();         // product name, host, trusted keys and the self-test deadline, for the runtime

// ---- device ------------------------------------------------------------------------------------------------------------
class IOtaDevice : public IOtaHost {          // IOtaHost: mqttHold(bool), wifiUp()
public:
    virtual bool outputOn() = 0;
    virtual bool jobRunning() = 0;
    virtual bool leaseActive() = 0;
    virtual bool outputOffVerified() = 0;     // switches OFF and reads it back
    virtual bool tunnelUp() = 0;
    virtual bool supplyLinkOk() = 0;
};

class PsuOtaHooks : public fota::IDeviceHooks, public IOtaPolicy {
public:
    PsuOtaHooks(IOtaDevice& dev, bool forceFail) : dev_(dev), force_(forceFail) {}
    bool canUpdateNow(char* why, size_t cap) override;     // IDeviceHooks and IOtaPolicy
    void onBeforeUpdate() override;
    fota::SelfTest selfTest() override;
    bool forceFail() const { return force_; }
    bool lastOffConfirmed() const { return offOk_; }
    const char* selfTestWaitingFor() const override { return waiting_; }
private:
    IOtaDevice& dev_;
    bool force_;
    bool offOk_ = true;
    const char* waiting_ = "";
};

// ---- what the PSU's OTA tools see -------------------------------------------------------------------------------------------
// The runtime's OtaService, plus the PSU's wording around esp-fleet-ota's rejected-version memory (D23): the list in ota_status ("rejected",
// only when not empty; esp-device-core 0.5.0 adds it itself, then this adds nothing) and a `rejected` refusal for ota_update of a version
// that failed on this unit before. `force` (esp-device-core D18) is passed through unchanged to the service: it skips only the library's
// `rejected` refusal; the PSU policy (output on, job, lease) and every library check still apply.
class PsuOtaApi : public IOtaApi {
public:
    using RejectedFn = std::function<const fota::RejectedVersions*()>;   // null / empty: nothing remembered
    PsuOtaApi(IOtaApi& inner, RejectedFn rejected) : inner_(inner), rejected_(std::move(rejected)) {}
    OtaCallResult check(bool force = false) override;
    OtaCallResult update(const char* version, bool force = false) override;
    size_t statusJson(char* out, size_t cap) const override;
    OtaOverview overview() const override { return inner_.overview(); }
private:
    const fota::RejectedVersions* rejected() const { return rejected_ ? rejected_() : nullptr; }
    IOtaApi& inner_;
    RejectedFn rejected_;
};

// OtaService, FleetOtaEngine, otaConsoleCommand and otaStatusSuffix come from esp-device-core (edc/ota_service.h).
