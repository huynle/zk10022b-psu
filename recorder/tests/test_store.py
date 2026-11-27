import os
import sqlite3
import tempfile
import unittest

from psu_recorder import store


class StoreTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.path = os.path.join(self.tmp.name, "t.sqlite")
        self.db = store.open_db(self.path)

    def tearDown(self):
        self.db.close()
        self.tmp.cleanup()

    def test_wal_and_tables(self):
        self.assertEqual(self.db.execute("PRAGMA journal_mode").fetchone()[0], "wal")
        names = {r[0] for r in self.db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
        self.assertTrue({"runs", "segments", "samples", "gaps", "status_snapshots"} <= names)

    def test_schema_columns_match_contract(self):
        def cols(t):
            return [r[1] for r in self.db.execute("PRAGMA table_info(%s)" % t)]
        self.assertEqual(cols("runs")[:6], ["id", "label", "started_utc", "ended_utc", "source", "notes"])
        self.assertEqual(cols("segments"), ["id", "run_id", "boot_id", "first_seq", "started_utc"])
        self.assertEqual(cols("samples"),
                         ["run_id", "segment_id", "seq", "t_utc_ms", "age_ms", "v", "i", "p", "flags"])
        self.assertEqual(cols("gaps"), ["id", "run_id", "segment_id", "after_seq", "kind", "detail"])
        self.assertEqual(cols("status_snapshots"), ["id", "run_id", "t_utc_ms", "json"])

    def test_reopen_is_idempotent(self):
        self.db.close()
        self.db = store.open_db(self.path)
        rid = store.create_run(self.db, "x", "2026-01-01T00:00:00Z", "src", "", 200)
        self.db.close()
        self.db = store.open_db(self.path)
        self.assertEqual(store.get_run(self.db, rid)["label"], "x")

    def test_insert_samples_is_idempotent(self):
        rid = store.create_run(self.db, "x", "2026-01-01T00:00:00Z", "src", "", 200)
        seg = store.get_or_create_segment(self.db, rid, "abcd1234", 1, "2026-01-01T00:00:00Z")
        rows = [(1, 1000, 100, 5.0, 1.0, 5.0, 3), (2, 1200, 100, 5.0, 1.0, 5.0, 3)]
        self.assertEqual(store.insert_samples(self.db, rid, seg, rows), 2)
        self.assertEqual(store.insert_samples(self.db, rid, seg, rows), 0)
        self.assertEqual(store.count_samples(self.db, rid), 2)

    def test_segment_reused_for_same_boot_id(self):
        rid = store.create_run(self.db, "x", "t", "src", "", 200)
        a = store.get_or_create_segment(self.db, rid, "aaaa0001", 1, "t")
        b = store.get_or_create_segment(self.db, rid, "aaaa0001", 1, "t")
        c = store.get_or_create_segment(self.db, rid, "bbbb0002", 1, "t")
        self.assertEqual(a, b)
        self.assertNotEqual(a, c)

    def test_gap_kind_is_checked(self):
        rid = store.create_run(self.db, "x", "t", "src", "", 200)
        seg = store.get_or_create_segment(self.db, rid, "aaaa0001", 1, "t")
        store.add_gap(self.db, rid, seg, 5, "dropped", "n=3")
        with self.assertRaises(sqlite3.IntegrityError):
            store.add_gap(self.db, rid, seg, 5, "bogus", "")

    def test_end_run_and_list(self):
        rid = store.create_run(self.db, "x", "2026-01-01T00:00:00Z", "src", "n", 200)
        store.end_run(self.db, rid, "2026-01-01T00:01:00Z")
        runs = store.list_runs(self.db)
        self.assertEqual(len(runs), 1)
        self.assertEqual(runs[0]["ended_utc"], "2026-01-01T00:01:00Z")
        self.assertEqual(runs[0]["period_ms"], 200)

    def test_snapshots(self):
        rid = store.create_run(self.db, "x", "t", "src", "", 200)
        store.add_snapshot(self.db, rid, 5000, {"v_out": 5.0})
        snaps = store.get_snapshots(self.db, rid)
        self.assertEqual(snaps, [(5000, {"v_out": 5.0})])

    def test_resolve_run(self):
        a = store.create_run(self.db, "a", "t", "src", "", 200)
        b = store.create_run(self.db, "b", "t", "src", "", 200)
        self.assertEqual(store.resolve_run(self.db, "latest"), b)
        self.assertEqual(store.resolve_run(self.db, str(a)), a)
        with self.assertRaises(KeyError):
            store.resolve_run(self.db, "99")


if __name__ == "__main__":
    unittest.main()
