// Time abstraction so the core is deterministic under test. No Arduino headers.
#pragma once
#include <cstdint>

class IClock {
public:
    virtual ~IClock() = default;
    virtual uint64_t nowMs() = 0;          // monotonic milliseconds
    virtual void sleepMs(uint32_t ms) = 0; // blocking delay (firmware: also feeds the watchdog)
};
