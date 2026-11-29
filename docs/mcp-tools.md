# MCP tool reference: zk10022b-psu

The firmware is an MCP server (JSON-RPC 2.0, Streamable HTTP, **single JSON response, no SSE, stateless**). It is reached through the mcp-gateway tunnel (`POST /mcp`), or over stdio in the host `sim` build. Example payloads below were produced by the simulator build (`pio run -e sim`, see `esp32-tools-v2-sim-transcript.txt` for a full run through every tool); on real hardware the numbers differ.

## Protocol behaviour

| Request | Result |
|---|---|
| `initialize` | echoes the client's `protocolVersion` if it is `2025-06-18`, `2025-03-26` or `2024-11-05`, otherwise `2025-06-18`. `capabilities: {tools:{listChanged:false}}`, `serverInfo: {name:"zk10022b-psu-<device_name>", version}` |
| notification (no `id`), e.g. `notifications/initialized` | no JSON-RPC response; HTTP `202`, empty body |
| `ping` | `{}` |
| `tools/list`, `tools/call` | see below |
| any other method (e.g. `resources/list`, `server/discover`) | JSON-RPC error `-32601` |
| unknown tool, tool not listed, bad/missing/extra arguments, wrong argument type | JSON-RPC error `-32602` |
| malformed JSON | `-32700`, HTTP 400 |
| JSON array (batch) or non-object | `-32600`, HTTP 400 |

**Business failures are tool results, not JSON-RPC errors.** A request the safety layer rejects (over a cap, fault latched, readback mismatch, link down ...) returns a normal `result` with `isError: true`:

```json
{"content":[{"type":"text","text":"<compact JSON, same as structuredContent>"}],
 "structuredContent":{"error":"volts 125.01 V exceeds the hard cap of 125.00 V; rejected (never clamped)",
                      "code":"over_cap",
                      "state":{ ...full psu_status object... }},
 "isError":true}
```

`code` is one of (v0.3.0 adds `vin_limited` and `over_power`, see below): `invalid_argument`, `over_cap`, `link_down`, `fault`, `setpoint_over_cap`, `protection_below_setpoint`, `verify_mismatch`, `not_confirmed`, `not_on`, `not_allowed`, `off_failed`, `unexpected`, and (tools v2) `would_loosen` (a protection limit would be raised), `job_busy` (a ramp/charge job is running), `output_on` (psu_start / psu_charge need the output OFF), `lease_too_short` (psu_ramp longer than the lease), `protection_too_loose` (psu_charge guard).

Range violations of otherwise well-typed arguments (`count` outside 1..200, `lease_s` outside 5..3600, a voltage over the cap) are `isError` results; type/shape violations are `-32602`. Numbers are never clamped.

Annotations: every tool has `openWorldHint:false`. Read tools (`psu_status`, `psu_recent_samples`, `psu_limits`, `psu_info`): `readOnlyHint:true`. Write tools: `readOnlyHint:false`; `destructiveHint:true` for `psu_output_on`, `psu_start`, `psu_charge`, `psu_ramp`, `psu_set_protection`, otherwise `false`; `idempotentHint:true` for `psu_set_voltage`, `psu_set_current`, `psu_set_protection`, `psu_job_cancel`, `psu_output_off`, `psu_clear_fault`.

Every numeric input in a schema carries `minimum`/`maximum` (open-ended: `step`, `since`). Numbers are validated (finite, range) and **rejected, never clamped**.

Units: volts, amps, watts, degrees C as JSON numbers. Limits quoted below are the defaults; each unit's runtime limits come from its provisioned configuration (never above the compile-time ceilings 30 V / 10 A) and `psu_limits` reports the effective values.

## Memory and refusals
Replies are streamed in small chunks (no allocation above ~2 KB, ~9 KB peak even for the 12.6 KB `tools/list`), so they work on the ESP32-C3's ~96 KB heap. If the largest free heap block is below 8 KB the device answers **HTTP 503** with JSON-RPC error `-32000` ("low memory ... request refused, nothing was changed; retry shortly") before executing anything; `psu_output_off` is never refused.

## MQTT status (`psu_info.mqtt`, fw 0.3.1)
`{enabled, tls, connected, reconnects, last_error, published, dropped}`: `enabled`/`tls` come from the configuration (`tls:false` means plain, unencrypted TCP); `connected` is the live session state; `reconnects` counts successful connections after the first; `last_error` is a short reason (`null` if none, e.g. "TLS connect failed: ...", "broker refused: bad credentials", "dropped: low memory (largest block N B, free M B)"); `published` / `dropped` count publishes the client accepted / publishes that were refused (client error, not connected, or too large for the buffer). It never contains the host, topics, user or password. The console `status` command shows `mqtt=up|down: <why>|backoff Ns: <reason>|off` and the transport. Telemetry/topic contract: `esp32-design.md` section 10.

## Limits (v0.3.0: the module's full range)
The ZK-10022B is a step-down converter rated 0-125 V, 0-22 A, 1500 W (input 11-140 V). The default caps equal the ceilings (125.00 V, 22.00 A, 1500 W); a unit configured earlier keeps its stored 20 V / 5 A until the owner raises them (`limits 125 22 1500` at the console). Three independent refusals, all "refuse, never clamp", all before anything is written:
- `over_cap`: above the configured cap (`psu_limits.max_v_set` / `max_i_set`; ceilings 125.00 V / 22.00 A, so 125.01 V and 22.01 A are refused).
- `vin_limited`: a V-SET above **0.95 x Vin - 1.00 V** using the input voltage read from the supply *right now* (floor to 0.01 V; 19.56 V in -> 17.58 V accepted, 17.59 V refused; at 140 V in the 125 V cap binds). Applies to `psu_set_voltage`, `psu_start`, `psu_charge` (cv), the `psu_ramp` target and **every ramp step** (Vin dropping mid-ramp aborts it at the last good V-SET, job reason `vin_limited`). `psu_start` re-checks after its writes and rolls back; a previous V-SET that is above the limit is not restored. A dead link gives the normal `link_down` error. The message names the limit, the request and Vin. `psu_set_current` is not input limited.
- `over_power`: V-SET x I-SET above `power_cap_w` (default 1500 W, config `max_power_w` 1..1500, console `set max_power_w` / `limits <v> <i> <w>`, portal "Max power"). Checked on the new pair for `psu_set_voltage` / `psu_set_current` (other value read from the device now), `psu_start` (new volts x amps), `psu_charge` (cv x cc), the ramp target and each ramp step (against the current I-SET; a panel change mid-ramp aborts with reason `over_power`). `psu_output_on` and `psu_clear_fault` also refuse a pair already above the cap at the panel. It is a set-point check, not a measurement. Examples at 1500 W: 100 V x 15 A allowed, 100 V x 15.01 A refused; 60 V x 22 A (1320 W) allowed, 68.19 V x 22 A refused.
Protection is unchanged and still tighten-only; OVP may sit at 130 V and OCP at 23 A (device defaults) and the 0.5 V / 0.1 A margins work at those values.
**Safety consequence: lethal voltages (up to 125 V) and 22 A are reachable remotely through the gateway.** Use a USB isolator if a computer is connected while the output can exceed 60 V, and keep the caps lowered (console `limits`) if that is not wanted.

## Safety model in one paragraph
**Remote callers can only make the supply safer or run bounded jobs**: protection limits can be tightened remotely, never raised (that needs the front panel); cutoffs and jobs are enforced on the device and keep working when WiFi, the tunnel or the gateway drops. The firmware enforces everything locally: set-points above the cap are rejected (never clamped) and verified by reading the register back; `psu_output_on` re-reads the device state *at that moment* and refuses on a dead link, a latched fault, a device set-point above the cap, or a device OVP/OCP below the set-point; every ON carries a lease and the output is switched OFF automatically when it expires (extend with `psu_keepalive`; a running charge job refreshes its own); set-points must stay 0.5 V / 0.1 A below the supply's own OVP/OCP; `psu_output_off` is always allowed; a link loss while ON makes the firmware retry OFF every second until confirmed; there is no MQTT command path.

## Tools

### psu_status (read)
Input: none. Refreshes from the supply first; if the link is dead the last known values are returned with `link_ok:false` and a growing `link_age_ms`.
Output fields: `v_set i_set v_out i_out p_out output_on mode("off"|"CV"|"CC") fault fault_name("none"|"OVP"|"OCP"|"unknown") on_time_s v_in temp_c charge_mah energy_mwh ovp_v ocp_a lease_remaining_s link_ok link_age_ms uptime_s wifi_rssi fw_version` (`ovp_v`/`ocp_a`/`link_age_ms` are `null` until first read; `charge_mah`/`energy_mwh` are the supply's own inferred registers) plus, since tools v2:
- `energy_wh`, `charge_ah`: integrated **on the device** (trapezoid of `v_out*i_out` / `i_out` over the poll timestamps) since the output was switched ON; kept after OFF until the next ON. Not taken from the supply's registers. A load below ~0.05 A reads 0 and is therefore undercounted; across a link gap the larger of both end readings is used (conservative).
- `stop_reason` (string|null) and `stop_uptime_s`: why the output last stopped since boot: `lease_expired`, `max_time`, `max_voltage`, `min_current`, `max_energy`, `max_charge`, `taper_complete`, `fault`, `link_lost`, `manual` (psu_output_off or a front-panel switch-off), `job_cancelled`, `boot_recovery` (the 60 s boot lease of an output found ON after a reset expired), plus two internal ones: `start_failed` (psu_start/psu_charge rollback) and `job_aborted` (a ramp could not verify a step and the state was not known-safe).
- `cutoffs`: the armed cutoffs, always an object with `max_voltage_v min_current_a min_current_after_s min_current_hold_s max_time_s max_energy_wh max_charge_ah`, `null` where not armed.
- `job`: `{type:null}` until a job has run since boot, afterwards the running or last job: `{type:"ramp"|"charge", state:"running"|"done"|"aborted", elapsed_s, reason?, ...}`. Ramp: `from_v to_v v_set duration_s steps_done steps_total`. Charge: `phase("cc"|"cv"|"taper") charge_ah energy_wh cutoff_amps cv_volts cc_amps max_time_s`. `reason` (finished jobs) is `completed`, `taper_complete`, or the abort reason (`manual`, `fault`, `link_lost`, `lease_expired`, `max_time`, `max_voltage`, `job_cancelled`, `verify_mismatch`, `protection`, ...).
```json
{"v_set":12,"i_set":1,"v_out":0,"i_out":0,"p_out":0,"output_on":false,"mode":"off","fault":0,"fault_name":"none","on_time_s":0,"v_in":12,"temp_c":28.5,"charge_mah":0,"energy_mwh":0,"ovp_v":130,"ocp_a":23,"lease_remaining_s":0,"link_ok":true,"link_age_ms":0,"uptime_s":0,"wifi_rssi":0,"fw_version":"0.2.0","energy_wh":0,"charge_ah":0,"stop_reason":null,"stop_uptime_s":0,"cutoffs":{"max_voltage_v":null,"min_current_a":null,"min_current_after_s":null,"min_current_hold_s":null,"max_time_s":null,"max_energy_wh":null,"max_charge_ah":null},"job":{"type":null}}
```

### psu_recent_samples (read)
Input: `{count?: integer 1..200 (default 50), step?: integer >= 1 (default 1), since?: integer >= 0}`. Reads the on-device ring (1200 samples at 200 ms = **4 minutes** since fw 0.3.2; it was 2400 / 8 minutes; compile-time `PSU_RING_SAMPLES`, reported as `psu_limits.ring_samples`), **oldest first / newest last**.
Output: `{boot_id, period_ms, latest_seq, oldest_seq, dropped, samples:[[seq, age_ms, v_out, i_out, p_out, flags], ...]}`.
- `seq` counts up from 1 at each boot, one per stored sample; samples are only taken while the supply link is OK, so an outage leaves a **time gap** (visible through `age_ms`) but no missing seq. `boot_id` (8 lowercase hex chars, random per boot) changes on reboot, which is how a recorder detects that seq restarted.
- `age_ms` is the time since the sample was taken, relative to the moment the response is built. `flags`: bit0 output_on, bit1 CC, bits2-3 fault code (0 none, 1 OVP, 2 OCP, 3 other).
- Without `since`: the newest `count` samples at stride `step`; `period_ms` = 200 ms x `step`.
- With `since=N`: samples with `seq > N`, oldest first, at most `count`; `step` is ignored (`period_ms` is 200). `dropped` is the number of samples with `seq > N` that were already overwritten (`oldest_seq - N - 1` when positive, else 0). If `N > latest_seq` (the device rebooted) the newest `count` samples are returned and `dropped` is 0.
- Recording loop: remember the last `seq`; call again with `since=<last seq>` more often than every 4 minutes (the `psu_recorder` default is every 20 s, capped at 60 % of the ring span); compare `boot_id` and `dropped` each time.
```json
{"boot_id":"dddfd0e1","period_ms":200,"latest_seq":23,"oldest_seq":1,"dropped":0,"samples":[[21,459,12,0.66,7.9,1],[22,232,12,0.66,7.9,1],[23,4,12,0.66,7.9,1]]}
```

### psu_limits (read)
Input: none. **Live** (it refreshes from the supply first). Output: `max_v_set max_i_set` (effective caps), `ceiling_v_set ceiling_i_set` (compile-time ceilings 125 V / 22 A), `power_cap_w`, `vin_v` and `vmax_now_v` (= 0.95 x Vin - 1 V, both `null` while the supply link is down), `max_lease_s default_lease_s min_lease_s protection_raise_enabled prot_margin_v prot_margin_a charge_max_time_s ring_samples sample_period_ms device_ovp_v device_ocp_a` plus the ranges `cutoffs{max_voltage_v, min_current_a, min_current_after_s, min_current_hold_s, max_time_s, max_energy_wh, max_charge_ah}` (each `{min,max,default?}`), `charge{max_time_s, taper_hold_s, cutoff_amps, min_on_s, protection_guard_v/a, protection_target_v/a}` and `ramp{duration_s, min_step_ms, min_step_v}`. (`protection_write_enabled` of v1 is replaced by `protection_raise_enabled`.)

### psu_info (read)
Input: none. Diagnostics, no secrets: `device_name fw_version build reset_reason last_crash uptime_s heap_free heap_min_free heap_largest_block heap_min_largest_block`, `wifi{connected rssi ip ssid}`, `tunnel{up reconnects last_close_code}`, `modbus{requests ok crc_errors timeouts exceptions retries}`, `mqtt{enabled tls connected reconnects sheds last_error published dropped}`, `ota{version slot state last_result available}` (fw 0.4.0, `null` when the firmware has no OTA service; `last_result` is `<kind>|<reason>|<version>`, `available` is `null` when nothing is known), `config{gateway_host mqtt_enabled protection_raise_enabled caps{max_v_set max_i_set max_power_w max_lease_s default_lease_s min_lease_s prot_margin_v prot_margin_a}}`. The platform values (heap, reset reason, WiFi/tunnel state, gateway host) come from a small provider interface implemented by the firmware glue; the structure has no field for the tunnel token, WiFi/MQTT/OTA passwords or the setup PIN, so they cannot appear. The `modbus` counters live in the core `ModbusMaster` (`requests` = frames put on the wire, `ok` = valid answers, `retries` = read attempts beyond the first). `heap_min_largest_block` (fw 0.3.2) is the smallest largest-free-block seen since boot, sampled every main-loop pass and right after each MQTT TLS handshake (a dip inside a blocking call elsewhere is not seen); `heap_min_free` is the platform watermark of total free heap. `mqtt.sheds` counts how often a running MQTT session was dropped for low memory (not waits before a start, not connection losses). The 5 s console status line and the console `status` show `minblk=` and `sheds=` (and `minfree=` on the 5 s line). `heap_largest_block` is the largest single allocation that would succeed (the number that matters on a fragmented heap). `heap_free` / `heap_min_free` are how the 2400-sample ring is checked on real hardware (see `esp32-bringup.md`). `last_crash` (fw 0.4.2) is `null`, or the full crash record of the previous boot as an object (esp-device-core's format: `{reason, exc, core, arch, pc, addr, cause, bt[], bt_more, uptime_s, fw}`, see `ota.md` "Crash record"); it is reported by the one boot after the crash and is gone after a power cycle.

### psu_set_voltage (write, idempotent)
Input: `{volts: number}` (required; schema `minimum 0`, `maximum` = the cap). Resolution 0.01 V (rounded to nearest). Rejects negative / non-finite / above-cap values, and (always, not only while ON) a V-SET above **device OVP - 0.5 V**, judged against the OVP read from the device right now. Refused with `job_busy` while a job runs. Verified by readback (one retry); success only when the readback matches. Nothing is written on a refusal.
Output: `{v_set, verified:true}`.
```json
// request  {"name":"psu_set_voltage","arguments":{"volts":14.6}}   (device OVP 15 V)   -> isError:true
{"error":"V-SET 14.60 V is above the device OVP 15.00 V minus the 0.50 V margin (a set-point must stay below its own protection); rejected, nothing written","code":"protection_below_setpoint"}
```

### psu_set_current (write, idempotent)
Input: `{amps: number}`. Same rules for I-SET (cap, device OCP - 0.10 A, `job_busy`). Output: `{i_set, verified:true}`.

### psu_set_protection (write, destructiveHint, idempotent) - **tighten only**
Always listed. Input: `{ovp_v?: number, ocp_a?: number}` (at least one). Everything is checked against the device state read **now**, all checks before any write, so a refusal of either field writes nothing:
- a value **above** the device's current limit is refused with `would_loosen`: "raising a protection limit is not possible remotely: use the supply's front panel". Equal-to-current is an allowed no-op (`changed:false`, nothing sent).
- the new OVP must be `>= V-SET + 0.5 V`, the new OCP `>= I-SET + 0.10 A` (`protection_below_setpoint`).
- each change is a verified FC16 write (0x0053 OVP / 0x0054 OCP) with one retry; a mismatch is an error (state read back). If the second write fails the first stays tightened (safe).
- The limits **persist in the supply (active group M0) across power cycles**. The only way to raise them again is the supply's front panel.
- The Modbus layer reaches 0x0053/0x0054 only through a dedicated `writeProtection()` that itself refuses any value above the device value (defense in depth); the generic write path never allows them. A development build with `-DPSU_ALLOW_PROTECTION_RAISE=1` allows raising up to `PSU_MAX_OVP_CV` / `PSU_MAX_OCP_CA` (25 V / 6 A) and reports `protection_raise_enabled:true`.
Output: `{ovp_v, ocp_a, changed:{ovp, ocp}}`.
```json
{"ovp_v":15,"ocp_a":3,"changed":{"ovp":true,"ocp":true}}
// ovp_v:16 afterwards -> isError
{"error":"raising a protection limit is not possible remotely: use the supply's front panel (ovp_v 16.00 V requested, device has 15.00 V)","code":"would_loosen"}
```

### psu_start (write, destructiveHint)
Atomic run start from OFF. Input: `{volts, amps, lease_s?, ovp_v?, ocp_a?, cutoffs?:{max_voltage_v?, min_current_a?, min_current_after_s?, min_current_hold_s?, max_time_s?, max_energy_wh?, max_charge_ah?}}`.
1. **Validate everything first, nothing written on refusal**: caps (over-cap rejected, never clamped), lease range, cutoff ranges, `max_voltage_v >= volts` (and `<= cap + 1 V`), `min_current_a` 0.05..`amps`, `min_current_hold_s` 5..600 (default 30), `min_current_after_s` 0..86400 (default 30; both need `min_current_a`), `max_time_s` 1..86400, `max_energy_wh`/`max_charge_ah` > 0; link OK; fault == 0; output currently OFF (`output_on` error otherwise: use `psu_set_*` / `psu_keepalive`); no job running; protection tightening requested must not raise (`would_loosen`); the effective OVP/OCP (device value, or the tightened one) must leave 0.5 V / 0.1 A above the **new** `volts` / `amps` (`protection_below_setpoint`).
2. Apply, each write verified: tighten protection, I-SET, V-SET, arm cutoffs, switch ON under the lease. (When a tightening is requested, writes that *lower* a set-point go before it, so that `OVP >= V-SET + margin` and `OCP >= I-SET + margin` hold after every single write; without tightening the order is I-SET then V-SET.) Before arming, the device protection is read again and the margins re-checked.
3. On **any** failure after the first write: verified OFF, previous V-SET/I-SET restored (best effort, verified, **only if the previous value is within the cap and would still sit 0.5 V / 0.1 A below the - possibly tightened - protection**; otherwise it is left at the new value and the result says "not restored"), cutoffs disarmed. Protection stays tightened (safe). The error result carries `rollback:{output_off, v_set_restored, i_set_restored, protection_tightened, cutoffs_armed:false}` and the full `state`.
Cutoffs (evaluated every tick after the poll, on the device, independent of WiFi/tunnel/gateway): `max_voltage_v` (v_out > value in 0.01 V for 2 consecutive polls), `min_current_a` (i_out < value continuously for `hold` seconds, CV mode only, ignored for the first `after` seconds), `max_time_s`, `max_energy_wh`, `max_charge_ah` (on-device integrals). On trigger: stop reason recorded, verified OFF (3 tries + the once-a-second retry latch), cutoffs and job cleared. Cutoffs live in RAM only: after a reboot nothing is armed and only the 60 s boot lease applies.
Output on success: the status object plus `armed` (the same shape as `cutoffs`).
```json
// {"volts":4,"amps":0.5,"cutoffs":{"max_time_s":100}} with the ON write swallowed by the device -> isError
{"error":"output did not turn on within 1.5 s (0x0012 still 0): the ON write had no effect | ROLLED BACK: output OFF (verified); V-SET back at 6.00 V; I-SET back at 1.00 A; cutoffs disarmed","code":"not_confirmed","rollback":{"output_off":true,"v_set_restored":true,"i_set_restored":true,"protection_tightened":false,"cutoffs_armed":false},"state":{ ... }}
```

### psu_ramp (write, destructiveHint)
Input: `{to_volts, duration_s: 1..3600}`. Requires: output ON **under a lease**, link OK, no fault, no job, `to_volts` within the cap and `<= device OVP - 0.5 V`, `to_volts <=` an armed `max_voltage_v` cutoff, and `duration_s <= lease_remaining_s` (otherwise `lease_too_short`: "extend the lease first with psu_keepalive"; the ramp does **not** extend the lease). Steps V-SET linearly from the current value: `n = min(duration_s*5, |dv|/0.01)` steps (so >= 200 ms apart and >= 0.01 V each), each a verified write. Every step re-checks cap, device OVP margin and the armed cutoff. Ends `done`/`completed` when the last verified value equals the target. Aborts on: output off, fault, link loss, a cutoff, lease expiry, `psu_job_cancel`, a protection that was tightened below the next step (`protection`, holds), a verify mismatch (`verify_mismatch`: **holds** the last known value under the existing lease when the read-back value is within the cap and OVP margin, otherwise a verified OFF). Cutoffs keep applying. Output: `{started:true, job:{...}}`.

### psu_charge (write, destructiveHint)
Unattended CC-CV charge job. Input: `{cv_volts, cc_amps, cutoff_amps, max_time_s, taper_hold_s?, max_charge_ah?, set_protection?}` with `cutoff_amps` 0.05..`cc_amps`, `max_time_s` 60..86400 (**required**), `taper_hold_s` 10..300 (default 30), `set_protection` default `true`.
- Preconditions as `psu_start` (link, fault 0, output OFF, no job, margins) plus the **protection guard**: the device OVP must end up `<= cv_volts + 1.0 V` and OCP `<= cc_amps + 1.0 A`. With `set_protection:true` they are first tightened to `cv_volts + 0.5 V` / `cc_amps + 0.5 A` (a device limit that is already tighter is kept; if it leaves less than the 0.5 V / 0.1 A margin the call is refused); with `false` the guard must already hold (`protection_too_loose`, nothing written).
- Runs: I-SET=`cc_amps`, V-SET=`cv_volts` (verified), arms `max_voltage = cv_volts + 0.3 V` and `max_time_s` (and `max_charge_ah`), output ON; the supply does CC then CV. Done (`taper_complete`) when in CV `i_out <= cutoff_amps` continuously for `taper_hold_s`, counted only after at least 30 s on; then verified OFF. A disconnected battery ends the charge the same way (`i_out` falls to 0).
- **Job-bound lease**: while the job runs the device refreshes the lease itself to `min(remaining job time, 3600) + 30 s` every tick, so no keepalive is needed (`psu_keepalive` returns `job_busy`). If the job logic stops running the lease still switches the output off; `max_time_s` bounds everything.
- **Trade-off**: dropping WiFi/the tunnel/the gateway does **not** stop a running charge (it is device-side). Losing the *supply* link, a fault, a cutoff, any switch-off or `psu_job_cancel` does.
- While a job runs `psu_set_voltage`, `psu_set_current` and `psu_output_on` return `job_busy`; `psu_output_off`, `psu_job_cancel` and tightening `psu_set_protection` still work. Only one job at a time.
Output: the status object (with `job` and `cutoffs`) plus `armed`. Progress is `psu_status.job`: `{type:"charge", state, elapsed_s, phase, charge_ah, energy_wh, cutoff_amps, ...}`.

### psu_job_cancel (write, idempotent)
Input: none. A **ramp** stops at the current verified V-SET and the output stays ON under its normal lease; a **charge** switches the output OFF (verified, reason `job_cancelled`) and disarms its cutoffs. No running job: `{cancelled:false}`. Output: `{cancelled, job_type?, output_on, job}`.

### psu_output_on (write, destructiveHint)
Input: `{lease_s?: integer 5..3600 (default 60)}`. Preconditions, all checked against the device immediately before the write: link OK; no latched fault (otherwise: use `psu_clear_fault`); device V-SET and I-SET within the caps; device OVP >= V-SET and OCP >= I-SET. The ON write is FC16; success requires reading back `0x0012==1` and fault `0` within 1.5 s. `job_busy` while a job runs. Output: the full status object (after refresh) with `lease_remaining_s` set.
Failure examples (`isError:true`): `fault` ("fault 1 (OVP) is latched; use psu_clear_fault first"), `protection_below_setpoint` ("protection limit below setpoint: device OCP 0.50 A < I-SET 1.00 A"), `link_down`, `setpoint_over_cap`, `not_confirmed` (write ignored), `invalid_argument` (lease out of range, e.g. "lease_s must be an integer between 5 and 3600 seconds (got 2); not clamped").

### psu_output_off (write, idempotent)
Input: none. Always allowed (also with a latched fault, a dead-looking link, violated preconditions, or a running job - which it ends with reason `manual`). Writes OFF, reads back, up to 3 attempts. Output: status object. If it cannot be confirmed: `isError`, code `off_failed`, message "... output may still be ON; will keep retrying every second" and the firmware keeps retrying in the background.

### psu_keepalive (write)
Input: `{lease_s?: integer 5..3600 (default 60)}`. Replaces the lease with `now + lease_s`. Errors with `not_on` if the output is off or was not started by us (a front-panel switch-on is not adopted), `link_down` if the output state cannot be confirmed, `job_busy` during a charge. Allowed (and needed for long ramps) during a ramp. Output: `{lease_remaining_s}`.

### psu_clear_fault (write, idempotent)
Input: none. Acts only when a fault is latched. The clear write (`0x0012=1`) can turn the output ON on a clean state or with a benign fault code, so it first applies **the same preconditions as `psu_output_on`**, read from the device right then: link OK; device V-SET and I-SET within the caps; device OVP >= V-SET and OCP >= I-SET. If one fails the call returns `isError` (`link_down`, `setpoint_over_cap` or `protection_below_setpoint`), **nothing is written and the fault stays latched**. Otherwise one FC16 write of `0x0012=1` (never repeated), then it reads back. The output stays OFF; call `psu_output_on` afterwards. If the output unexpectedly turned on, it is switched OFF immediately and the call returns `isError` (`unexpected`).
Output: `{cleared, fault_before, fault_after, output_on}` (plus `note` when nothing was latched; the same four fields accompany an error).

### ota_status (read, fw 0.4.0)
Input: none. Never touches the network. Output: `current_version`, `running_slot` (`app0`/`app1`), `state` (`idle` `checking` `available` `downloading` `verifying` `rebooting` `pending_verify` `ok` `failed`), `last_result{kind,reason,version}` (kind `none|ok|rolled_back|refused|failed`; reasons are the library's snake_case codes, e.g. `self_test_failed`, `signature_invalid`, `device_refused`), `available_version` (`null` or the version the last successful check verified), `last_check` (reason of the latest check, `none` = ok), `progress`/`total` (bytes, while downloading), `channel` (`stable|beta`), `auto{mode: off|check|install, interval_h}`, `update_queued` (an `ota_update` was accepted and the download has not started yet), `self_test_waiting` (`null`, or `wifi|tunnel|supply_link|forced_fail` while an image awaits confirmation), and since fw 0.4.2 `rejected` (only present when not empty: the versions, oldest first, at most 8, whose image failed its self-test or rolled back on this unit; they are not installed again). Setting up and releasing: `ota.md`.

### ota_check (fetches, annotations: not destructive, idempotent, openWorld)
Input: none. Closes MQTT for the duration of the call, fetches `manifest.json` + `.sig` from `fw.huynle.com` (blocks up to ~30 s, bounded by the library), verifies the signature and the policy (product, chip, board, channel, newer than the running version, anti-downgrade floor, https, allowed host) and records the result. **Installs nothing and does not touch the supply.**
Output: `{update_available, available_version|null, code, current_version}`. `code` is `none` (update available), or the reason: `not_newer` (already current: a normal, non-error result), otherwise an `isError` result with `error: "update check failed: <code>"` for e.g. `manifest_fetch_failed`, `signature_invalid`, `unknown_key_id`, `key_version_mismatch`, `wrong_board`, `below_floor`, `host_not_allowed`, `busy` (a download or an unconfirmed image is in flight), `rejected` (fw 0.4.2: the offered version already rolled back on this unit, see `ota_status.rejected`; wait for a newer release, or since fw 0.4.3 retry it with `ota_update` `force: true`; the reply carries a `hint`). Without an OTA service: `isError`, code `ota_unavailable`.

### ota_update (write, destructiveHint, openWorld, fw 0.4.0)
Input: `{version: string (required, max 32 chars), force?: boolean (default false, fw 0.4.3)}`: the exact version `ota_check` reported, e.g. `0.4.1`. No `latest`, no prefix match. `force: true` retries a version that failed its self-test or rolled back on this unit (it skips only that `rejected` refusal; the output must still be off, no job, no lease, and the server must still offer exactly that version); the reply then carries `forced: true`. Replaces the running firmware, so it is `destructiveHint`.
Refused with an `isError` result `{started:false, code, error, detail?}`: `version_required` (empty), `no_update_available` (no verified check yet), `version_mismatch` (not the available version), `busy`, `rejected` (fw 0.4.2: that version failed here before; `detail` `<version> failed here before (rolled back)`), `device_refused` with `detail` `output_on|job_running|lease_active` (switch the output off first; the supply link may be down). Any other property, or a non-boolean `force`, is a `-32602` error. See `ota.md` "Rejected versions". On success it returns **immediately** `{started:true, code:"started", version, note}`: the MCP reply goes out first, then the device main loop closes MQTT, re-fetches and re-verifies the manifest (a different/newer release at that moment ends in `version_mismatch` / a refusal visible in `ota_status.last_result`), downloads, hash-checks, and reboots by itself. Poll `ota_status`; the tunnel drops during the reboot. The new image must bring WiFi, the tunnel and the supply link up within 180 s or the previous image is restored.

### device_logs (read, fw 0.4.2, registered by esp-device-core)
Input: `{lines?: 1..200 (default 50), since?: seq >= 0}`. The device's recent console lines (boot, WiFi, tunnel, MQTT, OTA, the 5 s status line and the PSU's own lines) from a static 4 KB ring, oldest first: `{first_seq, latest_seq, dropped, more, restarted, lines[{seq, ms, text}]}`. Poll with `since` = the last `seq` you got. Secrets (token, passwords, PIN) are masked before a line is stored. Contract: esp-device-core `docs/integration.md` "Debugging without a cable". The sim registers it too and logs its own `[sim]` lines.

### config_get (read) / config_set (write), fw 0.4.5, registered by esp-device-core

`config_get` lists every setting (secrets as `set`/`unset`, never a value) with the running `config_hash` (= the status `config_hash`) and the
saved one. `config_set {changes:{key:value}, expect_config_hash}` changes only the remote-settable core keys listed in `device-core.md`
("fw 0.4.5"), all or nothing; `ota_auto`/`ota_interval_h` apply at once, the others after a reboot (`restart_required`). It never reboots.
Gateway policy: `config_get` allow, `config_set` always ask the owner. Contract and replies: esp-device-core `docs/integration.md` "Remote settings".

### identify (read, fw 0.4.3, registered by esp-device-core)
Input: `{seconds?: 1..60 (default 10)}`. Blinks the board's LED (three fast blinks, a pause) for that long and prints `[identify] <device_id> <device_name> for <n> s` on the console (and in `device_logs`). Changes no setting and no output but the LED (`readOnlyHint`, closed world). The PSU's default build has **no LED** (`PSU_LED_PIN -1`, the controller board's LED is unknown), so it answers `{blinking:false, reason:"no LED on this board", device_id, device_name}`; with an LED configured: `{blinking:true, seconds, led_kind, device_id, device_name}`. `seconds` out of range: `isError`, code `bad_argument`. LED build flags: `ota.md` "Finding a unit". The sim registers it too (no LED).

## Using it from the gateway
Over the tunnel the gateway sends `POST /mcp` requests as `req` frames; see `docs/esp32-design.md` section 8. For a test without hardware, point `mcp-gateway tunnel --stdio` at the simulator binary (see `firmware/README.md`).
