// Modbus RTU master (FC03 read, FC16 write) over an abstract request/response transport.
// No Arduino headers. All writes pass through an address allow-list (spec section 5.8).
#pragma once
#include <cstddef>
#include <cstdint>
#include "psu_clock.h"

namespace modbus {

uint16_t crc16(const uint8_t* data, size_t len);

enum class Status : uint8_t {
    Ok,
    Timeout,      // no bytes received
    CrcError,     // frame failed CRC (transient ~1%: callers retry reads)
    Exception,    // device answered with an exception frame (see lastException())
    BadResponse,  // wrong slave/function/length
    Refused,      // blocked locally by the write allow-list, nothing was sent
    BadArgument,
};
const char* statusName(Status s);

// Frame building. Return frame length (CRC included) or 0 if `cap` is too small / args invalid.
size_t buildReadHolding(uint8_t slave, uint16_t addr, uint16_t count, uint8_t* out, size_t cap);
size_t buildWriteMultiple(uint8_t slave, uint16_t addr, const uint16_t* vals, uint16_t count,
                          uint8_t* out, size_t cap);

// Frame parsing. `exc` receives the exception code when Status::Exception.
Status parseReadResponse(const uint8_t* buf, size_t len, uint8_t slave, uint16_t count,
                         uint16_t* out, uint8_t* exc);
Status parseWriteResponse(const uint8_t* buf, size_t len, uint8_t slave, uint16_t addr,
                          uint16_t count, uint8_t* exc);

} // namespace modbus

// One request frame in, one response frame out. Returns bytes received (0 = timeout).
class IModbusTransport {
public:
    virtual ~IModbusTransport() = default;
    virtual size_t transact(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t respCap,
                            uint32_t timeoutMs) = 0;
};

class ModbusMaster {
public:
    ModbusMaster(IModbusTransport& tp, IClock& clock, uint8_t slave, uint32_t timeoutMs,
                 uint32_t retryGapMs, bool allowProtectionRaise);

    // Reads with up to `tries` attempts (CRC errors / timeouts retried, exceptions are not).
    modbus::Status readHolding(uint16_t addr, uint16_t count, uint16_t* out, int tries = 3);
    // Single FC16 write attempt. Refused (nothing sent) unless every register in
    // [addr, addr+count) is on the allow-list {0x0000, 0x0001, 0x0012}. The protection registers
    // 0x0053/0x0054 are NEVER reachable through this path (tools v2 section 2).
    modbus::Status writeMultiple(uint16_t addr, const uint16_t* vals, uint16_t count);
    modbus::Status writeRegister(uint16_t addr, uint16_t value) { return writeMultiple(addr, &value, 1); }

    // The ONLY path to 0x0053 (OVP) / 0x0054 (OCP). Tighten-only by construction: `deviceRaw` is the value
    // the caller just read from the device; a value above it is Refused (nothing sent) unless the build
    // allows raising AND the value is <= raiseCeilingRaw. Single FC16 attempt, no readback here.
    modbus::Status writeProtection(uint16_t addr, uint16_t valueRaw, uint16_t deviceRaw, uint16_t raiseCeilingRaw);

    static bool isWriteAllowed(uint16_t addr, const uint16_t* vals, uint16_t count);

    uint8_t lastException() const { return lastException_; }
    uint32_t crcErrors() const { return crcErrors_; }
    uint32_t timeouts() const { return timeouts_; }
    uint32_t transactions() const { return transactions_; }    // requests put on the wire
    uint32_t okCount() const { return ok_; }                   // transactions with a valid, parsed answer
    uint32_t exceptions() const { return exceptions_; }
    uint32_t retries() const { return retries_; }              // read attempts beyond the first

private:
    modbus::Status transactOnce(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t* respLen);
    modbus::Status sendWrite(uint16_t addr, const uint16_t* vals, uint16_t count);
    void tally(modbus::Status s);
    IModbusTransport& tp_;
    IClock& clock_;
    uint8_t slave_;
    uint32_t timeoutMs_;
    uint32_t retryGapMs_;
    bool allowRaise_;
    uint8_t lastException_ = 0;
    uint32_t crcErrors_ = 0, timeouts_ = 0, transactions_ = 0, ok_ = 0, exceptions_ = 0, retries_ = 0;
};
