#!/usr/bin/env python3
"""STRICTLY READ-ONLY: FC03 only."""
import time, serial, minimalmodbus, os
PORT=os.environ.get("PSU_PORT","/dev/ttyUSB0")
OUT=open(os.environ.get("PSU_SCAN_OUT","scan2_results.txt"),"w")
def log(s=""):
    print(s,flush=True); OUT.write(s+"\n"); OUT.flush()
ins=minimalmodbus.Instrument(PORT,1,mode=minimalmodbus.MODE_RTU,close_port_after_each_call=False)
ins.clear_buffers_before_each_transaction=True
s=ins.serial; s.baudrate=115200; s.bytesize=8; s.parity=serial.PARITY_NONE; s.stopbits=1; s.timeout=0.4
def rd(r):
    try: return ("ok",ins.read_register(r,0,functioncode=3,signed=False))
    except minimalmodbus.NoResponseError as e: return ("timeout","timeout")
    except minimalmodbus.ModbusException as e: return ("exc",type(e).__name__+": "+str(e).split("\n")[0][:70])
    except Exception as e: return ("err",type(e).__name__+": "+str(e).split("\n")[0][:70])
log("== Current values 0x0000-0x0022 (FC03) ==")
for r in range(0,0x23):
    st,v=rd(r); time.sleep(0.02)
    log(f"0x{r:04X} {v:6d} 0x{v:04X}" if st=="ok" else f"0x{r:04X} {st} {v}")
for lo,hi in [(0x23,0xFF),(0x100,0x1FF),(0x1000,0x10FF),(0x2000,0x20FF)]:
    log(f"== Scan 0x{lo:04X}-0x{hi:04X} ==")
    ans=0; illegal=0; other={}; consec=0; aborted=False
    for r in range(lo,hi+1):
        st,v=rd(r); time.sleep(0.02)
        if st=="ok":
            ans+=1; consec=0; log(f"0x{r:04X} {v:6d} 0x{v:04X}")
        elif st=="timeout":
            consec+=1; log(f"0x{r:04X} TIMEOUT")
            if consec>=5:
                time.sleep(1.0); st0,v0=rd(0)
                log(f"  link check 0x0000 -> {st0} {v0}")
                if st0!="ok": aborted=True; log("  LINK DEAD, abort range"); break
                consec=0
        else:
            consec=0
            if "llegal" in v or "address" in v.lower(): illegal+=1
            else: other[v]=other.get(v,0)+1; log(f"0x{r:04X} {st} {v}")
    log(f"-- range summary: answered={ans} illegal_addr={illegal} other_exc={other} aborted={aborted}")
log("== Final recheck 0x0000-0x0022 ==")
for r in range(0,0x23):
    st,v=rd(r); time.sleep(0.02)
    log(f"0x{r:04X} {v:6d} 0x{v:04X}" if st=="ok" else f"0x{r:04X} {st} {v}")
