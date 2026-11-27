#!/usr/bin/env python3
"""Drive the host `sim` binary (production MCP server on the simulated supply) over stdio through every tool and print
a transcript. No hardware, no network: it only spawns .pio/build/sim/program.

    pio run -e sim && python3 tools/sim_transcript.py > transcript.txt

Simulated time is accelerated with --speed, so `wait(sim_seconds)` sleeps sim_seconds/speed real seconds.
'>' requests, '<' responses (structuredContent, or the JSON-RPC error), '#' commentary, '# sim:' = simulator control channel.
"""
import json
import subprocess
import sys
import threading
import time
from pathlib import Path

BIN = Path(__file__).resolve().parent.parent / ".pio/build/sim/program"


class Sim:
    def __init__(self, title, args, speed=1.0):
        print("\n" + "=" * 100)
        print(f"## {title}")
        print(f"## program {' '.join(args)} --speed {speed}")
        print("=" * 100, flush=True)
        self.speed = speed
        self.n = 0
        self.p = subprocess.Popen([str(BIN), *args, "--speed", str(speed)], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        threading.Thread(target=self._drain_err, daemon=True).start()

    def _drain_err(self):
        for line in self.p.stderr:
            line = line.rstrip()
            if line.startswith("[sim]"):
                print("# sim:", line[6:], flush=True)

    def say(self, text):
        print("# " + text, flush=True)

    def wait(self, sim_s):
        time.sleep(sim_s / self.speed)

    def raw(self, method, params=None, show=True):
        self.n += 1
        req = {"jsonrpc": "2.0", "id": self.n, "method": method}
        if params is not None:
            req["params"] = params
        line = json.dumps(req, separators=(",", ":"))
        if show:
            print("> " + line, flush=True)
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())

    def call(self, name, args=None, show=True, trim=None):
        resp = self.raw("tools/call", {"name": name, "arguments": args or {}}, show=show)
        if "error" in resp:
            out, flag = {"JSON-RPC error": resp["error"]}, "RPC-ERROR"
        else:
            r = resp["result"]
            out, flag = r["structuredContent"], ("isError" if r["isError"] else "ok")
        shown = trim(out) if trim else out
        if show:
            print(f"< [{flag}] " + json.dumps(shown, separators=(",", ":")), flush=True)
        return out, flag

    def control(self, line):
        print("> (sim control) " + line, flush=True)
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()
        time.sleep(0.15)

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=5)
        except Exception:
            self.p.kill()


def pick(*keys):
    return lambda o: {k: o.get(k) for k in keys}


def brief(o):
    s = o.get("state", o)
    return {k: s.get(k) for k in ("v_set", "i_set", "v_out", "i_out", "output_on", "mode", "fault_name", "lease_remaining_s",
                                  "energy_wh", "charge_ah", "stop_reason", "stop_uptime_s", "cutoffs", "job", "ovp_v", "ocp_a")}


def armed(o):
    return {k: v for k, v in (o.get("armed") or {}).items() if v is not None}


def main():
    if not BIN.exists():
        sys.exit("build first: pio run -e sim")

    # ---------------------------------------------------------------- 1
    s = Sim("1. protocol, tool list, read tools, sample sequence numbers, tighten-only protection", ["--load", "18.3"], speed=40)
    r = s.raw("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "transcript", "version": "1"}})
    print("< " + json.dumps(r["result"]["serverInfo"]))
    r = s.raw("tools/list")
    print("< tools: " + ", ".join(f'{t["name"]}[{"R" if t["annotations"]["readOnlyHint"] else "W"}{"!" if t["annotations"].get("destructiveHint") else ""}{"=" if t["annotations"].get("idempotentHint") else ""}]'
                                  for t in r["result"]["tools"]))
    print("#   legend: R read-only, W write, ! destructiveHint, = idempotentHint")
    for t in r["result"]["tools"]:
        if t["name"] in ("psu_start", "psu_charge"):
            print(f'< schema {t["name"]}: required={t["inputSchema"].get("required")} properties={list(t["inputSchema"]["properties"])}')
    s.call("psu_status")
    s.call("psu_limits")
    s.call("psu_info")
    s.say("sequence numbers: output ON so the samples carry data, take a batch, then ask only for what is newer")
    s.call("psu_output_on", {"lease_s": 900}, trim=pick("output_on", "lease_remaining_s"))
    s.wait(5)
    first, _ = s.call("psu_recent_samples", {"count": 3})
    cursor = first["samples"][-1][0]
    s.wait(3)
    s.say(f"since={cursor} (the last seq seen): only newer rows, oldest first, `step` is ignored")
    s.call("psu_recent_samples", {"since": cursor, "count": 4, "step": 9})
    s.say("since far beyond latest_seq = the device rebooted: newest `count` rows, dropped 0 (a recorder sees boot_id differ)")
    s.call("psu_recent_samples", {"since": 999999, "count": 2})
    s.say("let the 1200-sample ring (4 min) overwrite the oldest rows (~600 s simulated), then ask since=1: `dropped` counts the lost ones")
    s.call("psu_keepalive", {"lease_s": 900}, show=False)
    s.wait(250)
    s.call("psu_keepalive", {"lease_s": 900}, show=False)
    s.wait(250)
    s.call("psu_keepalive", {"lease_s": 900}, show=False)
    s.wait(100)
    s.call("psu_recent_samples", {"since": 1, "count": 2})
    s.call("psu_output_off", trim=pick("output_on", "stop_reason"))
    s.say("--- psu_set_protection: tighten-only")
    s.call("psu_set_protection", {"ovp_v": 15, "ocp_a": 3})
    s.call("psu_set_protection", {"ovp_v": 15})
    s.say("raising either limit is refused (would_loosen) and NOTHING is sent: the device stays at 15 V / 3 A")
    s.call("psu_set_protection", {"ovp_v": 16}, trim=pick("error", "code"))
    s.call("psu_set_protection", {"ovp_v": 14, "ocp_a": 25}, trim=pick("error", "code"))
    s.call("psu_set_protection", {"ovp_v": 12.4}, trim=pick("error", "code"))
    s.call("psu_set_voltage", {"volts": 14.6}, trim=pick("error", "code"))
    s.call("psu_status", trim=pick("ovp_v", "ocp_a", "v_set"))
    s.close()

    # ---------------------------------------------------------------- 2
    s = Sim("2. psu_start (atomic), forced mid-way failures with rollback, every cutoff firing", ["--load", "18.3"], speed=40)
    s.say("success: tighten protection, I-SET, V-SET, arm cutoffs, ON under a lease")
    s.call("psu_start", {"volts": 5, "amps": 1, "lease_s": 120, "ovp_v": 8, "ocp_a": 2,
                         "cutoffs": {"max_voltage_v": 5.5, "min_current_a": 0.2, "min_current_after_s": 20, "min_current_hold_s": 10,
                                     "max_time_s": 600, "max_energy_wh": 1.5, "max_charge_ah": 0.3}},
           trim=lambda o: {**brief(o), "armed": o.get("armed")})
    s.say("a second psu_start while ON is refused (nothing written); then OFF")
    s.call("psu_start", {"volts": 6, "amps": 1}, trim=pick("error", "code"))
    s.call("psu_output_off", trim=pick("output_on", "stop_reason"))
    s.call("psu_status", trim=lambda o: {"cutoffs": o["cutoffs"], "stop_reason": o["stop_reason"]})

    s.say("psu_set_current / psu_set_voltage: the 8 V OVP tightened above leaves room for 7.5 V at most (0.5 V margin)")
    s.call("psu_set_current", {"amps": 1})
    s.call("psu_set_voltage", {"volts": 7.6}, trim=pick("error", "code"))
    s.call("psu_set_voltage", {"volts": 6})
    s.say("forced failure #1: the sim acks but ignores the next write to 0x0012 (the ON write). Previous set-points: 6 V / 1 A")
    s.control("#sim ignore-writes 18 1")
    s.call("psu_start", {"volts": 4, "amps": 0.5, "cutoffs": {"max_time_s": 100}},
           trim=lambda o: {"error": o.get("error"), "code": o.get("code"), "rollback": o.get("rollback"), "state": brief(o)})
    s.say("forced failure #2: the V-SET write itself fails (verify mismatch): ON is never attempted, OFF is verified, I-SET is put back")
    s.control("#sim ignore-writes 0 2")
    s.call("psu_start", {"volts": 4, "amps": 0.5},
           trim=lambda o: {"error": o.get("error"), "code": o.get("code"), "rollback": o.get("rollback"),
                           "v_set": o["state"]["v_set"], "i_set": o["state"]["i_set"], "output_on": o["state"]["output_on"]})
    s.control("#sim clear-ignore")

    def run_cutoff(label, args, prep=None, wait=14):
        s.say(f"--- cutoff: {label}")
        s.call("psu_start", args, trim=lambda o: {"output_on": o.get("output_on"), "armed": armed(o), "error": o.get("error")})
        if prep:
            prep()
        s.wait(wait)
        s.call("psu_status", trim=lambda o: {"output_on": o["output_on"], "stop_reason": o["stop_reason"], "stop_uptime_s": o["stop_uptime_s"],
                                             "energy_wh": o["energy_wh"], "charge_ah": o["charge_ah"],
                                             "cutoffs_armed": any(v is not None for v in o["cutoffs"].values())})
        s.call("psu_output_off", show=False)

    run_cutoff("max_time_s=8", {"volts": 5, "amps": 1, "cutoffs": {"max_time_s": 8}})
    run_cutoff("max_energy_wh=0.003 (5 V into 18.3 ohm = 1.37 W)", {"volts": 5, "amps": 1, "cutoffs": {"max_energy_wh": 0.003}})
    run_cutoff("max_charge_ah=0.0008 (0.27 A)", {"volts": 5, "amps": 1, "cutoffs": {"max_charge_ah": 0.0008}})
    run_cutoff("max_voltage_v=5.5: the output is pushed to 7 V behind the firmware's back (2 consecutive polls)",
               {"volts": 5, "amps": 1, "cutoffs": {"max_voltage_v": 5.5}}, prep=lambda: s.control("#sim vset 7"), wait=5)
    s.control("#sim vset 12")
    run_cutoff("min_current_a=0.30 (the 0.27 A load is below it), after 0 s, hold 5 s, CV mode",
               {"volts": 5, "amps": 1, "cutoffs": {"min_current_a": 0.30, "min_current_after_s": 0, "min_current_hold_s": 5}})
    s.say("--- stop reasons without cutoffs: lease_expired")
    s.call("psu_output_on", {"lease_s": 5}, show=False)
    s.wait(9)
    s.call("psu_status", trim=pick("output_on", "stop_reason", "stop_uptime_s"))
    s.say("--- fault: the device OCP drops to 0.1 A while ON (trip) -> stop_reason fault")
    s.call("psu_output_on", {"lease_s": 60}, show=False)
    s.control("#sim ocp 0.1")
    s.wait(4)
    s.call("psu_status", trim=pick("output_on", "fault_name", "stop_reason"))
    s.say("psu_clear_fault refuses while the device OCP (0.1 A) sits below I-SET (1 A): nothing is written, the fault stays latched")
    s.call("psu_clear_fault", trim=pick("error", "code", "fault_before", "fault_after"))
    s.control("#sim ocp 2")
    s.call("psu_clear_fault")
    s.call("psu_keepalive", {"lease_s": 30}, trim=pick("error", "code"))
    s.close()

    # ---------------------------------------------------------------- 3
    s = Sim("3. psu_ramp and psu_job_cancel (ramp)", ["--load", "18.3", "--vset", "5"], speed=30)
    s.call("psu_ramp", {"to_volts": 9, "duration_s": 20}, trim=pick("error", "code"))
    s.call("psu_output_on", {"lease_s": 300}, show=False)
    s.call("psu_ramp", {"to_volts": 9, "duration_s": 20})
    s.wait(10)
    s.call("psu_status", trim=lambda o: {"v_set": o["v_set"], "v_out": o["v_out"], "job": o["job"]})
    s.say("while the job runs, psu_ramp / psu_set_voltage are refused with job_busy")
    s.call("psu_ramp", {"to_volts": 3, "duration_s": 5}, trim=pick("error", "code"))
    s.call("psu_set_voltage", {"volts": 3}, trim=pick("error", "code"))
    s.wait(12)
    s.call("psu_status", trim=lambda o: {"v_set": o["v_set"], "job": o["job"]})
    s.say("second ramp, cancelled half way: V-SET stays at the last verified step, the output stays ON under its lease")
    s.call("psu_ramp", {"to_volts": 4, "duration_s": 20})
    s.wait(8)
    s.call("psu_job_cancel")
    s.wait(5)
    s.call("psu_status", trim=lambda o: {"v_set": o["v_set"], "output_on": o["output_on"], "lease_remaining_s": o["lease_remaining_s"], "job": o["job"]})
    s.call("psu_job_cancel")
    s.say("a ramp longer than the remaining lease is refused")
    s.call("psu_keepalive", {"lease_s": 10}, show=False)
    s.call("psu_ramp", {"to_volts": 6, "duration_s": 60}, trim=pick("error", "code"))
    s.call("psu_output_off", trim=pick("output_on", "stop_reason"))
    s.close()

    # ---------------------------------------------------------------- 4
    s = Sim("4. psu_charge on the battery model (1S, 0.05 Ah pack at 60 %): CC -> CV -> taper_complete", ["--battery", "1,0.05,0.6,0.1"], speed=60)
    s.say("refusals first: loose protection with set_protection=false; missing max_time_s (schema -32602)")
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1, "max_time_s": 1800, "set_protection": False}, trim=pick("error", "code"))
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1})
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1, "max_time_s": 1800, "taper_hold_s": 30},
           trim=lambda o: {**brief(o), "armed": armed(o)})
    seen = []
    deadline = time.time() + 90
    while time.time() < deadline:
        s.wait(15)
        st, _ = s.call("psu_status", show=False)
        j = st["job"]
        seen.append(j.get("phase"))
        print(f"# t~{j['elapsed_s']:>4}s phase={str(j.get('phase')):<5} v_out={st['v_out']:.2f} i_out={st['i_out']:.2f} mode={st['mode']:<3} "
              f"charge={st['charge_ah']:.4f}Ah energy={st['energy_wh']:.4f}Wh lease_remaining={st['lease_remaining_s']}s state={j['state']}", flush=True)
        if j["state"] != "running":
            break
    s.call("psu_status", trim=lambda o: {"output_on": o["output_on"], "stop_reason": o["stop_reason"], "job": o["job"],
                                         "cutoffs": {k: v for k, v in o["cutoffs"].items() if v is not None}})
    print("# phases seen:", sorted(set(p for p in seen if p)), flush=True)

    s.say("--- disconnected battery ends a charge: restart, pull the battery, i_out falls to 0 in CV")
    s.control("#sim soc 0.5")
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1, "max_time_s": 1800, "taper_hold_s": 10}, trim=pick("output_on", "job"))
    s.wait(40)
    s.control("#sim disconnect-battery")
    s.wait(5)
    s.call("psu_status", trim=lambda o: {"mode": o["mode"], "i_out": o["i_out"], "job": o["job"]})
    s.wait(60)
    s.call("psu_status", trim=lambda o: {"output_on": o["output_on"], "stop_reason": o["stop_reason"], "job": o["job"]})

    s.say("--- psu_job_cancel on a charge: verified OFF with reason job_cancelled (keepalive is refused: the job owns the lease)")
    s.control("#sim connect-battery")
    s.control("#sim soc 0.4")
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1, "max_time_s": 1800}, trim=pick("output_on", "job"))
    s.wait(20)
    s.call("psu_keepalive", {"lease_s": 5}, trim=pick("error", "code"))
    s.call("psu_job_cancel")
    s.call("psu_status", trim=lambda o: {"output_on": o["output_on"], "stop_reason": o["stop_reason"], "job": o["job"], "lease_remaining_s": o["lease_remaining_s"]})

    s.say("--- losing the SUPPLY link ends a charge (WiFi/gateway loss would not): all Modbus transactions time out")
    s.control("#sim soc 0.4")
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1, "max_time_s": 1800}, trim=pick("output_on", "job"))
    s.wait(10)
    s.control("#sim drop 100000")
    s.wait(8)
    s.control("#sim drop 0")
    s.wait(5)
    s.call("psu_status", trim=lambda o: {"output_on": o["output_on"], "stop_reason": o["stop_reason"], "job": o["job"], "link_ok": o["link_ok"]})
    s.say("--- max_time bounds a charge (60 s limit on a pack that needs longer)")
    s.control("#sim soc 0.3")
    s.call("psu_charge", {"cv_volts": 4.2, "cc_amps": 1.0, "cutoff_amps": 0.1, "max_time_s": 60}, trim=pick("output_on", "job"))
    s.wait(75)
    s.call("psu_status", trim=lambda o: {"output_on": o["output_on"], "stop_reason": o["stop_reason"], "job": o["job"]})
    s.say("--- psu_info after the session (Modbus counters; no secrets in the document)")
    s.call("psu_info")
    s.close()


if __name__ == "__main__":
    main()
