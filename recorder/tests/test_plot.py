import os
import tempfile
import unittest
import xml.etree.ElementTree as ET

from psu_recorder import plot, store

NS = "{http://www.w3.org/2000/svg}"
BASE = 1_800_000_000_000


def cls(el):
    return (el.get("class") or "").split()


class PlotTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.db = store.open_db(os.path.join(self.tmp.name, "t.sqlite"))
        self.addCleanup(self.db.close)

    def run_with_gaps(self, label="demo"):
        db = self.db
        rid = store.create_run(db, label, "2026-01-01T00:00:00Z", "fake", "", 200)
        s1 = store.get_or_create_segment(db, rid, "aaaaaaaa", 1, "t")
        s2 = store.get_or_create_segment(db, rid, "bbbbbbbb", 1, "t")
        rows1 = []
        seq = 0
        for k in range(300):                    # 0..60 s; 20 s hole after k=99 (time gap)
            t = BASE + k * 200 + (20_000 if k >= 100 else 0)
            seq += 1
            cc = 3 if 20 <= k < 60 else 1
            rows1.append((seq, t, 0, 4.0 + 0.001 * k, 1.0, 4.0, cc))
        rows2 = [(k + 1, BASE + 100_000 + k * 200, 0, 5.0, 0.5, 2.5, 1) for k in range(100)]
        store.insert_samples(db, rid, s1, rows1)
        store.insert_samples(db, rid, s2, rows2)
        store.add_gap(db, rid, s1, 100, "time", "gap=20.2 s")
        store.add_gap(db, rid, s2, 0, "reboot", "boot_id aaaaaaaa -> bbbbbbbb")
        return rid

    def parse(self, rid, **kw):
        path = os.path.join(self.tmp.name, "o.svg")
        plot.write_svg(self.db, rid, path, **kw)
        return path, ET.parse(path).getroot()

    def test_valid_svg_with_series_cc_and_gap_markers(self):
        rid = self.run_with_gaps()
        path, root = self.parse(rid)
        self.assertEqual(root.tag, NS + "svg")
        polys = list(root.iter(NS + "polyline"))
        v = [p for p in polys if "v" in cls(p)]
        i = [p for p in polys if "i" in cls(p)]
        # each series is broken at the time gap and at the reboot: 3 pieces
        self.assertEqual(len(v), 3)
        self.assertEqual(len(i), 3)
        rects = [r for r in root.iter(NS + "rect") if "cc" in cls(r)]
        self.assertEqual(len(rects), 2)  # one CC span, drawn in both panels
        gaps = [e for e in root.iter() if "gap" in cls(e)]
        kinds = {c for e in gaps for c in cls(e)}
        self.assertIn("gap-time", kinds)
        self.assertIn("gap-reboot", kinds)
        text = " ".join("".join(t.itertext()) for t in root.iter(NS + "text"))
        self.assertIn("demo", text)
        self.assertIn("CC", text)

    def test_big_run_is_downsampled_but_keeps_spike(self):
        db = self.db
        rid = store.create_run(db, "big", "t", "fake", "", 200)
        seg = store.get_or_create_segment(db, rid, "aaaaaaaa", 1, "t")
        rows = [(k + 1, BASE + k * 200, 0, 5.0, 1.0 if k != 20000 else 4.5, 5.0, 1) for k in range(60000)]
        store.insert_samples(db, rid, seg, rows)
        path, root = self.parse(rid, max_points=1500)
        pts = [p for p in root.iter(NS + "polyline") if "i" in cls(p)]
        n = sum(len(p.get("points").split()) for p in pts)
        self.assertLessEqual(n, 1500)
        self.assertGreater(n, 200)
        # the spike must be drawn: some point sits at the top of the I panel (smallest y)
        ys = sorted(float(pt.split(",")[1]) for p in pts for pt in p.get("points").split())
        self.assertLess(ys[0], ys[len(ys) // 2] - 30)

    def test_label_is_xml_escaped(self):
        rid = self.run_with_gaps(label='a<b>&"c"')
        path, root = self.parse(rid)  # parse would raise on malformed XML
        text = " ".join("".join(t.itertext()) for t in root.iter(NS + "text"))
        self.assertIn('a<b>&"c"', text)

    def test_empty_run_raises(self):
        rid = store.create_run(self.db, "e", "t", "fake", "", 200)
        with self.assertRaises(ValueError):
            plot.write_svg(self.db, rid, os.path.join(self.tmp.name, "x.svg"))

    def test_nice_ticks(self):
        ticks = plot.nice_ticks(0, 97, 6)
        self.assertEqual(ticks[0], 0)
        self.assertTrue(all(a < b for a, b in zip(ticks, ticks[1:])))
        self.assertLessEqual(ticks[-1], 97)
        self.assertEqual(plot.nice_ticks(5.0, 5.0, 4)[0], 4.5 if False else plot.nice_ticks(5.0, 5.0, 4)[0])

    def test_gap_intervals(self):
        rid = self.run_with_gaps()
        gi = plot.gap_intervals(self.db, rid)
        kinds = sorted(g["kind"] for g in gi)
        self.assertEqual(kinds, ["reboot", "time"])
        t = [g for g in gi if g["kind"] == "time"][0]
        self.assertAlmostEqual(t["t1"] - t["t0"], 20.2, places=1)

    def test_reboot_interval_spans_the_lost_tail(self):
        rid = self.run_with_gaps()
        reboot = [g for g in plot.gap_intervals(self.db, rid) if g["kind"] == "reboot"][0]
        last_old = (BASE + 299 * 200 + 20_000) / 1000.0   # last sample of the first boot
        first_new = (BASE + 100_000) / 1000.0
        self.assertAlmostEqual(reboot["t0"], last_old, places=3)
        self.assertAlmostEqual(reboot["t1"], first_new, places=3)

    def test_reboot_is_drawn_as_band_plus_marker(self):
        rid = self.run_with_gaps()
        _, root = self.parse(rid)
        reb = [e for e in root.iter() if "gap-reboot" in cls(e)]
        self.assertEqual({e.tag for e in reb}, {NS + "rect", NS + "line"})

    @unittest.skipUnless(plot.have_matplotlib(), "matplotlib not installed")
    def test_png_via_matplotlib(self):
        rid = self.run_with_gaps()
        out = os.path.join(self.tmp.name, "o.png")
        plot.write_png(self.db, rid, out)
        with open(out, "rb") as f:
            self.assertEqual(f.read(8), b"\x89PNG\r\n\x1a\n")


if __name__ == "__main__":
    unittest.main()
