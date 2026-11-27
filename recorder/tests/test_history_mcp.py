import hashlib
import json
import os
import subprocess
import sys
import tempfile
import unittest

import psu_history_mcp as hm
from psu_recorder import store

BASE = 1_800_000_000_000
HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(os.path.dirname(HERE), "psu_history_mcp.py")


def call(srv, name, args=None, mid=1):
    return srv.handle({"jsonrpc": "2.0", "id": mid, "method": "tools/call",
                       "params": {"name": name, "arguments": args if args is not None else {}}})


class HistoryBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = os.path.join(self.tmp.name, "h.sqlite")
        db = store.open_db(self.path)
        rid = store.create_run(db, "charge A", "2026-01-01T00:00:00Z", "fake", "n", 200)
        seg = store.get_or_create_segment(db, rid, "aaaaaaaa", 1, "t")
        rows = []
        for k in range(5000):  # 1000 s
            i = 1.0 if k != 3333 else 4.75       # one narrow spike
            v = 4.0 if k != 4444 else 0.25       # one narrow dip
            rows.append((k + 1, BASE + k * 200, 0, v, i, v * i, 3 if k < 1000 else 1))
        store.insert_samples(db, rid, seg, rows)
        store.add_gap(db, rid, seg, 2000, "time", "gap=1.0 s")
        store.end_run(db, rid, "2026-01-01T00:17:00Z")
        db.close()
        self.srv = hm.HistoryServer(self.path)

    @staticmethod
    def payload(resp):
        return resp["result"]["structuredContent"]


class ProtocolTest(HistoryBase):
    def test_initialize_and_ping(self):
        r = self.srv.handle({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                             "params": {"protocolVersion": "2025-03-26"}})
        self.assertEqual(r["result"]["protocolVersion"], "2025-03-26")
        self.assertIn("tools", r["result"]["capabilities"])
        r = self.srv.handle({"jsonrpc": "2.0", "id": 2, "method": "initialize", "params": {"protocolVersion": "x"}})
        self.assertEqual(r["result"]["protocolVersion"], "2025-06-18")
        self.assertEqual(self.srv.handle({"jsonrpc": "2.0", "id": 3, "method": "ping"})["result"], {})

    def test_notification_gets_no_response(self):
        self.assertIsNone(self.srv.handle({"jsonrpc": "2.0", "method": "notifications/initialized"}))

    def test_unknown_method(self):
        r = self.srv.handle({"jsonrpc": "2.0", "id": 4, "method": "resources/list"})
        self.assertEqual(r["error"]["code"], -32601)

    def test_tools_list_schemas_and_annotations(self):
        tools = self.srv.handle({"jsonrpc": "2.0", "id": 5, "method": "tools/list"})["result"]["tools"]
        self.assertEqual([t["name"] for t in tools],
                         ["psu_history_runs", "psu_history_summary", "psu_history_samples"])
        for t in tools:
            self.assertTrue(t["annotations"]["readOnlyHint"])
            self.assertFalse(t["annotations"]["openWorldHint"])
            self.assertEqual(t["inputSchema"]["type"], "object")
            self.assertFalse(t["inputSchema"]["additionalProperties"])
            self.assertTrue(t["description"])
        by = {t["name"]: t["inputSchema"] for t in tools}
        self.assertEqual(by["psu_history_summary"]["required"], ["run"])
        s = by["psu_history_samples"]
        self.assertEqual(s["required"], ["run"])
        self.assertEqual(s["properties"]["max_points"]["maximum"], 500)
        self.assertEqual(s["properties"]["max_points"]["minimum"], 1)
        self.assertEqual(s["properties"]["run"]["type"], "integer")
        self.assertIn("from_s", s["properties"])
        self.assertIn("to_s", s["properties"])

    def test_bad_params_are_jsonrpc_errors(self):
        for name, args in (("psu_history_summary", {}), ("psu_history_summary", {"run": "1"}),
                           ("psu_history_summary", {"run": True}),
                           ("psu_history_runs", {"x": 1}), ("psu_history_samples", {"run": 1, "bogus": 1}),
                           ("psu_history_samples", {"run": 1, "max_points": 1.5}), ("nope", {})):
            r = call(self.srv, name, args)
            self.assertEqual(r["error"]["code"], -32602, (name, args))

    def test_range_violations_are_tool_errors_not_clamped(self):
        for args in ({"run": 1, "max_points": 501}, {"run": 1, "max_points": 0},
                     {"run": 1, "from_s": -1}, {"run": 1, "from_s": 10, "to_s": 5}):
            r = call(self.srv, "psu_history_samples", args)
            self.assertTrue(r["result"]["isError"], args)
            self.assertEqual(self.payload(r)["code"], "invalid_argument")

    def test_unknown_run_is_tool_error(self):
        r = call(self.srv, "psu_history_summary", {"run": 42})
        self.assertTrue(r["result"]["isError"])
        self.assertEqual(self.payload(r)["code"], "not_found")

    def test_missing_database_is_tool_error(self):
        srv = hm.HistoryServer(os.path.join(self.tmp.name, "nope.sqlite"))
        r = call(srv, "psu_history_runs")
        self.assertTrue(r["result"]["isError"])
        self.assertEqual(self.payload(r)["code"], "db_unavailable")


class ToolsTest(HistoryBase):
    def test_runs(self):
        p = self.payload(call(self.srv, "psu_history_runs"))
        self.assertEqual(len(p["runs"]), 1)
        run = p["runs"][0]
        self.assertEqual((run["id"], run["label"], run["samples"], run["gaps"]), (1, "charge A", 5000, 1))

    def test_text_content_mirrors_structured(self):
        r = call(self.srv, "psu_history_runs")
        self.assertEqual(json.loads(r["result"]["content"][0]["text"]), self.payload(r))

    def test_summary(self):
        p = self.payload(call(self.srv, "psu_history_summary", {"run": 1}))
        self.assertEqual(p["samples"], 5000)
        self.assertAlmostEqual(p["i"]["max"], 4.75)
        self.assertAlmostEqual(p["v"]["min"], 0.25)
        self.assertAlmostEqual(p["span_s"], 999.8, places=3)
        self.assertIn("energy_wh", p)

    def test_samples_downsampled_keeps_extremes(self):
        p = self.payload(call(self.srv, "psu_history_samples", {"run": 1, "max_points": 100}))
        self.assertLessEqual(p["returned"], 100)
        self.assertTrue(p["downsampled"])
        self.assertEqual(p["total_in_range"], 5000)
        self.assertEqual(p["columns"], ["segment", "seq", "t_s", "v", "i", "p", "flags"])
        ii = p["columns"].index("i")
        vi = p["columns"].index("v")
        self.assertEqual(max(r[ii] for r in p["rows"]), 4.75)
        self.assertEqual(min(r[vi] for r in p["rows"]), 0.25)
        ts = [r[2] for r in p["rows"]]
        self.assertEqual(ts, sorted(ts))
        self.assertEqual(p["rows"][0][2], 0.0)

    def test_samples_default_and_max_cap(self):
        p = self.payload(call(self.srv, "psu_history_samples", {"run": 1}))
        self.assertLessEqual(p["returned"], 200)
        p = self.payload(call(self.srv, "psu_history_samples", {"run": 1, "max_points": 500}))
        self.assertLessEqual(p["returned"], 500)
        self.assertGreater(p["returned"], 200)

    def test_time_window(self):
        p = self.payload(call(self.srv, "psu_history_samples", {"run": 1, "from_s": 100, "to_s": 110,
                                                                "max_points": 500}))
        self.assertFalse(p["downsampled"])
        self.assertEqual(p["returned"], 51)  # 100.0 .. 110.0 s inclusive at 5 Hz
        self.assertGreaterEqual(p["rows"][0][2], 100.0)
        self.assertLessEqual(p["rows"][-1][2], 110.0)
        self.assertEqual(p["gaps"], [])

    def test_gaps_reported_within_window(self):
        p = self.payload(call(self.srv, "psu_history_samples", {"run": 1, "from_s": 390, "to_s": 410}))
        self.assertEqual([g["kind"] for g in p["gaps"]], ["time"])

    def test_small_run_not_downsampled(self):
        p = self.payload(call(self.srv, "psu_history_samples", {"run": 1, "from_s": 0, "to_s": 5}))
        self.assertFalse(p["downsampled"])

    def test_database_is_never_modified(self):
        def digest():
            h = hashlib.sha256()
            with open(self.path, "rb") as f:
                h.update(f.read())
            return h.hexdigest()

        before = digest()
        for name, args in (("psu_history_runs", {}), ("psu_history_summary", {"run": 1}),
                           ("psu_history_samples", {"run": 1})):
            call(self.srv, name, args)
        self.assertEqual(before, digest())

    def test_sees_data_written_after_server_start(self):
        db = store.open_db(self.path)
        store.create_run(db, "second", "t", "fake", "", 200)
        db.close()
        p = self.payload(call(self.srv, "psu_history_runs"))
        self.assertEqual(len(p["runs"]), 2)


class StdioEndToEnd(HistoryBase):
    def test_script_over_stdio(self):
        msgs = [{"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18"}},
                {"jsonrpc": "2.0", "method": "notifications/initialized"},
                {"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                 "params": {"name": "psu_history_runs", "arguments": {}}}]
        inp = "\n".join(json.dumps(m) for m in msgs) + "\nnot json\n[1,2]\n"
        p = subprocess.run([sys.executable, SCRIPT, "--db", self.path], input=inp, capture_output=True,
                           text=True, timeout=30)
        self.assertEqual(p.returncode, 0, p.stderr)
        lines = [json.loads(x) for x in p.stdout.splitlines()]
        self.assertEqual([m.get("id") for m in lines], [1, 2, None, None])
        self.assertEqual(lines[1]["result"]["structuredContent"]["runs"][0]["label"], "charge A")
        self.assertEqual(lines[2]["error"]["code"], -32700)
        self.assertEqual(lines[3]["error"]["code"], -32600)


if __name__ == "__main__":
    unittest.main()
