#include "zk_sim.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include "psu_limits.h"
#include "zk_regs.h"

double BatteryModel::ocv() const {
    // soc -> volts per cell, piecewise linear (typical Li-ion/LiPo, 3.0 V empty .. 4.2 V full)
    static const double pts[][2] = {{0.00, 3.00}, {0.05, 3.45}, {0.20, 3.62}, {0.50, 3.78}, {0.80, 3.98}, {0.95, 4.12}, {1.00, 4.20}};
    double x = soc < 0 ? 0 : soc > 1 ? 1 : soc;
    double v = 4.20;
    for (size_t i = 1; i < sizeof pts / sizeof pts[0]; i++) {
        if (x <= pts[i][0]) {
            double f = (x - pts[i - 1][0]) / (pts[i][0] - pts[i - 1][0]);
            v = pts[i - 1][1] + f * (pts[i][1] - pts[i - 1][1]);
            break;
        }
    }
    return v * (cells < 1 ? 1 : cells);
}

ZkSim::ZkSim(IClock& clock, uint8_t slave) : clock_(clock), slave_(slave) {
    lastUpdate_ = clock_.nowMs();
}

bool ZkSim::isLegalAddress(uint16_t a) {
    if (a > 0x00FE) return false;
    if (a == 0x21) return false;
    if (a >= 0x23 && a <= 0x4F) return false;
    return true;
}

ZkSim::Out ZkSim::computeOutput() {
    if (!outputOn) {
        double v = 0;
        if (decayTauMs > 0 && decayFromV_ > 0) {
            double dt = (double)(clock_.nowMs() - offSince_);
            v = decayFromV_ * std::exp(-dt / decayTauMs);
            if (v < 0.005) v = 0;
        }
        return {v, 0, false};
    }
    double v = vset / 100.0;
    if (limitOutputByVin) {
        const double vmax = vmaxFromVinRaw(vinRaw) / 100.0;
        if (v > vmax) v = vmax;
    }
    if (battery.enabled) {
        if (!battery.connected) return {v, 0, false};          // nothing to push into
        const double voc = battery.ocv();
        const double r = battery.rIntOhm > 1e-6 ? battery.rIntOhm : 1e-6;
        double i = (v - voc) / r;
        if (i <= 0) return {v, 0, false};                      // the supply cannot sink current
        if (i * 100.0 > iset + 1e-9) {                         // constant-current phase
            i = iset / 100.0;
            return {voc + i * r, i, true};
        }
        return {v, i, false};                                  // constant-voltage phase
    }
    if (loadOhm <= 0) return {v, 0, false};
    double i = v / loadOhm;
    if (i * 100.0 > iset + 1e-9) {          // current limit reached: constant-current mode
        i = iset / 100.0;
        return {i * loadOhm, i, true};
    }
    return {v, i, false};
}

void ZkSim::setOutput(bool on) {
    if (on == outputOn) return;
    if (on) {
        outputOn = true;
        onSince_ = clock_.nowMs();
        charge_ = energy_ = 0;
        decayFromV_ = 0;
        checkTrips();
    } else {
        decayFromV_ = computeOutput().v;
        outputOn = false;
        offSince_ = clock_.nowMs();
    }
}

void ZkSim::checkTrips() {
    if (!outputOn) return;
    if (vset > ovp) { fault = 1; setOutput(false); return; }
    Out o = computeOutput();
    if (o.i * 100.0 > ocp + 1e-9) { fault = 2; setOutput(false); }
}

void ZkSim::update() {
    uint64_t now = clock_.nowMs();
    if (outputOn && now > lastUpdate_) {
        // a battery changes its own voltage while it charges: integrate in <=100 ms slices
        const bool slice = battery.enabled && battery.connected;
        uint64_t t = lastUpdate_;
        while (t < now) {
            double dt = (double)(slice ? std::min<uint64_t>(now - t, 100) : now - t);
            Out o = computeOutput();
            charge_ += o.i * dt / 3600.0;         // A*ms -> mAh
            energy_ += o.v * o.i * dt / 3600.0;   // W*ms -> mWh
            if (slice && battery.capacityAh > 0) {
                battery.soc += (o.i * dt / 3600000.0) / battery.capacityAh;   // A*ms -> Ah
                if (battery.soc > 1.0) battery.soc = 1.0;
            }
            t += (uint64_t)dt;
        }
    }
    lastUpdate_ = now;
    checkTrips();
}

uint16_t ZkSim::readRegister(uint16_t addr) {
    update();
    Out o = computeOutput();
    double iRep = o.i < 0.05 ? 0.0 : o.i;     // current reads 0 below ~0.05 A
    switch (addr) {
        case zk::REG_VSET: case zk::REG_VSET_MIRROR: return vset;
        case zk::REG_ISET: case zk::REG_ISET_MIRROR: return iset;
        case zk::REG_VOUT: return (uint16_t)std::lround(o.v * 100.0);
        case zk::REG_IOUT: return (uint16_t)std::lround(iRep * 100.0);
        case zk::REG_POUT: return (uint16_t)std::lround(o.v * iRep * 10.0);
        case zk::REG_VIN: return vinRaw;
        case zk::REG_CHARGE_LO: return (uint16_t)((uint32_t)charge_ & 0xFFFF);
        case zk::REG_CHARGE_HI: return (uint16_t)((uint32_t)charge_ >> 16);
        case zk::REG_ENERGY_LO: return (uint16_t)((uint32_t)energy_ & 0xFFFF);
        case zk::REG_ENERGY_HI: return (uint16_t)((uint32_t)energy_ >> 16);
        case zk::REG_ON_TIME: return outputOn ? (uint16_t)((clock_.nowMs() - onSince_) / 1000) : 0;
        case zk::REG_TEMP: return tempRaw;
        case zk::REG_FAULT: return fault;
        case zk::REG_CC: return (outputOn && o.cc) ? 1 : 0;
        case zk::REG_OUTPUT: return outputOn ? 1 : 0;
        case zk::REG_MODEL: return zk::MODEL_ID;
        case zk::REG_OVP: return ovp;
        case zk::REG_OCP: return ocp;
        default: return 0;                    // valid but unmodelled
    }
}

void ZkSim::writeOutputRegister(uint16_t value, bool) {
    if (value == 1) {
        if (forceOn_) {                        // injected race: write both clears the fault and turns on
            forceOn_ = false;
            fault = 0;
            setOutput(true);
        } else if (fault != 0) {
            fault = 0;                         // first ON write after a trip only clears the latch
        } else if (!outputOn) {
            if (tripCode_ != 0) { fault = tripCode_; tripCode_ = 0; }
            else if (vset > ovp) fault = 1;         // OVP trip at turn-on
            else setOutput(true);
        }
    } else if (value == 0) {
        setOutput(false);
    }
}

bool ZkSim::applyWrite(uint16_t addr, uint16_t value, uint8_t fc) {
    switch (addr) {
        case zk::REG_VSET: vset = value; checkTrips(); return true;
        case zk::REG_ISET: iset = value; checkTrips(); return true;
        case zk::REG_OVP: ovp = value; checkTrips(); return true;
        case zk::REG_OCP: ocp = value; checkTrips(); return true;
        case zk::REG_OUTPUT:
            if (fc == 6) return false;         // FC06 is accepted but ignored for 0x0012
            writeOutputRegister(value, true);
            return true;
        default: return false;                 // unmodelled: accepted, no effect
    }
}

size_t ZkSim::exception(uint8_t fc, uint8_t code, uint8_t* resp) {
    resp[0] = slave_; resp[1] = fc | 0x80; resp[2] = code;
    uint16_t c = modbus::crc16(resp, 3);
    resp[3] = c & 0xFF; resp[4] = c >> 8;
    return 5;
}

size_t ZkSim::transact(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t respCap, uint32_t) {
    transactions_++;
    if (dropRequests_ > 0) { dropRequests_--; return 0; }
    if (dropSingleAddr_ != 0xFFFF && reqLen == 8 && req[1] == 0x03 && (uint16_t)((req[2] << 8) | req[3]) == dropSingleAddr_ &&
        (uint16_t)((req[4] << 8) | req[5]) == 1)
        return 0;
    update();
    if (reqLen < 4 || reqLen > 256) return 0;
    uint16_t got = (uint16_t)(req[reqLen - 2] | (req[reqLen - 1] << 8));
    if (modbus::crc16(req, reqLen - 2) != got) return 0;   // a slave stays silent on bad CRC
    if (req[0] != slave_) return 0;

    uint8_t out[260];
    size_t n = 0;
    uint8_t fc = req[1];
    if (reqLen < 9 && fc != 0x03 && fc != 0x06) { n = exception(fc, 0x01, out); fc = 0; }
    uint16_t addr = reqLen >= 8 ? (uint16_t)((req[2] << 8) | req[3]) : 0;
    if (fc == 0) {
        // unsupported function code / short frame: answered above
    } else if (fc == 0x03) {
        uint16_t count = reqLen >= 8 ? (uint16_t)((req[4] << 8) | req[5]) : 0;
        if (reqLen != 8 || count < 1 || count > 125) n = exception(fc, 0x03, out);
        else {
            bool legal = true;
            for (uint32_t a = addr; a < (uint32_t)addr + count; a++)
                if (a > 0xFFFF || !isLegalAddress((uint16_t)a)) { legal = false; break; }
            if (!legal) n = exception(fc, 0x02, out);
            else {
                out[0] = slave_; out[1] = 0x03; out[2] = (uint8_t)(count * 2);
                for (uint16_t i = 0; i < count; i++) {
                    uint16_t v = readRegister((uint16_t)(addr + i));
                    out[3 + i * 2] = v >> 8; out[4 + i * 2] = v & 0xFF;
                }
                n = 3 + (size_t)count * 2;
                uint16_t c = modbus::crc16(out, n);
                out[n++] = c & 0xFF; out[n++] = c >> 8;
            }
        }
    } else if (fc == 0x06) {
        uint16_t value = reqLen >= 8 ? (uint16_t)((req[4] << 8) | req[5]) : 0;
        if (reqLen != 8) n = exception(fc, 0x03, out);
        else if (!isLegalAddress(addr)) n = exception(fc, 0x02, out);
        else {
            bool applied = ignoreWrites_ > 0 ? false : applyWrite(addr, value, 6);
            if (ignoreWrites_ > 0) ignoreWrites_--;
            writes_.push_back({addr, value, 6, applied});
            memcpy(out, req, 8);              // FC06 response echoes the request
            n = 8;
        }
    } else if (fc == 0x10) {
        uint16_t count = (uint16_t)((req[4] << 8) | req[5]);
        uint8_t bc = req[6];
        if (count < 1 || count > 123 || bc != count * 2 || reqLen != (size_t)(9 + bc)) n = exception(fc, 0x03, out);
        else {
            bool legal = true;
            for (uint32_t a = addr; a < (uint32_t)addr + count; a++)
                if (a > 0xFFFF || !isLegalAddress((uint16_t)a)) { legal = false; break; }
            if (!legal) n = exception(fc, 0x02, out);
            else {
                bool ignore = ignoreWrites_ > 0;
                if (ignore) ignoreWrites_--;
                for (uint16_t i = 0; i < count; i++) {
                    uint16_t value = (uint16_t)((req[7 + i * 2] << 8) | req[8 + i * 2]);
                    bool ignoreThis = ignore;
                    for (auto& h : addrHooks_) {
                        if (ignoreThis || h.n <= 0 || (uint16_t)(addr + i) != h.addr) continue;
                        if (h.skip > 0) h.skip--;
                        else { h.n--; ignoreThis = true; }
                    }
                    bool applied = ignoreThis ? false : applyWrite((uint16_t)(addr + i), value, 16);
                    writes_.push_back({(uint16_t)(addr + i), value, 16, applied});
                    if (onWrite) onWrite(writes_.back());
                }
                out[0] = slave_; out[1] = 0x10;
                out[2] = req[2]; out[3] = req[3]; out[4] = req[4]; out[5] = req[5];
                uint16_t c = modbus::crc16(out, 6);
                out[6] = c & 0xFF; out[7] = c >> 8;
                n = 8;
                if (dropWriteAck_) { dropWriteAck_ = false; return 0; }
            }
        }
    } else {
        n = exception(fc, 0x01, out);
    }

    if (dropResponses_ > 0) { dropResponses_--; return 0; }
    if (corruptCrc_) { corruptCrc_ = false; out[n - 1] ^= 0xFF; }
    if (n > respCap) n = respCap;
    memcpy(resp, out, n);
    return n;
}
