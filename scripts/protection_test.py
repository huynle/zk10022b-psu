#!/usr/bin/env python3
"""Protection test: OVP (0x0053, /100 V) and OCP (0x0054, /100 A) of active group M0.
Stage 1 (output off): OVP=125.00V, OCP=20.00A -> readback, then restore.
Stage 2 (output on, 18.3 ohm load, V-SET 4.00V): OVP=3.00V trip test, then OCP=0.10A trip test.
Aborts if Vout>420 raw or Iout>400 raw. Always: output off, restore V/I/OVP/OCP in finally."""
import sys, time, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
HOLD = float(sys.argv[1]) if len(sys.argv) > 1 else 8
O = {0x00: 1200, 0x01: 336, 0x53: 13000, 0x54: 2300}
m = minimalmodbus.Instrument(PORT, 1, mode=minimalmodbus.MODE_RTU)
m.serial.baudrate = 115200; m.serial.timeout = 0.5
m.close_port_after_each_call = False; m.clear_buffers_before_each_transaction = True
def rd(a): return m.read_register(a, 0, functioncode=3)
def snap(tag):
    row = {}
    for a in list(range(0x23)) + list(range(0x50, 0x60)):
        try: row[a] = rd(a)
        except (minimalmodbus.IllegalRequestError, minimalmodbus.InvalidResponseError): pass
    print(f"[{time.strftime('%H:%M:%S')}] {tag}: " + " ".join(f"{a:02X}={v}" for a, v in row.items()), flush=True)
    return row
def w(addr, vals, note):
    print(f"[{time.strftime('%H:%M:%S')}] FC16 0x{addr:04X} <- {vals}  ({note})", flush=True)
    try: m.write_registers(addr, vals)
    except Exception as e: print(f"   write exception: {type(e).__name__}: {str(e)[:100]}", flush=True)
def watch(secs, tag):
    end = time.time() + secs
    while time.time() < end:
        v, i = rd(0x02), rd(0x03)
        if v > 420 or i > 400: raise RuntimeError(f"ABORT {tag}: Vout={v} Iout={i}")
        time.sleep(0.5)
b = snap("BEFORE")
if b[0x12] != 0 or b[0x02] != 0 or any(b[a] != v for a, v in O.items()):
    print("ABORT: unexpected start state, nothing written"); raise SystemExit(2)
S = {"before": b}
try:
    # Stage 1
    w(0x0053, [12500], "OVP 125.00V"); w(0x0054, [2000], "OCP 20.00A")
    time.sleep(0.5); S["s1"] = snap("S1: OVP/OCP written (output off)"); time.sleep(HOLD)
    w(0x0053, [O[0x53]], "restore OVP"); w(0x0054, [O[0x54]], "restore OCP"); time.sleep(0.5); snap("S1 restored")
    # Stage 2a: OVP trip
    w(0x0000, [400], "V-SET 4.00V"); w(0x0001, [100], "I-SET 1.00A"); w(0x0053, [300], "OVP 3.00V (below V-SET)")
    time.sleep(0.5); S["s2a_set"] = snap("S2a: set, output off")
    w(0x0012, [1], "output ON"); time.sleep(1); S["s2a_1s"] = snap("S2a: +1s"); watch(HOLD, "2a"); S["s2a_end"] = snap("S2a: +end")
    w(0x0012, [0], "output OFF"); w(0x0053, [O[0x53]], "restore OVP"); time.sleep(1); S["s2a_off"] = snap("S2a: off, OVP restored")
    # Stage 2b: OCP trip
    w(0x0054, [10], "OCP 0.10A (load draws ~0.22A)"); time.sleep(0.5)
    w(0x0012, [1], "output ON"); time.sleep(1); S["s2b_1s"] = snap("S2b: +1s"); watch(HOLD, "2b"); S["s2b_end"] = snap("S2b: +end")
finally:
    w(0x0012, [0], "output OFF")
    for a, v in O.items(): w(a, [v], f"restore 0x{a:04X}")
    time.sleep(1); a = snap("END: off + restored")
    ok = a[0x12] == 0 and all(a[k] == v for k, v in O.items())
    print("RESTORE", "OK" if ok else "FAILED - CHECK PANEL", flush=True)
NOISE = {0x05, 0x0C, 0x0D}
def d(x, y):
    return {f"{k:02X}": (S[x].get(k), S[y].get(k)) for k in sorted(set(S[x]) | set(S[y])) if k not in NOISE and S[x].get(k) != S[y].get(k)}
print("DIFF before->s1:", d("before", "s1"))
if "s2a_end" in S: print("DIFF s2a_set->s2a_end:", d("s2a_set", "s2a_end"))
if "s2b_end" in S: print("DIFF s2b_1s->s2b_end:", d("s2b_1s", "s2b_end"))
