#!/usr/bin/env python3
"""Load test: 36.4 ohm resistor bank (1/4W parts). CV at 2.50V, then CC clamp at 30mA and 50mA. Reads regs 0x00-0x22 each stage.
Aborts if Vout>320 raw or Iout raw>150. Output always turned off + 12.00V/3.36A restored in finally."""
import sys, time, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
HOLD = float(sys.argv[1]) if len(sys.argv) > 1 else 14
ORIG_V, ORIG_I = 1200, 336
m = minimalmodbus.Instrument(PORT, 1, mode=minimalmodbus.MODE_RTU)
m.serial.baudrate = 115200; m.serial.timeout = 0.5
m.close_port_after_each_call = False; m.clear_buffers_before_each_transaction = True
def rd(a):
    return m.read_register(a, 0, functioncode=3)
def snap(tag):
    row = {}
    for a in range(0x23):
        try: row[a] = rd(a)
        except (minimalmodbus.IllegalRequestError, minimalmodbus.InvalidResponseError): pass
    print(f"[{time.strftime('%H:%M:%S')}] {tag}: " + " ".join(f"{a:02X}={v}" for a, v in row.items()), flush=True)
    return row
def w(addr, vals, note):
    print(f"[{time.strftime('%H:%M:%S')}] FC16 0x{addr:04X} <- {vals}  ({note})", flush=True); m.write_registers(addr, vals)
def watch(secs, tag):
    end = time.time() + secs; n = 0
    while time.time() < end:
        v, i = rd(0x02), rd(0x03)
        if v > 320 or i > 150: raise RuntimeError(f"ABORT {tag}: Vout={v} Iout={i}")
        time.sleep(0.5); n += 1
b = snap("BEFORE")
if b[0x12] != 0 or b[0x02] != 0 or (b[0x00], b[0x01]) != (ORIG_V, ORIG_I):
    print("ABORT: unexpected start state, nothing written"); raise SystemExit(2)
snaps = {"before": b}
try:
    w(0x0000, [250], "V-SET 2.50V"); w(0x0001, [20], "I-SET 0.20A")
    time.sleep(0.5); snaps["set_off"] = snap("SET (output off)")
    w(0x0012, [1], "output ON"); time.sleep(2); watch(HOLD - 2, "CV"); snaps["cv"] = snap("CV: 2.50V/0.20A")
    w(0x0001, [3], "I-SET 0.03A -> expect CC clamp"); time.sleep(2); watch(HOLD - 2, "CC1"); snaps["cc1"] = snap("CC1: I-SET 0.03A")
    w(0x0001, [5], "I-SET 0.05A"); time.sleep(2); watch(HOLD - 2, "CC2"); snaps["cc2"] = snap("CC2: I-SET 0.05A")
finally:
    w(0x0012, [0], "output OFF")
    w(0x0000, [ORIG_V], "restore V"); w(0x0001, [ORIG_I], "restore I")
    time.sleep(0.8); a = snap("END: off + restored")
    print("RESTORE", "OK" if (a[0] == ORIG_V and a[1] == ORIG_I and a[0x12] == 0) else "FAILED - CHECK PANEL", flush=True)
ks = sorted(set(snaps.get("cv", {})) | set(snaps.get("cc1", {})))
print("DIFF cv->cc1:", {f"{k:02X}": (snaps["cv"].get(k), snaps["cc1"].get(k)) for k in ks if snaps["cv"].get(k) != snaps["cc1"].get(k)})
print("DIFF cc1->cc2:", {f"{k:02X}": (snaps["cc1"].get(k), snaps["cc2"].get(k)) for k in ks if snaps["cc1"].get(k) != snaps["cc2"].get(k)})
