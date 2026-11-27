import re
import unittest

from psu_recorder.errors import SourceError, ToolError
from psu_recorder.fake import FakeFirmware, VirtualClock, constant_profile


def make(**kw):
    clock = VirtualClock(1_800_000_000.0)
    fw = FakeFirmware(clock, **kw)
    return clock, fw


class FakeContractTest(unittest.TestCase):
    def test_row_shape_and_envelope(self):
        clock, fw = make()
        clock.advance(10.0)
        r = fw.call("psu_recent_samples", {"count": 5})
        self.assertEqual(set(r), {"boot_id", "period_ms", "latest_seq", "oldest_seq", "dropped", "samples"})
        self.assertRegex(r["boot_id"], r"^[0-9a-f]{8}$")
        self.assertEqual(r["period_ms"], 200)
        self.assertEqual(r["latest_seq"], 50)
        self.assertEqual(len(r["samples"]), 5)
        seq, age, v, i, p, flags = r["samples"][-1]
        self.assertEqual(seq, 50)
        self.assertEqual(age, 0)  # the tick at exactly now
        self.assertEqual((v, i, p, flags), (5.0, 1.0, 5.0, 1))

    def test_without_since_newest_oldest_first_and_step(self):
        clock, fw = make()
        clock.advance(10.0)
        r = fw.call("psu_recent_samples", {"count": 5, "step": 2})
        self.assertEqual([s[0] for s in r["samples"]], [42, 44, 46, 48, 50])
        ages = [s[1] for s in r["samples"]]
        self.assertEqual(ages, sorted(ages, reverse=True))

    def test_since_returns_newer_oldest_first_limited_by_count(self):
        clock, fw = make()
        clock.advance(10.0)
        r = fw.call("psu_recent_samples", {"since": 0, "count": 10})
        self.assertEqual([s[0] for s in r["samples"]], list(range(1, 11)))
        self.assertEqual(r["dropped"], 0)
        r = fw.call("psu_recent_samples", {"since": 45, "count": 200})
        self.assertEqual([s[0] for s in r["samples"]], [46, 47, 48, 49, 50])
        r = fw.call("psu_recent_samples", {"since": 50, "count": 200})
        self.assertEqual(r["samples"], [])

    def test_dropped_when_ring_overwritten(self):
        clock, fw = make(capacity=50)
        clock.advance(20.0)  # 100 samples, ring keeps 51..100
        r = fw.call("psu_recent_samples", {"since": 10, "count": 200})
        self.assertEqual(r["oldest_seq"], 51)
        self.assertEqual(r["latest_seq"], 100)
        self.assertEqual(r["dropped"], 40)  # oldest_seq - since - 1
        self.assertEqual(r["samples"][0][0], 51)

    def test_since_beyond_latest_returns_newest_no_drop(self):
        clock, fw = make()
        clock.advance(10.0)
        r = fw.call("psu_recent_samples", {"since": 9999, "count": 3})
        self.assertEqual(r["dropped"], 0)
        self.assertEqual([s[0] for s in r["samples"]], [48, 49, 50])

    def test_reboot_changes_boot_id_and_restarts_seq(self):
        clock, fw = make()
        fw.schedule_reboot(1_800_000_000.0 + 10.0)
        clock.advance(8.0)
        a = fw.call("psu_recent_samples", {})
        clock.advance(6.0)  # reboot at +10, 4 s of new samples
        b = fw.call("psu_recent_samples", {})
        self.assertNotEqual(a["boot_id"], b["boot_id"])
        self.assertEqual(a["latest_seq"], 40)
        self.assertEqual(b["latest_seq"], 20)
        self.assertEqual(b["samples"][0][0], 1)

    def test_link_outage_consumes_no_seq_but_shows_time_gap(self):
        clock, fw = make()
        base = 1_800_000_000.0
        fw.add_link_outage(base + 5.0, base + 8.0)
        clock.advance(10.0)
        r = fw.call("psu_recent_samples", {"count": 200})
        seqs = [s[0] for s in r["samples"]]
        self.assertEqual(seqs, list(range(1, len(seqs) + 1)))
        self.assertLess(len(seqs), 50)
        ages = {s[0]: s[1] for s in r["samples"]}
        jumps = [ages[k] - ages[k + 1] for k in range(1, len(seqs))]
        self.assertGreater(max(jumps), 2500)

    def test_latency_age_is_relative_to_response_build(self):
        clock, fw = make(latency_s=1.0)
        clock.advance(10.0)
        t0 = clock.now()
        r = fw.call("psu_recent_samples", {"count": 1})
        self.assertAlmostEqual(clock.now() - t0, 1.0)
        # response built at t0+0.5 s; newest tick is t0+0.4 s -> age 100 ms
        self.assertEqual(r["samples"][0][1], 100)

    def test_fail_next_raises_source_error_then_recovers(self):
        clock, fw = make()
        fw.fail_next(2)
        for _ in range(2):
            with self.assertRaises(SourceError):
                fw.call("psu_status", {})
        self.assertIn("v_out", fw.call("psu_status", {}))

    def test_bad_arguments_are_tool_errors(self):
        _, fw = make()
        with self.assertRaises(ToolError):
            fw.call("psu_recent_samples", {"count": 201})
        with self.assertRaises(ToolError):
            fw.call("psu_recent_samples", {"since": -1})
        with self.assertRaises(ToolError):
            fw.call("nope", {})

    def test_status_reflects_profile(self):
        clock, fw = make(profile=constant_profile(12.0, 2.0, 3))
        clock.advance(1.0)
        s = fw.call("psu_status", {})
        self.assertEqual((s["v_out"], s["i_out"], s["output_on"]), (12.0, 2.0, True))
        self.assertEqual(s["mode"], "CC")

    def test_rpc_envelope(self):
        clock, fw = make()
        clock.advance(2.0)
        resp = fw.handle_rpc({"jsonrpc": "2.0", "id": 7, "method": "tools/call",
                              "params": {"name": "psu_recent_samples", "arguments": {"count": 2}}})
        self.assertEqual(resp["id"], 7)
        self.assertFalse(resp["result"].get("isError", False))
        self.assertEqual(resp["result"]["structuredContent"]["latest_seq"], 10)
        self.assertIsNone(fw.handle_rpc({"jsonrpc": "2.0", "method": "notifications/initialized"}))
        resp = fw.handle_rpc({"jsonrpc": "2.0", "id": 8, "method": "tools/call",
                              "params": {"name": "psu_recent_samples", "arguments": {"count": 999}}})
        self.assertTrue(resp["result"]["isError"])
        resp = fw.handle_rpc({"jsonrpc": "2.0", "id": 9, "method": "bogus"})
        self.assertEqual(resp["error"]["code"], -32601)


if __name__ == "__main__":
    unittest.main()
