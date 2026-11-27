# ESP32-C3 firmware: implementation notes (deviations and resolved ambiguities)

Companion to `esp32-design.md` and `esp32-provisioning.md`. Everything not listed here follows those specs.

## Deviations from the specs
1. **No links2004/WebSockets.** The stock Arduino WebSocket libraries swallow the close code (`clientDisconnect(client, 1000)` on every close frame), so "stop on 4003, back off longer on 4001" is impossible with them. `lib/psu_core/ws_codec` is a small RFC 6455 client (handshake + `Sec-WebSocket-Accept` check, masked frames, fragmentation, ping/pong/close with codes) plus the reconnect policy, host-tested against the RFC vectors. TLS uses `NetworkClientSecure` with the Arduino-ESP32 certificate bundle (validation on; `PSU_TLS_INSECURE` debug flag defaults to 0). The pinned ISRG Root X1 fallback was not needed.
2. **Partition table.** The default 1.25 MB OTA slots are too small (image 1.39 MB); `partitions.csv` uses two 1.875 MB slots on the 4 MB flash.
3. **PlatformIO Core >= 6.2.0 required** for the pioarduino platform; the build was done with Core 6.2.0 from a venv. `-I .../libraries/Network/src` is added because PlatformIO's LDF does not hand the core's `Network` library to `WiFi`.
4. **MQTT topics** are `<mqtt_prefix>/{telemetry,status,online}` with the prefix defaulting to `psu/<device_name>` (provisioning addendum), not the fixed `psu/zk10022b/...` of the design spec.
5. **Protection gating** (v1 text, superseded by tools v2, see below): the compile-time flag is now `PSU_ALLOW_PROTECTION_RAISE`; it is a runtime flag in `PsuLimits` (not `#if`-removed code) so both builds are unit-tested. `psu_set_protection` is always listed and tighten-only.
6. `psu_limits` has one extra field (`min_lease_s`), `psu_recent_samples.period_ms` is the spacing of the returned rows (200 ms x step), and `psu_clear_fault` adds a `note` when nothing was latched. `initialize` adds an `instructions` string and `serverInfo.name` carries the device name suffix.

## Ambiguities and how they were resolved
- **Rounding vs clamping:** a value is rejected if its rounded 0.01 resolution value exceeds the cap (20.004 V is accepted as 20.00 V; 20.006 V is rejected).
- **While ON, `psu_set_voltage/current`** additionally refuse a value above the device OVP/OCP (it would trip the supply).
- **Link loss while ON** latches an OFF request that is retried every second until the OFF is confirmed, even if the link comes back first (the spec says "keep trying to write OFF every second").
- **Boot lease** is adopted only at boot; a front-panel switch-on later is not adopted and `psu_keepalive` refuses it.
- **`validate()`** is syntax/range only; `missingRequired()` (wifi_ssid, gateway_host, tunnel_token) decides "complete". The first-boot config (name + PIN) is persisted so the PIN survives reboots. The portal requires a complete result; the console `save` allows an incomplete one with a note.
- **Setup AP in provisioning mode** stays open until a config is saved; the 600 s window applies to requested/fallback windows on configured units.
- **Handshake without `Sec-WebSocket-Protocol` echo** is tolerated; a wrong echo is rejected. HTTP 401/403 on the upgrade backs off 5 min instead of stopping for good (only close 4003 stops).
- **Unknown console commands** do not echo the typed word (it could be a pasted secret).
- **MQTT** is compiled in by default (`PSU_MQTT=1`) and only runs in normal mode with `mqtt_enabled`.

## Tools v2 (`esp32-tools-v2.md`): deviations and resolved ambiguities
Where the spec was ambiguous the safer reading was taken.

**Recording / ring**
- `Sample` is 16 bytes (32-bit seq, 32-bit capture time = low 32 bits of the clock, ages by wrapping subtraction, exact below 49 days). `PSU_RING_SAMPLES` is **2400** (37.5 KB, 8 min). The spec's condition (">= 80 KB heap stays free") could not be *measured* without hardware; it is estimated as ~117 KB (spec figure, with the old 28.8 KB ring) + 28.8 - 37.5 = ~108 KB, minus the few hundred bytes of new state. `psu_info.heap_free`/`heap_min_free` exist so this is checked at bring-up (`esp32-bringup.md` step 5.4); build with `-DPSU_RING_SAMPLES=1200` if it is short.
- `psu_recent_samples` with `since` returns `period_ms` 200 (step ignored); `oldest_seq`/`latest_seq` are 0 on an empty ring; `latest_seq` is the newest stored seq (not the counter after a `clear()`).
- `boot_id` is set by the glue (`esp_random()` after WiFi is started; `std::random_device` in the sim); unset it is `00000000`.

**Protection**
- `0x0053/0x0054` are not in the generic allow-list at all; the only path is `ModbusMaster::writeProtection(addr, value, deviceValue, raiseCeiling)`, which refuses (nothing sent) any value above the device value unless the build allows raising and the value is within the ceiling. The controller checks the same rule first (two independent layers; mutation-tested separately).
- `psu_set_voltage/current` read the device OVP/OCP **fresh** before every write (not the poll cache) and refuse when they cannot be read. The margin rule is `raw + margin <= protection` (exactly OVP-0.5 V is allowed).
- `psu_limits.protection_write_enabled` was replaced by `protection_raise_enabled`; `PSU_ALLOW_PROTECTION_WRITE` is now a compile `#error` so a stale build flag cannot silently mean something else.
- `psu_set_protection` is annotated `destructiveHint:true, idempotentHint:true`. All checks of both fields precede any write. A value above the device limit is `would_loosen` (message text as in the spec, with the requested/device values appended).

**`psu_start` / `psu_charge`**
- Write order: the spec order (tighten, I-SET, V-SET) is used when no tightening is requested **as I-SET then V-SET**; when a tightening is requested, writes that lower a set-point go first, then the tightening, then writes that raise one. This keeps `OVP >= V-SET + margin` and `OCP >= I-SET + margin` true after every single write (tested by replaying the write log), which the spec order would violate when e.g. 18 V -> 5 V with `ovp_v` 6. Set-points that already equal the target are not rewritten.
- After the writes the device protection is read again and the margins re-checked before arming and switching ON (defense in depth).
- Rollback restores the previous V-SET/I-SET only if the previous value is within the hard cap **and** would still sit a margin below the (possibly tightened) protection; otherwise it is left at the new, safe value and the result says "not restored". A previous value above the cap (set on the front panel) is never written back.
- A stop is recorded when it is **requested** (so it is visible even if the OFF needs the retry latch), once per ON period.
- Extra validation beyond the spec (rejected, never clamped): `max_voltage_v <= cap + 1 V` (so charge's cv+0.3 V fits), `min_current_a <= amps`, `min_current_after_s/hold_s` without `min_current_a` is an error (silently ignoring would hide a typo), upper bounds 1e6 Wh / 1e5 Ah.
- `psu_charge`: a device limit that is already tighter than `cv+0.5 V`/`cc+0.5 A` is kept (tighten-only) and must still leave the margin, else refusal. The job-bound lease (`min(remaining, 3600) + 30 s`) is intentionally exempt from `max_lease_s` (3630 s at most), refreshed only on a healthy link. `taper_complete` timing starts counting only after 30 s on (`PSU_CHARGE_MIN_ON_S`); the 30 s is the spec's, the constant is new.
- While a job runs: `psu_set_voltage/current/output_on` -> `job_busy`; `psu_keepalive` -> `job_busy` for a charge (the job owns the lease) but is allowed for a ramp; `psu_output_off`, `psu_job_cancel` and tightening protection always work. (The spec only said "starting a second job returns job_busy"; letting a caller change V-SET under a charge/ramp would defeat the job's guarantees.)

**Cutoffs and integration**
- `max_voltage`: strict `>` on the raw 0.01 V reading, counted per V/I reading (poll, status refresh), reset by any in-range reading. Time/energy/charge fire at `>=`. `min_current` needs CV mode, `after` elapsed, `i_out < value` continuously for `hold`; any contrary reading restarts the hold.
- Integration starts when the output is switched ON by us (zero start sample) or first seen ON (front panel, found at boot); resets at every new ON; the last value stays readable after OFF. Across a gap > 2 s the larger of the two end readings is used. Current below ~0.05 A reads 0 and is undercounted (documented, tested).
- Cutoffs/jobs are only evaluated while the supply link is OK and no OFF is pending; link loss ends the run immediately (`link_lost`) and the existing once-a-second OFF latch takes over.
- Stop reasons beyond the spec list: `start_failed`, `job_aborted`. A front-panel switch-off is recorded as `manual`; an unannounced OFF with a fault code as `fault`. `boot_recovery` = the lease that expired was the 60 s boot-adoption lease.

**`psu_ramp`**
- Spec conflict: section 0.3 ("a failed/aborted job always ends with a verified OFF, or for ramp cancel a held set-point") vs 5.1 ("a failed verify aborts and holds"). Resolved as: a verify failure holds the last *known* value under the existing lease only if it was read back and is within the cap and the OVP margin; otherwise a verified OFF (`job_aborted`). A protection tightened below the next step aborts the ramp and holds (`protection`). A ramp to the current value is `done` immediately without writes. A ramp to a value above an armed `max_voltage` cutoff is refused.

**`psu_info`**
- `wifi.ssid` is included (allowed by the spec); there is no field for any password/token/PIN in `PlatformInfo`, and a test pins the exact key set. `tunnel.reconnects` counts connections after the first; `last_close_code` is `null` until the first close. `build` = firmware version + compile date/time.

**Simulator**
- `--battery CELLS,AH,SOC[,R]`, `--speed N` (accelerated clock) and a `#sim <cmd>` stdin control channel (disconnect-battery, soc, ignore-writes, drop, vset, ocp, panel-off, ...) exist only in the host sim (answered on stderr, never reachable through MCP). `ZkSim` gained `battery`, `ignoreWritesTo(addr, n, skip)` and an `onWrite` callback for tests.
- The firmware version is 0.2.0.

## Response memory budget (fix for the tools/list abort, fw 0.2.0 on the real board)
**Symptom.** On the real ESP32-C3 the gateway's `tools/list` made the firmware `abort()` (decoded: `std::bad_alloc` from `operator new` inside ArduinoJson `TextFormatter::writeRaw` -> `std::string` growth). Free heap after WiFi+TLS is only ~96 KB and fragmented. The tools/list reply is 12.6 KB, and the old path held, at once: the `JsonDocument` of all tools, the serialized `std::string` (doubling 12.6 -> 16 -> 32 KB), the base64 copy per 32 KiB chunk, the wrapped frame JSON, and (in `main.cpp`) the masked WebSocket frame copy. `psu_recent_samples` with 200 rows and (less) `psu_limits`/`psu_info` took the same path. The host tests had no heap limit and could not see it.

**Measured before the fix** (new suite `test/test_memory`, tracking `operator new`, request handled through `TunnelSession`): tools/list: largest single allocation **24,576 B**, peak extra live heap **61,488 B**; `psu_recent_samples count=200`: **24,576 B / 49,264 B**.

**Fix (streaming, no whole-body copy anywhere).**
- `McpServer::handle(body, IBodySink&)` writes the reply piece by piece (`body_sink.h`); `handlePost` is now a thin wrapper that collects it in a string (tests, stdio sim). tools/list serializes **one tool at a time**; `psu_recent_samples` serializes the header and then **one row at a time**; a tool result's `text` field is produced by streaming the same structured value through an escaping writer (same escapes ArduinoJson uses), so there is never a copy of the structured JSON as a string.
- `TunnelSession` turns the stream into frames immediately: raw chunk buffer of `kDefaultChunkBytes` = **1536 B** (was 32 KiB; multiple of 3, so only the last frame has base64 padding), the data frame is built in place with `base64Append` (no temporary base64 string, no `JsonDocument` per frame), head/end frames use a stack `snprintf`. The wire protocol is unchanged (head, data*, end; the spec allows up to 32 KiB per data frame, many small frames are valid).
- `main.cpp`: `TunnelClient::sendText` writes the WebSocket frame with `ws::writeMaskedFrame` (header + masked payload in <= 512-byte pieces straight to the TLS client) instead of `ws::encodeFrame`'s whole-frame copy. The receive path (`pumpOpen`) is wrapped in `catch (std::bad_alloc)` -> drop the connection and reconnect.

**Measured after the fix** (same tests, limit 4096 B single allocation / 16384 B peak extra live): tools/list **2,120 B / 7,760 B**; samples-200 **2,120 B / 8,816 B**; psu_info 2,008 / 5,688; psu_status 1,864 / 5,688; psu_limits 2,120 / 7,808; initialize 1,544 / 2,368. The reassembled replies are **byte-identical** to the pre-fix output: golden length + FNV-1a hashes for tools/list (12,591 B), samples-200, psu_status, psu_limits, a tool error and an RPC error with escaped id/name were captured from the old code (main 15f05a8) and are pinned in the test; the stdio sim's tools/list output was compared with `cmp` old vs new.

**Graceful failure.** The esp32c3 build has C++ exceptions enabled (`CONFIG_CXX_EXCEPTIONS=y`, `-fexceptions`; `CONFIG_COMPILER_CXX_EXCEPTIONS_EMG_POOL_SIZE=0` means the exception object itself is malloc'd, which is fine while small blocks are free, as they are on a fragmented heap). `TunnelSession::onFrame`/`handleReq` catch `std::bad_alloc`: before the response started -> a tiny HTTP 500 JSON body (or the request is dropped if even that does not fit); after the head was sent -> the stream is terminated with `{"t":"end","id":N,"e":"internal"}`, a string prepared *before* the head went out so ending it needs no allocation. Tested by failing the Nth allocation for every N across a whole tools/list and samples-200 request (one-shot and "all allocations after the Nth fail"): no exception escapes, no leak (live bytes return to baseline), a started response is always terminated, and the session keeps working. The test also shows the request is never executed twice and `psu_output_off` still works after any failure.
**Heap guard (pre-check).** `McpServer::setHeapGuard(largestFreeBlock, PSU_MIN_FREE_BLOCK = 8192)`: if the largest free block is smaller, every request except `psu_output_off` (and notifications, which have no reply) is refused with **HTTP 503** and JSON-RPC error -32000 before anything runs, so nothing is written to the supply. `psu_output_off` is never refused: switching OFF is always allowed; if it then runs out of memory the dead-man lease and the OFF retry latch still apply. The firmware wires it to `ESP.getMaxAllocHeap()`.
**Observability.** `PlatformInfo.heap_largest_block` -> `psu_info.heap_largest_block` and `maxblk=` on the 5 s console status line and the console `status` command (alongside `heap=`).

**Deviations / notes.** `serverInfo`/firmware version was not bumped (0.2.0: golden `psu_status`/`psu_limits` outputs carry it); the build string in `psu_info` has the compile time. A request `id` is echoed as a small string (a 16 KiB `id` would still be copied once; request bodies are bounded to 16 KiB anyway). The request side (`onFrame` parses the whole request frame into a `JsonDocument`) is unchanged and is bounded by the 16 KiB body limit; a request that large can still fail, gracefully (500/drop) rather than abort. The ArduinoJson output path writes byte by byte through a virtual call into a std::string chunk buffer: fine at 12-20 KB, not measured for speed on the C3.

**Not verifiable without hardware:** the real free heap and largest block at runtime with WiFi+TLS+tunnel up while a gateway refresh runs (watch `maxblk=` on the console and `psu_info.heap_largest_block`/`heap_min_free`); that `bad_alloc` is really catchable on the C3 when the heap is truly exhausted (exceptions are enabled in the sdkconfig and the code is guarded, but the failure was only simulated on the host); the throughput/latency of many small TLS records (each frame is now 5-6 `tls.write` calls); mbedTLS's own allocations while sending.

## Not verifiable without hardware
Tools v2 additionally: that the real supply accepts and reads back FC16 writes to 0x0053/0x0054 (and that they persist in group M0), the real CV/CC flag and current readings at low current and with a real lithium pack (taper detection depends on `0x0011` and the 0.05 A resolution), how a real supply behaves with a battery connected/disconnected at the output (back-feed, decay), the heap actually free with WiFi+TLS up and a 2400-entry ring, the time the blocking verified writes of `psu_start`/ramp steps take against the 15 s watchdog on the real UART, and the `reset_reason` strings on a real brown-out/panic. Everything else in this file as before:
SoftAP, captive DNS on real phones, NVS persistence across power loss and brown-out, USB-CDC console, live TLS to a real gateway, UART timing against the real supply, ArduinoOTA, button/LED pins, entropy quality of the hardware RNG at first boot (the PIN is generated after WiFi is started so the RF noise source is active).

## v0.3.0: limits for the module's full range (125 V / 22 A / 1500 W)
Owner decision: the ZK-10022B is a **step-down** converter (the old README said buck-boost) rated 0-125 V, 0-22 A, 1500 W, input 11-140 V, output at most about 0.95 x Vin - 1 V. The owner explicitly wants no 60 V guard and no other artificial clamp.

**Changed defaults.** `PSU_ABS_MAX_VSET_CV` 3000 -> **12500**; `PSU_ABS_MAX_ISET_CA` 1000 -> **2200**; `PSU_MAX_VSET_CV` 2000 -> 12500; `PSU_MAX_ISET_CA` 500 -> 2200; new `PSU_ABS_MAX_POWER_W` = `PSU_MAX_POWER_W` = 1500; `DeviceConfig` defaults now equal the ceilings (new field `max_power_w`, NVS key `pmax`); `PSU_FW_VERSION` 0.2.0 -> **0.3.0**; sim supply Vin 12 V -> 19.5 V (test rig 140 V). Console: `set max_power_w`, `limits <v> <i> [w]`; portal field `max_power`.

**Decisions and ambiguities (safest reading).**
- Existing NVS values are never rewritten: a stored 2000/500 stays and is shown in `psu_limits` next to the ceilings. A missing `pmax` key (older firmware) takes the 1500 W default.
- vmax_now = floor(0.95 x Vin_cV) - 100 cV, in integer centivolts, never negative; **no hysteresis**: the floor is the only tolerance and errs on the safe side (19.56 V -> 17.58 V, not 17.582). Vin is the 0.01 V register 0x0005 (labelled "inferred" in the register map and **not verified against a real reading by this work**; the sim default is 19.5 V, the bench supply is reported to run from ~19.56 V).
- The input check uses a **fresh** read (set_voltage reads V-SET, I-SET, Vin in one block; start/ramp/charge read the status block), so a sagging input is seen immediately. If it cannot be read the existing link error is returned and nothing is written. During a ramp an unreadable Vin ends the run like a failed step write (`link_lost`, verified OFF).
- `over_power` compares V-SET x I-SET <= max_power_w x 10000 in centi-units (equal is allowed). `psu_start` judges only the NEW pair; the old pair at the panel is irrelevant. `psu_output_on`/`psu_clear_fault` additionally refuse a pair already above the cap (a panel set-point can otherwise bypass the cap by switching on); this is a stricter reading than the requirement text, chosen because those writes can turn the output ON.
- Ramp: the target is checked up front (vin + power vs the current I-SET); each step re-reads Vin and re-checks power; on violation the ramp ends `aborted` with reason `vin_limited` / `over_power`, holds the last good V-SET under its lease (like a cancel).
- `psu_limits` is live (refreshes first); `vin_v`/`vmax_now_v` are `null` when the link is down. `ceiling_*` are reported next to the effective caps. `psu_info.config.caps.max_power_w` added (key whitelist test updated).
- The old 20 V / 5 A tests were not weakened: suites that test cap logic run with a `legacy()` 20 V / 5 A limits set; the new defaults are covered by `test_limits`.
- The sim models Vin (`--vin V`, `#sim vin V`) and, unless `--ideal`, limits its output to 0.95 x Vin - 1 V like the real converter (`ZkSim::limitOutputByVin`, default off in unit tests).

**Golden hashes (`test_memory`) deliberately changed**, each checked field by field against the 917b1da output (structural JSON diff of the sim): `tools/list` (schema maxima 20->125, 5->22, cutoff 21->126, descriptions of psu_limits/set_voltage/set_current/start/ramp; 12,591 -> 13,258 B), `psu_limits` (+ceiling_v_set, ceiling_i_set, power_cap_w, vin_v, vmax_now_v), `psu_status` (fw_version 0.3.0 and v_in 140 V in the rig; +2 B) and the tool error (it embeds the same status). **Unchanged:** `psu_recent_samples` count 200 and the RPC error with escapes. Memory budget with the larger tools/list: tools/list max single allocation 2,120 B, peak extra live 7,760 B (limits 4,096 / 16,384): unchanged.

**Not verifiable without hardware.** That register 0x0005 really is the input voltage in 0.01 V on the real unit across its range, and that the real converter's limit is close to 0.95 x Vin - 1 V (the formula is the owner's, from the module data); how the supply behaves when V-SET is above what its input allows (the new check prevents it); behaviour at 125 V / 22 A / 1500 W (thermal, OVP/OCP margins, back-feed, the 140 V input); the real timing of the fresh Vin read before each ramp step (one extra Modbus transaction per step, ~16 ms) against the 15 s watchdog; the NVS behaviour of a unit upgraded from 0.2.x.

## v0.3.1: MQTT over TLS
**What changed.** `DeviceConfig.mqtt_tls` (new configs: on, default port 8883; existing NVS without key `mtls`: on iff port 8883; a stored value wins). All decisions are in `lib/psu_core/mqtt_logic` (transport plan, heap guard, backoff/session state machine, publisher) and host tested; `src/main.cpp` only moves bytes. TLS uses the tunnel's CA bundle and connects by host name (SNI + hostname check). A source lint in `test_mqtt` fails the build if the MQTT section of `main.cpp` ever calls `setInsecure`/references `PSU_TLS_INSECURE`/subscribes, or stops using the bundle, the plan's server name or `MQTT_BUFFER_BYTES`. Telemetry payload gained `seq` and `boot`, loses `t` until SNTP is valid, and is hand formatted (no heap); the old `telemetryJson` is removed. `Sample` gained `fault` (the exact register value) in the former padding byte (still 16 B). Version 0.3.1.

**Expected mbedTLS cost (estimate, not measured).** `CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN=16384`, no variable or dynamic buffers => per TLS session two ~16.7 KB record buffers (~34 KB) + ~6 KB context, plus a ~15-20 KB transient during the handshake (cert chain parse, ECDSA verify, ECDHE) => ~40 KB steady, ~55-60 KB peak for MQTT on top of the tunnel's. With ~96 KB free after WiFi + tunnel (measured earlier) that leaves roughly 55 KB while connected, so MQTT TLS is tight but expected to fit; the guard makes it safe if it does not.

**Guard thresholds (config.h, to be tuned on hardware).** Start TLS: free >= 72,000 B and largest block >= 24,576 B (plain: 30,000 / 14,336). Drop a running session: largest block < 10,240 B or free < 20,000 B (hysteresis against the start values). The MCP guard refuses at 8,192 B, so MQTT is shed first; a test asserts `DROP_BLOCK >= MCP guard + 2 KB`. MQTT TLS additionally waits for valid time and until the tunnel is up or 90 s of uptime have passed ("the tunnel gets its memory first"). Memory-driven waiting is not a failure (no backoff); a connect failure or a loss backs off 10 s .. 5 min (an up time under 60 s does not reset the backoff), logging the reason once per step. psu_info/console `status`/5 s line show `mqtt=up|down: why|backoff Ns: reason|off`.

**Buffer.** Worst-case status (finished charge job + all five cutoffs armed + 125 V/22 A values + longest strings) is **870 B** (idle sim status 577 B; the "~725 B" quoted earlier was an idle device). Buffer 2048 B (topic <= 74 B + 7 B header + 870 B = 951 B, 2.1x margin), one allocation, asserted by test; a payload that does not fit, or a refused `publish`, increments `psu_info.mqtt.dropped` and is never truncated. Telemetry (94 B) and status use a 2 KB static scratch, nothing is allocated per telemetry publish; the status document uses one ArduinoJson pool (1 KB on the ESP32-C3) every 10 s.

**Finding about the memory test harness (affects the earlier tools-list-oom report).** `test_memory`'s tracking `operator new` does **not** see ArduinoJson, which allocates with `malloc`. The measured 2,120 B / 7,760 B for tools/list therefore cover std::string/frame buffers only; ArduinoJson's pools (1 KB each on the 32-bit target, 4 KB on the 64-bit host, one document at a time) come on top, still well below the 4 KB / 16 KB limits but not asserted. The new publish-path tests measure the status document by passing an explicit tracking `ArduinoJson::Allocator`; the MCP path is not covered that way yet (follow-up).

**Deviations / decisions.** Telemetry is built from the newest ring sample (not the live registers) so `seq` identifies exactly the published values; only the newest unpublished sample is sent, so a gap in `seq` is possible under load. `fault` is the exact register value (6 stays 6), via the new `Sample.fault`. The portal checkbox is accompanied by a hidden `mqtt_tls_form` marker (an unchecked box only counts when the form was really submitted; the existing `mqtt_enabled` checkbox still resets on a partial post, unchanged). No validation error for TLS with an IP-address host (it just fails the host name check at connect time with a clear reason). The DNS lookup and a 3 s TCP probe precede the TLS handshake (as for the tunnel) and the task watchdog is removed around the blocking handshake (bounded by `setTimeout(8)`).

**Not verifiable without hardware.** The real handshake with mqtt.huynle.com (TLS 1.2 ECDHE-ECDSA-AES256-GCM-SHA384 and 1.3, chain YE2 -> ISRG Root X1/X2, whether the bundle contains the needed roots and `PubSubClient` + `NetworkClientSecure` hostname verification behave as assumed); the actual heap with two TLS sessions and whether the start/drop thresholds are right; the time the blocking connect takes against the 15 s watchdog; broker ACL behaviour (`psu/lab-psu/#` allowed, `cmd/#` denied) and the retained/LWT behaviour; Telegraf ingestion of the new keys; NVS upgrade of a unit that already stored `mp`/`me` without `mtls`.

## Follow-up (fw 0.3.1): console `show` truncation, measured heap with two TLS sessions, memory options
**Bug: `show` stopped after ~250 characters (seen on the real device, TLS and plain config).** Cause: `main.cpp` called `Serial.setTxTimeoutMs(0)`. The USB-CDC (`HWCDC`) driver has a 256-byte TX ring; with a terminal attached, `write()` waits `tx_timeout` for space per chunk and gives up after 20 failed waits, dropping the rest. With a 0 ms timeout that happens at once, so anything longer than ~256 bytes loses its tail; `show` is ~900 B and ended inside the `mqtt_tls` line (the cut was at exactly 250-256 B; the settings were stored correctly, only the print was cut). `renderShow` itself was never wrong (tests now assert all 21 keys, one line each, no NUL, printable ASCII, secrets masked, for TLS on and off). Fix: `lib/psu_core/console_out` (`consoleWriteAll` + `IConsoleSink`) writes in <= 64 B chunks, never more than the free ring space, waits 1 ms (feeding the watchdog) for the host to drain, resets a 50 ms stall timer on every byte of progress, gives up on the rest only when a terminal is attached but reads nothing for 50 ms (so the main loop, lease and Modbus polling are never held up long), and never waits when no terminal is attached. `main.cpp` implements the sink on `Serial` (`availableForWrite`, `Serial` as the connected flag), uses it for console command output, the 5 s status line (which can reach ~250 B with a long MQTT reason) and MQTT log lines, and sets a 10 ms TX timeout instead of 0. **Why tests cannot fully cover it:** the real `HWCDC` ring, ISR drain, host pickup timing and `availableForWrite()` semantics exist only on the chip; tests cover the policy against a model of the ring (including the old behaviour reproducing the exact symptom), and a source lint that fails if `setTxTimeoutMs(0)` or direct `Serial.println(out...)` of console output comes back. Mutation checks: chunk cap, no waiting, no progress reset, blocking when unplugged, glue regressions all killed; "no stall bound" makes the stalled-terminal test loop forever (detected as a hang, not as a clean failure).

**Measured heap on the real device with BOTH TLS sessions (tunnel + MQTT), reported by the owner, not by this work:** during a gateway `tools/list` refresh: free ~38 KB, largest block ~28 KB, minimum free 21.3 KB. Before MQTT: 85-97 KB free, 73.7 KB largest block. So MQTT TLS costs roughly 50-60 KB, in line with the 55-60 KB peak estimated earlier, and the minimum (21.3 KB) is only ~1.3 KB above the `PSU_MQTT_DROP_FREE` = 20,000 B shed threshold. **Thresholds are deliberately unchanged for now** (start TLS: 72 KB free / 24 KB block; drop: 20 KB free / 10 KB block). Consequence to watch: a refresh at an unlucky moment can shed MQTT (it then backs off and reconnects); the MCP guard (8 KB block) is not at risk (28 KB block).

**Options for a later phase (estimates, none implemented or measured):**
1. *mbedTLS asymmetric record buffers / smaller content length* (`CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN` with a 4 KB outgoing record, or `MBEDTLS_SSL_VARIABLE_BUFFER_LENGTH`): the incoming side must stay 16 KB unless the server negotiates max_fragment_length (Let's Encrypt/mosquitto support is not guaranteed), the outgoing side can drop from ~16.7 KB to ~4.7 KB per session. Saves ~12 KB per session, ~24 KB for two, at the cost of rebuilding the Arduino-ESP32 libs (a custom sdkconfig; PlatformIO would need a pioarduino "lib builder" build, the stock precompiled libs cannot be changed from `platformio.ini`). Highest saving, highest effort.
2. *Dynamic/variable buffer length* (`MBEDTLS_SSL_VARIABLE_BUFFER_LENGTH`, currently off) frees the 16 KB buffers when idle and allocates per record: ~10-20 KB average saving but it fragments the heap (bad for the "largest block" metric) and needs the same sdkconfig rebuild.
3. *Smaller sample ring*: 2400 x 16 B = 37.5 KB; 1200 entries (`-DPSU_RING_SAMPLES=1200`, no sdkconfig change) saves 18.75 KB, 600 saves 28 KB, at the cost of 4 / 2 minutes of recorder history (the TSDB path does not depend on the ring, `psu_recent_samples since=` does). Cheapest, but a vector of 37.5 KB is one block: shrinking it also raises the largest free block.
4. *Shed margins*: raise `PSU_MQTT_DROP_FREE` to ~24-26 KB (less chance of the heap hitting the MCP guard, more MQTT flapping) or lower it to ~16 KB (stays connected through refreshes, thinner reserve); better: make the drop decision on `heap_min_free` trends or only when the MCP guard would trip (largest block) instead of total free. Zero RAM saved, pure policy.
5. *Reuse one TLS session*: tunnel and MQTT cannot share a socket, but a long-lived MQTT session avoids the handshake peak; the steady state is what costs. Alternatively publish telemetry through the tunnel (new tunnel frame type) and drop the MQTT TLS session entirely: saves ~40 KB but is a protocol/design change.
6. *Static response/scratch buffers*: the 2 KB MQTT scratch and the status JSON pool (1 KB) are already small; moving them from BSS/heap changes little (< 3 KB).
Recommendation when it matters: measure first (`psu_info.heap_min_free` over a day), then try option 3 (free, reversible), then 1.

## fw 0.3.2: heap headroom (ring halved) and heap observability
**Why.** Measured by the owner on the real C3 with tunnel + MQTT TLS: free ~38 KB, largest block ~28 KB, `heap_min_free` 17.2 KB after a flash (already below the 20,000 B MQTT shed threshold) and 21.3 KB during a gateway tools/list refresh.
**Change.** `PSU_RING_SAMPLES` 2400 -> **1200** (4 minutes at 200 ms; still a compile-time `#ifndef` define, `-DPSU_RING_SAMPLES=2400` restores it). `sizeof(Sample)` is 16 B, so the ring drops from 37.5 KB to 18.75 KB: **expected heap gain ~ +18.75 KB** (free ~38 -> ~57 KB, and because the ring is one contiguous vector the largest block should grow by up to the same amount, if the freed block is the biggest hole; the expectation is the 28 KB block rising towards ~47 KB, not verified). The ring is allocated from the heap at runtime (`std::vector`), so this shows up in heap numbers, not in the static RAM figure of the build. **No TLS/MQTT threshold and no mbedTLS setting was changed** (start TLS 72 KB free / 24 KB block; drop 20 KB free / 10 KB block): with the expected ~57 KB free the 72 KB start threshold is still not met after a cold start, but a session that is up has ~37 KB of margin above the 20 KB shed line instead of ~18 KB; whether MQTT TLS still starts at boot with these numbers has to be seen on hardware (start threshold unchanged on purpose).
**Consequences checked.** `psu_limits.ring_samples` 1200; the `psu_recent_samples` description and docs say 4 minutes and "poll `since` more often than every 4 minutes"; `dropped` now appears after ~240 s without polling (tests: ring wrap at 1200); the recorder derives its poll cap from the ring span (60 % = 144 s; default poll 20 s unchanged) and its tests pin 1200 x 200 ms (a 150 s recorder stall does not drop); the sim transcript text was updated; `docs/esp32-tools-v2.md` (the historical spec) still says 2400, superseded here. **Goldens changed in `test_memory`: two, same lengths:** `tools/list` (the `psu_recent_samples` description says "4 minutes", was "8 minutes") and `psu_limits` (`ring_samples` 2400 -> 1200), verified with a structural JSON diff of the 0.3.1 and 0.3.2 sim outputs; `psu_status` differs only by the (normalised) version, everything else unchanged. Memory budget: tools/list 2,120 B max single / 7,760 B peak; psu_info grew to 7,808 B peak (two more keys; limit 16,384) - still within the budget.
**Observability for the day-long measurement.** `psu_info.heap_min_largest_block` (new): smallest largest-free-block since boot, from the pure `HeapWatch` (lib/psu_core/heap_watch.h), fed by `loop()` on every pass and right after each blocking MQTT TLS handshake (dips inside other blocking calls, e.g. the tunnel's own handshake, are not seen: the platform keeps no such watermark; `heap_min_free` remains the platform's own total-free watermark). `psu_info.mqtt.sheds` (new): running MQTT sessions dropped for low memory. Both are on the 5 s console line (`minblk=`, `minfree=`, `sheds=`) and in the console `status` (`minblk=`, `sheds=`). Key whitelist tests updated. The sampling cost is one `ESP.getMaxAllocHeap()` per loop pass, which `mqttLoop` already did.
**Not verifiable without hardware.** The real heap gain (and the change in largest block); whether MQTT TLS now starts at boot / how often it sheds (`mqtt.sheds`, `heap_min_largest_block` over a day); that the per-loop `getMaxAllocHeap()` sampling costs nothing noticeable; that a 4-minute ring is enough for the real recorder over the tunnel (the recorder's 20 s poll leaves a 12x margin).

## fw 0.4.0: signed pull OTA (esp-fleet-ota)

Guide: `ota.md`. The library (`huynle/esp-fleet-ota`, pinned by commit in `lib_deps`) does the work; the PSU adds `lib/psu_core/ota_logic.*` (policy hooks, scheduler, queue, config/status formatting, console), `ota_api.h`, `ota_settings.h`, `include/ota_keys.h` and the glue block in `src/main.cpp`.

**Decisions (agent, owner to confirm).**
- **MQTT is closed for every network OTA step** (`ota_check`, the auto-check, the whole download) through `IOtaDevice::mqttHold`, and `MqttSession` has a `held` input that parks it as "paused for a firmware update" with no failure counted and no backoff. After a successful download it stays closed until the reboot; after a failed one it is released. Reason: a third TLS session next to the tunnel + MQTT does not fit the ~96 KB heap (see fw 0.3.1/0.3.2 notes).
- **The library's auto-check is never enabled** (it installs by itself and cannot close MQTT first). `OtaService` runs `ota_auto` `off|check|install` itself, on top of `FleetOta::check()/update()`.
- **`ota_update` returns before the download** (the library's `update()` re-fetches the manifest and does a blocking TLS handshake, which would stall the reply and the tunnel). The tool validates the exact version against the verified available one and `canUpdateNow`, queues, and `OtaService::tick()` (main loop) calls `FleetOta::update()`. Everything refused later (a new release, the output switched on in between) shows up as `last_result` `refused|<reason>|<version>`, and MQTT is given back.
- **Self-test = WiFi AND tunnel AND a successful Modbus poll**, 180 s (library default 120 s). A unit that cannot reach the gateway after an update rolls back by design. `PSU_OTA_SELFTEST_FORCE_FAIL` exists only for `env:esp32c3-rollbacktest` (guarded by an `#error` in `config.h` and a native lint of `platformio.ini`).
- **`lib/psu_core/base64.{h,cpp}` renamed to `psu_base64.{h,cpp}`**: the library uses the Arduino core's `HTTPClient`, which includes `<base64.h>` and was picking up ours (build error `'base64' has not been declared`). Pure rename plus the include lines.
- The key table is `include/ota_keys.h` (public key, SHA-256 fingerprint pinned by a test); a break-glass key is planned as a second entry.
- Settings `ota_auto`/`ota_interval_h`/`ota_channel` are in `DeviceConfig` (validated, saved, shown, console `set`; not in the setup portal; NVS keys `oauto`, `oint`, `ochan`).
- `psu_info.ota` is `null` when no service is attached (sim builds without it; tests). The retained MQTT status gets an `ota{state,last_result,available}` object; the worst case still fits the 2 KB MQTT buffer with the 25 % margin (`test_memory`).
- Only the OTA envs and files above changed behaviour; the sim (`pio run -e sim`) runs the real `OtaService` and `PsuOtaHooks` over a scripted engine (`#sim ota-available <v>|none`, `#sim ota-reset`): there is no network and no image there.

**Tests.** `test_ota` (54: hooks, service, scheduler, settings, console, key fingerprint, build-file lints), `test_ota_integration` (11, `pio test -e native-ota`, needs OpenSSL like the library's own tests: the REAL `FleetOta` against fake HTTP/flash/NVS, including rollback and the 180 s deadline), plus additions in `test_mcp`, `test_config`, `test_console`, `test_mqtt`, `test_memory`. `pio test -e native` skips `test_ota_integration` (`test_ignore`), so the default suite needs no OpenSSL.

**Goldens in `test_memory`: one changed.** `tools/list` (13,258 -> 15,536 B) gained `ota_status`, `ota_check`, `ota_update`; a structural JSON diff of the sim output against main 31fe1be (fw 0.3.2) shows the first 15 tools identical and in order, only the 3 appended. `psu_status`, `psu_limits`, samples and the error goldens are unchanged (the version string is normalised). `psu_info` is not hashed; its new `ota` key is pinned in `test_mcp` (whitelist test). Memory budget with the 18 tools (host measurement, limits 4,096 / 16,384): tools/list max single allocation 2,304 B (was 2,120), peak extra live 9,136 B (was 7,760); `ota_status` / `ota_check` / `ota_update` 2,304 B / 7,200-7,248 B; `psu_info` 9,184 B peak. The retained MQTT status with the OTA object is 1,036 B worst case (870 B without) in the 2,048 B buffer (limit: 75 % of it), its scratch document is unchanged (max single 4,096 B host pool, peak 4,263 B).

**Not verifiable without hardware:** see the last section of `ota.md`.

## Extraction into esp-device-core (fw 0.4.1, no behaviour change)

Details and the library boundary: `device-core.md`. Decisions made while moving (agent, owner to confirm):
- **The library is pinned by commit** (`[device_core] lib`, https://github.com/huynle/esp-device-core). It was consumed by local path during the extraction; a git-ignored `device_core.local.ini` can still point `lib` at a local `symlink://` checkout for development.
- **`DeviceConfig` derives from the library's `CoreConfig`** and registers its five limits with the registry on first construction, so all existing tests keep their typed field access. The NVS namespace (`psucfg`) and every key name and storage type are unchanged.
- **Tests that moved to the library, unchanged apart from the type and name of the product** (123 of 779 `RUN_TEST`s): `test_ws` 24, `test_mode` 25, `test_mqtt` 32 (transport, heap guard, backoff session), `test_console_out` 9 (chunked writer), `test_heapwatch` 6, and 27 of `test_ota`
  (OtaService scheduler, status, console). Two needed a real change: `test_the_old_zero_timeout_write_reproduces_the_real_device_symptom` (the library has no PSU `show` text, so it asserts on a generic long text) and
  `test_mode`'s "limit above the ceiling" case (now `gateway_port = 0`; the PSU's own limit case is `test_an_invalid_limit_keeps_the_unit_in_setup_mode` in `test_registry`).
- **Replaced** (6): the five source lints that read the old `main.cpp` for code that now lives in the library moved to the library's `test_glue_lints`, and the PSU keeps two lints on its own `main.cpp`
  (`test_glue_hands_the_telemetry_and_status_to_the_library_and_leaves_tls_to_it`, `test_glue_wires_the_psu_hooks_into_the_runtime_...`); `test_overview_for_psu_info` became `test_overview_for_the_device_info_tool`.
- **New PSU tests** (`test_registry`, 10): the 0.4.1 flash image loads and saves back identically, older flash (no OTA keys, no power cap key) gets the defaults, the limits are safety settings and never `remote_settable`.
- `native-ota` 11/11. Its integration test offered 0.4.1 as the update while the firmware is now 0.4.1 (`not_newer`), so it failed on main at the 0.4.1 release; fixed in commit ce27277 (it offers 0.9.0).


## fw 0.4.2: library pins for esp-fleet v2 (identity, logs, crash record, rejected versions, bench build)

Library pins: esp-device-core `0097ccc` (0.3.0), esp-fleet-ota `80a45a7`. Everything new comes from the libraries; the PSU wires it in. Safety behaviour,
limits, leases, cutoffs, jobs and the OTA refusal rules are unchanged; `test_registry` still loads the 0.4.1 flash image and writes it back identically.

- **Retained MQTT status identity**: `ProductProfile.product = "zk10022b-psu"` (`PSU_PRODUCT`, also the OTA product), `board = PSU_BOARD` (= `FOTA_BOARD`,
  `esp32-c3-devkitm-1`). The runtime appends `device_id device_name product chip board rssi config_hash last_crash`. The PSU's own worst-case document
  is 1,063 B against `MQTT_STATUS_PRODUCT_BUDGET` 1,537 B (`test_memory`, worst-case values incl. a 32-character version), so the identity is always added.
- **`device_logs`** is registered by `DeviceRuntime::attachMcp` (after the PSU and OTA tools). The PSU's only direct console print (`[config] first boot ...`,
  dev seed builds) now goes through `edcLog()`; a lint in `test_ota` keeps `Serial.print*` out of `main.cpp` (Serial1, the Modbus UART, is untouched).
  The PSU registers no secret setting of its own (its five settings are the safety limits), so no `SettingDef::ref` was needed.
  The sim registers `device_logs` too, over a host `ConsoleLog` fed by its `[sim]` stderr lines.
- **`psu_info.last_crash`**: `PlatformInfo::last_crash` parsed into the reply (an object, `null` when none; a record that does not parse is `null`, never a
  broken reply). Memory budget with a worst-case record: unchanged (max single 2,120 B, peak 4,768 B, `test_memory`).
- **Panic hook**: `-Wl,--wrap=esp_panic_handler` in `env:esp32c3` (bench and rollbacktest inherit it; native lint `test_every_esp32_env_links_the_panic_hook`).
- **Rejected versions (esp-fleet-ota D23)**: `PsuOtaApi` (`lib/psu_core/ota_logic.*`) wraps the runtime's `OtaService` for the MCP tools: it adds the
  `rejected` list to `ota_status` (only when not empty; worst case with 8 x 32-character versions 719 B < the tool's 768 B buffer) and turns the service's
  `no_update_available` for a remembered version into `rejected` with a readable detail. Tested on a fake and end to end against the real library
  (`test_a_rolled_back_version_is_remembered_and_refused_on_re_offer`, `native-ota`).
- **Not done, blocked by esp-device-core 0.3.0** (agent decision: keep the safe behaviour, document, no library change from this repository):
  the `force` flag on `ota_update` / `ota update` (the library's `IOtaApi::update(version)` / `OtaService` / `FleetOtaEngine` cannot pass it, and the service
  refuses anything the last check did not make available), and the `dev` channel for the bench build (`otaChannelValid` allows `stable|beta` only, in the
  console, the boot validation and the manifest URL). `ota_update` keeps rejecting an unknown `force` property (`-32602`, `test_mcp`).
- **Bench env** `esp32c3-bench` = `esp32c3` + `-DPSU_BENCH_ENV=1` (unused by the code today; placeholder for the dev channel and the dev key, see `ota.md`).
- **Versions**: 0.4.2; the rollback test image is `0.4.3-rollbacktest`. `test_ota_integration`'s "newer release appears" case offered 0.4.2, which is
  `not_newer` on 0.4.2; it now offers 0.9.1 (newer than the 0.9.0 it requested, as intended).
- **Duplicate esp-fleet-ota checkout**: esp-device-core 0.3.0's `library.json` still depends on esp-fleet-ota `2adb81a`, so PlatformIO installs a second copy
  (`.pio/libdeps/<env>/esp-fleet-ota@src-...`). The build uses the project's pin (`esp-fleet-ota`, `80a45a7`): verified by `fota_rejected.o` in the build
  and by the code that uses `fota::OtaStatus::rejected` compiling. The library's dependency should be bumped to the same commit.

**Sizes** (pioarduino, `esp32c3`): static RAM 49,192 -> 54,272 B (+5,080: the 4 KB log ring with its line buffer, mutex and crash copy, ~4.7 KB per the
library, plus esp-fleet-ota's rejected list); flash 1,539,435 -> 1,563,057 B; `firmware.bin` 1,622,896 -> 1,652,368 B (+29,472), headroom in the
1,966,080 B OTA slot 313,712 B. **Goldens:** only `tools/list` changed (15,536 -> 15,856 B): the three OTA tool descriptions mention `rejected`
(structural diff of the sim against main 5edf133: same tools, order and schemas).

**Tests:** `native` 667/667 (was 651), `native-ota` 12/12 (was 11).

**Needs hardware:** the panic hook and RTC record, `device_logs` through the gateway, the identity keys on the broker, the rejected list after a real rollback.


## fw 0.4.3: force, the bench flavour (dev channel + dev key), identify, platform pin

Library pins: esp-device-core `5e13e26` (0.5.1), esp-fleet-ota `ecf7793` (code identical to `80a45a7`, adds `keys/esp-fleet-ota-dev-v1.pem`).
Platform pinned to pioarduino `55.03.312` for every ESP env. Safety behaviour, limits (125 V / 22 A / 1500 W, the Vin limit), leases, cutoffs,
jobs, the OTA refusal rules (output on / job / lease) and the NVS layout are unchanged; `test_registry` still loads the 0.4.1 flash image and
writes it back identically.

- **Platform pin**: the moving pioarduino `stable` URL resolved to 61.04.00, which lacks `mbedtls/sha256.h`, so an unpinned clean build failed.
  `env:esp32c3` now names the 55.03.312 zip (bench and rollbacktest extend it); `test_every_esp32_env_pins_the_platform_release` refuses the
  `stable` URL and an override in the derived envs.
- **`force`** (esp-device-core D18): `IOtaApi::check(bool force)` / `update(const char*, bool force)` gained the flag, so `PsuOtaApi` overrides both
  and passes `force` through unchanged (0.4.2 could not: the 0.3.0 interface had no flag, and `ota_update` refused the property with `-32602`).
  `ota_update {"version","force"}`: `force` optional boolean, default false. The PSU policy (`PsuOtaHooks::canUpdateNow`) runs on the forced path
  too, so a forced update is still refused while the output is on, a job runs or a lease is active. `PsuOtaApi` keeps naming the version in the
  `rejected` detail (the 0.5.0 service now answers `rejected` itself, with a generic detail). The PSU's `ota_check` / `ota_update` descriptions
  mention `force`.
- **Bench flavour**: `config.h` derives `PSU_BENCH_BUILD` from `PSU_BENCH_ENV` (only `env:esp32c3-bench`; setting `PSU_BENCH_BUILD` directly is an
  `#error`). It sets `ProductProfile.allow_dev_channel` (D17) and adds the second trusted key `esp-fleet-ota-dev` v1 (`include/ota_keys.h`, PEM
  verbatim from esp-fleet-ota `ecf7793`, fingerprint `d9601240...392b`). The production table is unchanged (one key). `test_ota` compiles the
  key table of both flavours in a subprocess (one test binary can only be one flavour: `kOtaKeys` is an inline variable, two definitions would be an
  ODR violation), computes the fingerprint from the embedded PEM and compares the PEM with the library's file. `scripts/check_dev_key.sh` checks
  the built images (release checklist in `ota.md`).
- **identify / LED**: `DeviceBoard{PSU_BUTTON_PIN, kPsuLed.pin, 15000, kPsuLed.kind}` (`lib/psu_core/psu_board.h`); `PSU_LED_PIN` stays -1 (the
  controller board's LED is unknown) and `PSU_LED_KIND` (a `LedKind`, default `ActiveHigh`) is new. An ESP32-C3-DevKitM-1: `-DPSU_LED_PIN=8
  -DPSU_LED_KIND=LedKind::Ws2812`. The sim registers `identify` like the device runtime does (no LED: `blinking:false`).
- **OTA TX power** (D20): library default kept, 11 dBm during the download. Reason: the controller has been powered from the supply's CON1 +5 V,
  which sagged during a 1.6 MB download; the real fix is a separate 5 V supply. Not overridden in `ProductProfile`.
- **Versions**: 0.4.3; the rollback test image is `0.4.4-rollbacktest`.
- **Duplicate esp-fleet-ota checkout** (as in 0.4.2): esp-device-core 0.5.1's `library.json` depends on esp-fleet-ota `80a45a7`, the PSU pins `ecf7793`,
  so PlatformIO installs both (`.pio/libdeps/<env>/esp-fleet-ota` = `ecf7793`, `esp-fleet-ota@src-...` = `80a45a7`). `src/` of the two is identical
  (`diff -r`), and the link uses the project's copy (`fota_rejected.cpp.o` from `.../esp-fleet-ota/` in `firmware.map`). Pinning `80a45a7` instead would
  remove the second copy but not carry the published dev key file the bench key is copied from.

**Sizes** (pioarduino 55.03.312, `esp32c3`): static RAM 54,272 -> 54,448 B (+176); flash 1,563,057 -> 1,573,105 B (+10,048: identify, the TX power
guard, force); `firmware.bin` 1,652,368 -> 1,664,176 B (+11,808), headroom in the 1,966,080 B OTA slot 301,904 B. `esp32c3-bench` 1,664,400 B
(+224: the dev key and its table entry), `esp32c3-rollbacktest` 1,664,208 B. **Goldens:** only `tools/list` changed (15,856 -> 16,176 B): the `force`
property of `ota_update` and two descriptions (structural diff of the sim against main ee09cdf: same tools, order, annotations and other schemas;
the sim additionally lists `identify` after `device_logs`, as the device does).

**Needs hardware:** a forced update of a real rolled-back version, the `dev` channel against a real dev manifest signed with the dev key, the TX power
change during a download (and whether 11 dBm keeps a unit on CON1 +5 V alive), `identify` on a board with an LED.
