#!/usr/bin/env python3
"""Protection test 2 (clean): S1 OVP=125V/OCP=20A visible on panel; S2 OCP=0.10A trip from a clean state; S3 OVP=3V trip, then restore OVP and
re-enable to see whether the fault (0x0010) clears. 18.3 ohm load, V-SET 4.00V. Aborts if Vout>420 or Iout>400. Always off + full restore."""
import sys, time, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
O = {0x00: 1200, 0x01: 336, 0x53: 13000, 0x54: 2300}
m = minimalmodbus.Instrument(PORT, 1, mode=minimalmodbus.MODE_RTU)
m.serial.baudrate = 115200; m.serial.timeout = 0.5
m.close_port_after_each_call = False; m.clear_buffers_before_each_transaction = True
def rd(a): return m.read_register(a, 0, functioncode=3)
KEYS = [0x00, 0x01, 0x02, 0x03, 0x04, 0x0C, 0x10, 0x11, 0x12, 0x53, 0x54]
def snap(tag):
    row = {}
    for a in KEYS:
        try: row[a] = rd(a)
        except Exception as e: row[a] = type(e).__name__
    print(f"[{time.strftime('%H:%M:%S')}] {tag}: " + " ".join(f"{a:02X}={v}" for a, v in row.items()), flush=True); return row
def w(addr, vals, note):
    print(f"[{time.strftime('%H:%M:%S')}] FC16 0x{addr:04X} <- {vals}  ({note})", flush=True)
    try: m.write_registers(addr, vals)
    except Exception as e: print(f"   write exception: {type(e).__name__}: {str(e)[:100]}", flush=True)
def watch(secs, tag, step=0.5, log_every=1.0):
    end = time.time() + secs; nxt = 0
    while time.time() < end:
        v, i, s12, s10 = rd(0x02), rd(0x03), rd(0x12), rd(0x10)
        if v > 420 or i > 400: raise RuntimeError(f"ABORT {tag}: Vout={v} Iout={i}")
        if time.time() >= nxt: print(f"   {tag}: Vout={v} Iout={i} 0x12={s12} 0x10={s10}", flush=True); nxt = time.time() + log_every
        time.sleep(step)
b = snap("BEFORE")
if b[0x12] != 0 or b[0x02] != 0 or any(b[a] != v for a, v in O.items()):
    print("ABORT: unexpected start state, nothing written"); raise SystemExit(2)
try:
    # S1: visible limits, output off
    w(0x0053, [12500], "OVP 125.00V"); w(0x0054, [2000], "OCP 20.00A"); time.sleep(0.4); snap("S1 written"); time.sleep(10)
    w(0x0053, [O[0x53]], "restore OVP"); w(0x0054, [O[0x54]], "restore OCP"); time.sleep(0.4); snap("S1 restored")
    # S2: OCP trip from clean state
    w(0x0000, [400], "V-SET 4.00V"); w(0x0001, [100], "I-SET 1.00A"); w(0x0054, [10], "OCP 0.10A"); time.sleep(0.5); snap("S2 set (0x10 should be 0)")
    w(0x0012, [1], "output ON #1"); watch(4, "S2-on1")
    w(0x0012, [1], "output ON #2 (retry)"); watch(3, "S2-on2")
    w(0x0012, [0], "output OFF"); w(0x0054, [O[0x54]], "restore OCP"); time.sleep(1); snap("S2 end")
    # S3: OVP trip, then clear check
    w(0x0053, [300], "OVP 3.00V"); time.sleep(0.4)
    w(0x0012, [1], "output ON (expect OVP trip)"); watch(3, "S3-ovp")
    w(0x0012, [0], "output OFF"); w(0x0053, [O[0x53]], "restore OVP"); time.sleep(0.5); snap("S3 after OVP restored (0x10 latched?)")
    w(0x0012, [1], "output ON again (expect normal 4.00V)"); watch(5, "S3-clear"); snap("S3 cleared?")
finally:
    w(0x0012, [0], "output OFF")
    for a, v in O.items(): w(a, [v], f"restore 0x{a:04X}")
    time.sleep(1); a = snap("END")
    print("RESTORE", "OK" if a[0x12] == 0 and all(a[k] == v for k, v in O.items()) else "FAILED - CHECK PANEL", flush=True)
