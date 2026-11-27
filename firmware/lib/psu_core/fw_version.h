#pragma once
// The bench image's version (docs/ota.md "Bench build"). A bench unit installs dev-channel releases, which are versioned
// X.Y.Z-dev.N and must be newer than what the unit runs (anti-downgrade). A bench image that reported a release version
// such as "0.4.3" would refuse every later 0.4.3-dev.N, so the bench build takes its version from the build
// (FW_VERSION=X.Y.Z-dev.N, platformio.ini env:esp32c3-bench) and does not compile with anything else.
// The production flavour keeps its reviewed version in include/config.h.

// X.Y.Z-dev.N: numeric identifiers without leading zeros (semver), nothing after N.
constexpr bool psuFwDigits(const char* s, int& i) {
    if (s[i] < '0' || s[i] > '9') return false;
    if (s[i] == '0' && s[i + 1] >= '0' && s[i + 1] <= '9') return false;   // leading zero
    while (s[i] >= '0' && s[i] <= '9') i++;
    return true;
}
constexpr bool psuIsDevVersion(const char* s) {
    int i = 0;
    if (!psuFwDigits(s, i) || s[i++] != '.') return false;
    if (!psuFwDigits(s, i) || s[i++] != '.') return false;
    if (!psuFwDigits(s, i)) return false;
    const char* tag = "-dev.";
    for (int k = 0; tag[k]; k++)
        if (s[i++] != tag[k]) return false;
    if (!psuFwDigits(s, i)) return false;
    return s[i] == '\0';
}

#if defined(PSU_BENCH_BUILD) && PSU_BENCH_BUILD
static_assert(psuIsDevVersion(PSU_FW_VERSION),
              "bench build: set FW_VERSION=X.Y.Z-dev.N (e.g. FW_VERSION=0.4.3-dev.1 pio run -e esp32c3-bench); "
              "a bench image never carries a release version");
#endif
