// Small formatting helpers shared by the controller translation units. No Arduino headers.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

inline std::string psuFmt(const char* f, double a = 0, double b = 0, double c = 0) {
    char buf[200];
    snprintf(buf, sizeof buf, f, a, b, c);
    return buf;
}
inline std::string v2(uint16_t raw) { return psuFmt("%.2f", raw / 100.0); }
inline const char* faultName(int f) { return f == 0 ? "none" : f == 1 ? "OVP" : f == 2 ? "OCP" : "unknown"; }
