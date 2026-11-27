import contextlib
import csv
import io
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

from psu_recorder import cli, store
from psu_recorder.fake import FakeFirmware, RealClock

from .fake_http import FakeHttpServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CANARY = "CANARY-TOKEN-5d2e8b10"


class CliBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.db_path = os.path.join(self.tmp.name, "t.sqlite")

    def run_cli(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = cli.main(list(argv))
        return code, out.getvalue(), err.getvalue()

    def record_fake(self, duration="60", extra=()):
        return self.run_cli("record", "--fake", "--db", self.db_path, "--label", "demo",
                            "--duration", duration, *extra)


class RecordFakeTest(CliBase):
    def test_record_fake_60s(self):
        code, out, err = self.record_fake()
        self.assertEqual(code, 0, err)
        db = store.open_db(self.db_path)
        self.addCleanup(db.close)
        self.assertGreaterEqual(store.count_samples(db, 1), 295)
        self.assertIn("run 1", out)
        self.assertEqual(store.get_run(db, 1)["label"], "demo")
        self.assertGreaterEqual(len(store.get_snapshots(db, 1)), 2)

    def test_fake_scenario_creates_gaps(self):
        code, out, err = self.record_fake("120", ["--fake-scenario", "reboot@60,outage@20-30"])
        self.assertEqual(code, 0, err)
        db = store.open_db(self.db_path)
        self.addCleanup(db.close)
        kinds = sorted(g["kind"] for g in store.list_gaps(db, 1))
        self.assertEqual(kinds, ["reboot", "time"])

    def test_bad_scenario_is_usage_error(self):
        code, out, err = self.record_fake("10", ["--fake-scenario", "explode@3"])
        self.assertEqual(code, 2)

    def test_source_is_required(self):
        code, out, err = self.run_cli("record", "--db", self.db_path, "--label", "x")
        self.assertEqual(code, 2)

    def test_sources_are_exclusive(self):
        code, out, err = self.run_cli("record", "--fake", "--stdio", "cat", "--db", self.db_path, "--label", "x")
        self.assertEqual(code, 2)

    def test_bad_numbers_are_usage_errors(self):
        for bad in (["--duration", "-5"], ["--poll", "0"]):
            code, out, err = self.run_cli("record", "--fake", "--db", self.db_path, "--label", "x", *bad)
            self.assertEqual(code, 2, bad)


class ReportingTest(CliBase):
    def setUp(self):
        CliBase.setUp(self)
        code, _, err = self.record_fake("60")
        self.assertEqual(code, 0, err)

    def test_runs(self):
        code, out, err = self.run_cli("runs", "--db", self.db_path)
        self.assertEqual(code, 0)
        self.assertIn("demo", out)
        self.assertIn("1", out.splitlines()[1])

    def test_summary_text(self):
        code, out, err = self.run_cli("summary", "1", "--db", self.db_path)
        self.assertEqual(code, 0)
        for needle in ("duration", "samples", "min", "peak power", "Wh", "Ah"):
            self.assertIn(needle, out)

    def test_summary_json_and_latest(self):
        code, out, err = self.run_cli("summary", "latest", "--json", "--db", self.db_path)
        self.assertEqual(code, 0)
        data = json.loads(out)
        self.assertEqual(data["run"], 1)
        self.assertGreater(data["energy_wh"], 0)

    def test_unknown_run_is_error(self):
        code, out, err = self.run_cli("summary", "99", "--db", self.db_path)
        self.assertEqual(code, 1)
        self.assertIn("no such run", err)

    def test_export_csv(self):
        path = os.path.join(self.tmp.name, "o.csv")
        code, out, err = self.run_cli("export", "1", "--csv", path, "--db", self.db_path)
        self.assertEqual(code, 0, err)
        with open(path, newline="") as f:
            rows = list(csv.DictReader(f))
        db = store.open_db(self.db_path)
        self.addCleanup(db.close)
        self.assertEqual(len(rows), store.count_samples(db, 1))
        self.assertEqual(list(rows[0]), ["segment_id", "boot_id", "seq", "t_utc_ms", "t_utc", "t_s", "age_ms",
                                         "v_out", "i_out", "p_out", "flags", "output_on", "cc", "fault_code"])
        self.assertEqual(rows[0]["t_s"], "0.000")
        self.assertTrue(rows[0]["t_utc"].endswith("Z"))
        self.assertEqual([int(r["seq"]) for r in rows], sorted(int(r["seq"]) for r in rows))
        self.assertIn(rows[10]["cc"], ("0", "1"))

    def test_plot_svg(self):
        path = os.path.join(self.tmp.name, "o.svg")
        code, out, err = self.run_cli("plot", "1", "--out", path, "--db", self.db_path)
        self.assertEqual(code, 0, err)
        with open(path) as f:
            self.assertTrue(f.read().lstrip().startswith("<?xml"))

    def test_plot_png_without_matplotlib_is_a_clear_error(self):
        with mock.patch("psu_recorder.plot.have_matplotlib", return_value=False):
            code, out, err = self.run_cli("plot", "1", "--out", os.path.join(self.tmp.name, "o.png"),
                                          "--db", self.db_path)
        self.assertEqual(code, 1)
        self.assertIn("matplotlib", err)

    def test_plot_bad_extension(self):
        code, out, err = self.run_cli("plot", "1", "--out", os.path.join(self.tmp.name, "o.txt"),
                                      "--db", self.db_path)
        self.assertEqual(code, 2)


class TokenTest(CliBase):
    """The gateway token must never show up anywhere."""

    def setUp(self):
        CliBase.setUp(self)
        p = mock.patch.dict(os.environ, {"PSU_GATEWAY_TOKEN": CANARY})
        p.start()
        self.addCleanup(p.stop)

    def everything(self, *captured):
        blob = "\n".join(captured)
        for name in os.listdir(self.tmp.name):
            with open(os.path.join(self.tmp.name, name), "rb") as f:
                blob += "\n" + f.read().decode("latin-1")
        return blob

    def test_missing_token_is_config_error(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("PSU_GATEWAY_TOKEN")
            code, out, err = self.run_cli("record", "--url", "https://example.invalid/mcp",
                                          "--db", self.db_path, "--label", "x")
        self.assertEqual(code, 1)
        self.assertIn("PSU_GATEWAY_TOKEN", err)

    def test_successful_http_recording_never_leaks_token(self):
        with FakeHttpServer(CANARY, firmware=FakeFirmware(RealClock())) as srv:
            code, out, err = self.run_cli("record", "--url", srv.url, "--db", self.db_path, "--label", "http",
                                          "--duration", "2", "--poll", "1", "--tool-prefix", "lab-psu_")
            self.assertEqual(code, 0, err)
            self.assertTrue(all(n.startswith("lab-psu_") for n in srv.tool_names()))
        self.run_cli("summary", "1", "--db", self.db_path)
        _, csv_out, _ = self.run_cli("export", "1", "--csv", os.path.join(self.tmp.name, "o.csv"),
                                     "--db", self.db_path)
        self.run_cli("plot", "1", "--out", os.path.join(self.tmp.name, "o.svg"), "--db", self.db_path)
        self.assertNotIn(CANARY, self.everything(out, err, csv_out))
        db = store.open_db(self.db_path)
        self.addCleanup(db.close)
        self.assertGreater(store.count_samples(db, 1), 0)
        self.assertNotIn(CANARY, json.dumps(store.list_runs(db)))

    def test_rejected_token_exits_4_without_echo(self):
        with FakeHttpServer("a-different-token", echo_token_in_errors=True) as srv:
            code, out, err = self.run_cli("record", "--url", srv.url, "--db", self.db_path, "--label", "bad",
                                          "--duration", "5", "--poll", "1")
        self.assertEqual(code, 4)
        self.assertNotIn(CANARY, self.everything(out, err))

    def test_log_records_never_contain_token(self):
        import logging
        records = []

        class H(logging.Handler):
            def emit(self, rec):
                records.append(rec.getMessage())

        h = H()
        logging.getLogger("psu_recorder").addHandler(h)
        self.addCleanup(logging.getLogger("psu_recorder").removeHandler, h)
        with FakeHttpServer("other", echo_token_in_errors=True) as srv:
            self.run_cli("record", "--url", srv.url, "--db", self.db_path, "--label", "bad",
                         "--duration", "3", "--poll", "1")
        self.assertTrue(records)
        self.assertNotIn(CANARY, "\n".join(records))


class SignalTest(CliBase):
    def test_sigint_stops_cleanly_and_closes_the_run(self):
        env = dict(os.environ, PYTHONPATH=ROOT)
        srv = "%s %s" % (sys.executable, os.path.join(HERE, "fake_mcp_server.py"))
        p = subprocess.Popen([sys.executable, "-m", "psu_recorder", "record", "--stdio", srv,
                              "--db", self.db_path, "--label", "sig", "--poll", "1"],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(3.0)
        p.send_signal(signal.SIGINT)
        out, err = p.communicate(timeout=20)
        self.assertEqual(p.returncode, 0, err)
        db = store.open_db(self.db_path)
        self.addCleanup(db.close)
        run = store.get_run(db, 1)
        self.assertIsNotNone(run["ended_utc"])
        self.assertGreater(store.count_samples(db, 1), 5)


if __name__ == "__main__":
    unittest.main()
