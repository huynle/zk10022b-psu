"""Plots of a recorded run: V and I over time, CC periods shaded, gaps marked.

``write_svg`` is a hand-written stdlib writer (always available).
``write_png`` uses matplotlib when it is importable (optional dependency).
"""

import bisect
import math
from xml.sax.saxutils import escape, quoteattr

from . import analysis, store

W, H = 1000, 640
ML, MR, MT, MB = 72, 24, 44, 52
PANEL_GAP = 34
V_COLOR, I_COLOR = "#1f6fd1", "#d14b1f"


def have_matplotlib():
    try:
        import matplotlib  # noqa: F401
        return True
    except Exception:
        return False


def nice_ticks(lo, hi, n=5):
    """Roughly ``n`` round tick values within [lo, hi]."""
    if hi <= lo:
        return [lo]
    raw = (hi - lo) / float(max(1, n))
    mag = 10 ** math.floor(math.log10(raw))
    for m in (1, 2, 2.5, 5, 10):
        if m * mag >= raw:
            step = m * mag
            break
    first = math.ceil(lo / step - 1e-9) * step
    out = []
    k = 0
    while first + k * step <= hi + 1e-9:
        out.append(round(first + k * step, 10))
        k += 1
    return out


def gap_intervals(db, run_id):
    """Gaps with times (epoch seconds): [{kind, t0, t1, detail, segment_id}].

    time/dropped gaps span the last sample before to the first sample after; a
    reboot is a point at the first sample of the new segment.
    """
    out = []
    for g in store.list_gaps(db, run_id):
        seg = g["segment_id"]
        if g["kind"] == "reboot":
            row = db.execute("SELECT MIN(t_utc_ms) FROM samples WHERE segment_id=?", (seg,)).fetchone()
            if row[0] is None:
                continue
            t = row[0] / 1000.0
            # the tail of the previous boot (after the last poll) is lost with the reboot:
            # the interval runs from that previous segment's last sample to this one's first
            prev = db.execute("SELECT MAX(t_utc_ms) FROM samples WHERE run_id=? AND segment_id<?",
                              (run_id, seg)).fetchone()
            t0 = min(prev[0] / 1000.0, t) if prev[0] is not None else t
            out.append({"kind": "reboot", "t0": t0, "t1": t, "detail": g["detail"], "segment_id": seg})
            continue
        nxt = db.execute("SELECT t_utc_ms FROM samples WHERE segment_id=? AND seq>? ORDER BY seq LIMIT 1",
                         (seg, g["after_seq"])).fetchone()
        if nxt is None:
            continue
        prv = db.execute("SELECT t_utc_ms FROM samples WHERE segment_id=? AND seq<=? ORDER BY seq DESC LIMIT 1",
                         (seg, g["after_seq"])).fetchone()
        t1 = nxt[0] / 1000.0
        t0 = prv[0] / 1000.0 if prv else t1
        out.append({"kind": g["kind"], "t0": t0, "t1": t1, "detail": g["detail"], "segment_id": seg})
    return sorted(out, key=lambda g: g["t0"])


def _load(db, run_id, max_points):
    """(label, rows=[(t_s, v, i, seg)], t_first_s, gaps, cc_spans) with rows relative to first sample."""
    run = store.get_run(db, run_id)
    if run is None:
        raise KeyError("no such run: %s" % run_id)
    raw = [(t / 1000.0, v, i, seg) for seg, _b, _s, t, _a, v, i, _p, _f in store.iter_samples(db, run_id)]
    if not raw:
        raise ValueError("run %s has no samples" % run_id)
    t_first = min(r[0] for r in raw)
    raw.sort(key=lambda r: r[0])
    rows = analysis.downsample(raw, max_points, (1, 2))
    gaps = gap_intervals(db, run_id)
    cc = [(a / 1000.0, b / 1000.0) for a, b in analysis.cc_periods(db, run_id)]
    return run["label"], rows, t_first, gaps, cc


def _pieces(rows, gaps):
    """Split rows into polylines: new piece on segment change or after a time/dropped gap."""
    ends = sorted(g["t1"] for g in gaps if g["kind"] in ("time", "dropped"))
    pieces = []
    key = None
    for r in rows:
        k = (r[3], bisect.bisect_right(ends, r[0]))
        if k != key:
            pieces.append([])
            key = k
        pieces[-1].append(r)
    return pieces


def _range(vals, include_zero=False):
    lo, hi = min(vals), max(vals)
    if include_zero:
        lo = min(lo, 0.0)
    if hi - lo < 1e-9:
        lo, hi = lo - 0.5, hi + 0.5
    pad = (hi - lo) * 0.06
    return (lo if (include_zero and lo == 0.0) else lo - pad), hi + pad


def _fmt(x):
    return ("%.4f" % x).rstrip("0").rstrip(".")


def write_svg(db, run_id, path, max_points=2000):
    label, rows, t_first, gaps, cc = _load(db, run_id, max_points)
    t_end = rows[-1][0] - t_first
    span = t_end if t_end > 0 else 1.0
    pw = W - ML - MR
    ph = (H - MT - MB - PANEL_GAP) / 2.0
    panels = [("v", "Voltage (V)", V_COLOR, 1, False, MT),
              ("i", "Current (A)", I_COLOR, 2, True, MT + ph + PANEL_GAP)]

    def X(t_abs):
        return ML + (t_abs - t_first) / span * pw

    out = ['<?xml version="1.0" encoding="UTF-8"?>',
           '<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d" '
           'font-family="sans-serif" font-size="12">' % (W, H, W, H),
           '<rect x="0" y="0" width="%d" height="%d" fill="#ffffff"/>' % (W, H),
           '<text x="%d" y="26" font-size="16" font-weight="bold">%s</text>'
           % (ML, escape("PSU run %s: %s" % (run_id, label)))]
    xticks = nice_ticks(0, span, 8)
    for key, title, color, col, zero, top in panels:
        vals = [r[col] for r in rows]
        lo, hi = _range(vals, include_zero=zero)

        def Y(v, top=top, lo=lo, hi=hi):
            return top + ph - (v - lo) / (hi - lo) * ph

        out.append('<g class="panel %s">' % key)
        out.append('<rect x="%d" y="%s" width="%d" height="%s" fill="none" stroke="#999"/>'
                   % (ML, _fmt(top), pw, _fmt(ph)))
        for tv in xticks:
            x = ML + tv / span * pw
            out.append('<line class="grid" x1="%s" y1="%s" x2="%s" y2="%s" stroke="#e6e6e6"/>'
                       % (_fmt(x), _fmt(top), _fmt(x), _fmt(top + ph)))
        for yv in nice_ticks(lo, hi, 5):
            y = Y(yv)
            out.append('<line class="grid" x1="%d" y1="%s" x2="%d" y2="%s" stroke="#e6e6e6"/>'
                       % (ML, _fmt(y), ML + pw, _fmt(y)))
            out.append('<text x="%d" y="%s" text-anchor="end">%s</text>' % (ML - 6, _fmt(y + 4), _fmt(yv)))
        out.append('<text x="14" y="%s" transform="rotate(-90 14 %s)" text-anchor="middle" fill="%s">%s</text>'
                   % (_fmt(top + ph / 2), _fmt(top + ph / 2), color, escape(title)))
        for a, b in cc:
            x0, x1 = X(a), max(X(b), X(a) + 1.5)
            out.append('<rect class="cc" x="%s" y="%s" width="%s" height="%s" fill="#ffb347" '
                       'fill-opacity="0.25"><title>CC %s s to %s s</title></rect>'
                       % (_fmt(x0), _fmt(top), _fmt(x1 - x0), _fmt(ph), _fmt(a - t_first), _fmt(b - t_first)))
        for g in gaps:
            if g["kind"] == "reboot":
                x0, x1 = X(g["t0"]), X(g["t1"])
                if x1 - x0 > 0.5:
                    out.append('<rect class="gap gap-reboot" x="%s" y="%s" width="%s" height="%s" fill="#8a2be2" '
                               'fill-opacity="0.10"><title>%s</title></rect>'
                               % (_fmt(x0), _fmt(top), _fmt(x1 - x0), _fmt(ph), escape(g["detail"])))
                out.append('<line class="gap gap-reboot" x1="%s" y1="%s" x2="%s" y2="%s" stroke="#8a2be2" '
                           'stroke-width="1.5" stroke-dasharray="5,3"><title>%s</title></line>'
                           % (_fmt(x1), _fmt(top), _fmt(x1), _fmt(top + ph), escape(g["detail"])))
            else:
                x0, x1 = X(g["t0"]), X(g["t1"])
                w = max(x1 - x0, 2.0)
                out.append('<rect class="gap gap-%s" x="%s" y="%s" width="%s" height="%s" fill="#d62728" '
                           'fill-opacity="0.18" stroke="#d62728" stroke-opacity="0.5"><title>%s: %s</title></rect>'
                           % (g["kind"], _fmt(x0), _fmt(top), _fmt(w), _fmt(ph), g["kind"], escape(g["detail"])))
        for piece in _pieces(rows, gaps):
            pts = " ".join("%s,%s" % (_fmt(X(r[0])), _fmt(Y(r[col]))) for r in piece)
            if len(piece) == 1:  # a lone point still shows up as a tiny segment
                x, y = _fmt(X(piece[0][0])), _fmt(Y(piece[0][col]))
                pts = "%s,%s %s,%s" % (x, y, _fmt(float(x) + 0.01), y)
            out.append('<polyline class="series %s" fill="none" stroke="%s" stroke-width="1.3" points="%s"/>'
                       % (key, color, pts))
        out.append('</g>')
    ax_y = H - MB + 20
    for tv in xticks:
        x = ML + tv / span * pw
        out.append('<text x="%s" y="%d" text-anchor="middle">%s</text>' % (_fmt(x), H - MB + 18, _fmt(tv)))
    out.append('<text x="%d" y="%d" text-anchor="middle">time since first sample (s)</text>'
               % (ML + pw // 2, ax_y + 18))
    lx = ML + 260
    out.append('<rect x="%d" y="14" width="14" height="10" fill="#ffb347" fill-opacity="0.4"/>'
               '<text x="%d" y="24">CC (constant-current) period</text>' % (lx, lx + 20))
    out.append('<rect x="%d" y="14" width="14" height="10" fill="#d62728" fill-opacity="0.3"/>'
               '<text x="%d" y="24">gap (time / dropped)</text>' % (lx + 220, lx + 240))
    out.append('<line x1="%d" y1="19" x2="%d" y2="19" stroke="#8a2be2" stroke-width="1.5" '
               'stroke-dasharray="5,3"/><text x="%d" y="24">reboot</text>' % (lx + 410, lx + 430, lx + 436))
    out.append('</svg>')
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(out) + "\n")
    return path


def write_png(db, run_id, path, max_points=4000):
    if not have_matplotlib():
        raise RuntimeError("matplotlib is not installed; write an .svg instead")
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    label, rows, t_first, gaps, cc = _load(db, run_id, max_points)
    fig, axes = plt.subplots(2, 1, sharex=True, figsize=(11, 6.5))
    for ax, col, name, color in ((axes[0], 1, "Voltage (V)", V_COLOR), (axes[1], 2, "Current (A)", I_COLOR)):
        for piece in _pieces(rows, gaps):
            ax.plot([r[0] - t_first for r in piece], [r[col] for r in piece], color=color, lw=1.0)
        for a, b in cc:
            ax.axvspan(a - t_first, max(b, a + 0.2) - t_first, color="#ffb347", alpha=0.25, lw=0)
        for g in gaps:
            if g["kind"] == "reboot":
                ax.axvspan(g["t0"] - t_first, g["t1"] - t_first, color="#8a2be2", alpha=0.10, lw=0)
                ax.axvline(g["t1"] - t_first, color="#8a2be2", ls="--", lw=1.2)
            else:
                ax.axvspan(g["t0"] - t_first, g["t1"] - t_first, color="#d62728", alpha=0.18, lw=0)
        ax.set_ylabel(name)
        ax.grid(True, alpha=0.3)
    axes[1].set_xlabel("time since first sample (s)")
    fig.suptitle("PSU run %s: %s   (orange = CC, red = gap, dashed = reboot)" % (run_id, label))
    fig.tight_layout()
    fig.savefig(path, dpi=110)
    plt.close(fig)
    return path
