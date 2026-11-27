// Convenience wiring of simulator + Modbus master + controller on a manual clock.
// Used by the unit tests and by the host `sim` build. No Arduino headers.
#pragma once
#include "modbus_rtu.h"
#include "psu_controller.h"
#include "psu_limits.h"
#include "sim_clock.h"
#include "zk_sim.h"

struct SimRig {
    ManualClock clock;
    ZkSim sim;
    PsuLimits limits;
    ModbusMaster master;
    PsuController ctl;

    explicit SimRig(const PsuLimits& l = PsuLimits())
        : sim(clock), limits(l),
          master(sim, clock, l.slave_id, l.modbus_timeout_ms, l.retry_gap_ms, l.allow_protection_raise),
          ctl(master, clock, limits) {
        sim.vinRaw = 14000;     // test rig default: a 140 V input, so the input limit (132 V) never binds unless a test lowers it
    }

    // Advance simulated time in `stepMs` slices, running the controller loop each slice.
    void run(uint32_t totalMs, uint32_t stepMs = 50) {
        for (uint32_t t = 0; t < totalMs; t += stepMs) {
            clock.advance(stepMs);
            ctl.tick();
        }
    }
};
