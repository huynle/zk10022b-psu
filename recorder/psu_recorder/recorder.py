"""The poll loop.

Per poll: ``psu_recent_samples {since: last_seq, count: 200}``; each sample's wall
time is ``midpoint(request, response) - age_ms``; rows are deduplicated by
(boot_id, seq); gaps are recorded, never interpolated.

Exit codes of ``Recorder.run()`` (also the process exit codes of ``record``):
  0  clean stop (duration reached, SIGINT/SIGTERM) with at least one sample
  3  stopped cleanly but no sample was ever recorded (source never worked)
  4  authentication failure (HTTP 401/403): retrying cannot help; data so far is kept
  (1 and 2 are used by the CLI for configuration and usage errors)
"""

import datetime
import logging
import threading

from . import store
from .errors import AuthError, SourceError
from .fake import RealClock

log = logging.getLogger("psu_recorder")

EXIT_OK = 0
EXIT_NO_DATA = 3
EXIT_AUTH = 4

GAP_FACTOR = 3
RING_FRACTION = 0.6          # never poll less often than 60 % of the ring span
SLOW_RTT_S = 2.0              # warn when a round trip is slower (midpoint timing gets coarse)
MAX_PAGE_STREAK = 50         # immediate re-polls (catch-up pages) before sleeping again


def compute_interval(base, span_ms, speedup, min_poll):
    """Seconds until the next poll.

    ``base`` is the configured interval, ``span_ms`` the span covered by the
    device ring (0 if unknown), ``speedup`` a factor <= 1 applied after drops.
    """
    interval = base * speedup
    if span_ms:
        interval = min(interval, RING_FRACTION * span_ms / 1000.0)
    return max(min(min_poll, base), interval)


def _iso(epoch_s):
    return datetime.datetime.fromtimestamp(epoch_s, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class Recorder:
    def __init__(self, source, db, label, clock=None, base_poll=20.0, count=200, status_every=30.0,
                 duration=None, notes="", stop=None, min_poll=1.0, max_backoff=30.0):
        self.source = source
        self.db = db
        self.label = label
        self.clock = clock or RealClock()
        self.base_poll = float(base_poll)
        self.count = int(count)
        self.status_every = float(status_every)
        self.duration = duration
        self.notes = notes
        self.stop = stop or threading.Event()
        self.min_poll = min_poll
        self.max_backoff = max_backoff
        self.run_id = None
        self.stats = {"polls": 0, "errors": 0, "samples": 0, "dropped": 0, "reboots": 0,
                      "time_gaps": 0, "status_ok": 0, "status_errors": 0}
        self.intervals = []     # sleeps after clean polls (seconds)
        self.backoffs = []      # sleeps after failed polls
        self._speedup = 1.0
        self._dropped_since_sleep = False
        self._consec_errors = 0
        self._max_span_ms = 0
        self._period_ms = 200
        self._seg = None
        self._boot_id = None
        self._last_seq = 0
        self._last_t = None
        self._next_status = None
        self._have_first = False

    # ------------------------------------------------------------------ main loop
    def run(self):
        start = self.clock.now()
        self.run_id = store.create_run(self.db, self.label, _iso(start), self.source.describe,
                                       self.notes, self._period_ms)
        log.info("run %d started: %s", self.run_id, self.label)
        self._next_status = start
        code = None
        try:
            streak = 0
            while not self._should_stop(start):
                res = self._poll()
                if not res.error:
                    self._maybe_status()
                if res.more and streak < MAX_PAGE_STREAK:
                    streak += 1
                    continue
                streak = 0
                delay = self._next_delay(res.error)
                if self.duration is not None:
                    delay = min(delay, max(0.0, start + self.duration - self.clock.now()))
                self.clock.sleep(delay, self.stop)
            # final catch-up so the tail of the run is not lost
            for _ in range(20):
                res = self._poll()
                if res.error or not res.more:
                    break
        except AuthError as e:
            log.error("authentication failed: %s", e)
            code = EXIT_AUTH
        finally:
            store.end_run(self.db, self.run_id, _iso(self.clock.now()))
        if code is None:
            code = EXIT_OK if store.count_samples(self.db, self.run_id) else EXIT_NO_DATA
        log.info("run %d ended (exit %d): %s", self.run_id, code, self.stats)
        return code

    def _should_stop(self, start):
        if self.stop.is_set():
            return True
        return self.duration is not None and self.clock.now() - start >= self.duration

    def _next_delay(self, error):
        if error:
            n = self._consec_errors
            delay = min(self.max_backoff, self.min_poll * (2 ** (n - 1)))
            if self._max_span_ms:
                delay = min(delay, max(self.min_poll, RING_FRACTION * self._max_span_ms / 1000.0))
            self.backoffs.append(delay)
            return delay
        delay = compute_interval(self.base_poll, self._max_span_ms, self._speedup, self.min_poll)
        if not self._dropped_since_sleep:
            self._speedup = min(1.0, self._speedup * 1.5)   # relax gradually after clean cycles
        self._dropped_since_sleep = False
        self.intervals.append(delay)
        return delay

    # ------------------------------------------------------------------ one poll
    class _Result:
        def __init__(self, error=False, more=False):
            self.error = error
            self.more = more

    def _poll(self):
        args = {"count": self.count}
        if self._have_first:
            args["since"] = self._last_seq
        t0 = self.clock.now()
        self.stats["polls"] += 1
        try:
            resp = self.source.call("psu_recent_samples", args)
            rows, meta = self._validate(resp)
        except AuthError:
            raise
        except SourceError as e:
            self.stats["errors"] += 1
            self._consec_errors += 1
            log.warning("poll failed (%d in a row): %s", self._consec_errors, e)
            return self._Result(error=True)
        t1 = self.clock.now()
        self._consec_errors = 0
        if t1 - t0 > SLOW_RTT_S:
            log.warning("slow round trip %.1f s: sample timestamps are only good to +/- %.1f s",
                        t1 - t0, (t1 - t0) / 2.0)
        mid_ms = (t0 + t1) / 2.0 * 1000.0
        return self._ingest(rows, meta, mid_ms)

    @staticmethod
    def _validate(resp):
        try:
            meta = {"boot_id": str(resp["boot_id"]), "period_ms": int(resp["period_ms"]),
                    "latest_seq": int(resp["latest_seq"]), "oldest_seq": int(resp["oldest_seq"]),
                    "dropped": int(resp.get("dropped", 0))}
            rows = []
            for r in resp["samples"]:
                seq, age, v, i, p, flags = r
                rows.append((int(seq), int(age), float(v), float(i), float(p), int(flags)))
        except (KeyError, TypeError, ValueError) as e:
            raise SourceError("malformed psu_recent_samples response: %s" % e)
        return rows, meta

    def _ingest(self, rows, meta, mid_ms):
        boot_id = meta["boot_id"]
        if meta["period_ms"] != self._period_ms:
            self._period_ms = meta["period_ms"]
            store.set_period(self.db, self.run_id, self._period_ms)
        period = self._period_ms

        if self._boot_id is not None and boot_id != self._boot_id:
            # Reboot: seq restarted. The rows of this response were filtered by the
            # old `since`, so drop them and fetch the new boot from seq 0 right away.
            old = self._boot_id
            self._new_segment(boot_id, 1, mid_ms)
            seg_id = self._seg
            store.add_gap(self.db, self.run_id, seg_id, 0, "reboot",
                          "boot_id %s -> %s (last seq of previous boot: %d)" % (old, boot_id, self._last_seq))
            self.stats["reboots"] += 1
            log.warning("device rebooted (boot_id %s -> %s)", old, boot_id)
            self._last_seq = 0
            self._last_t = None
            self._max_span_ms = 0
            return self._Result(more=True)

        if self._boot_id is None:
            self._new_segment(boot_id, rows[0][0] if rows else 1, mid_ms)
            self._have_first = True
            self._last_seq = 0

        span_ms = (meta["latest_seq"] - meta["oldest_seq"] + 1) * period if meta["latest_seq"] else 0
        self._max_span_ms = max(self._max_span_ms, span_ms)

        dropped = meta["dropped"]
        boundary_covered = False
        if dropped > 0:
            store.add_gap(self.db, self.run_id, self._seg, self._last_seq, "dropped",
                          "dropped=%d (seq %d..%d lost)" % (dropped, self._last_seq + 1,
                                                            self._last_seq + dropped))
            self.stats["dropped"] += dropped
            self._speedup = max(0.1, self._speedup * 0.5)
            self._dropped_since_sleep = True
            boundary_covered = True
            log.warning("ring overrun: %d samples dropped after seq %d", dropped, self._last_seq)

        new = sorted((r for r in rows if r[0] > self._last_seq), key=lambda r: r[0])
        limit = GAP_FACTOR * period
        out = []
        prev_seq, prev_t = self._last_seq, self._last_t
        for seq, age, v, i, p, flags in new:
            t = int(round(mid_ms - age))
            if prev_t is not None:
                if seq > prev_seq + 1 and not boundary_covered and prev_seq > 0:
                    store.add_gap(self.db, self.run_id, self._seg, prev_seq, "dropped",
                                  "dropped=%d (unreported seq jump)" % (seq - prev_seq - 1))
                    self.stats["dropped"] += seq - prev_seq - 1
                elif not boundary_covered and t - prev_t > limit:
                    store.add_gap(self.db, self.run_id, self._seg, prev_seq, "time",
                                  "gap=%.1f s (link outage or recorder stall)" % ((t - prev_t) / 1000.0))
                    self.stats["time_gaps"] += 1
            boundary_covered = False
            out.append((seq, t, age, v, i, p, flags))
            prev_seq, prev_t = seq, t
        if out:
            n = store.insert_samples(self.db, self.run_id, self._seg, out)
            self.stats["samples"] += n
            self._last_seq, self._last_t = prev_seq, prev_t
        return self._Result(more=len(rows) >= self.count and bool(out))

    def _new_segment(self, boot_id, first_seq, mid_ms):
        self._seg = store.get_or_create_segment(self.db, self.run_id, boot_id, first_seq,
                                                _iso(mid_ms / 1000.0))
        self._boot_id = boot_id

    # ------------------------------------------------------------------ status snapshots
    def _maybe_status(self):
        now = self.clock.now()
        if now < self._next_status:
            return
        t0 = now
        try:
            status = self.source.call("psu_status", {})
        except AuthError:
            raise
        except SourceError as e:
            self.stats["status_errors"] += 1
            self._next_status = now + min(self.status_every, 5.0)
            log.warning("status snapshot failed: %s", e)
            return
        t1 = self.clock.now()
        store.add_snapshot(self.db, self.run_id, int((t0 + t1) / 2.0 * 1000), status)
        self.stats["status_ok"] += 1
        self._next_status = t1 + self.status_every
