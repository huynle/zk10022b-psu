// Manually advanced clock for deterministic tests. sleepMs() just advances time.
#pragma once
#include "psu_clock.h"

class ManualClock : public IClock {
public:
    uint64_t nowMs() override { return t_; }
    void sleepMs(uint32_t ms) override { t_ += ms; if (onSleep) onSleep(ms); }
    void advance(uint64_t ms) { t_ += ms; }
    // optional hook: lets a test act "during" a blocking delay
    void (*onSleep)(uint32_t ms) = nullptr;
private:
    uint64_t t_ = 0;
};
