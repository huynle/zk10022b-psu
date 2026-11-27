// ZK10022B register map (docs/esp32-design.md section 4). Raw units noted per register.
#pragma once
#include <cstdint>

namespace zk {

constexpr uint16_t REG_VSET = 0x0000;     // raw/100 V   R/W
constexpr uint16_t REG_ISET = 0x0001;     // raw/100 A   R/W
constexpr uint16_t REG_VOUT = 0x0002;     // raw/100 V
constexpr uint16_t REG_IOUT = 0x0003;     // raw/100 A
constexpr uint16_t REG_POUT = 0x0004;     // raw/10 W
constexpr uint16_t REG_VIN = 0x0005;      // raw/100 V (inferred)
constexpr uint16_t REG_CHARGE_LO = 0x0006; // mAh, 32 bit, low word first (inferred)
constexpr uint16_t REG_CHARGE_HI = 0x0007;
constexpr uint16_t REG_ENERGY_LO = 0x0008; // mWh, 32 bit, low word first (inferred)
constexpr uint16_t REG_ENERGY_HI = 0x0009;
constexpr uint16_t REG_ON_TIME = 0x000C;  // seconds since output ON
constexpr uint16_t REG_TEMP = 0x000D;     // raw/10 C (inferred)
constexpr uint16_t REG_FAULT = 0x0010;    // 0 none, 1 OVP, 2 OCP, others exist
constexpr uint16_t REG_CC = 0x0011;       // 1 = constant current
constexpr uint16_t REG_OUTPUT = 0x0012;   // 1/0, FC16 only
constexpr uint16_t REG_MODEL = 0x0016;    // 10022
constexpr uint16_t REG_VSET_MIRROR = 0x001F;
constexpr uint16_t REG_ISET_MIRROR = 0x0020;
constexpr uint16_t REG_OVP = 0x0053;      // raw/100 V (active group M0)
constexpr uint16_t REG_OCP = 0x0054;      // raw/100 A

// Block read of 0x00-0x1F is legal; 0x21 and 0x23-0x4F and 0xFF raise exception 0x02.
constexpr uint16_t STATUS_BLOCK_FIRST = 0x0000;
constexpr uint16_t STATUS_BLOCK_COUNT = 0x0020;
constexpr uint16_t FAST_BLOCK_FIRST = REG_VOUT;
constexpr uint16_t FAST_BLOCK_COUNT = 3;   // Vout, Iout, Pout
constexpr uint16_t MODEL_ID = 10022;

constexpr int FAULT_NONE = 0;
constexpr int FAULT_OVP = 1;
constexpr int FAULT_OCP = 2;

} // namespace zk
