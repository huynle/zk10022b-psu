import os
import tempfile
import unittest

from psu_recorder import analysis, store


def pts(seg, t0_ms, n, dt_ms, vf, if_):
    return [(seg, t0_ms + k * dt_ms, vf(k * dt_ms / 1000.0), if_(k * dt_ms / 1000.0)) for k in range(n)]


class IntegrateTest(unittest.TestCase):
    def test_constant_current_exact(self):
        # 60 s, 5 V, 1 A -> 0.08333 Wh, 0.016667 Ah
        r = analysis.integrate(pts(1, 0, 301, 200, lambda t: 5.0, lambda t: 1.0), 200)
        self.assertAlmostEqual(r["charge_ah"], 60 / 3600.0, places=9)
        self.assertAlmostEqual(r["energy_wh"], 5 * 60 / 3600.0, places=9)
        self.assertAlmostEqual(r["integrated_s"], 60.0, places=6)
        self.assertEqual(r["skipped_gaps"], 0)

    def test_current_ramp_exact(self):
        # I = 0.02 t over 60 s at 10 V: Q = 0.5*0.02*3600 = 36 As = 0.01 Ah; E = 0.1 Wh
        r = analysis.integrate(pts(1, 0, 301, 200, lambda t: 10.0, lambda t: 0.02 * t), 200)
        self.assertAlmostEqual(r["charge_ah"], 0.01, places=9)
        self.assertAlmostEqual(r["energy_wh"], 0.1, places=9)

    def test_both_ramps_within_trapezoid_error(self):
        # V = 1 + 0.1 t, I = 0.01 t: integral of V*I over 0..60 = 90 Ws = 0.025 Wh
        r = analysis.integrate(pts(1, 0, 301, 200, lambda t: 1 + 0.1 * t, lambda t: 0.01 * t), 200)
        self.assertAlmostEqual(r["energy_wh"], 0.025, delta=0.025 * 1e-3)

    def test_gap_larger_than_3x_period_is_skipped(self):
        a = pts(1, 0, 51, 200, lambda t: 5.0, lambda t: 1.0)          # 0..10 s
        b = pts(1, 20_000, 51, 200, lambda t: 5.0, lambda t: 1.0)     # 20..30 s
        r = analysis.integrate(a + b, 200)
        self.assertAlmostEqual(r["charge_ah"], 20 / 3600.0, places=9)
        self.assertEqual(r["skipped_gaps"], 1)
        self.assertAlmostEqual(r["skipped_s"], 10.0, places=6)

    def test_boundary_exactly_3x_period_is_integrated(self):
        s = [(1, 0, 5.0, 1.0), (1, 600, 5.0, 1.0), (1, 1201, 5.0, 1.0)]
        r = analysis.integrate(s, 200)
        self.assertAlmostEqual(r["integrated_s"], 0.6, places=6)
        self.assertEqual(r["skipped_gaps"], 1)

    def test_never_integrates_across_segments(self):
        a = pts(1, 0, 6, 200, lambda t: 5.0, lambda t: 1.0)          # 1 s
        b = pts(2, 1200, 6, 200, lambda t: 5.0, lambda t: 1.0)       # starts 200 ms after a ended
        r = analysis.integrate(a + b, 200)
        self.assertAlmostEqual(r["integrated_s"], 2.0, places=6)
        self.assertEqual(r["skipped_gaps"], 0)

    def test_non_monotonic_time_contributes_nothing(self):
        r = analysis.integrate([(1, 1000, 5.0, 1.0), (1, 900, 5.0, 1.0), (1, 1100, 5.0, 1.0)], 200)
        self.assertGreaterEqual(r["integrated_s"], 0.0)
        self.assertLessEqual(r["integrated_s"], 0.2 + 1e-9)

    def test_empty_and_single(self):
        self.assertEqual(analysis.integrate([], 200)["energy_wh"], 0.0)
        self.assertEqual(analysis.integrate([(1, 0, 5.0, 1.0)], 200)["charge_ah"], 0.0)


class DownsampleTest(unittest.TestCase):
    def make(self, n=10000):
        rows = []
        for k in range(n):
            v = 5.0
            i = 1.0
            if k == 1234:
                i = 4.9      # spike
            if k == 7777:
                v = 0.3      # dip
            rows.append((k, k * 200, v, i, v * i))
        return rows

    def test_small_input_unchanged(self):
        rows = self.make(100)
        self.assertEqual(analysis.downsample(rows, 500, (2, 3, 4)), rows)

    def test_peaks_survive_and_bounded(self):
        rows = self.make()
        out = analysis.downsample(rows, 500, (2, 3, 4))
        self.assertLessEqual(len(out), 500)
        self.assertGreater(len(out), 100)
        self.assertEqual(max(r[3] for r in out), 4.9)
        self.assertEqual(min(r[2] for r in out), 0.3)
        self.assertEqual(out[0], rows[0])
        self.assertEqual(out[-1], rows[-1])
        self.assertEqual([r[0] for r in out], sorted(r[0] for r in out))
        self.assertEqual(len({r[0] for r in out}), len(out))

    def test_tiny_budget(self):
        out = analysis.downsample(self.make(1000), 2, (2, 3))
        self.assertLessEqual(len(out), 2)


class SummaryTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.db = store.open_db(os.path.join(self.tmp.name, "t.sqlite"))
        self.addCleanup(self.tmp.cleanup)
        self.addCleanup(self.db.close)

    def make_run(self):
        rid = store.create_run(self.db, "demo", "2026-01-01T00:00:00Z", "fake", "", 200)
        s1 = store.get_or_create_segment(self.db, rid, "aaaaaaaa", 1, "2026-01-01T00:00:00Z")
        s2 = store.get_or_create_segment(self.db, rid, "bbbbbbbb", 1, "2026-01-01T00:02:00Z")
        base = 1_800_000_000_000
        rows1 = [(k + 1, base + k * 200, 0, 5.0, 1.0 + (0.5 if k == 100 else 0), 5.0, 3 if k < 150 else 1)
                 for k in range(301)]
        rows2 = [(k + 1, base + 120_000 + k * 200, 0, 12.0, 2.0, 24.0, 1) for k in range(51)]
        store.insert_samples(self.db, rid, s1, rows1)
        store.insert_samples(self.db, rid, s2, rows2)
        store.add_gap(self.db, rid, s2, 0, "reboot", "boot_id aaaaaaaa -> bbbbbbbb")
        store.add_gap(self.db, rid, s1, 120, "dropped", "n=7")
        store.add_snapshot(self.db, rid, base, {"v_out": 5.0})
        store.end_run(self.db, rid, "2026-01-01T00:02:10Z")
        return rid

    def test_summary_numbers(self):
        rid = self.make_run()
        s = analysis.run_summary(self.db, rid)
        self.assertEqual(s["samples"], 352)
        self.assertEqual(s["segments"], 2)
        self.assertEqual(s["gaps"], {"dropped": 1, "time": 0, "reboot": 1})
        self.assertAlmostEqual(s["v"]["min"], 5.0)
        self.assertAlmostEqual(s["v"]["max"], 12.0)
        self.assertAlmostEqual(s["i"]["max"], 2.0)
        self.assertAlmostEqual(s["peak_power_w"], 24.0)
        self.assertAlmostEqual(s["span_s"], 130.0, places=3)
        # segment 1: 60 s at 5 V, ~1 A (+0.5 A at one sample), segment 2: 10 s at 12 V, 2 A
        self.assertAlmostEqual(s["integrated_s"], 70.0, places=3)
        self.assertAlmostEqual(s["skipped_s"], 0.0, places=3)  # reboot gap is a segment break, not skipped time
        self.assertAlmostEqual(s["charge_ah"], (60 * 1.0 + 0.2 * 0.5 + 20) / 3600.0, places=6)
        self.assertAlmostEqual(s["period_ms"], 200)

    def test_text_mentions_key_facts(self):
        rid = self.make_run()
        txt = analysis.format_summary(analysis.run_summary(self.db, rid))
        for needle in ("demo", "samples", "Wh", "Ah", "peak power", "reboot", "dropped"):
            self.assertIn(needle, txt)

    def test_text_says_when_integration_skipped_gaps(self):
        rid = store.create_run(self.db, "g", "t", "fake", "", 200)
        seg = store.get_or_create_segment(self.db, rid, "aaaaaaaa", 1, "t")
        rows = [(k + 1, k * 200, 0, 5.0, 1.0, 5.0, 1) for k in range(10)]
        rows += [(k + 11, 60_000 + k * 200, 0, 5.0, 1.0, 5.0, 1) for k in range(10)]
        store.insert_samples(self.db, rid, seg, rows)
        s = analysis.run_summary(self.db, rid)
        self.assertEqual(s["skipped_gaps"], 1)
        self.assertIn("skipped", analysis.format_summary(s))

    def test_cc_periods(self):
        rid = self.make_run()
        periods = analysis.cc_periods(self.db, rid)
        self.assertEqual(len(periods), 1)
        t0, t1 = periods[0]
        self.assertEqual(t0, 1_800_000_000_000)
        self.assertEqual(t1, 1_800_000_000_000 + 149 * 200)

    def test_empty_run_summary(self):
        rid = store.create_run(self.db, "empty", "t", "fake", "", 200)
        s = analysis.run_summary(self.db, rid)
        self.assertEqual(s["samples"], 0)
        self.assertIn("no samples", analysis.format_summary(s))


if __name__ == "__main__":
    unittest.main()
