#include "ota_logic.h"
#include <cstdio>
#include <cstring>
#include "ota_keys.h"

namespace {

void copyStr(char* dst, size_t cap, const char* src) {
    if (!dst || !cap) return;
    if (!src) src = "";
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
}

const char* const kHosts[] = {OTA_HOST};
const OtaProduct kProduct = {OTA_PRODUCT, OTA_HOST, kOtaKeys, kOtaKeyCount, (uint32_t)PSU_OTA_SELFTEST_DEADLINE_S * 1000u};

} // namespace

// ================================================================ identity (the generic builders live in esp-device-core)
std::string otaManifestUrl(const char* chip, const char* channel) { return otaManifestUrl(kProduct, chip, channel); }
const OtaProduct& psuOtaProduct() { return kProduct; }
const char* const* otaAllowedHosts() { return kHosts; }
size_t otaAllowedHostCount() { return sizeof(kHosts) / sizeof(kHosts[0]); }
fota::OtaConfig otaMakeConfig(const char* chip, const char* channel, char* urlBuf, size_t urlCap) {
    return otaBuildConfig(kProduct, kHosts, chip, channel, urlBuf, urlCap);
}

// ================================================================ hooks
bool PsuOtaHooks::canUpdateNow(char* why, size_t cap) {
    const char* r = nullptr;
    if (dev_.outputOn()) r = "output_on";
    else if (dev_.jobRunning()) r = "job_running";
    else if (dev_.leaseActive()) r = "lease_active";
    if (r) copyStr(why, cap, r);
    else copyStr(why, cap, "");
    return r == nullptr;
}

void PsuOtaHooks::onBeforeUpdate() {
    offOk_ = dev_.outputOffVerified();   // OFF first, then free the heap: never leave a live output behind a dead radio
    dev_.mqttHold(true);
}

fota::SelfTest PsuOtaHooks::selfTest() {
    if (force_) { waiting_ = "forced_fail"; return fota::SelfTest::fail; }
    if (!dev_.wifiUp()) { waiting_ = "wifi"; return fota::SelfTest::pending; }
    if (!dev_.tunnelUp()) { waiting_ = "tunnel"; return fota::SelfTest::pending; }
    if (!dev_.supplyLinkOk()) { waiting_ = "supply_link"; return fota::SelfTest::pending; }
    waiting_ = "";
    return fota::SelfTest::pass;
}


// ================================================================ PsuOtaApi
// The library (esp-fleet-ota D23) refuses an offer of a version whose image failed its self-test or rolled back on this unit: ota_check
// answers `rejected`, so no version is available and the service's ota_update would only say no_update_available. Say why instead.
OtaCallResult PsuOtaApi::check(bool force) {
    OtaCallResult c = inner_.check(force);
    if (!c.ok && c.code && !strcmp(c.code, "rejected"))
        snprintf(c.detail, sizeof c.detail, "this version failed here before (rolled back)");
    return c;
}

OtaCallResult PsuOtaApi::update(const char* version, bool force) {
    OtaCallResult u = inner_.update(version, force);
    const fota::RejectedVersions* rej = rejected();
    // esp-device-core 0.5.0 answers `rejected` itself (with a generic detail); 0.3.0 said no_update_available. Either way: name the version.
    const bool refused = u.code && (!strcmp(u.code, "rejected") || (!force && !strcmp(u.code, "no_update_available")));
    if (!u.ok && refused && version && *version && rej && rej->contains(version)) {
        u.code = "rejected";
        snprintf(u.detail, sizeof u.detail, "%.24s failed here before (rolled back)", version);
    }
    return u;
}

// The service's document plus ,"rejected":["<v>",...] (oldest first) before its closing brace, only when the list is not empty. 0 when the
// result does not fit `cap` (never a truncated document). The entries are valid semver ([0-9A-Za-z.+-]): no JSON escaping needed.
size_t PsuOtaApi::statusJson(char* out, size_t cap) const {
    const size_t n = inner_.statusJson(out, cap);
    const fota::RejectedVersions* rej = rejected();
    if (!n || !rej || !rej->count || out[n - 1] != '}' || strstr(out, "\"rejected\":")) return n;
    size_t need = n - 1 + strlen(",\"rejected\":[") + 2 + 1;   // ...  "]}" + NUL
    for (uint8_t i = 0; i < rej->count; i++) need += strlen(rej->version[i]) + 2 + (i ? 1 : 0);
    if (need > cap) { out[0] = 0; return 0; }
    size_t p = n - 1;
    p += (size_t)snprintf(out + p, cap - p, ",\"rejected\":[");
    for (uint8_t i = 0; i < rej->count; i++) p += (size_t)snprintf(out + p, cap - p, "%s\"%s\"", i ? "," : "", rej->version[i]);
    p += (size_t)snprintf(out + p, cap - p, "]}");
    return p;
}
