"""Pure analysis helpers: integration, downsampling, run summaries.

Integration semantics follow docs/esp32-tools-v2.md section 3: trapezoid over
the sample timestamps of v*i (energy) and i (charge). Never across segments
(reboots), and never across a time gap larger than ``gap_factor`` x period
(the gap is reported, not interpolated).
"""

import datetime

GAP_FACTOR = 3
FLAG_ON = 1
FLAG_CC = 2


def integrate(points, period_ms, gap_factor=GAP_FACTOR):
    """points: iterable of (segment_id, t_ms, v, i) ordered by segment then time."""
    wh = ah = 0.0
    integ_ms = skipped_ms = 0
    skipped_gaps = nonpositive = 0
    prev = None
    limit = gap_factor * period_ms
    for seg, t, v, i in points:
        if prev is not None and prev[0] == seg:
            dt = t - prev[1]
            if dt <= 0:
                nonpositive += 1
            elif dt > limit:
                skipped_gaps += 1
                skipped_ms += dt
            else:
                sec = dt / 1000.0
                ah += sec * (i + prev[3]) / 2.0 / 3600.0
                wh += sec * (v * i + prev[2] * prev[3]) / 2.0 / 3600.0
                integ_ms += dt
        prev = (seg, t, v, i)
    return {"energy_wh": wh, "charge_ah": ah, "integrated_s": integ_ms / 1000.0,
            "skipped_s": skipped_ms / 1000.0, "skipped_gaps": skipped_gaps,
            "nonmonotonic": nonpositive}


def downsample(rows, max_points, cols):
    """Min/max-preserving bucket downsampling.

    ``rows`` is a list of sequences, ``cols`` the column indices whose extremes
    must survive. Each bucket keeps the argmin and argmax of every column; the
    first and last rows are always kept. Order is preserved, result <= max_points.
    """
    n = len(rows)
    if max_points <= 0:
        return []
    if n <= max_points:
        return list(rows)
    if max_points == 1:
        return [rows[0]]
    budget = max_points - 2
    # Largest bucket count whose kept extremes still fit the budget (flat data
    # keeps one point per bucket, so smooth traces use the whole budget).
    nb = max(1, budget // 2) if budget > 0 else 0
    while True:
        keep = _bucket_extremes(rows, cols, nb) if nb else {0, n - 1}
        if len(keep) <= max_points or nb <= 1:
            break
        nb = max(1, int(nb * 0.85) if nb > 6 else nb - 1)
    idx = sorted(keep)
    if len(idx) > max_points:  # budget too small for per-bucket extremes: thin evenly
        inner = idx[1:-1]
        want = max_points - 2
        step = len(inner) / float(want) if want > 0 else 0
        inner = [inner[int(k * step)] for k in range(want)] if want > 0 else []
        idx = [idx[0]] + inner + [idx[-1]]
    return [rows[k] for k in idx]


def _bucket_extremes(rows, cols, nb):
    n = len(rows)
    keep = {0, n - 1}
    for b in range(nb):
        lo, hi = b * n // nb, (b + 1) * n // nb
        if lo >= hi:
            continue
        for c in cols:
            best_lo = best_hi = lo
            for k in range(lo, hi):
                x = rows[k][c]
                if x < rows[best_lo][c]:
                    best_lo = k
                if x > rows[best_hi][c]:
                    best_hi = k
            keep.add(best_lo)
            keep.add(best_hi)
    return keep


def _stat():
    return {"min": None, "max": None, "mean": None}


def run_summary(db, run_id):
    from . import store
    run = store.get_run(db, run_id)
    if run is None:
        raise KeyError("no such run: %s" % run_id)
    period = run["period_ms"] or 200
    gaps = {"dropped": 0, "time": 0, "reboot": 0}
    for g in store.list_gaps(db, run_id):
        gaps[g["kind"]] += 1
    n = 0
    vmin = imin = float("inf")
    vmax = imax = float("-inf")
    vsum = isum = 0.0
    peak_p, peak_t = float("-inf"), None
    first_t = last_t = None
    seg_span = {}
    pts = []

    for seg, _boot, _seq, t, _age, v, i, p, _flags in store.iter_samples(db, run_id):
        n += 1
        vmin, vmax = min(vmin, v), max(vmax, v)
        imin, imax = min(imin, i), max(imax, i)
        vsum += v
        isum += i
        if p > peak_p:
            peak_p, peak_t = p, t
        if first_t is None:
            first_t = t
        last_t = t if last_t is None else max(last_t, t)
        lo, hi = seg_span.get(seg, (t, t))
        seg_span[seg] = (min(lo, t), max(hi, t))
        pts.append((seg, t, v, i))
    integ = integrate(pts, period)
    out = {
        "run": run_id, "label": run["label"], "source": run["source"],
        "started_utc": run["started_utc"], "ended_utc": run["ended_utc"], "notes": run["notes"],
        "period_ms": period, "samples": n, "segments": len(store.list_segments(db, run_id)),
        "gaps": gaps, "snapshots": len(store.get_snapshots(db, run_id)),
        "v": _stat(), "i": _stat(), "peak_power_w": None, "peak_power_t_s": None,
        "span_s": 0.0, "recorded_s": 0.0, "first_t_utc_ms": first_t, "last_t_utc_ms": last_t,
    }
    out.update(integ)
    if n:
        out["v"] = {"min": vmin, "max": vmax, "mean": vsum / n}
        out["i"] = {"min": imin, "max": imax, "mean": isum / n}
        out["peak_power_w"] = peak_p
        out["peak_power_t_s"] = (peak_t - first_t) / 1000.0
        out["span_s"] = (last_t - first_t) / 1000.0
        out["recorded_s"] = sum(hi - lo for lo, hi in seg_span.values()) / 1000.0
    return out


def format_summary(s):
    lines = ["Run %s: %s" % (s["run"], s["label"]),
             "  source:   %s" % s["source"],
             "  started:  %s   ended: %s" % (s["started_utc"], s["ended_utc"] or "(still running or killed)")]
    if not s["samples"]:
        lines.append("  no samples recorded")
        return "\n".join(lines)
    g = s["gaps"]
    lines += [
        "  duration: %.1f s (first to last sample), %.1f s of data in %d segment(s)"
        % (s["span_s"], s["recorded_s"], s["segments"]),
        "  samples:  %d (period %d ms), %d status snapshot(s)" % (s["samples"], s["period_ms"], s["snapshots"]),
        "  gaps:     dropped %d, time %d, reboot %d" % (g["dropped"], g["time"], g["reboot"]),
        "  V:        min %.3f  max %.3f  mean %.3f" % (s["v"]["min"], s["v"]["max"], s["v"]["mean"]),
        "  I:        min %.3f  max %.3f  mean %.3f" % (s["i"]["min"], s["i"]["max"], s["i"]["mean"]),
        "  peak power: %.3f W at t=%.1f s" % (s["peak_power_w"], s["peak_power_t_s"]),
        "  energy:   %.5f Wh   charge: %.5f Ah   (trapezoid over %.1f s)"
        % (s["energy_wh"], s["charge_ah"], s["integrated_s"]),
    ]
    if s["skipped_gaps"]:
        lines.append("  note: integration skipped %d gap(s) longer than %dx the period, %.1f s in total; "
                     "energy and charge therefore undercount" % (s["skipped_gaps"], GAP_FACTOR, s["skipped_s"]))
    if s["nonmonotonic"]:
        lines.append("  note: %d sample(s) had non-increasing timestamps and were not integrated"
                     % s["nonmonotonic"])
    return "\n".join(lines)


def cc_periods(db, run_id):
    """[(t0_ms, t1_ms)] spans of consecutive samples with the CC flag, per segment."""
    from . import store
    out = []
    cur = None
    seg_prev = None
    for seg, _boot, _seq, t, _age, _v, _i, _p, flags in store.iter_samples(db, run_id):
        cc = bool(flags & FLAG_CC)
        if cur is not None and (not cc or seg != seg_prev):
            out.append(tuple(cur))
            cur = None
        if cc:
            if cur is None:
                cur = [t, t]
            else:
                cur[1] = t
        seg_prev = seg
    if cur is not None:
        out.append(tuple(cur))
    return out


def iso_utc(epoch_ms):
    return datetime.datetime.fromtimestamp(epoch_ms / 1000.0, datetime.timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"
