#!/usr/bin/env python3
"""Load test 2: 18.3 ohm bank (10 x 1/4W). CV 3.00V, CV 4.00V, CC 0.10A, CC 0.15A. Reads regs 0x00-0x22 each stage.
Aborts if Vout>420 raw or Iout raw>400. Output always turned off + 12.00V/3.36A restored in finally."""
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
        if v > 420 or i > 400: raise RuntimeError(f"ABORT {tag}: Vout={v} Iout={i}")
        time.sleep(0.5); n += 1
b = snap("BEFORE")
if b[0x12] != 0 or b[0x02] != 0 or (b[0x00], b[0x01]) != (ORIG_V, ORIG_I):
    print("ABORT: unexpected start state, nothing written"); raise SystemExit(2)
snaps = {"before": b}
try:
    w(0x0000, [300], "V-SET 3.00V"); w(0x0001, [100], "I-SET 1.00A")
    time.sleep(0.5); snaps["set_off"] = snap("SET (output off)")
    w(0x0012, [1], "output ON"); time.sleep(2); watch(HOLD - 2, "S1"); snaps["s1"] = snap("S1: CV 3.00V (exp ~0.164A 0.49W)")
    w(0x0000, [400], "V-SET 4.00V live"); time.sleep(2); watch(HOLD - 2, "S2"); snaps["s2"] = snap("S2: CV 4.00V (exp ~0.219A 0.87W)")
    w(0x0001, [10], "I-SET 0.10A -> CC"); time.sleep(2); watch(HOLD - 2, "S3"); snaps["s3"] = snap("S3: CC 0.10A (exp V~1.83)")
    w(0x0001, [15], "I-SET 0.15A -> CC"); time.sleep(2); watch(HOLD - 2, "S4"); snaps["s4"] = snap("S4: CC 0.15A (exp V~2.75)")
finally:
    w(0x0012, [0], "output OFF")
    w(0x0000, [ORIG_V], "restore V"); w(0x0001, [ORIG_I], "restore I")
    time.sleep(0.8); a = snap("END: off + restored")
    print("RESTORE", "OK" if (a[0] == ORIG_V and a[1] == ORIG_I and a[0x12] == 0) else "FAILED - CHECK PANEL", flush=True)
for a, b2 in (("s1","s2"),("s2","s3"),("s3","s4")):
    ks = sorted(set(snaps[a]) | set(snaps[b2]))
    print(f"DIFF {a}->{b2}:", {f"{k:02X}": (snaps[a].get(k), snaps[b2].get(k)) for k in ks if snaps[a].get(k) != snaps[b2].get(k)})
