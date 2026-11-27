import os
import tempfile
import threading
import unittest

from psu_recorder import store
from psu_recorder.errors import AuthError, SourceError
from psu_recorder.fake import FakeFirmware, VirtualClock
from psu_recorder.recorder import EXIT_AUTH, EXIT_NO_DATA, EXIT_OK, Recorder, compute_interval
from psu_recorder.source import Source

T0 = 1_800_000_000.0


class StallClock(VirtualClock):
    """Virtual clock whose Nth sleep (1-based, ``stalls = {n: extra_s}``) takes extra time:
    the recorder process was suspended / the laptop slept. The stall happens between polls."""

    def __init__(self, start):
        VirtualClock.__init__(self, start)
        self.stalls = {}
        self._n = 0

    def sleep(self, seconds, stop=None):
        self._n += 1
        VirtualClock.sleep(self, seconds + self.stalls.get(self._n, 0.0), stop)


class Hook(Source):
    """Wraps a fake firmware; ``before`` runs before each call (may advance time, inject faults)."""
    describe = "hook"

    def __init__(self, fw, before=None):
        self.fw = fw
        self.before = before
        self.n = 0
        self.args_log = []

    def call(self, tool, args=None):
        self.n += 1
        self.args_log.append((tool, dict(args or {})))
        if self.before:
            self.before(self, tool, args)
        return self.fw.call(tool, args)


class RecorderBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.db = store.open_db(os.path.join(self.tmp.name, "t.sqlite"))
        self.addCleanup(self.db.close)
        self.clock = StallClock(T0)

    def fw(self, **kw):
        return FakeFirmware(self.clock, **kw)

    def record(self, source, duration=120, **kw):
        kw.setdefault("base_poll", 20.0)
        rec = Recorder(source, self.db, "test", clock=self.clock, duration=duration, **kw)
        code = rec.run()
        return rec, code

    def seqs(self, run_id=1):
        return [(r[0], r[1]) for r in self.db.execute(
            "SELECT segment_id, seq FROM samples WHERE run_id=? ORDER BY segment_id, seq", (run_id,))]

    def gaps(self, kind=None):
        return [g for g in store.list_gaps(self.db, 1) if kind is None or g["kind"] == kind]


class ComputeIntervalTest(unittest.TestCase):
    def test_default_when_ring_is_big(self):
        self.assertEqual(compute_interval(20.0, 240_000, 1.0, 1.0), 20.0)

    def test_capped_at_60_percent_of_ring_span(self):
        self.assertAlmostEqual(compute_interval(20.0, 20_000, 1.0, 1.0), 12.0)

    def test_speedup_shortens(self):
        self.assertAlmostEqual(compute_interval(20.0, 240_000, 0.25, 1.0), 5.0)

    def test_floor(self):
        self.assertEqual(compute_interval(20.0, 400, 1.0, 1.0), 1.0)
        self.assertEqual(compute_interval(0.5, 400, 1.0, 1.0), 0.5)  # floor never above the base

    def test_unknown_span(self):
        self.assertEqual(compute_interval(20.0, 0, 1.0, 1.0), 20.0)


class CollectTest(RecorderBase):
    def test_no_duplicates_no_gaps_over_many_polls(self):
        fw = self.fw(latency_s=0.3)
        rec, code = self.record(Hook(fw), duration=600)
        self.assertEqual(code, EXIT_OK)
        rows = self.db.execute("SELECT seq, t_utc_ms FROM samples WHERE run_id=1 ORDER BY seq").fetchall()
        seqs = [r[0] for r in rows]
        self.assertEqual(seqs, list(range(seqs[0], seqs[-1] + 1)))
        self.assertGreaterEqual(len(seqs), 2900)
        self.assertEqual(len(seqs), len(set(seqs)))
        self.assertEqual(self.gaps(), [])
        # sample wall time = device tick time (response midpoint minus age_ms)
        for seq, t in rows[::97]:
            self.assertAlmostEqual(t, round(T0 * 1000) + seq * 200, delta=2)
        self.assertGreaterEqual(rec.stats["polls"], 25)

    def test_overlapping_responses_are_deduped(self):
        fw = self.fw()

        def drop_since(src, tool, args):
            if args and "since" in args:
                del args["since"]  # source ignores since: always the newest 200

        rec, _ = self.record(Hook(fw, drop_since), duration=300)
        seqs = [s for _, s in self.seqs()]
        self.assertEqual(len(seqs), len(set(seqs)))
        self.assertEqual(seqs, sorted(seqs))
        self.assertGreater(len(seqs), 1000)

    def test_first_poll_has_no_since_then_since_follows(self):
        hook = Hook(self.fw())
        self.record(hook, duration=60)
        polls = [a for t, a in hook.args_log if t == "psu_recent_samples"]
        self.assertNotIn("since", polls[0])
        self.assertEqual(polls[0]["count"], 200)
        self.assertIn("since", polls[1])  # empty first poll (device just booted): since=0
        self.assertGreater(polls[2]["since"], 0)

    def test_time_gap_recorded_for_link_outage(self):
        fw = self.fw()
        fw.add_link_outage(T0 + 30, T0 + 40)
        self.record(Hook(fw), duration=90)
        tg = self.gaps("time")
        self.assertEqual(len(tg), 1)
        self.assertIn("10.", tg[0]["detail"])
        self.assertEqual(self.gaps("dropped"), [])
        seqs = [s for _, s in self.seqs()]
        self.assertEqual(seqs, list(range(seqs[0], seqs[-1] + 1)))  # no seq consumed by the outage


class DroppedTest(RecorderBase):
    def test_dropped_is_recorded_and_recording_continues(self):
        fw = self.fw(capacity=50)  # 10 s of ring
        self.clock.stalls = {6: 30.0}  # recorder unable to poll for 30 s

        rec, _ = self.record(Hook(fw), duration=120, base_poll=5.0)
        d = self.gaps("dropped")
        self.assertEqual(len(d), 1)
        seqs = [s for _, s in self.seqs()]
        missing = sorted(set(range(seqs[0], seqs[-1] + 1)) - set(seqs))
        self.assertGreater(len(missing), 100)
        self.assertIn("dropped=%d" % len(missing), d[0]["detail"])
        self.assertEqual(d[0]["after_seq"], missing[0] - 1)
        # the time hole is described by the 'dropped' gap alone (no duplicate 'time' gap)
        self.assertEqual(self.gaps("time"), [])
        self.assertGreater(seqs[-1], missing[-1] + 100)  # kept recording

    def test_poll_interval_speeds_up_after_drop_then_relaxes(self):
        fw = self.fw(capacity=1200)
        self.clock.stalls = {3: 300.0}  # > 240 s ring span

        rec, _ = self.record(Hook(fw), duration=900, base_poll=40.0)
        self.assertEqual(len(self.gaps("dropped")), 1)
        after = rec.intervals[rec.intervals.index(min(rec.intervals)):]
        self.assertLess(min(rec.intervals), 40.0 * 0.6)
        self.assertGreater(after[-1], min(rec.intervals))  # relaxes again

    def test_default_poll_is_safe_for_the_4_minute_ring_of_firmware_0_3_2(self):
        # firmware 0.3.2 keeps 1200 samples x 200 ms = 240 s; the CLI default poll is 20 s
        span_ms = 1200 * 200
        interval = compute_interval(20.0, span_ms, 1.0, 1.0)
        self.assertEqual(interval, 20.0)
        self.assertLessEqual(interval, 0.6 * span_ms / 1000.0)          # 144 s: the ring can never overflow between polls
        self.assertLess(interval * 7, span_ms / 1000.0)                  # even 6 consecutive missed polls stay inside the ring
        # a longer base poll is shortened to 60 % of the 240 s span, never beyond
        self.assertAlmostEqual(compute_interval(300.0, span_ms, 1.0, 1.0), 144.0)

    def test_no_drop_with_default_poll_on_a_1200_sample_ring_even_after_a_stall(self):
        fw = self.fw(capacity=1200)
        self.clock.stalls = {4: 150.0}   # recorder unable to poll for 150 s: still inside the 240 s ring
        rec, _ = self.record(Hook(fw), duration=900, base_poll=20.0)
        self.assertEqual(self.gaps("dropped"), [])
        seqs = [s for _, s in self.seqs()]
        self.assertEqual(sorted(set(range(seqs[0], seqs[-1] + 1)) - set(seqs)), [])   # contiguous
        self.assertLessEqual(max(rec.intervals), 20.0)

    def test_unreported_seq_jump_is_still_a_gap(self):
        fw = self.fw()

        class Jumpy(Hook):
            def call(self, tool, args=None):
                out = Hook.call(self, tool, args)
                if tool == "psu_recent_samples" and self.n == 3:
                    out = dict(out)
                    out["samples"] = [r for r in out["samples"] if not 4 <= r[0] % 100 <= 6] or out["samples"]
                    out["samples"] = out["samples"][:2] + out["samples"][4:]
                return out

        self.record(Jumpy(fw), duration=60, base_poll=5.0)
        self.assertGreaterEqual(len(self.gaps("dropped")), 1)


class SlowLinkTest(RecorderBase):
    def test_slow_round_trip_is_flagged_but_recorded(self):
        fw = self.fw(latency_s=6.0)
        with self.assertLogs("psu_recorder", "WARNING") as cm:
            self.record(Hook(fw), duration=60)
        self.assertTrue(any("round trip" in m for m in cm.output))
        self.assertGreater(store.count_samples(self.db, 1), 100)


class RebootTest(RecorderBase):
    def test_reboot_creates_new_segment_and_loses_nothing(self):
        fw = self.fw()
        fw.schedule_reboot(T0 + 100)
        rec, _ = self.record(Hook(fw), duration=200)
        segs = store.list_segments(self.db, 1)
        self.assertEqual(len(segs), 2)
        self.assertNotEqual(segs[0]["boot_id"], segs[1]["boot_id"])
        rb = self.gaps("reboot")
        self.assertEqual(len(rb), 1)
        self.assertEqual(rb[0]["segment_id"], segs[1]["id"])
        by_seg = {}
        for seg, seq in self.seqs():
            by_seg.setdefault(seg, []).append(seq)
        s2 = by_seg[segs[1]["id"]]
        self.assertEqual(s2[0], 1)  # new boot recorded from its first sample
        self.assertEqual(s2, list(range(1, len(s2) + 1)))
        self.assertEqual(s2[-1], fw._seq)
        s1 = by_seg[segs[0]["id"]]
        self.assertEqual(s1, list(range(s1[0], s1[-1] + 1)))
        self.assertEqual(self.gaps("dropped"), [])

    def test_two_reboots(self):
        fw = self.fw()
        fw.schedule_reboot(T0 + 50)
        fw.schedule_reboot(T0 + 120)
        self.record(Hook(fw), duration=200)
        self.assertEqual(len(store.list_segments(self.db, 1)), 3)
        self.assertEqual(len(self.gaps("reboot")), 2)


class ErrorHandlingTest(RecorderBase):
    def test_transient_errors_back_off_and_recover(self):
        fw = self.fw()

        def boom(src, tool, args):
            if src.n == 4:
                fw.fail_next(5)

        rec, code = self.record(Hook(fw, boom), duration=200)
        self.assertEqual(code, EXIT_OK)
        self.assertEqual(rec.stats["errors"], 5)
        seqs = [s for _, s in self.seqs()]
        self.assertEqual(seqs, list(range(seqs[0], seqs[-1] + 1)))
        self.assertEqual(self.gaps("dropped"), [])
        self.assertEqual(rec.backoffs[:4], [1.0, 2.0, 4.0, 8.0])

    def test_backoff_resets_after_success(self):
        fw = self.fw()

        def boom(src, tool, args):
            if src.n in (3, 8):
                fw.fail_next(1)

        rec, _ = self.record(Hook(fw, boom), duration=200)
        self.assertEqual(rec.backoffs, [1.0, 1.0])

    def test_status_failure_does_not_stop_recording(self):
        fw = self.fw()

        class NoStatus(Hook):
            def call(self, tool, args=None):
                if tool == "psu_status":
                    raise SourceError("status broken")
                return Hook.call(self, tool, args)

        rec, code = self.record(NoStatus(fw), duration=100)
        self.assertEqual(code, EXIT_OK)
        self.assertEqual(store.get_snapshots(self.db, 1), [])
        self.assertGreater(store.count_samples(self.db, 1), 400)

    def test_auth_error_stops_with_distinct_exit_code_keeping_data(self):
        fw = self.fw()

        def revoke(src, tool, args):
            if src.n == 8:
                raise AuthError("HTTP 401")

        rec, code = self.record(Hook(fw, revoke), duration=300)
        self.assertEqual(code, EXIT_AUTH)
        self.assertGreater(store.count_samples(self.db, 1), 0)
        self.assertIsNotNone(store.get_run(self.db, 1)["ended_utc"])

    def test_never_any_sample_is_exit_no_data(self):
        fw = self.fw()
        fw.fail_next(10_000)
        rec, code = self.record(Hook(fw), duration=60)
        self.assertEqual(code, EXIT_NO_DATA)
        self.assertGreater(rec.stats["errors"], 3)
        self.assertIsNotNone(store.get_run(self.db, 1)["ended_utc"])


class LifecycleTest(RecorderBase):
    def test_status_snapshots_every_30s(self):
        rec, _ = self.record(Hook(self.fw()), duration=100)
        snaps = store.get_snapshots(self.db, 1)
        self.assertGreaterEqual(len(snaps), 3)
        self.assertLessEqual(len(snaps), 6)
        self.assertIn("v_out", snaps[0][1])
        ts = [t for t, _ in snaps]
        self.assertTrue(all(b - a >= 29_000 for a, b in zip(ts, ts[1:])))

    def test_duration_is_respected_and_run_closed(self):
        rec, _ = self.record(Hook(self.fw()), duration=100)
        elapsed = self.clock.now() - T0
        self.assertGreaterEqual(elapsed, 100)
        self.assertLess(elapsed, 125)
        run = store.get_run(self.db, 1)
        self.assertEqual(run["label"], "test")
        self.assertIsNotNone(run["ended_utc"])
        self.assertEqual(run["period_ms"], 200)

    def test_final_poll_collects_the_tail(self):
        fw = self.fw()
        rec, _ = self.record(Hook(fw), duration=100)
        last = max(s for _, s in self.seqs())
        self.assertGreaterEqual(last, fw._seq - 5)  # last poll happens at the end, not up to 20 s before

    def test_stop_event_stops_promptly(self):
        stop = threading.Event()
        fw = self.fw()

        def halt(src, tool, args):
            if src.n == 6:
                stop.set()

        rec = Recorder(Hook(fw, halt), self.db, "t", clock=self.clock, stop=stop, base_poll=20.0)
        code = rec.run()
        self.assertEqual(code, EXIT_OK)
        self.assertLess(self.clock.now() - T0, 200)
        self.assertIsNotNone(store.get_run(self.db, 1)["ended_utc"])

    def test_capped_count_pages_until_caught_up(self):
        fw = self.fw()
        self.clock.stalls = {2: 100.0}  # 500 samples pending, count=200 per page

        rec, _ = self.record(Hook(fw), duration=200)
        seqs = [s for _, s in self.seqs()]
        self.assertEqual(seqs, list(range(seqs[0], seqs[-1] + 1)))
        self.assertEqual(self.gaps("dropped"), [])


if __name__ == "__main__":
    unittest.main()
