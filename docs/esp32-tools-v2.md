# Tools v2: recording support, tighten-only protection, run control, jobs, diagnostics

> **Update v0.3.0 (limits):** the 20 V / 5 A numbers quoted in this spec are the old defaults. Defaults and ceilings are now 125 V / 22 A / 1500 W, set-points are additionally refused above 0.95 x Vin - 1 V (`vin_limited`) and above the power cap (`over_power`). See `mcp-tools.md` "Limits" and `esp32-implementation-notes.md` "v0.3.0".

Status: spec. Extends `esp32-design.md` (safety rules 5.x stay in force underneath everything here), `mcp-tools.md`, `esp32-provisioning.md`. Real-hardware facts: the register map, protection/fault behaviour and write tests measured on the real supply (`esp32-design.md` section 3, `data/`).

## 0. Principles (non-negotiable)
1. Nothing here may weaken a rule of section 5 of `esp32-design.md`: hard caps (never clamped), read-back on every write, lease dead-man, `output_off` always allowed, address allow-list, clear_fault preconditions.
2. **Remote callers can only make the supply safer or run bounded jobs.** Protection limits can be tightened remotely, never raised.
3. Every job and cutoff is enforced ON THE DEVICE and keeps working when WiFi, the tunnel or the gateway drops. A failed/aborted job always ends with a verified OFF (or, for `psu_ramp` cancel, a held verified set-point under the normal lease).
4. A new tool must not be callable unless its preconditions hold; on refusal nothing is written.
5. New numeric inputs are validated (finite, range) and rejected, never clamped. Schemas carry `minimum`/`maximum`.

## 1. Sample sequence numbers (recording contract)

`psu_recent_samples` (read-only) new input: `{count:int 1..200 (default 50), step:int>=1 (default 1), since?:int>=0}`.
- Every stored sample gets a monotonically increasing `seq` (uint32, starts at 1 at each boot). Samples are taken every `PSU_SAMPLE_MS` (200) only while the supply link is OK; samples missed during a link outage consume no seq (the recorder sees the time gap through `age_ms`).
- A random `boot_id` (8 lowercase hex chars, `esp_random()`/injected RNG, fixed for the whole boot) lets a recorder detect reboots (seq restarts).
- Output: `{boot_id, period_ms, latest_seq, oldest_seq, dropped, samples:[[seq, age_ms, v_out, i_out, p_out, flags], ...]}`; oldest first; `age_ms` = time since the sample was taken, relative to the moment the response is built; v/i/p are numbers in V/A/W; `flags` as before (bit0 output on, bit1 CC, bits2-3 fault code).
- With `since=N`: samples with `seq > N`, oldest first, at most `count`, `step` ignored. `dropped` = number of samples with seq > N that were already overwritten (0 normally; it is `oldest_seq - N - 1` when positive). If N > latest_seq (device rebooted) return the newest `count` samples and `dropped:0`; the recorder detects the reboot via `boot_id`.
- Without `since`: newest `count` samples at stride `step`, same row shape.
- Ring capacity: keep `PSU_RING_SAMPLES` configurable; the implementer should measure `sizeof(Sample)` and the free heap on the esp32c3 build (~117 KB free at runtime now) and raise the default to 2400 (8 minutes) only if >= 80 KB heap stays free; otherwise keep 1200 and say so.
- This changes the row shape (seq prepended). Update `mcp-tools.md`, tests, the sim.

## 2. `psu_set_protection` (tighten-only)

Always listed (the old compile-time `PSU_ALLOW_PROTECTION_WRITE` becomes `PSU_ALLOW_PROTECTION_RAISE`, default 0 = raising impossible; with 1, raising is allowed up to `PSU_MAX_OVP_CV`/`PSU_MAX_OCP_CA`, for development only).
Input `{ovp_v?:number, ocp_a?:number}` (at least one). Rules, all checked against the device state read NOW, nothing written on refusal:
- new OVP must be `<= device OVP` and `>= V-SET + PSU_PROT_MARGIN_V` (0.5 V); new OCP must be `<= device OCP` and `>= I-SET + PSU_PROT_MARGIN_A` (0.10 A). Equal-to-current is an allowed no-op (`changed:false`).
- raising: refuse with code `would_loosen` and the message "raising a protection limit is not possible remotely: use the supply's front panel".
- write each (FC16 0x0053 / 0x0054) with read-back; on mismatch report error, state read back.
- Output: `{ovp_v, ocp_a, changed:{ovp:bool, ocp:bool}}`. Note in the tool description that the limits persist in the supply (active group M0) across power cycles.
- The Modbus write allow-list contains 0x53/0x54 only via this path (tests must prove no other code path writes them, and that a raise is refused with nothing sent).
- `psu_set_voltage`/`psu_set_current` keep their rules; additionally refuse a V-SET above `device OVP - PSU_PROT_MARGIN_V` and an I-SET above `device OCP - PSU_PROT_MARGIN_A` ALWAYS (not only while on) so a set-point can never sit above its own protection.

## 3. Cutoffs (device-side stop conditions)

Cutoffs arm with `psu_start` / `psu_charge` and are evaluated every `tick()` (after the poll) while the output is on. On trigger: switch OFF with the existing verified off (3 tries, retry latch), record the stop, clear job/cutoffs.
Stop reasons (strings): `lease_expired`, `max_time`, `max_voltage`, `min_current`, `max_energy`, `max_charge`, `taper_complete`, `fault`, `link_lost`, `manual` (psu_output_off), `job_cancelled`, `boot_recovery`.
- `max_voltage_v`: v_out > value (raw compare in 0.01 V) for 2 consecutive polls.
- `min_current_a` with `min_current_after_s` (default 30; ignored before this many seconds since ON) and `min_current_hold_s` (default 30, range 5..600): i_out < value continuously for hold seconds, only while mode is CV (not CC).
- `max_time_s` (1..86400): seconds since ON.
- `max_energy_wh`, `max_charge_ah`: on-device integration of v_out*i_out and i_out over the on-time using the poll timestamps (trapezoid, since ON; they are NOT taken from the inferred supply registers). Document that current below ~0.05 A reads 0 so small loads are undercounted.
- `psu_status` additions: `energy_wh`, `charge_ah`, `stop_reason` (string|null; last stop since boot), `stop_uptime_s`, `cutoffs` (armed list with values or null), `job` (see 5).
- Cutoffs live in RAM only; after a reboot nothing is armed and the boot lease (60 s) applies.

## 4. `psu_start` (atomic run start)

Input `{volts, amps, lease_s?, ovp_v?, ocp_a?, cutoffs?:{max_voltage_v?, min_current_a?, min_current_after_s?, min_current_hold_s?, max_time_s?, max_energy_wh?, max_charge_ah?}}`.
1. Validate everything first with no writes: caps, lease range, cutoff ranges, `max_voltage_v >= volts`, all `output_on` preconditions with the NEW set-points taken into account (OVP/OCP margins using the new V/I and any tightening requested), fault==0, link OK, output currently off (refuse if on: use psu_set_* / keepalive).
2. Apply in this order, each verified: tighten protection (if given), set I-SET, set V-SET, arm cutoffs, `outputOn(lease)`.
3. On ANY failure after the first write: verified OFF, restore the previous V-SET/I-SET (best effort, verified, report if not restored), disarm cutoffs; protection stays tightened (safe) and the result says so. The result always states the final state.
Output on success: the status plus `armed` cutoffs.

## 5. Jobs (one at a time) and cancel

`job` in `psu_status`: `{type:"ramp"|"charge"|null, state:"running"|"done"|"aborted", elapsed_s, ...type specific}`; at most one running job; starting a second returns `job_busy`.
- **Abort rules for every job**: output turned off by anything, fault, link lost, cutoff trigger, verify mismatch, lease lost (ramp), `psu_job_cancel`. The reason is recorded.
- `psu_job_cancel` (write): ramp -> stop at the current verified V-SET, output stays on under its lease; charge -> verified OFF with reason `job_cancelled`. No job -> `{cancelled:false}`.

### 5.1 `psu_ramp` `{to_volts, duration_s:1..3600}`
Requires: output ON under a lease, no fault, no job, `to_volts` within caps and <= device OVP - margin, `duration_s <= lease_remaining_s` (else error "extend the lease first with psu_keepalive"). Steps V-SET from the current value to `to_volts` linearly: step period >= 200 ms and step size >= 0.01 V (n = min(duration_s*5, |dv|/0.01)). Each step is a verified write; a failed verify aborts and holds. Done when the last verified value equals the target. Interaction with cutoffs: they still apply.

### 5.2 `psu_charge` `{cv_volts, cc_amps, cutoff_amps, max_time_s, taper_hold_s?, max_charge_ah?, set_protection?}`
Unattended CC-CV charge, device-side. Ranges: `cv_volts`/`cc_amps` within caps; `cutoff_amps` 0.05..cc_amps (reads 0 below 0.05 A); `max_time_s` 60..`PSU_CHARGE_MAX_TIME_S` (86400) REQUIRED; `taper_hold_s` 10..300 (default 30); `set_protection` default true.
Preconditions: all `output_on` preconditions, output currently off, no job, link OK, fault == 0.
Protection guard: device OVP must be `<= cv_volts + 1.0 V` and OCP `<= cc_amps + 1.0 A`; with `set_protection:true` the job first TIGHTENS them to `cv_volts + 0.5 V` and `cc_amps + 0.5 A` (tighten-only rules apply: if that would be below the margins or the guard still fails, refuse); with false the guard must already hold else refuse.
Run: set I-SET=cc_amps, V-SET=cv_volts (verified), arm max_voltage = cv_volts + 0.3 V and max_time, output ON. The supply itself does CC then CV. Done (`taper_complete`) when mode is CV and i_out <= cutoff_amps continuously for taper_hold_s after at least 30 s on (this also ends a charge when the battery is disconnected: i_out falls to 0). Then verified OFF.
**Job-bound lease**: while the charge job runs the device refreshes the lease itself to `min(remaining job time, 3600) + 30 s` each tick, so a long charge does not need keepalive calls; the lease dead-man still ends the output if the job logic stops running, and `max_time_s` bounds everything. Dropping WiFi/gateway does NOT stop a running charge (document this trade-off); losing the supply link does (OFF retry latch).
Status/progress: `job:{type:"charge", state, elapsed_s, phase:"cc"|"cv"|"taper", charge_ah, energy_wh, cutoff_amps}`.

## 6. `psu_info` (read-only)
`{device_name, fw_version, build, reset_reason (string from the platform), uptime_s, heap_free, heap_min_free, wifi:{connected, rssi, ip}, tunnel:{up, reconnects, last_close_code}, modbus:{requests, ok, crc_errors, timeouts, exceptions, retries}, config:{gateway_host, mqtt_enabled, protection_raise_enabled, caps:{...}} }`. No secrets (no token, passwords, PIN, SSID password); SSID allowed. Core code takes platform values through a small provider interface so it stays host-testable; the Modbus counters live in the core `ModbusMaster`.

## 7. Simulator additions (`lib/zk_sim`)
- **Battery load model**: open-circuit voltage curve (3.0..4.2 V per cell, `cells` N, capacity Ah, internal resistance), connected/disconnected, so that CC-CV charging, taper and the disconnected-battery case can be tested; plus the existing resistor load.
- Keep deterministic injected clock; fault-injection hooks already there.

## 8. Tool list and annotations
Final list: `psu_status, psu_recent_samples, psu_limits, psu_info` (read, readOnlyHint); `psu_set_voltage, psu_set_current, psu_set_protection, psu_start, psu_ramp, psu_charge, psu_job_cancel, psu_output_on, psu_output_off, psu_keepalive, psu_clear_fault` (write). Destructive hints: `psu_output_on, psu_start, psu_charge, psu_ramp, psu_set_protection` true. `psu_limits` also reports the new limits (margins, charge max time, cutoff ranges, protection_raise_enabled, ring size/period).

## 9. Acceptance
`pio test -e native` all green with new tests for every rule above (including every refusal path with "nothing written" assertions, atomic-start rollback, each cutoff, job abort reasons, charge on the battery model incl. taper and disconnected battery, tighten-only incl. raise refusal and allow-list proof, seq/since/dropped/boot_id semantics, psu_info masking), mutation checks on the new safety rules, `pio run -e sim` driven through all tools, `pio run -e esp32c3` links with RAM/flash reported (flash must stay below the 1.875 MB OTA slot: report the headroom). Update `docs/mcp-tools.md`, `docs/esp32-design.md` section 5 cross-references, firmware README.
