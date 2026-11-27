import os
import sys
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer
from unittest import mock

from psu_recorder.errors import AuthError, ConfigError, SourceError, ToolError
from psu_recorder.source import HttpMcpSource, StdioMcpSource, parse_tool_result

from .fake_http import FakeHttpServer

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = [sys.executable, os.path.join(HERE, "fake_mcp_server.py")]
CANARY = "CANARY-TOKEN-9f3a1c77"


def _h(headers, name):
    for k, v in headers.items():
        if k.lower() == name.lower():
            return v
    return None


class ParseToolResultTest(unittest.TestCase):
    def test_structured_preferred(self):
        r = {"content": [{"type": "text", "text": "{\"a\":1}"}], "structuredContent": {"a": 2}}
        self.assertEqual(parse_tool_result(r), {"a": 2})

    def test_json_text_fallback(self):
        self.assertEqual(parse_tool_result({"content": [{"type": "text", "text": "{\"a\":1}"}]}), {"a": 1})

    def test_non_json_text_is_wrapped(self):
        self.assertEqual(parse_tool_result({"content": [{"type": "text", "text": "hello"}]}),
                         {"text": "hello"})

    def test_is_error(self):
        r = {"isError": True, "structuredContent": {"error": "bad", "code": "over_cap"},
             "content": [{"type": "text", "text": "x"}]}
        with self.assertRaises(ToolError) as cm:
            parse_tool_result(r)
        self.assertEqual(cm.exception.code, "over_cap")
        self.assertIn("bad", str(cm.exception))

    def test_empty_is_source_error(self):
        with self.assertRaises(SourceError):
            parse_tool_result({"content": []})


class StdioSourceTest(unittest.TestCase):
    def make(self, env=None, **kw):
        src = StdioMcpSource(SERVER, env=dict(os.environ, **(env or {})), **kw)
        self.addCleanup(src.close)
        return src

    def test_handshake_then_call(self):
        src = self.make()
        s = src.call("psu_status", {})
        self.assertIn("v_out", s)
        r = src.call("psu_recent_samples", {"count": 3})
        self.assertEqual(r["period_ms"], 200)

    def test_string_command_is_split(self):
        src = StdioMcpSource("%s %s" % (sys.executable, os.path.join(HERE, "fake_mcp_server.py")))
        self.addCleanup(src.close)
        self.assertIn("v_out", src.call("psu_status", {}))

    def test_text_only_result(self):
        src = self.make({"FAKE_TEXT_ONLY": "1"})
        self.assertIn("v_out", src.call("psu_status", {}))

    def test_tool_error(self):
        src = self.make()
        with self.assertRaises(ToolError) as cm:
            src.call("psu_recent_samples", {"count": 999})
        self.assertEqual(cm.exception.code, "invalid_argument")

    def test_jsonrpc_error_is_source_error(self):
        src = self.make()
        with self.assertRaises(SourceError):
            src.call("no_such_tool", {})
        self.assertIn("v_out", src.call("psu_status", {}))  # connection still fine

    def test_process_death_then_respawn(self):
        src = self.make({"FAKE_DIE_AFTER": "1"})
        src.call("psu_status", {})
        with self.assertRaises(SourceError):
            src.call("psu_status", {})
        self.assertIn("v_out", src.call("psu_status", {}))

    def test_timeout(self):
        src = self.make({"FAKE_HANG_AFTER": "1"}, timeout=0.6)
        src.call("psu_status", {})
        with self.assertRaises(SourceError):
            src.call("psu_status", {})

    def test_missing_binary_is_source_error(self):
        src = StdioMcpSource(["/nonexistent/binary-xyz"])
        with self.assertRaises(SourceError):
            src.call("psu_status", {})


class HttpSourceTest(unittest.TestCase):
    def setUp(self):
        patcher = mock.patch.dict(os.environ, {"PSU_GATEWAY_TOKEN": CANARY})
        patcher.start()
        self.addCleanup(patcher.stop)

    def src(self, server, **kw):
        s = HttpMcpSource(server.url, "PSU_GATEWAY_TOKEN", **kw)
        self.addCleanup(s.close)
        return s

    def test_default_prefix_json(self):
        with FakeHttpServer(CANARY) as srv:
            s = self.src(srv)
            self.assertIn("v_out", s.call("psu_status", {}))
            self.assertEqual(srv.tool_names(), ["lab-psu_psu_status"])

    def test_custom_prefix(self):
        with FakeHttpServer(CANARY, prefix="lab-psu.") as srv:
            s = self.src(srv, tool_prefix="lab-psu.")
            s.call("psu_status", {})
            self.assertEqual(srv.tool_names(), ["lab-psu.psu_status"])

    def test_sse_response(self):
        with FakeHttpServer(CANARY, sse=True) as srv:
            s = self.src(srv)
            r = s.call("psu_recent_samples", {"count": 2})
            self.assertEqual(r["period_ms"], 200)

    def test_session_id_and_protocol_headers(self):
        with FakeHttpServer(CANARY) as srv:
            s = self.src(srv)
            s.call("psu_status", {})
            s.call("psu_status", {})
            posts = [r for r in srv.requests if r["method"] == "POST"]
            methods = [r["body"]["method"] for r in posts]
            self.assertEqual(methods[:2], ["initialize", "notifications/initialized"])
            call_req = posts[2]
            self.assertEqual(_h(call_req["headers"], "Mcp-Session-Id"), "sess-1")
            self.assertTrue(_h(call_req["headers"], "MCP-Protocol-Version"))
            self.assertEqual(_h(call_req["headers"], "Authorization"), "Bearer " + CANARY)
            # initialize is done once
            self.assertEqual(methods.count("initialize"), 1)

    def test_stateless_server_without_session_id(self):
        with FakeHttpServer(CANARY, session=False) as srv:
            s = self.src(srv)
            self.assertIn("v_out", s.call("psu_status", {}))
            self.assertIsNone(_h(srv.requests[-1]["headers"], "Mcp-Session-Id"))

    def test_session_expiry_reinitializes_once(self):
        with FakeHttpServer(CANARY) as srv:
            s = self.src(srv)
            s.call("psu_status", {})
            srv.expire_session_once = True
            self.assertIn("v_out", s.call("psu_status", {}))
            methods = [r["body"]["method"] for r in srv.requests if r["method"] == "POST"]
            self.assertEqual(methods.count("initialize"), 2)

    def test_tool_error(self):
        with FakeHttpServer(CANARY) as srv:
            s = self.src(srv)
            with self.assertRaises(ToolError):
                s.call("psu_recent_samples", {"count": 999})

    def test_close_deletes_session(self):
        with FakeHttpServer(CANARY) as srv:
            s = HttpMcpSource(srv.url, "PSU_GATEWAY_TOKEN")
            s.call("psu_status", {})
            s.close()
            self.assertEqual(srv.requests[-1]["method"], "DELETE")

    def test_unauthorized_is_auth_error_and_never_echoes_token(self):
        with FakeHttpServer("another-token", echo_token_in_errors=True) as srv:
            s = self.src(srv)
            with self.assertRaises(AuthError) as cm:
                s.call("psu_status", {})
            self.assertNotIn(CANARY, str(cm.exception))
            self.assertNotIn(CANARY, repr(cm.exception))

    def test_missing_env_is_config_error(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("PSU_GATEWAY_TOKEN")
            with self.assertRaises(ConfigError) as cm:
                HttpMcpSource("https://example.invalid/mcp", "PSU_GATEWAY_TOKEN")
            self.assertIn("PSU_GATEWAY_TOKEN", str(cm.exception))

    def test_refuses_token_over_plain_http_to_remote_host(self):
        with self.assertRaises(ConfigError) as cm:
            HttpMcpSource("http://gateway.example.com/mcp", "PSU_GATEWAY_TOKEN")
        self.assertNotIn(CANARY, str(cm.exception))

    def test_redirect_is_not_followed_and_token_not_forwarded(self):
        seen = []

        class Target(BaseHTTPRequestHandler):
            def do_POST(self):
                seen.append(dict(self.headers))
                self.send_response(200)
                self.end_headers()

            def log_message(self, *a):
                pass

        target = HTTPServer(("127.0.0.1", 0), Target)
        threading.Thread(target=target.serve_forever, daemon=True).start()
        self.addCleanup(target.server_close)
        self.addCleanup(target.shutdown)
        with FakeHttpServer(CANARY) as srv:
            srv.redirect_to = "http://127.0.0.1:%d/steal" % target.server_address[1]
            s = self.src(srv)
            with self.assertRaises(SourceError) as cm:
                s.call("psu_status", {})
            self.assertNotIn(CANARY, str(cm.exception))
        self.assertEqual(seen, [])

    def test_connection_refused_is_source_error(self):
        s = HttpMcpSource("http://127.0.0.1:1/mcp", "PSU_GATEWAY_TOKEN", timeout=2)
        with self.assertRaises(SourceError) as cm:
            s.call("psu_status", {})
        self.assertNotIn(CANARY, str(cm.exception))


if __name__ == "__main__":
    unittest.main()
