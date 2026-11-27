#!/usr/bin/env python3
"""First write test: toggle output on/off via reg 0x0012 (FC06), logging regs 0x00-0x22 before/during/after.
Only writes 0x0012 (1 then 0). Output is ALWAYS turned off in finally. Requires NO load/battery on the output."""
import sys, time, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
HOLD = float(sys.argv[1]) if len(sys.argv) > 1 else 14
m = minimalmodbus.Instrument(PORT, 1, mode=minimalmodbus.MODE_RTU)
m.serial.baudrate = 115200; m.serial.timeout = 0.5
m.close_port_after_each_call = False; m.clear_buffers_before_each_transaction = True

def snap(tag):
    row = {}
    for a in range(0x23):
        try: row[a] = m.read_register(a, 0, functioncode=3)
        except (minimalmodbus.IllegalRequestError, minimalmodbus.InvalidResponseError): pass
    print(f"[{time.strftime('%H:%M:%S')}] {tag}: " + " ".join(f"{a:02X}={v}" for a, v in row.items()), flush=True)
    return row

before = snap("BEFORE")
try:
    print(f"[{time.strftime('%H:%M:%S')}] WRITE 0x0012 = 1", flush=True)
    m.write_register(0x0012, 1, 0, functioncode=6)
    print(f"[{time.strftime('%H:%M:%S')}] readback 0x0012 = {m.read_register(0x0012,0,3)}", flush=True)
    time.sleep(2); on1 = snap("ON+2s")
    time.sleep(max(0, HOLD - 6)); on2 = snap("ON-late")
finally:
    print(f"[{time.strftime('%H:%M:%S')}] WRITE 0x0012 = 0", flush=True)
    m.write_register(0x0012, 0, 0, functioncode=6)
    time.sleep(1.5)
    after = snap("AFTER")
print("DIFF before->ON+2s:", {f"{a:02X}": (before.get(a), on1.get(a)) for a in on1 if before.get(a) != on1.get(a)})
print("DIFF ON+2s->ON-late:", {f"{a:02X}": (on1.get(a), on2.get(a)) for a in on2 if on1.get(a) != on2.get(a)})
print("DIFF before->after:", {f"{a:02X}": (before.get(a), after.get(a)) for a in after if before.get(a) != after.get(a)})
