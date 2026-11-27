#include "modbus_rtu.h"
#include "zk_regs.h"

namespace modbus {

uint16_t crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

const char* statusName(Status s) {
    switch (s) {
        case Status::Ok: return "ok";
        case Status::Timeout: return "timeout";
        case Status::CrcError: return "crc_error";
        case Status::Exception: return "device_exception";
        case Status::BadResponse: return "bad_response";
        case Status::Refused: return "refused_by_allow_list";
        case Status::BadArgument: return "bad_argument";
    }
    return "?";
}

static size_t finish(uint8_t* out, size_t body) {
    uint16_t c = crc16(out, body);
    out[body] = c & 0xFF;      // CRC is little-endian on the wire
    out[body + 1] = c >> 8;
    return body + 2;
}

size_t buildReadHolding(uint8_t slave, uint16_t addr, uint16_t count, uint8_t* out, size_t cap) {
    if (count < 1 || count > 125 || cap < 8) return 0;
    out[0] = slave; out[1] = 0x03;
    out[2] = addr >> 8; out[3] = addr & 0xFF;
    out[4] = count >> 8; out[5] = count & 0xFF;
    return finish(out, 6);
}

size_t buildWriteMultiple(uint8_t slave, uint16_t addr, const uint16_t* vals, uint16_t count,
                          uint8_t* out, size_t cap) {
    if (count < 1 || count > 123 || !vals) return 0;
    size_t body = 7 + (size_t)count * 2;
    if (cap < body + 2) return 0;
    out[0] = slave; out[1] = 0x10;
    out[2] = addr >> 8; out[3] = addr & 0xFF;
    out[4] = count >> 8; out[5] = count & 0xFF;
    out[6] = (uint8_t)(count * 2);
    for (uint16_t i = 0; i < count; i++) {
        out[7 + i * 2] = vals[i] >> 8;
        out[8 + i * 2] = vals[i] & 0xFF;
    }
    return finish(out, body);
}

// Common validation: length, CRC, slave id, exception frames. On Ok `fc` is the function code.
static Status checkEnvelope(const uint8_t* buf, size_t len, uint8_t slave, uint8_t fc, uint8_t* exc) {
    if (len == 0) return Status::Timeout;
    if (len < 5) return Status::BadResponse;
    uint16_t got = (uint16_t)(buf[len - 2] | (buf[len - 1] << 8));
    if (crc16(buf, len - 2) != got) return Status::CrcError;
    if (buf[0] != slave) return Status::BadResponse;
    if (buf[1] == (uint8_t)(fc | 0x80)) {
        if (len != 5) return Status::BadResponse;
        if (exc) *exc = buf[2];
        return Status::Exception;
    }
    if (buf[1] != fc) return Status::BadResponse;
    return Status::Ok;
}

Status parseReadResponse(const uint8_t* buf, size_t len, uint8_t slave, uint16_t count,
                         uint16_t* out, uint8_t* exc) {
    Status s = checkEnvelope(buf, len, slave, 0x03, exc);
    if (s != Status::Ok) return s;
    if (buf[2] != count * 2 || len != (size_t)(5 + count * 2)) return Status::BadResponse;
    for (uint16_t i = 0; i < count; i++) out[i] = (uint16_t)((buf[3 + i * 2] << 8) | buf[4 + i * 2]);
    return Status::Ok;
}

Status parseWriteResponse(const uint8_t* buf, size_t len, uint8_t slave, uint16_t addr,
                          uint16_t count, uint8_t* exc) {
    Status s = checkEnvelope(buf, len, slave, 0x10, exc);
    if (s != Status::Ok) return s;
    if (len != 8) return Status::BadResponse;
    uint16_t a = (uint16_t)((buf[2] << 8) | buf[3]);
    uint16_t n = (uint16_t)((buf[4] << 8) | buf[5]);
    return (a == addr && n == count) ? Status::Ok : Status::BadResponse;
}

} // namespace modbus

using modbus::Status;

ModbusMaster::ModbusMaster(IModbusTransport& tp, IClock& clock, uint8_t slave, uint32_t timeoutMs,
                           uint32_t retryGapMs, bool allowProtectionRaise)
    : tp_(tp), clock_(clock), slave_(slave), timeoutMs_(timeoutMs), retryGapMs_(retryGapMs),
      allowRaise_(allowProtectionRaise) {}

void ModbusMaster::tally(Status s) {
    if (s == Status::Ok) ok_++;
    else if (s == Status::Exception) exceptions_++;
    else if (s == Status::CrcError) crcErrors_++;
}

Status ModbusMaster::transactOnce(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t* respLen) {
    transactions_++;
    *respLen = tp_.transact(req, reqLen, resp, 256, timeoutMs_);
    if (*respLen == 0) timeouts_++;
    return *respLen == 0 ? Status::Timeout : Status::Ok;
}

Status ModbusMaster::readHolding(uint16_t addr, uint16_t count, uint16_t* out, int tries) {
    uint8_t req[8];
    if (!out || tries < 1 || modbus::buildReadHolding(slave_, addr, count, req, sizeof req) == 0)
        return Status::BadArgument;
    Status last = Status::Timeout;
    for (int attempt = 0; attempt < tries; attempt++) {
        if (attempt > 0) { retries_++; clock_.sleepMs(retryGapMs_); }
        uint8_t resp[256];
        size_t n = 0;
        Status s = transactOnce(req, sizeof req, resp, &n);
        if (s == Status::Ok) s = modbus::parseReadResponse(resp, n, slave_, count, out, &lastException_);
        tally(s);
        if (s == Status::Ok) return s;
        last = s;
        if (s == Status::Exception) return s;   // deterministic device answer: do not retry
    }
    return last;
}

bool ModbusMaster::isWriteAllowed(uint16_t addr, const uint16_t* vals, uint16_t count) {
    if (count < 1 || !vals) return false;
    if ((uint32_t)addr + count > 0x10000u) return false;
    for (uint16_t i = 0; i < count; i++) {
        uint16_t a = (uint16_t)(addr + i);
        bool ok = a == zk::REG_VSET || a == zk::REG_ISET || a == zk::REG_OUTPUT;   // 0x53/0x54: writeProtection() only
        if (!ok) return false;
        if (a == zk::REG_OUTPUT && vals[i] > 1) return false;
    }
    return true;
}

Status ModbusMaster::sendWrite(uint16_t addr, const uint16_t* vals, uint16_t count) {
    uint8_t req[64];
    size_t reqLen = modbus::buildWriteMultiple(slave_, addr, vals, count, req, sizeof req);
    if (reqLen == 0) return Status::BadArgument;
    uint8_t resp[256];
    size_t n = 0;
    Status s = transactOnce(req, reqLen, resp, &n);
    if (s == Status::Ok) s = modbus::parseWriteResponse(resp, n, slave_, addr, count, &lastException_);
    tally(s);
    return s;
}

Status ModbusMaster::writeMultiple(uint16_t addr, const uint16_t* vals, uint16_t count) {
    if (!isWriteAllowed(addr, vals, count)) return Status::Refused;
    return sendWrite(addr, vals, count);
}

Status ModbusMaster::writeProtection(uint16_t addr, uint16_t valueRaw, uint16_t deviceRaw, uint16_t raiseCeilingRaw) {
    if (addr != zk::REG_OVP && addr != zk::REG_OCP) return Status::Refused;
    if (valueRaw > deviceRaw && !(allowRaise_ && valueRaw <= raiseCeilingRaw)) return Status::Refused;   // never loosen
    return sendWrite(addr, &valueRaw, 1);
}
