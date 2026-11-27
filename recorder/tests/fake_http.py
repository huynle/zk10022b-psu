"""Local HTTP MCP server (Streamable HTTP subset) around the fake firmware, for tests.

Binds 127.0.0.1 only. Records every request for assertions. Adversarial knobs:
echo_token_in_errors makes error bodies contain the Authorization header value.
"""
import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from psu_recorder.fake import FakeFirmware, RealClock


class FakeHttpServer:
    def __init__(self, token, prefix="lab-psu_", sse=False, session=True,
                 echo_token_in_errors=False, firmware=None):
        self.token = token
        self.prefix = prefix
        self.sse = sse
        self.session = session
        self.echo_token_in_errors = echo_token_in_errors
        self.fw = firmware or FakeFirmware(RealClock())
        self.requests = []  # dicts: method, headers, body
        self.session_id = "sess-1"
        self.expire_session_once = False
        self.redirect_to = None
        self.lock = threading.Lock()
        outer = self

        class H(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *a):
                pass

            def _send(self, code, body=b"", ctype="application/json", headers=None):
                self.send_response(code)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (headers or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                self.wfile.write(body)

            def do_DELETE(self):
                with outer.lock:
                    outer.requests.append({"method": "DELETE", "headers": dict(self.headers), "body": None})
                self._send(200)

            def do_POST(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n)
                body = json.loads(raw) if raw else None
                with outer.lock:
                    outer.requests.append({"method": "POST", "headers": dict(self.headers), "body": body})
                if outer.redirect_to:
                    return self._send(302, b"", headers={"Location": outer.redirect_to})
                auth = self.headers.get("Authorization")
                if auth != "Bearer " + outer.token:
                    msg = "unauthorized"
                    if outer.echo_token_in_errors:
                        msg += " got " + str(auth)
                    return self._send(401, msg.encode(), "text/plain")
                method = body.get("method")
                extra = {}
                if method == "initialize" and outer.session:
                    extra["Mcp-Session-Id"] = outer.session_id
                elif outer.session and method != "initialize":
                    if outer.expire_session_once:
                        outer.expire_session_once = False
                        outer.session_id = outer.session_id + "x"
                        return self._send(404, b"session expired", "text/plain")
                    if self.headers.get("Mcp-Session-Id") != outer.session_id:
                        return self._send(400, b"bad session", "text/plain")
                if method == "tools/call":
                    name = body["params"]["name"]
                    if not name.startswith(outer.prefix):
                        return self._send(200, json.dumps({
                            "jsonrpc": "2.0", "id": body["id"],
                            "error": {"code": -32602, "message": "unknown tool " + name}}).encode())
                    body = json.loads(json.dumps(body))
                    body["params"]["name"] = name[len(outer.prefix):]
                resp = outer.fw.handle_rpc(body)
                if resp is None:
                    return self._send(202, b"", headers=extra)
                data = json.dumps(resp)
                if outer.sse:
                    ev = ("event: message\ndata: " + json.dumps(
                        {"jsonrpc": "2.0", "method": "notifications/message", "params": {}}) +
                        "\n\nevent: message\ndata: " + data + "\n\n")
                    return self._send(200, ev.encode(), "text/event-stream", extra)
                return self._send(200, data.encode(), "application/json", extra)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        self.url = "http://127.0.0.1:%d/mcp" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *a):
        self.httpd.shutdown()
        self.httpd.server_close()

    def tool_names(self):
        return [r["body"]["params"]["name"] for r in self.requests
                if r["method"] == "POST" and r["body"] and r["body"].get("method") == "tools/call"]
