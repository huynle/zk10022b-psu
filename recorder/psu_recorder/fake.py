"""A faithful fake of the firmware's recording contract (docs/esp32-tools-v2.md section 1).

Used by the tests, by ``psu_recorder record --fake`` (demo) and as the tool
behind the tiny stdio/HTTP fake MCP servers. Everything is deterministic:
time comes from an injected clock (``VirtualClock`` advances only when told to).

Contract implemented:
  * a sample every ``period_ms`` while the supply link is OK; samples missed
    during a link outage consume no seq
  * ``seq`` is uint32, starts at 1 at each boot; ``boot_id`` is 8 hex chars,
    fixed per boot, changes on reboot
  * ring of ``capacity`` samples
  * ``psu_recent_samples {count, step, since}`` as specified, ``age_ms`` relative
    to the moment the response is built
"""

import json
import math
import random
import threading
import time
from collections import deque

from .errors import SourceError, ToolError

FLAG_ON = 1
FLAG_CC = 2


class RealClock:
    def now(self):
        return time.time()

    def sleep(self, seconds, stop=None):
        if seconds <= 0:
            return
        if stop is not None:
            stop.wait(seconds)
        else:
            time.sleep(seconds)


class VirtualClock:
    """Deterministic clock: time moves only through advance()/sleep()."""

    def __init__(self, start=1_800_000_000.0):
        self._t = float(start)

    def now(self):
        return self._t

    def advance(self, seconds):
        self._t += seconds

    def sleep(self, seconds, stop=None):
        if stop is not None and stop.is_set():
            return
        if seconds > 0:
            self._t += seconds


def constant_profile(v, i, flags=FLAG_ON):
    return lambda t: (v, i, flags)


def cccv_profile(v_start=3.6, v_cv=4.2, i_cc=1.0, cc_s=30.0, tau_s=20.0):
    """Li-ion style charge: CC ramp of V, then CV with exponential current taper."""
    def f(t):
        if t < cc_s:
            return (v_start + (v_cv - v_start) * t / cc_s, i_cc, FLAG_ON | FLAG_CC)
        return (v_cv, i_cc * math.exp(-(t - cc_s) / tau_s), FLAG_ON)
    return f


class InvalidParams(ToolError):
    """Maps to JSON-RPC -32602 in handle_rpc."""


class FakeFirmware:
    def __init__(self, clock, capacity=1200, period_ms=200, profile=None, seed=1,
                 latency_s=0.0):
        self.clock = clock
        self.capacity = capacity
        self.period_ms = period_ms
        self.profile = profile or constant_profile(5.0, 1.0, FLAG_ON)
        self.latency_s = latency_s
        self._rng = random.Random(seed)
        self._t0_ms = self._now_ms()
        self._lock = threading.Lock()
        self._fail = 0
        self._reboots = []
        self._outages = []
        self.calls = []  # (tool, args) log
        self._boot()

    # ---- scenario controls -------------------------------------------------
    def schedule_reboot(self, at_epoch_s):
        self._reboots.append(round(at_epoch_s * 1000))
        self._reboots.sort()

    def add_link_outage(self, start_epoch_s, end_epoch_s):
        self._outages.append((round(start_epoch_s * 1000), round(end_epoch_s * 1000)))

    def fail_next(self, n):
        self._fail += n

    # ---- device model --------------------------------------------------------
    def _now_ms(self):
        return round(self.clock.now() * 1000)

    def _boot(self, at_ms=None):
        self._boot_ms = self._now_ms() if at_ms is None else at_ms
        self._k = 0
        self._seq = 0
        self._ring = deque(maxlen=self.capacity)
        self.boot_id = "%08x" % self._rng.getrandbits(32)

    def _link_ok(self, t_ms):
        return not any(a <= t_ms < b for a, b in self._outages)

    def _advance_to(self, now_ms):
        while True:
            next_tick = self._boot_ms + (self._k + 1) * self.period_ms
            reboot = self._reboots[0] if self._reboots else None
            if reboot is not None and reboot <= now_ms and reboot <= next_tick:
                self._reboots.pop(0)
                self._boot(reboot)
                continue
            if next_tick > now_ms:
                return
            self._k += 1
            if self._link_ok(next_tick):
                self._seq += 1
                v, i, flags = self.profile((next_tick - self._t0_ms) / 1000.0)
                v, i = round(v, 3), round(i, 3)
                self._ring.append((self._seq, next_tick, v, i, round(v * i, 3), flags))

    # ---- tools ---------------------------------------------------------------
    def call(self, tool, args=None):
        args = dict(args or {})
        with self._lock:
            self.calls.append((tool, dict(args)))
            if self._fail > 0:
                self._fail -= 1
                raise SourceError("injected transient failure")
            half = self.latency_s / 2.0
            if half and hasattr(self.clock, "advance"):
                self.clock.advance(half)
            now_ms = self._now_ms()
            self._advance_to(now_ms)
            if tool == "psu_recent_samples":
                out = self._recent(args, now_ms)
            elif tool == "psu_status":
                if args:
                    raise InvalidParams("psu_status takes no arguments", "invalid_argument")
                out = self._status(now_ms)
            else:
                raise InvalidParams("unknown tool %s" % tool, "invalid_argument")
            if half and hasattr(self.clock, "advance"):
                self.clock.advance(half)
            return out

    def _recent(self, args, now_ms):
        extra = set(args) - {"count", "step", "since"}
        if extra:
            raise InvalidParams("unexpected argument(s): %s" % ", ".join(sorted(extra)),
                                "invalid_argument")
        count = args.get("count", 50)
        step = args.get("step", 1)
        since = args.get("since")
        for name, val in (("count", count), ("step", step), ("since", since)):
            if val is not None and (isinstance(val, bool) or not isinstance(val, int)):
                raise InvalidParams("%s must be an integer" % name, "invalid_argument")
        if not 1 <= count <= 200:
            raise ToolError("count must be 1..200 (got %d)" % count, "invalid_argument")
        if step < 1:
            raise ToolError("step must be >= 1", "invalid_argument")
        if since is not None and since < 0:
            raise ToolError("since must be >= 0", "invalid_argument")
        ring = list(self._ring)
        latest = self._seq
        oldest = ring[0][0] if ring else 0
        dropped = 0
        if since is None:
            picked = ring[::-1][::step][:count][::-1]
        elif since > latest:
            picked = ring[-count:]
        else:
            if ring:
                dropped = max(0, oldest - since - 1)
            picked = [r for r in ring if r[0] > since][:count]
        rows = [[s, now_ms - t, v, i, p, f] for (s, t, v, i, p, f) in picked]
        return {"boot_id": self.boot_id, "period_ms": self.period_ms, "latest_seq": latest,
                "oldest_seq": oldest, "dropped": dropped, "samples": rows}

    def _status(self, now_ms):
        v, i, flags = self.profile((now_ms - self._t0_ms) / 1000.0)
        on = bool(flags & FLAG_ON)
        return {
            "v_set": 5.0, "i_set": 1.0, "v_out": round(v, 3), "i_out": round(i, 3),
            "p_out": round(v * i, 3), "output_on": on,
            "mode": ("CC" if flags & FLAG_CC else "CV") if on else "off",
            "fault": 0, "fault_name": "none", "on_time_s": (now_ms - self._boot_ms) // 1000,
            "link_ok": self._link_ok(now_ms), "uptime_s": (now_ms - self._boot_ms) // 1000,
            "fw_version": "fake-0.1", "boot_id": self.boot_id,
        }

    # ---- JSON-RPC (shared by the fake stdio / HTTP servers) -----------------------
    def handle_rpc(self, msg):
        """Return the JSON-RPC response dict, or None for notifications."""
        if not isinstance(msg, dict) or "method" not in msg:
            return {"jsonrpc": "2.0", "id": None,
                    "error": {"code": -32600, "message": "invalid request"}}
        mid = msg.get("id")
        method = msg["method"]
        if mid is None:
            return None
        if method == "initialize":
            ver = (msg.get("params") or {}).get("protocolVersion")
            if ver not in ("2025-06-18", "2025-03-26", "2024-11-05"):
                ver = "2025-06-18"
            return _ok(mid, {"protocolVersion": ver, "capabilities": {"tools": {"listChanged": False}},
                             "serverInfo": {"name": "zk10022b-psu-fake", "version": "0.1"}})
        if method == "ping":
            return _ok(mid, {})
        if method == "tools/list":
            ro = {"readOnlyHint": True, "openWorldHint": False}
            return _ok(mid, {"tools": [
                {"name": "psu_status", "description": "fake status",
                 "inputSchema": {"type": "object", "properties": {}}, "annotations": ro},
                {"name": "psu_recent_samples", "description": "fake ring",
                 "inputSchema": {"type": "object", "properties": {
                     "count": {"type": "integer"}, "step": {"type": "integer"},
                     "since": {"type": "integer"}}}, "annotations": ro}]})
        if method == "tools/call":
            p = msg.get("params") or {}
            try:
                out = self.call(p.get("name"), p.get("arguments") or {})
            except InvalidParams as e:
                return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32602, "message": str(e)}}
            except ToolError as e:
                payload = {"error": str(e), "code": e.code}
                return _ok(mid, {"content": [{"type": "text", "text": json.dumps(payload)}],
                                 "structuredContent": payload, "isError": True})
            except SourceError as e:
                return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32603, "message": str(e)}}
            return _ok(mid, {"content": [{"type": "text", "text": json.dumps(out, separators=(",", ":"))}],
                             "structuredContent": out})
        return {"jsonrpc": "2.0", "id": mid,
                "error": {"code": -32601, "message": "method not found: %s" % method}}


def _ok(mid, result):
    return {"jsonrpc": "2.0", "id": mid, "result": result}


FakeSource = FakeFirmware
