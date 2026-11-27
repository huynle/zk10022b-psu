#!/usr/bin/env python3
"""STRICTLY READ-ONLY Modbus scan: function codes 3 and 4 only."""
import sys, time, serial, minimalmodbus
PORT = __import__("os").environ.get("PSU_PORT", "/dev/ttyUSB0")  # USB-TTL adapter on the supply's CON1 header
OUT = open(__import__("os").environ.get("PSU_SCAN_OUT", "scan_results.txt"), "w")
def log(*a):
    s = " ".join(str(x) for x in a); print(s); OUT.write(s + "\n"); OUT.flush()

def crc16(b):
    c = 0xFFFF
    for x in b:
        c ^= x
        for _ in range(8):
            c = (c >> 1) ^ 0xA001 if c & 1 else c >> 1
    return c

def mk(baud, addr):
    ins = minimalmodbus.Instrument(PORT, addr, mode=minimalmodbus.MODE_RTU,
                                   close_port_after_each_call=False)
    ins.clear_buffers_before_each_transaction = True
    ins.serial.baudrate = baud; ins.serial.bytesize = 8
    ins.serial.parity = serial.PARITY_NONE; ins.serial.stopbits = 1
    ins.serial.timeout = 0.5
    return ins

def rd(ins, reg, fc):
    try:
        return ("ok", ins.read_register(reg, 0, functioncode=fc, signed=False))
    except Exception as e:
        return ("err", f"{type(e).__name__}: {e}".split("\n")[0][:90])

def raw_probe(ins, addr, reg=0, fc=3):
    """read-only raw FC3 frame, report any bytes received"""
    frame = bytes([addr, fc, reg >> 8, reg & 0xFF, 0, 1])
    frame += crc16(frame).to_bytes(2, "little")
    s = ins.serial
    s.reset_input_buffer(); s.write(frame); s.flush()
    time.sleep(0.4)
    return s.read(256)

def find():
    combos = [(115200, 1)] + [(b, 1) for b in (9600, 19200, 38400, 57600)] + [(115200, a) for a in (2, 3, 4, 5)]
    ins = None
    for baud, addr in combos:
        if ins: ins.serial.close()
        ins = mk(baud, addr)
        st, v = rd(ins, 0, 3)
        log(f"connectivity baud={baud} addr={addr} FC3 reg0 -> {st} {v}")
        if st == "ok" or "llegal" in str(v) or "xception" in str(v) or "Slave reported" in str(v):
            # Slave reported = a real reply
            return ins, baud, addr
        rb = raw_probe(ins, addr)
        log(f"   raw bytes after request: {rb.hex() if rb else 'NONE'}")
    return None, None, None

ins, baud, addr = find()
if not ins:
    log("NO RESPONSE on any combo"); sys.exit(1)
log(f"RESPONDED: baud={baud} addr={addr}")
def block(fc, n):
    res = {}
    for r in range(0, 0x41):
        res[r] = rd(ins, r, fc)
    log(f"--- FC{fc} read #{n} ---")
    for r, (st, v) in res.items():
        if st == "ok": log(f"0x{r:04X}  {v:6d}  0x{v:04X}")
        else: log(f"0x{r:04X}  {v}")
    return res
for fc in (3, 4):
    block(fc, 1)
    time.sleep(4)
    block(fc, 2)
