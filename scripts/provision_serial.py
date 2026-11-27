#!/usr/bin/env python3
"""Provision the ESP32-C3 PSU controller over its USB console.

Run this yourself in a terminal (it asks for the values; secrets are typed hidden and are never printed):
    python3 scripts/provision_serial.py            # interactive setup
    python3 scripts/provision_serial.py --show     # just print the (masked) config and status

No third-party packages: talks to the tty with termios. macOS/Linux.
"""
import getpass, glob, os, select, sys, termios, time

def find_port():
    for pat in ("/dev/cu.usbmodem*", "/dev/ttyACM*"):
        p = sorted(glob.glob(pat))
        if p:
            return p[0]
    sys.exit("No USB serial port found (looked for /dev/cu.usbmodem* and /dev/ttyACM*). Is the C3 plugged in?")

class Console:
    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        a = termios.tcgetattr(self.fd)
        a[0] = 0; a[1] = 0; a[3] = 0                       # raw: iflag, oflag, lflag
        a[2] = (a[2] & ~(termios.CSIZE | termios.PARENB | termios.CSTOPB | termios.HUPCL)) | termios.CS8 | termios.CLOCAL | termios.CREAD
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)

    def read_quiet(self, quiet=0.8, total=4.0):
        buf = b""; end = time.time() + total; last = time.time()
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try: chunk = os.read(self.fd, 4096)
                except BlockingIOError: chunk = b""
                if chunk: buf += chunk; last = time.time()
            elif buf and time.time() - last > quiet:
                break
        return buf.decode(errors="replace")

    def cmd(self, line, show=True):
        os.read(self.fd, 65536) if select.select([self.fd], [], [], 0)[0] else None   # drop stale output
        os.write(self.fd, (line + "\n").encode())
        out = self.read_quiet()
        lines = [l for l in out.splitlines() if l.strip() and not l.startswith("[psu]") and l.strip() != ">"]
        if show:
            for l in lines:
                print("   ", l)
        return lines

def q(s):
    """Quote for the device console (double quotes; escape \\ and ")."""
    if s and not any(c.isspace() or c == '"' for c in s):
        return s
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'

def ask(prompt, secret=False, default=""):
    shown = f"{prompt}" + (f" [{default}]" if default else "") + ": "
    v = (getpass.getpass(shown) if secret else input(shown)).strip()
    return v or default

def main():
    port = find_port()
    print(f"Using {port}")
    c = Console(port)
    print("\nDevice says:")
    c.cmd("status")
    if "--show" in sys.argv:
        c.cmd("show")
        return
    print("\nPress Enter to skip any item you do not want to change.\n")
    name = ask("Device name (letters, digits, dashes)")
    ssid = ask("WiFi network name (SSID)")
    wpass = ask("WiFi password (hidden)", secret=True) if ssid else ""
    host = ask("Gateway host", default="")
    token = ask("Tunnel token (hidden, paste it here only)", secret=True)
    if not any((name, ssid, host, token)):
        print("Nothing to change."); return
    print("\nSending (secrets are not shown):")
    if name:  c.cmd(f"name {q(name)}")
    if ssid:  c.cmd(f"wifi {q(ssid)} {q(wpass)}" if wpass else f"wifi {q(ssid)}")
    if host:  c.cmd(f"gateway {q(host)} 443")
    if token: c.cmd(f"token {q(token)}")
    print("\nSaving:")
    res = c.cmd("save")
    print("\nSaved config (secrets masked):")
    c.cmd("show")
    if any("error" in l.lower() for l in res):
        print("\nSave reported an error above; nothing was saved. Fix the item and run again."); return
    if ask("\nReboot the device now? (y/N)").lower().startswith("y"):
        c.cmd("reboot"); print("Rebooting. Run with --show in ~15 s to see whether WiFi came up.")

if __name__ == "__main__":
    main()
