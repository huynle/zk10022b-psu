#!/usr/bin/env python3
"""Read-only MCP server over a psu_recorder SQLite database (stdio, one JSON-RPC message per line).

    python3 recorder/psu_history_mcp.py --db runs.sqlite

Intended to be exposed later through ``mcp-gateway tunnel --stdio`` (see README.md).
Tools (all read-only):
    psu_history_runs      list recorded runs
    psu_history_summary   duration, gaps, V/I stats, peak power, energy and charge of one run
    psu_history_samples   samples of one run, downsampled (min/max preserving) to <= 500 points

The database is opened read-only per request; this process never writes it, never
talks to the PSU and never needs a network or a token. Hand-written JSON-RPC, no SDK.
"""

import argparse
import json
import math
import os
import sqlite3
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from psu_recorder import analysis, plot, store  # noqa: E402

SERVER_NAME = "psu-history"
SERVER_VERSION = "0.1.0"
SUPPORTED = ("2025-06-18", "2025-03-26", "2024-11-05")
MAX_POINTS = 500
DEFAULT_POINTS = 200
MAX_GAPS = 50
ANNOTATIONS = {"readOnlyHint": True, "destructiveHint": False, "idempotentHint": True, "openWorldHint": False}

RUN_PROP = {"type": "integer", "minimum": 1, "description": "run id (see psu_history_runs)"}

TOOLS = [
    {"name": "psu_history_runs",
     "description": "List the recorded PSU runs (id, label, start/end, source, sample/segment/gap counts). Read-only.",
     "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False}},
    {"name": "psu_history_summary",
     "description": "Summary of one recorded run: duration, samples, gaps by kind (dropped/time/reboot), min/max/mean "
                    "V and I, peak power, and energy (Wh) / charge (Ah) by trapezoid integration over time "
                    "(never across reboots; time gaps longer than 3x the sample period are skipped and reported). "
                    "Read-only.",
     "inputSchema": {"type": "object", "properties": {"run": RUN_PROP}, "required": ["run"],
                     "additionalProperties": False}},
    {"name": "psu_history_samples",
     "description": "Samples of one run as rows [segment, seq, t_s, v, i, p, flags] (t_s = seconds since the run's "
                    "first sample; flags bit0 output on, bit1 CC, bits2-3 fault). More than max_points samples are "
                    "downsampled by min/max-preserving buckets so peaks and dips survive. Optional time window "
                    "from_s..to_s. Also returns the gaps inside the window. Read-only.",
     "inputSchema": {"type": "object", "properties": {
         "run": RUN_PROP,
         "max_points": {"type": "integer", "minimum": 1, "maximum": MAX_POINTS, "default": DEFAULT_POINTS,
                        "description": "upper bound on returned rows"},
         "from_s": {"type": "number", "minimum": 0, "description": "window start, seconds since first sample"},
         "to_s": {"type": "number", "minimum": 0, "description": "window end, seconds since first sample"}},
         "required": ["run"], "additionalProperties": False}},
]
for _t in TOOLS:
    _t["annotations"] = dict(ANNOTATIONS)


class InvalidParams(Exception):
    """JSON-RPC -32602 (wrong shape or type)."""


class ToolFailure(Exception):
    """A tool result with isError=true."""

    def __init__(self, message, code):
        Exception.__init__(self, message)
        self.code = code


def _is_int(x):
    return isinstance(x, int) and not isinstance(x, bool)


def _is_num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool)


def _check_args(args, schema):
    if not isinstance(args, dict):
        raise InvalidParams("arguments must be an object")
    props = schema["properties"]
    extra = sorted(set(args) - set(props))
    if extra:
        raise InvalidParams("unexpected argument(s): %s" % ", ".join(extra))
    for req in schema.get("required", []):
        if req not in args:
            raise InvalidParams("missing required argument: %s" % req)
    for name, val in args.items():
        kind = props[name]["type"]
        if kind == "integer" and not _is_int(val):
            raise InvalidParams("%s must be an integer" % name)
        if kind == "number" and not _is_num(val):
            raise InvalidParams("%s must be a number" % name)


class HistoryServer:
    def __init__(self, db_path):
        self.db_path = db_path

    # ------------------------------------------------------------------ JSON-RPC
    def handle(self, msg):
        if not isinstance(msg, dict) or "method" not in msg or not isinstance(msg["method"], str):
            return _err(None, -32600, "invalid request")
        mid = msg.get("id")
        method = msg["method"]
        if "id" not in msg:
            return None  # notification
        try:
            if method == "initialize":
                ver = (msg.get("params") or {}).get("protocolVersion")
                return _ok(mid, {"protocolVersion": ver if ver in SUPPORTED else SUPPORTED[0],
                                 "capabilities": {"tools": {"listChanged": False}},
                                 "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION}})
            if method == "ping":
                return _ok(mid, {})
            if method == "tools/list":
                return _ok(mid, {"tools": TOOLS})
            if method == "tools/call":
                return self._tools_call(mid, msg.get("params") or {})
        except InvalidParams as e:
            return _err(mid, -32602, str(e))
        except Exception:  # never leak internals or tracebacks
            return _err(mid, -32603, "internal error")
        return _err(mid, -32601, "method not found: %s" % method)

    def _tools_call(self, mid, params):
        name = params.get("name")
        tool = next((t for t in TOOLS if t["name"] == name), None)
        if tool is None:
            raise InvalidParams("unknown tool: %s" % name)
        args = params.get("arguments") or {}
        _check_args(args, tool["inputSchema"])
        try:
            out = getattr(self, "_" + name)(**args)
        except ToolFailure as e:
            payload = {"error": str(e), "code": e.code}
            return _ok(mid, {"content": [{"type": "text", "text": json.dumps(payload)}],
                             "structuredContent": payload, "isError": True})
        return _ok(mid, {"content": [{"type": "text", "text": json.dumps(out, separators=(",", ":"))}],
                         "structuredContent": out})

    # ------------------------------------------------------------------ helpers
    def _open(self):
        if not os.path.exists(self.db_path):
            raise ToolFailure("database not found", "db_unavailable")
        try:
            return store.open_db(self.db_path, readonly=True)
        except sqlite3.Error:
            raise ToolFailure("database cannot be opened read-only", "db_unavailable")

    def _run(self, db, run):
        if store.get_run(db, run) is None:
            raise ToolFailure("no such run: %d" % run, "not_found")
        return run

    # ------------------------------------------------------------------ tools
    def _psu_history_runs(self):
        db = self._open()
        try:
            runs = []
            for r in store.list_runs(db):
                runs.append({"id": r["id"], "label": r["label"], "started_utc": r["started_utc"],
                             "ended_utc": r["ended_utc"], "source": r["source"], "notes": r["notes"],
                             "period_ms": r["period_ms"], "samples": store.count_samples(db, r["id"]),
                             "segments": len(store.list_segments(db, r["id"])),
                             "gaps": len(store.list_gaps(db, r["id"]))})
            return {"runs": runs}
        finally:
            db.close()

    def _psu_history_summary(self, run):
        db = self._open()
        try:
            return analysis.run_summary(db, self._run(db, run))
        finally:
            db.close()

    def _psu_history_samples(self, run, max_points=DEFAULT_POINTS, from_s=None, to_s=None):
        if not 1 <= max_points <= MAX_POINTS:
            raise ToolFailure("max_points must be an integer between 1 and %d (got %d); not clamped"
                              % (MAX_POINTS, max_points), "invalid_argument")
        for name, val in (("from_s", from_s), ("to_s", to_s)):
            if val is not None and (not math.isfinite(val) or val < 0):
                raise ToolFailure("%s must be a finite number >= 0" % name, "invalid_argument")
        if from_s is not None and to_s is not None and to_s < from_s:
            raise ToolFailure("to_s must be >= from_s", "invalid_argument")
        db = self._open()
        try:
            rid = self._run(db, run)
            first = db.execute("SELECT MIN(t_utc_ms) FROM samples WHERE run_id=?", (rid,)).fetchone()[0]
            if first is None:
                return {"run": rid, "columns": COLUMNS, "rows": [], "total_in_range": 0, "returned": 0,
                        "downsampled": False, "gaps": []}
            lo = first + round(from_s * 1000) if from_s is not None else None
            hi = first + round(to_s * 1000) if to_s is not None else None
            rows = []
            for seg, _b, seq, t, _age, v, i, p, flags in store.iter_samples(db, rid):
                if (lo is not None and t < lo) or (hi is not None and t > hi):
                    continue
                rows.append((seg, seq, t, v, i, p, flags))
            rows.sort(key=lambda r: (r[2], r[0], r[1]))
            total = len(rows)
            picked = analysis.downsample(rows, max_points, (3, 4, 5))
            gaps = []
            win_lo = (lo if lo is not None else first) / 1000.0
            win_hi = hi / 1000.0 if hi is not None else float("inf")
            for g in plot.gap_intervals(db, rid):
                if g["t1"] >= win_lo and g["t0"] <= win_hi:
                    gaps.append({"kind": g["kind"], "t_s": round(g["t0"] - first / 1000.0, 3),
                                 "until_s": round(g["t1"] - first / 1000.0, 3), "detail": g["detail"]})
            return {"run": rid, "columns": COLUMNS,
                    "rows": [[s, q, round((t - first) / 1000.0, 3), v, i, p, f] for s, q, t, v, i, p, f in picked],
                    "total_in_range": total, "returned": len(picked), "downsampled": len(picked) < total,
                    "gaps": gaps[:MAX_GAPS], "gaps_truncated": len(gaps) > MAX_GAPS}
        finally:
            db.close()


COLUMNS = ["segment", "seq", "t_s", "v", "i", "p", "flags"]


def _ok(mid, result):
    return {"jsonrpc": "2.0", "id": mid, "result": result}


def _err(mid, code, message):
    return {"jsonrpc": "2.0", "id": mid, "error": {"code": code, "message": message}}


def serve(server, stdin=None, stdout=None):
    stdin = stdin or sys.stdin
    stdout = stdout or sys.stdout
    for line in stdin:
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            resp = _err(None, -32700, "parse error")
        else:
            resp = server.handle(msg)
        if resp is not None:
            stdout.write(json.dumps(resp, separators=(",", ":")) + "\n")
            stdout.flush()


def main(argv=None):
    ap = argparse.ArgumentParser(description="Read-only MCP server over a psu_recorder database (stdio).")
    ap.add_argument("--db", required=True, help="SQLite file written by `python -m psu_recorder record`")
    args = ap.parse_args(argv)
    serve(HistoryServer(args.db))
    return 0


if __name__ == "__main__":
    sys.exit(main())
