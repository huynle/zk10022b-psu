"""Tool sources: how the recorder reaches the PSU's MCP tools.

``Source.call(tool, args) -> dict`` returns the tool's structured result or raises

* ``ToolError``   the tool ran and reported isError (business refusal),
* ``AuthError``   HTTP 401/403 (retrying cannot help),
* ``SourceError`` any other transport/protocol failure (transient).

Implementations: ``StdioMcpSource`` (spawn an MCP server, e.g. the firmware
simulator) and ``HttpMcpSource`` (MCP Streamable HTTP through the gateway).

The gateway bearer token is read from an environment variable only. It is never
logged, stored or included in an exception message.
"""

import json
import os
import queue
import shlex
import subprocess
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

from . import __version__
from .errors import AuthError, ConfigError, SourceError, ToolError

PROTOCOL_VERSION = "2025-06-18"
CLIENT_INFO = {"name": "psu-recorder", "version": __version__}


class Source:
    """Interface."""

    def call(self, tool, args=None):  # pragma: no cover - interface
        raise NotImplementedError

    def close(self):
        pass

    describe = "source"


def parse_tool_result(result):
    """Turn an MCP tools/call result into a dict (or raise ToolError / SourceError)."""
    if not isinstance(result, dict):
        raise SourceError("malformed tool result")
    payload = result.get("structuredContent")
    text = None
    content = result.get("content")
    if isinstance(content, list) and content and isinstance(content[0], dict):
        text = content[0].get("text")
    if not isinstance(payload, dict):
        payload = None
        if isinstance(text, str):
            try:
                parsed = json.loads(text)
            except ValueError:
                payload = {"text": text}
            else:
                payload = parsed if isinstance(parsed, dict) else {"value": parsed}
    if result.get("isError"):
        msg = (payload or {}).get("error") or text or "tool reported an error"
        raise ToolError(str(msg), (payload or {}).get("code"), payload)
    if payload is None:
        raise SourceError("empty tool result")
    return payload


# --------------------------------------------------------------------------- stdio

class StdioMcpSource(Source):
    """Spawns ``cmd`` (list or shell-style string) and speaks line-delimited JSON-RPC."""

    def __init__(self, cmd, env=None, timeout=15.0):
        self.cmd = shlex.split(cmd) if isinstance(cmd, str) else list(cmd)
        self.env = env
        self.timeout = timeout
        self._proc = None
        self._q = None
        self._id = 0
        self._lock = threading.Lock()
        self.describe = "stdio:" + " ".join(self.cmd)

    # -- process management
    def _spawn(self):
        try:
            self._proc = subprocess.Popen(
                self.cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL, text=True, bufsize=1, env=self.env)
        except OSError as e:
            self._proc = None
            raise SourceError("cannot start %s: %s" % (self.cmd[0], e))
        q = queue.Queue()
        self._q = q

        def pump(stream, q=q):
            try:
                for line in stream:
                    q.put(line)
            finally:
                q.put(None)

        threading.Thread(target=pump, args=(self._proc.stdout,), daemon=True).start()
        try:
            self._request("initialize", {"protocolVersion": PROTOCOL_VERSION,
                                         "capabilities": {}, "clientInfo": CLIENT_INFO})
            self._send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        except SourceError:
            self._kill()
            raise

    def _kill(self):
        proc, self._proc = self._proc, None
        if proc is None:
            return
        try:
            proc.kill()
        except OSError:
            pass
        for stream in (proc.stdin, proc.stdout):
            try:
                stream.close()
            except (OSError, ValueError):
                pass
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            pass

    def _send(self, msg):
        try:
            self._proc.stdin.write(json.dumps(msg, separators=(",", ":")) + "\n")
            self._proc.stdin.flush()
        except (OSError, ValueError) as e:
            raise SourceError("write to MCP server failed: %s" % e)

    def _request(self, method, params):
        self._id += 1
        rid = self._id
        self._send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params})
        deadline = time.monotonic() + self.timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise SourceError("timeout waiting for MCP server (%s)" % method)
            try:
                line = self._q.get(timeout=left)
            except queue.Empty:
                raise SourceError("timeout waiting for MCP server (%s)" % method)
            if line is None:
                raise SourceError("MCP server exited")
            line = line.strip()
            if not line:
                continue
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            if isinstance(msg, dict) and msg.get("id") == rid:
                if "error" in msg:
                    err = msg["error"] or {}
                    raise _RpcError("%s (code %s)" % (err.get("message", "rpc error"), err.get("code")))
                return msg.get("result")

    # -- Source
    def call(self, tool, args=None):
        with self._lock:
            if self._proc is None or self._proc.poll() is not None:
                self._kill()
                self._spawn()
            try:
                result = self._request("tools/call", {"name": tool, "arguments": args or {}})
            except _RpcError as e:
                raise SourceError(str(e))
            except SourceError:
                self._kill()  # desynchronised or dead: next call respawns
                raise
            return parse_tool_result(result)

    def close(self):
        with self._lock:
            proc = self._proc
            if proc is not None:
                try:
                    proc.stdin.close()
                except (OSError, ValueError):
                    pass
                try:
                    proc.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
            self._kill()


class _RpcError(SourceError):
    pass


# --------------------------------------------------------------------------- HTTP

class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *a, **kw):
        return None


_LOOPBACK = ("127.0.0.1", "localhost", "::1")


class _SessionExpired(Exception):
    pass


class HttpMcpSource(Source):
    """MCP Streamable HTTP client (POST; JSON or SSE responses; Mcp-Session-Id).

    Tool names are sent as ``<tool_prefix><tool>`` (the gateway namespaces tools
    by server, e.g. ``lab-psu_psu_status``).
    """

    def __init__(self, url, token_env="PSU_GATEWAY_TOKEN", tool_prefix="lab-psu_", timeout=15.0):
        token = os.environ.get(token_env, "").strip()
        if not token:
            raise ConfigError("environment variable %s is not set (gateway bearer token)" % token_env)
        parts = urllib.parse.urlsplit(url)
        if parts.scheme not in ("http", "https") or not parts.hostname:
            raise ConfigError("bad URL scheme/host (need http(s)://host/path)")
        loopback = parts.hostname in _LOOPBACK
        if parts.scheme == "http" and not loopback:
            raise ConfigError("refusing to send a bearer token over plain http to a non-loopback "
                              "host; use https")
        self.url = url
        self.tool_prefix = tool_prefix
        self.timeout = timeout
        self._token = token
        handlers = [_NoRedirect()]
        if loopback:
            handlers.append(urllib.request.ProxyHandler({}))
        self._opener = urllib.request.build_opener(*handlers)
        self._session = None
        self._proto = PROTOCOL_VERSION
        self._id = 0
        self._lock = threading.Lock()
        self.describe = "http:%s%s" % (parts.netloc, parts.path)

    def __repr__(self):
        return "HttpMcpSource(%s)" % self.describe

    # -- helpers
    def _redact(self, text):
        return str(text).replace(self._token, "***")

    def _headers(self, with_session=True):
        h = {"Content-Type": "application/json",
             "Accept": "application/json, text/event-stream",
             "Authorization": "Bearer " + self._token,
             "User-Agent": "psu-recorder/" + __version__}
        if with_session:
            h["MCP-Protocol-Version"] = self._proto
            if self._session:
                h["Mcp-Session-Id"] = self._session
        return h

    def _post(self, body, rid=None, first=False):
        """POST one JSON-RPC message; returns the matching response message or None."""
        data = json.dumps(body, separators=(",", ":")).encode()
        req = urllib.request.Request(self.url, data=data, method="POST",
                                     headers=self._headers(with_session=not first))
        try:
            with self._opener.open(req, timeout=self.timeout) as resp:
                sid = resp.headers.get("Mcp-Session-Id")
                if sid and first:
                    self._session = sid
                ctype = (resp.headers.get("Content-Type") or "").lower()
                raw = resp.read()
        except urllib.error.HTTPError as e:
            try:
                err = self._http_error(e, first)
            finally:
                e.close()
            raise err
        except (urllib.error.URLError, OSError, ValueError) as e:
            raise SourceError(self._redact("request failed: %s" % e))
        if not raw.strip():
            return None
        text = raw.decode("utf-8", "replace")
        if "text/event-stream" in ctype:
            return _pick_sse(text, rid)
        try:
            msg = json.loads(text)
        except ValueError:
            raise SourceError("response is not JSON")
        return msg

    def _http_error(self, e, first):
        code = e.code
        if code in (401, 403):
            return AuthError("HTTP %d from gateway: token rejected or not permitted "
                             "(check the bearer token and its server scope)" % code)
        if code == 404 and self._session and not first:
            return _SessionExpired()
        if 300 <= code < 400:
            return SourceError("HTTP %d redirect not followed" % code)
        try:
            snippet = e.read(200).decode("utf-8", "replace")
        except Exception:
            snippet = ""
        return SourceError(self._redact("HTTP %d %s" % (code, snippet.strip())))

    def _initialize(self):
        self._session = None
        self._proto = PROTOCOL_VERSION
        self._id += 1
        msg = self._post({"jsonrpc": "2.0", "id": self._id, "method": "initialize",
                          "params": {"protocolVersion": PROTOCOL_VERSION, "capabilities": {},
                                     "clientInfo": CLIENT_INFO}}, self._id, first=True)
        if not isinstance(msg, dict) or "result" not in msg:
            raise SourceError("initialize failed")
        self._proto = (msg["result"] or {}).get("protocolVersion") or PROTOCOL_VERSION
        self._post({"jsonrpc": "2.0", "method": "notifications/initialized"})
        self._ready = True

    _ready = False

    def _tools_call(self, name, args):
        self._id += 1
        msg = self._post({"jsonrpc": "2.0", "id": self._id, "method": "tools/call",
                          "params": {"name": name, "arguments": args}}, self._id)
        if not isinstance(msg, dict):
            raise SourceError("no response to tools/call")
        if "error" in msg:
            err = msg["error"] or {}
            raise SourceError(self._redact("%s (code %s)" % (err.get("message", "rpc error"),
                                                              err.get("code"))))
        return parse_tool_result(msg.get("result"))

    # -- Source
    def call(self, tool, args=None):
        name = self.tool_prefix + tool
        with self._lock:
            if not self._ready:
                self._initialize()
            try:
                return self._tools_call(name, args or {})
            except _SessionExpired:
                self._ready = False
                self._initialize()
                try:
                    return self._tools_call(name, args or {})
                except _SessionExpired:
                    self._ready = False
                    raise SourceError("session expired and re-initialize did not help")

    def close(self):
        with self._lock:
            if self._session:
                req = urllib.request.Request(self.url, method="DELETE", headers=self._headers())
                try:
                    self._opener.open(req, timeout=min(self.timeout, 5)).close()
                except Exception:
                    pass
            self._session = None
            self._ready = False


def _pick_sse(text, rid):
    """Return the JSON-RPC response with id ``rid`` from an SSE body."""
    event_data = []
    messages = []
    for line in text.splitlines() + [""]:
        if line.startswith("data:"):
            event_data.append(line[5:].lstrip(" "))
        elif line == "":
            if event_data:
                try:
                    messages.append(json.loads("\n".join(event_data)))
                except ValueError:
                    pass
                event_data = []
    for m in messages:
        if isinstance(m, dict) and m.get("id") == rid and ("result" in m or "error" in m):
            return m
    if rid is None:
        return None
    raise SourceError("no matching response in event stream")
