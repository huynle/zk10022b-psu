// The PSU's runtime configuration: esp-device-core's CoreConfig (WiFi, gateway tunnel, MQTT, OTA, setup PIN) plus the PSU's own
// safety limits. The PSU settings are registered with the core's config registry the first time any DeviceConfig exists, so the console,
// the setup portal, validation, masking and the NVS mapping all see them. No Arduino headers.
#pragma once
#include <cstdint>
#include <string>
#include "edc/device_config.h"
#include "psu_limits.h"

struct DeviceConfig : CoreConfig {
    DeviceConfig();                           // registers the PSU product with the registry (once)
    uint16_t max_vset_cv = PSU_MAX_VSET_CV;   // 0.01 V   default = the ceiling (12500 = 125 V)
    uint16_t max_iset_ca = PSU_MAX_ISET_CA;   // 0.01 A   default = the ceiling (2200 = 22 A)
    uint16_t max_power_w = PSU_MAX_POWER_W;   // cap on V-SET * I-SET, 1..PSU_ABS_MAX_POWER_W
    uint32_t max_lease_s = 3600;
    uint32_t default_lease_s = 60;

    std::unique_ptr<CoreConfig> clone() const override { return std::unique_ptr<CoreConfig>(new DeviceConfig(*this)); }
    void assignFrom(const CoreConfig& o) override { *this = static_cast<const DeviceConfig&>(o); }
    bool equals(const CoreConfig& o) const override;
    bool operator==(const DeviceConfig& o) const { return equals(o); }
    bool operator!=(const DeviceConfig& o) const { return !equals(o); }
};
using MemConfigStore = MemConfigStoreT<DeviceConfig>;

// Registers the PSU's settings, console command, setup-portal fields and names with the core registry. Idempotent.
void registerPsuProduct();

// First-boot config: default name psu-<mac4>, defaults for everything else, the given PIN.
DeviceConfig makeDefaultConfig(const std::string& mac4, const std::string& setupPin);

// Limits for the controller, clamped to the compile-time ceilings.
PsuLimits limitsFromConfig(const DeviceConfig& c);
