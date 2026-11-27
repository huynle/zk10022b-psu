#!/usr/bin/env python3
"""Write test 2: FC16 (write multiple registers) of 0x0012=1. Output is forced off again in finally. NO load allowed."""
import sys, time, minimalmodbus
HOLD = float(sys.argv[1]) if len(sys.argv) > 1 else 6
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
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
if before.get(0x12) != 0 or before.get(0x02) != 0:
    print("ABORT: output not off at start (0x12/0x02 nonzero); no write sent."); raise SystemExit(2)
try:
    print(f"[{time.strftime('%H:%M:%S')}] FC16 write 0x0012 = [1]", flush=True)
    try: m.write_registers(0x0012, [1]); print("  -> accepted", flush=True)
    except Exception as e: print("  -> exception:", type(e).__name__, str(e)[:120], flush=True)
    time.sleep(0.3); a1 = snap("ON+0.3s")
    time.sleep(HOLD); a2 = snap(f"ON+{HOLD:.0f}s")
finally:
    try: m.write_registers(0x0012, [0])
    except Exception as e: print("off-write exc:", type(e).__name__, flush=True)
    time.sleep(1); after = snap("AFTER")
print("DIFF before->+3s:", {f"{a:02X}": (before.get(a), a2.get(a)) for a in a2 if before.get(a) != a2.get(a)})
