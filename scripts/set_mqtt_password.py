#!/usr/bin/env python3
"""Set the C3's MQTT password over USB serial without it touching files, history or the screen.

Usage:  python3 scripts/set_mqtt_password.py
        (paste the password at the hidden prompt; enables MQTT, saves and reboots)

Add --check to only report the length and hex check, without sending anything.

Or pipe it from the machine that holds it, e.g.:
        ssh <broker-host> 'cat <path-to-password-file>' | python3 scripts/set_mqtt_password.py
"""
import getpass
import glob
import sys
import time

import serial


def main() -> None:
    ports = glob.glob("/dev/cu.usbmodem*")
    if not ports:
        sys.exit("No ESP32-C3 found on /dev/cu.usbmodem*")
    pw = sys.stdin.readline() if not sys.stdin.isatty() else getpass.getpass("MQTT password for lab-psu (hidden): ")
    pw = pw.strip()
    if not pw or any(c.isspace() for c in pw):
        sys.exit("Empty password or whitespace in it; nothing sent.")
    is_hex = all(c in "0123456789abcdef" for c in pw)
    print(f"password read: {len(pw)} characters, lowercase hex: {'yes' if is_hex else 'NO'} (the broker file is 48 hex)")
    if "--check" in sys.argv:
        sys.exit(0)

    s = serial.Serial(ports[0], 115200, timeout=0.3)

    def cmd(line: str, wait: float = 1.5) -> str:
        s.reset_input_buffer()
        s.write((line + "\n").encode())
        buf = b""
        end = time.time() + wait
        while time.time() < end:
            buf += s.read(4096)
        lines = [l.strip() for l in buf.decode(errors="replace").splitlines()]
        return " | ".join(l for l in lines if l and l != ">" and not l.startswith("[psu]"))

    out = cmd("set mqtt_pass " + pw)
    del pw
    print("mqtt_pass ->", "ok" if out.startswith("ok") else "FAILED (" + out.split("|")[0][:80] + ")")
    if not out.startswith("ok"):
        s.close()
        sys.exit(1)
    print("mqtt_enabled ->", cmd("set mqtt_enabled yes")[:60])
    print("save ->", cmd("save", 3)[:60])
    cmd("reboot", 1)
    s.close()
    print("Rebooting. Give it about a minute, then tell the agent.")


if __name__ == "__main__":
    main()
