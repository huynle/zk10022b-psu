// Safety limits. Defaults come from config.h (compile time); the remote side cannot change them.
// Tests construct explicit copies to exercise the alternative build configurations.
#pragma once
#include <cstdint>
#include <algorithm>
#include "config.h"

// Highest V-SET the converter can deliver from the given input voltage (both 0.01 V units): 0.95 * Vin - 1.00 V,
// floor division (a tolerance in the safe direction: 19.56 V in -> 17.58 V), never negative.
inline uint16_t vmaxFromVinRaw(uint16_t vinRaw) {
    const uint32_t scaled = (uint32_t)vinRaw * PSU_VIN_FACTOR_PCT / 100;
    return scaled > PSU_VIN_OFFSET_CV ? (uint16_t)(scaled - PSU_VIN_OFFSET_CV) : 0;
}

struct PsuLimits {
    uint16_t max_vset_cv = PSU_MAX_VSET_CV;     // 0.01 V units
    uint16_t max_iset_ca = PSU_MAX_ISET_CA;     // 0.01 A units
    uint16_t max_ovp_cv = PSU_MAX_OVP_CV;
    uint16_t max_ocp_ca = PSU_MAX_OCP_CA;
    uint16_t max_power_w = PSU_MAX_POWER_W;     // cap on V-SET * I-SET, watts
    bool allow_protection_raise = PSU_ALLOW_PROTECTION_RAISE != 0;   // tools v2: raising limits (dev only); tightening is always possible
    uint16_t prot_margin_v_cv = PSU_PROT_MARGIN_V;   // set-point must sit this far below OVP (0.01 V)
    uint16_t prot_margin_a_ca = PSU_PROT_MARGIN_A;   // ... and below OCP (0.01 A)
    uint32_t charge_max_time_s = PSU_CHARGE_MAX_TIME_S;
    uint32_t cutoff_max_time_s = PSU_CUTOFF_MAX_TIME_S;
    uint32_t charge_min_on_s = PSU_CHARGE_MIN_ON_S;
    uint32_t default_lease_s = PSU_DEFAULT_LEASE_S;
    uint32_t max_lease_s = PSU_MAX_LEASE_S;
    uint32_t min_lease_s = PSU_MIN_LEASE_S;
    uint32_t boot_lease_s = PSU_BOOT_LEASE_S;
    uint32_t poll_ms = PSU_POLL_MS;
    uint32_t slow_poll_ms = PSU_SLOW_POLL_MS;
    uint32_t sample_ms = PSU_SAMPLE_MS;
    uint32_t ring_samples = PSU_RING_SAMPLES;
    uint8_t slave_id = PSU_SLAVE_ID;
    uint32_t modbus_timeout_ms = PSU_MODBUS_TIMEOUT_MS;
    uint32_t retry_gap_ms = PSU_RETRY_GAP_MS;
};

// Defense in depth: whatever produced a PsuLimits (config store, tests, a hostile flash image),
// nothing above the compile-time ceilings survives. The controller applies this itself.
inline PsuLimits clampLimits(PsuLimits l) {
    l.max_vset_cv = std::min<uint16_t>(l.max_vset_cv, PSU_ABS_MAX_VSET_CV);
    l.max_iset_ca = std::min<uint16_t>(l.max_iset_ca, PSU_ABS_MAX_ISET_CA);
    l.max_power_w = std::max<uint16_t>(1, std::min<uint16_t>(l.max_power_w, PSU_ABS_MAX_POWER_W));
    l.max_lease_s = std::min<uint32_t>(l.max_lease_s, PSU_ABS_MAX_LEASE_S);
    l.min_lease_s = std::min(l.min_lease_s, l.max_lease_s);
    l.default_lease_s = std::max(l.min_lease_s, std::min(l.default_lease_s, l.max_lease_s));
    l.boot_lease_s = std::max(l.min_lease_s, std::min(l.boot_lease_s, l.max_lease_s));
    return l;
}
