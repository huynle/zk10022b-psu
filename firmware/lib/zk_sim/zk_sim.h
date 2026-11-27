// Register-level simulation of the ZK10022B (docs/esp32-design.md section 9).
// Implements IModbusTransport: feed it a request frame, get the response frame (or silence).
// No Arduino headers; time comes from the injected clock.
#pragma once
#include <cstdint>
#include <functional>
#include <vector>
#include "modbus_rtu.h"
#include "psu_clock.h"

// Lithium-pack load model (tools v2 section 7): open-circuit voltage curve 3.0..4.2 V per cell, internal resistance,
// capacity, connected/disconnected. When enabled it replaces the resistive load. The supply can only source current.
struct BatteryModel {
    bool enabled = false;
    bool connected = true;
    int cells = 1;
    double capacityAh = 2.0;
    double soc = 0.5;           // 0..1
    double rIntOhm = 0.15;      // whole pack
    double ocv() const;         // pack open-circuit voltage at the current soc
};

class ZkSim : public IModbusTransport {
public:
    explicit ZkSim(IClock& clock, uint8_t slave = 1);

    size_t transact(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t respCap,
                    uint32_t timeoutMs) override;

    // ---- model parameters ----
    double loadOhm = 18.3;        // <= 0: open circuit (no load)
    double decayTauMs = 0;        // 0: Vout steps to 0 at OFF; >0: exponential decay hook
    bool limitOutputByVin = false; // true: Vout <= 0.95*Vin - 1 V like the real step-down converter (default: ideal supply)
    BatteryModel battery;         // enabled=true: a battery replaces the resistive load

    // ---- device state (public so tests can set up / inspect it) ----
    uint16_t vset = 1200, iset = 100, ovp = 13000, ocp = 2300;   // raw 0.01 units
    uint16_t vinRaw = 1950, tempRaw = 285;   // input voltage 0.01 V: the bench supply runs from ~19.5 V
    bool outputOn = false;
    uint16_t fault = 0;

    // ---- fault injection ----
    void dropNext(int n) { dropRequests_ = n; }          // request never arrives: no effect, no reply
    void dropResponseNext(int n) { dropResponses_ = n; } // request executes, reply lost
    void dropNextWriteAck() { dropWriteAck_ = true; }   // next FC16 executes, its ack is lost
    void corruptCrcOnce() { corruptCrc_ = true; }
    void ignoreNextWrites(int n) { ignoreWrites_ = n; }  // FC16 acked but not applied
    // FC16 writes to ONE register: let `skip` through, then ack-but-ignore the next `n` (rollback / ramp tests)
    // Several hooks (one per call) can be active at once.
    void ignoreWritesTo(uint16_t addr, int n, int skip = 0) { addrHooks_.push_back({addr, n, skip}); }
    void clearWriteHooks() { addrHooks_.clear(); }
    // Silently drop every FC03 request for EXACTLY one register (count 1). Block reads that include it are unaffected.
    // 0xFFFF = off. Lets a test fail one specific read (e.g. the per-step VIN read of a ramp) without killing the link.
    void dropSingleReadsOf(uint16_t addr) { dropSingleAddr_ = addr; }
    void turnOnOnNextOutputWrite() { forceOn_ = true; }  // next 0x0012 write turns the output ON regardless
    void tripOnNextOn(uint16_t faultCode) { tripCode_ = faultCode; }  // next clean ON write latches this fault instead
    void setCounters(double mah, double mwh) { charge_ = mah; energy_ = mwh; }

    // ---- inspection ----
    struct WriteRecord {
        uint16_t addr;
        uint16_t value;
        uint8_t fc;          // 6 or 16
        bool applied;        // false if ignored / no effect
    };
    const std::vector<WriteRecord>& writeLog() const { return writes_; }
    // Called after every FC16 register write has been processed: lets a test change the "device" in the middle of a
    // multi-write sequence (e.g. someone at the front panel lowers the OVP between two writes of psu_start).
    std::function<void(const WriteRecord&)> onWrite;
    uint32_t transactionCount() const { return transactions_; }
    uint32_t chargeMah() const { return (uint32_t)charge_; }
    uint32_t energyMwh() const { return (uint32_t)energy_; }

    // Advance the physical model to "now" (called automatically on every transaction).
    void update();
    uint16_t readRegister(uint16_t addr);   // model view of a register (no framing)
    static bool isLegalAddress(uint16_t addr);

private:
    struct Out { double v; double i; bool cc; };
    Out computeOutput();
    void checkTrips();
    void setOutput(bool on);
    void writeOutputRegister(uint16_t value, bool fc16);
    bool applyWrite(uint16_t addr, uint16_t value, uint8_t fc);
    size_t exception(uint8_t fc, uint8_t code, uint8_t* resp);

    IClock& clock_;
    uint8_t slave_;
    uint64_t lastUpdate_ = 0;
    uint64_t onSince_ = 0;
    uint64_t offSince_ = 0;
    double decayFromV_ = 0;
    double charge_ = 0, energy_ = 0;   // mAh / mWh since ON
    int dropRequests_ = 0, dropResponses_ = 0, ignoreWrites_ = 0;
    bool corruptCrc_ = false, forceOn_ = false;
    uint16_t tripCode_ = 0;
    bool dropWriteAck_ = false;
    struct AddrHook { uint16_t addr; int n; int skip; };
    std::vector<AddrHook> addrHooks_;
    uint16_t dropSingleAddr_ = 0xFFFF;
    uint32_t transactions_ = 0;
    std::vector<WriteRecord> writes_;
};
