#!/usr/bin/env python3
"""Tiny stdio MCP server around the fake firmware (real clock), for source tests.

Env knobs: FAKE_DIE_AFTER=n   exit (no reply) on the (n+1)th tools/call
           FAKE_HANG_AFTER=n  stop answering after n tools/call
           FAKE_TEXT_ONLY=1   omit structuredContent (JSON only inside content[0].text)
"""
import json
import os
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from psu_recorder.fake import FakeFirmware, RealClock  # noqa: E402


def main():
    fw = FakeFirmware(RealClock(), capacity=int(os.environ.get("FAKE_CAPACITY", "1200")))
    die_after = int(os.environ["FAKE_DIE_AFTER"]) if "FAKE_DIE_AFTER" in os.environ else None
    hang_after = int(os.environ["FAKE_HANG_AFTER"]) if "FAKE_HANG_AFTER" in os.environ else None
    text_only = os.environ.get("FAKE_TEXT_ONLY") == "1"
    initialized = False
    calls = 0
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        msg = json.loads(line)
        if msg.get("method") == "notifications/initialized":
            initialized = True
            continue
        if msg.get("method") == "tools/call":
            if not initialized:
                resp = {"jsonrpc": "2.0", "id": msg.get("id"),
                        "error": {"code": -32002, "message": "not initialized"}}
                print(json.dumps(resp), flush=True)
                continue
            if die_after is not None and calls >= die_after:
                sys.exit(3)
            if hang_after is not None and calls >= hang_after:
                time.sleep(60)
            calls += 1
        resp = fw.handle_rpc(msg)
        if resp is None:
            continue
        if text_only and "result" in resp:
            resp["result"].pop("structuredContent", None)
        print(json.dumps(resp), flush=True)


if __name__ == "__main__":
    main()
