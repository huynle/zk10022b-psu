#!/usr/bin/env python3
"""Does a tripped fault need two ON writes (ack, then enable)? OVP=3V trip at V-SET 4.00V into 18.3 ohm, restore OVP, ON, ON. Always off + restore."""
import time, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
O = {0x00: 1200, 0x01: 336, 0x53: 13000, 0x54: 2300}
m = minimalmodbus.Instrument(PORT, 1, mode=minimalmodbus.MODE_RTU)
m.serial.baudrate = 115200; m.serial.timeout = 0.5; m.close_port_after_each_call = False; m.clear_buffers_before_each_transaction = True
def rd(a):
    for k in range(3):
        try: return m.read_register(a, 0, functioncode=3)
        except minimalmodbus.InvalidResponseError:
            if k == 2: raise
            time.sleep(0.1)
def st(tag): print(f"[{time.strftime('%H:%M:%S')}] {tag}: Vout={rd(2)} Iout={rd(3)} 0x12={rd(0x12)} 0x10={rd(0x10)} OVP={rd(0x53)}", flush=True)
def w(a, v, note): print(f"[{time.strftime('%H:%M:%S')}] FC16 0x{a:04X} <- {v} ({note})", flush=True); m.write_registers(a, v)
b = {a: rd(a) for a in O}; assert rd(0x12) == 0 and rd(2) == 0 and rd(0x10) == 0 and b == O, f"bad start {b}"
try:
    w(0, [400], "V 4.00"); w(1, [100], "I 1.00"); w(0x53, [300], "OVP 3.00V"); time.sleep(0.4)
    w(0x12, [1], "ON (trip)"); time.sleep(1.5); st("after trip")
    w(0x12, [0], "OFF"); w(0x53, [O[0x53]], "restore OVP"); time.sleep(0.5); st("OVP restored")
    w(0x12, [1], "ON #1 (ack?)"); time.sleep(1.5); st("after ON #1")
    w(0x12, [1], "ON #2 (enable?)"); time.sleep(2.5); st("after ON #2")
finally:
    w(0x12, [0], "OFF")
    for a, v in O.items(): w(a, [v], f"restore 0x{a:04X}")
    time.sleep(1); a = {k: rd(k) for k in list(O) + [0x12]}; print("RESTORE", "OK" if a[0x12] == 0 and all(a[k] == v for k, v in O.items()) else "FAILED", flush=True)
