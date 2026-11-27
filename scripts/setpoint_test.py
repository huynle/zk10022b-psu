#!/usr/bin/env python3
"""Write test 3: V-SET (0x0000, /100) and I-SET (0x0001, /100) via FC16, with output toggling. NO load allowed.
Stages: A set 12.50V/3.00A (off) -> B output on -> C live V-SET 10.00V -> D output off + restore 12.00V/3.36A (always, in finally)."""
import sys, time, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
HOLD = float(sys.argv[1]) if len(sys.argv) > 1 else 12
ORIG_V, ORIG_I = 1200, 336
m = minimalmodbus.Instrument(PORT, 1, mode=minimalmodbus.MODE_RTU)
m.serial.baudrate = 115200; m.serial.timeout = 0.5
m.close_port_after_each_call = False; m.clear_buffers_before_each_transaction = True
KEYS = [0x00, 0x01, 0x02, 0x03, 0x04, 0x0C, 0x12, 0x1F, 0x20, 0x50, 0x51, 0x53, 0x54]
def snap(tag):
    row = {}
    for a in KEYS:
        try: row[a] = m.read_register(a, 0, functioncode=3)
        except Exception as e: row[a] = type(e).__name__
    print(f"[{time.strftime('%H:%M:%S')}] {tag}: " + " ".join(f"{a:02X}={v}" for a, v in row.items()), flush=True)
    return row
def w(addr, vals, note):
    print(f"[{time.strftime('%H:%M:%S')}] FC16 0x{addr:04X} <- {vals}  ({note})", flush=True)
    m.write_registers(addr, vals)
b = snap("BEFORE")
if b[0x12] != 0 or b[0x02] != 0 or (b[0x00], b[0x01]) != (ORIG_V, ORIG_I):
    print("ABORT: unexpected start state, nothing written"); raise SystemExit(2)
try:
    w(0x0000, [1250], "V-SET 12.50V"); w(0x0001, [300], "I-SET 3.00A")
    time.sleep(0.5); snap("A: set, output off"); time.sleep(HOLD)
    w(0x0012, [1], "output ON"); time.sleep(1.5); snap("B: on @12.50V"); time.sleep(HOLD)
    w(0x0000, [1000], "V-SET 10.00V live"); time.sleep(1.5); snap("C: live change"); time.sleep(HOLD)
finally:
    w(0x0012, [0], "output OFF")
    w(0x0000, [ORIG_V], "restore V"); w(0x0001, [ORIG_I], "restore I")
    time.sleep(0.8); a = snap("D: off + restored")
    ok = (a[0x00], a[0x01], a[0x12]) == (ORIG_V, ORIG_I, 0)
    print("RESTORE", "OK" if ok else "FAILED - CHECK PANEL", flush=True)
