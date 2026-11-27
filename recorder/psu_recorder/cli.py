"""Command line: ``python -m psu_recorder <record|runs|summary|export|plot>``.

Exit codes
  0  success / clean stop with data
  1  runtime or configuration error (missing PSU_GATEWAY_TOKEN, unknown run, no matplotlib for PNG...)
  2  usage error (bad flags)
  3  ``record`` stopped cleanly but never got a single sample
  4  ``record`` stopped because the gateway rejected the token (HTTP 401/403)
"""

import argparse
import csv
import json
import logging
import os
import re
import signal
import sys
import threading
import time

from . import analysis, plot, store
from .errors import ConfigError
from .fake import FakeFirmware, RealClock, VirtualClock, cccv_profile
from .recorder import Recorder
from .source import HttpMcpSource, StdioMcpSource

DEFAULT_DB = "psu_recorder.sqlite"
TOKEN_ENV = "PSU_GATEWAY_TOKEN"


class CliError(Exception):
    """Reported as 'error: ...' with exit code 1."""


def _positive(name):
    def conv(s):
        try:
            v = float(s)
        except ValueError:
            raise argparse.ArgumentTypeError("%s must be a number" % name)
        if v <= 0:
            raise argparse.ArgumentTypeError("%s must be > 0" % name)
        return v
    return conv


def build_parser():
    p = argparse.ArgumentParser(
        prog="psu_recorder",
        description="Record, summarise and plot ZK10022B PSU runs (host side).",
        epilog="Exit codes: 0 ok, 1 error, 2 usage, 3 no data recorded, 4 token rejected.")
    sub = p.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("record", help="poll the PSU and record samples into a SQLite database")
    src = r.add_mutually_exclusive_group(required=True)
    src.add_argument("--stdio", metavar="CMD", help="spawn an MCP server over stdio (e.g. the firmware sim)")
    src.add_argument("--url", help="MCP Streamable HTTP endpoint (gateway); token from $%s" % TOKEN_ENV)
    src.add_argument("--fake", action="store_true",
                     help="built-in fake firmware on a simulated clock (demo/tests; runs instantly)")
    r.add_argument("--tool-prefix", default="lab-psu_",
                   help="prefix of the gateway tool names, e.g. 'lab-psu_' or 'lab-psu.' (default lab-psu_)")
    r.add_argument("--db", default=DEFAULT_DB)
    r.add_argument("--label", required=True)
    r.add_argument("--notes", default="")
    r.add_argument("--duration", type=_positive("duration"), metavar="S", help="stop after S seconds")
    r.add_argument("--poll", type=_positive("poll"), default=20.0, metavar="S",
                   help="base poll interval (default 20; shortened automatically, never beyond 60%% of the ring)")
    r.add_argument("--status-every", type=_positive("status-every"), default=30.0, metavar="S")
    r.add_argument("--timeout", type=_positive("timeout"), default=15.0, metavar="S", help="per-call timeout")
    r.add_argument("--fake-scenario", default="",
                   help="with --fake: comma list of reboot@S and outage@S-E (seconds from start)")

    s = sub.add_parser("runs", help="list recorded runs")
    s.add_argument("--db", default=DEFAULT_DB)

    s = sub.add_parser("summary", help="duration, gaps, V/I stats, peak power, energy and charge")
    s.add_argument("run", help="run id or 'latest'")
    s.add_argument("--db", default=DEFAULT_DB)
    s.add_argument("--json", action="store_true")

    s = sub.add_parser("export", help="export samples as CSV")
    s.add_argument("run")
    s.add_argument("--csv", required=True, metavar="FILE")
    s.add_argument("--db", default=DEFAULT_DB)

    s = sub.add_parser("plot", help="plot V and I over time (SVG always, PNG if matplotlib is installed)")
    s.add_argument("run")
    s.add_argument("--out", required=True, metavar="FILE.svg|FILE.png")
    s.add_argument("--db", default=DEFAULT_DB)
    return p


def _parse_scenario(text, parser):
    events = []
    for tok in [t.strip() for t in text.split(",") if t.strip()]:
        m = re.fullmatch(r"reboot@(\d+(?:\.\d+)?)", tok)
        if m:
            events.append(("reboot", float(m.group(1)), None))
            continue
        m = re.fullmatch(r"outage@(\d+(?:\.\d+)?)-(\d+(?:\.\d+)?)", tok)
        if m and float(m.group(2)) > float(m.group(1)):
            events.append(("outage", float(m.group(1)), float(m.group(2))))
            continue
        parser.error("bad --fake-scenario item %r (use reboot@S or outage@S-E)" % tok)
    return events


def _open_existing(path):
    if not os.path.exists(path):
        raise CliError("database not found: %s" % path)
    return store.open_db(path)


def _with_db(fn):
    """Open the existing database for a read-only command and always close it."""
    def wrapper(a, parser):
        db = _open_existing(a.db)
        try:
            return fn(a, parser, db)
        finally:
            db.close()
    return wrapper


def _resolve(db, ref):
    try:
        return store.resolve_run(db, ref)
    except KeyError as e:
        raise CliError(e.args[0])


# ---------------------------------------------------------------------- commands

def cmd_record(a, parser):
    if a.fake:
        clock = VirtualClock(time.time())
        fw = FakeFirmware(clock, profile=cccv_profile())
        for kind, t0, t1 in _parse_scenario(a.fake_scenario, parser):
            if kind == "reboot":
                fw.schedule_reboot(clock.now() + t0)
            else:
                fw.add_link_outage(clock.now() + t0, clock.now() + t1)
        source = fw
        source.describe = "fake-firmware (simulated clock)"
    else:
        if a.fake_scenario:
            parser.error("--fake-scenario needs --fake")
        clock = RealClock()
        if a.stdio:
            source = StdioMcpSource(a.stdio, timeout=a.timeout)
        else:
            source = HttpMcpSource(a.url, TOKEN_ENV, a.tool_prefix, timeout=a.timeout)
    try:
        db = store.open_db(a.db)
    except Exception as e:
        raise CliError("cannot open database %s: %s" % (a.db, e))
    stop = threading.Event()
    old = {}
    if threading.current_thread() is threading.main_thread() and not a.fake:
        for sig in (signal.SIGINT, signal.SIGTERM):
            old[sig] = signal.signal(sig, lambda *_: stop.set())
    rec = Recorder(source, db, a.label, clock=clock, base_poll=a.poll, status_every=a.status_every,
                   duration=a.duration, notes=a.notes, stop=stop)
    try:
        code = rec.run()
        n = store.count_samples(db, rec.run_id)
        gaps = [g["kind"] for g in store.list_gaps(db, rec.run_id)]
    finally:
        for sig, h in old.items():
            signal.signal(sig, h)
        if hasattr(source, "close"):
            source.close()
        db.close()
    print("Recorded run %d '%s': %d samples, gaps: dropped %d, time %d, reboot %d; %d poll error(s); db=%s"
          % (rec.run_id, a.label, n, gaps.count("dropped"), gaps.count("time"), gaps.count("reboot"),
             rec.stats["errors"], a.db))
    return code


@_with_db
def cmd_runs(a, parser, db):
    runs = store.list_runs(db)
    print("%-4s %-24s %-20s %-20s %8s %5s  %s" % ("id", "label", "started_utc", "ended_utc", "samples", "gaps",
                                                   "source"))
    for r in runs:
        n = store.count_samples(db, r["id"])
        g = len(store.list_gaps(db, r["id"]))
        print("%-4d %-24s %-20s %-20s %8d %5d  %s" % (r["id"], r["label"][:24], r["started_utc"],
                                                       r["ended_utc"] or "-", n, g, r["source"]))
    return 0


@_with_db
def cmd_summary(a, parser, db):
    s = analysis.run_summary(db, _resolve(db, a.run))
    print(json.dumps(s, indent=2, sort_keys=True) if a.json else analysis.format_summary(s))
    return 0


@_with_db
def cmd_export(a, parser, db):
    rid = _resolve(db, a.run)
    t_first = db.execute("SELECT MIN(t_utc_ms) FROM samples WHERE run_id=?", (rid,)).fetchone()[0]
    with open(a.csv, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["segment_id", "boot_id", "seq", "t_utc_ms", "t_utc", "t_s", "age_ms", "v_out", "i_out",
                    "p_out", "flags", "output_on", "cc", "fault_code"])
        for seg, boot, seq, t, age, v, i, p, flags in store.iter_samples(db, rid):
            w.writerow([seg, boot, seq, t, analysis.iso_utc(t), "%.3f" % ((t - t_first) / 1000.0), age, v, i, p,
                        flags, flags & 1, (flags >> 1) & 1, (flags >> 2) & 3])
    print("wrote %s" % a.csv)
    return 0


@_with_db
def cmd_plot(a, parser, db):
    ext = os.path.splitext(a.out)[1].lower()
    if ext not in (".svg", ".png"):
        parser.error("--out must end in .svg or .png")
    rid = _resolve(db, a.run)
    try:
        if ext == ".svg":
            plot.write_svg(db, rid, a.out)
        else:
            if not plot.have_matplotlib():
                raise CliError("matplotlib is not installed: write an .svg instead (stdlib writer)")
            plot.write_png(db, rid, a.out)
    except ValueError as e:
        raise CliError(str(e))
    print("wrote %s" % a.out)
    return 0


COMMANDS = {"record": cmd_record, "runs": cmd_runs, "summary": cmd_summary, "export": cmd_export,
            "plot": cmd_plot}


def main(argv=None):
    parser = build_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as e:
        return e.code if isinstance(e.code, int) else 2
    log = logging.getLogger("psu_recorder")
    handler = logging.StreamHandler(sys.stderr)
    handler.setFormatter(logging.Formatter("%(asctime)s %(levelname)s %(message)s"))
    log.addHandler(handler)
    log.setLevel(logging.INFO)
    try:
        return COMMANDS[args.cmd](args, parser)
    except SystemExit as e:  # parser.error() inside a command
        return e.code if isinstance(e.code, int) else 2
    except (CliError, ConfigError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1
    finally:
        log.removeHandler(handler)
