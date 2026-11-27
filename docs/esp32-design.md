# ESP32-C3 firmware design: ZK10022B controller with built-in MCP gateway tunnel

Status: spec for implementation. Underlying decisions: an ESP32 with MQTT telemetry and a gateway tunnel (instead of a separate host computer), the Modbus-to-MCP bridge running on the ESP itself, and the register map and protection/fault behaviour measured on the real supply (section 3).

## 1. Goal

An ESP32-C3 sits on the supply's CON1 header (Modbus RTU over TTL, 115200 8N1, slave 1). It:

1. **Serves MCP tools through an mcp-gateway tunnel** (it IS the bridge: outbound `wss://` client speaking the gateway's tunnel wire protocol, answering JSON-RPC itself). No separate bridge process.
2. **Enforces all safety rules on-device**, independent of the gateway.
3. **Optionally publishes telemetry to MQTT** (history/HA). MQTT is telemetry-only: **there is no command topic**. Control is only possible through the MCP tunnel.

The same core code also builds natively (host) so it can be unit tested and run as a **stdio MCP server against a simulated supply**, which lets the gateway integration be tested before the hardware exists (`mcp-gateway tunnel --stdio <binary>`).

## 2. Repository layout (under `firmware/`)

```
firmware/
  platformio.ini            envs: esp32c3 (firmware), native (unit tests), sim (stdio MCP server + simulated supply)
  include/config.h          compile-time limits and pins (see §6)
  include/secrets.example.h copy to secrets.h (gitignored): WiFi, gateway URL, tunnel token, MQTT, OTA password
  lib/psu_core/             PLATFORM-INDEPENDENT C++17, no Arduino headers
    modbus_rtu.{h,cpp}      CRC16, frame build/parse, FC03/FC16, over an abstract byte transport
    zk_regs.h               register addresses/scales (§4)
    psu_controller.{h,cpp}  safety layer + polling + lease + sample ring
    mcp_server.{h,cpp}      JSON-RPC 2.0 / MCP (§7)
    tunnel_session.{h,cpp}  gateway tunnel frame handler (§8)
    sample_ring.h
  lib/zk_sim/               simulated supply (register model, §9) used by tests and the sim env
  src/main.cpp              Arduino glue ONLY: WiFi, NTP, UART transport, wss client, MQTT, OTA, main loop
  src/sim_main.cpp          stdio MCP server using zk_sim (one JSON-RPC message per line on stdin/stdout)
  test/test_*/              Unity tests for `pio test -e native`
```

Build/verify commands that MUST work: `pio test -e native`, `pio run -e sim`, `pio run -e esp32c3`.
Libraries: ArduinoJson 7.x (both native and firmware), `links2004/WebSockets` (wss, firmware only), `knolleary/PubSubClient` (firmware only, behind `PSU_MQTT`), ArduinoOTA (core). Use the pioarduino platform for Arduino-ESP32 3.x (`platform = https://github.com/pioarduino/platform-espressif32/releases/download/stable/platform-espressif32.zip`) and `board = esp32-c3-devkitm-1` with USB-CDC-on-boot flags. TLS must validate the server certificate (certificate bundle, or pinned ISRG Root X1 PEM as fallback); an explicit `PSU_TLS_INSECURE` build flag may exist for debugging only and defaults to off.

## 3. Hardware facts (verified on the real supply)

- Supply: Wuzhi ZK10022B, Modbus RTU slave 1, 115200 8N1, FC03 reads, **FC16 for all writes** (FC06 is accepted but ignored for 0x0012).
- Block read 0x02-0x04 takes ~16 ms; 0x00-0x1F ~26 ms. Occasional transient CRC error (~1%): retry reads (3 tries, 100 ms apart max), never treat a single CRC error as a fault.
- **Addresses 0x21, 0x23-0x4F, 0xFF are illegal** (exception 0x02). Read 0x00-0x1F in one request, not 0x00-0x22.
- Output is not actively discharged: after OFF, Vout decays over ~2 s with no load.
- ESP32-C3 pins (configurable in config.h): UART1 RX=GPIO4, TX=GPIO5. 3.3 V logic. A level shifter / isolator sits between ESP and the supply's TTL (level unmeasured).

## 4. Register map used (scales verified unless noted)

| Reg | Meaning | Scale | Access |
|---|---|---|---|
| 0x0000 | V-SET | raw/100 V | R/W (FC16) |
| 0x0001 | I-SET | raw/100 A | R/W (FC16) |
| 0x0002 | Vout | raw/100 V | R |
| 0x0003 | Iout | raw/100 A (reads 0 below ~0.05 A) | R |
| 0x0004 | Pout | raw/10 W | R |
| 0x0005 | Vin (inferred) | raw/100 V | R |
| 0x0006-0x0007 | output charge since ON (inferred) | mAh, 32-bit low word first | R |
| 0x0008-0x0009 | output energy since ON (inferred) | mWh, 32-bit low word first | R |
| 0x000C | seconds since output ON | s | R |
| 0x000D | temperature (inferred) | raw/10 C | R |
| 0x0010 | fault code: 0 none, 1 OVP, 2 OCP, other values exist (6 seen) | | R |
| 0x0011 | CC flag: 1 = constant current, 0 = CV or off | | R |
| 0x0012 | output on/off (FC16 only) | 1/0 | R/W |
| 0x0016 | model id = 10022 | | R |
| 0x0053 | OVP (active group M0) | raw/100 V (13000 = 130.00 V) | R/W |
| 0x0054 | OCP (active group M0) | raw/100 A (2300 = 23.00 A) | R/W |

Fault behaviour (verified): after an OVP/OCP trip the output goes off and 0x0010 latches (1/2) even after the output is switched off and the limit restored. **Recovery needs TWO ON writes**: the first write of 0x0012=[1] clears 0x0010 and leaves the output OFF; the second write turns the output ON. An ON write on a clean state turns the output on immediately.

## 5. Safety rules (implemented in `psu_controller`, enforced regardless of caller)

All numbers below are defaults from `config.h`; the remote side can never change them (they are compile-time).

1. **Hard caps**: `PSU_MAX_VSET_CV = 2000` (20.00 V), `PSU_MAX_ISET_CA = 500` (5.00 A). A request above a cap is **rejected with an error, never silently clamped**. Negative, NaN, or non-finite values are rejected. Resolution is 0.01 (round to nearest).
2. **Read-back verification**: after every write read the register back; mismatch = error result (and retry once). A write is only reported successful when the readback matches.
3. **`output_on` preconditions** (all checked immediately before writing): link OK (last poll < 2 s ago and ok), fault code == 0 (else error telling the caller to use `clear_fault`), V-SET <= cap and I-SET <= cap as read from the device NOW, device OVP >= V-SET and device OCP >= I-SET (else refuse: "protection limit below setpoint"). Then FC16 write 0x0012=[1]; verify within 1.5 s that 0x0012==1 and 0x0010==0; if a fault appears, report it. Never assume a write enabled the output.
4. **Lease (dead-man)**: `output_on` takes `lease_s` (default `PSU_DEFAULT_LEASE_S=60`, max `PSU_MAX_LEASE_S=3600`, min 5). When the lease expires the controller writes OFF (verified, retried up to 3 times). `psu_keepalive` extends the lease (only while the output is ON and ours). On boot, if the output is found ON and no fault, adopt a lease of `PSU_BOOT_LEASE_S=60` (so a reset ESP cannot leave an unmanaged output on). Losing the supply link while on = keep trying to write OFF every second.
5. **`output_off` always allowed**, even with a latched fault or when preconditions fail; it retries up to 3 times and verifies.
6. **`clear_fault`**: only acts when 0x0010 != 0. The clear write is 0x0012=[1], which on a clean state (or with a benign fault code such as the 6 seen on the real supply) turns the output ON, so **before** writing it applies the same preconditions as `output_on`, read from the device NOW: link OK (else `LinkDown`), V-SET <= cap and I-SET <= cap (else `SetpointOverCap`), device OVP >= V-SET and OCP >= I-SET (else `ProtectionBelowSetpoint`). On refusal nothing is written, the fault stays latched, and the message says why (e.g. lower V-SET first). Then it writes 0x0012=[1] ONCE and reads back: expected 0x0010==0 and 0x0012==0. If 0x0012==1 (race: the output turned on instead) immediately write OFF and report it. Never loops.
7. **Protection limits can only be tightened remotely.** *(Superseded by `esp32-tools-v2.md` section 2: the v1 text "not writable / tool not listed" no longer applies.)* `psu_set_protection` is always listed, but a value above the device's current limit is refused (`would_loosen`) and nothing is sent; new OVP/OCP must stay `>= V-SET + 0.5 V` / `I-SET + 0.10 A`; V-SET/I-SET are refused above `device OVP - 0.5 V` / `device OCP - 0.10 A` (always). `0x0053/0x0054` are reachable only through `ModbusMaster::writeProtection()`, which itself refuses raising. The compile-time flag is now `PSU_ALLOW_PROTECTION_RAISE` (default 0; development only).
8. **Never write baud/address, calibration, memory-group, or any register not in §4.** The Modbus layer exposes writes only through an allow-list of addresses {0x0000, 0x0001, 0x0012}; 0x0053/0x0054 only through the tighten-only `writeProtection()` path (tools v2); anything else is refused in code (tested).
9. **No state-changing action on boot** other than the lease adoption/expiry above. The ESP never turns the output on by itself.
10. All tool results and errors include the device state needed to understand them; never swallow errors.
11. **Tools v2 (`esp32-tools-v2.md`) keeps every rule above and adds**: cutoffs (device-side, RAM-only, evaluated every tick), the atomic `psu_start` with verified rollback, one-at-a-time jobs (`psu_ramp`, `psu_charge` with a job-bound lease) and `psu_job_cancel`, stop reasons, and the margins above. Refusals write nothing; a failed or aborted run always ends with a verified OFF (a ramp cancel/verify-abort holds a known-safe verified set-point under its normal lease).

## 6. `config.h` (compile-time)

Pins (`PSU_UART_RX=4`, `PSU_UART_TX=5`), baud, slave id, the caps/leases from §5, poll period (`PSU_POLL_MS=100` for the V/I/P block, `PSU_SLOW_POLL_MS=1000` for the 0x00-0x1F status block), sample ring (`PSU_RING_SAMPLES=1200` since fw 0.3.2, sample period `PSU_SAMPLE_MS=200` i.e. 4 minutes; was 2400 / 8 minutes), telemetry (`PSU_MQTT` on/off, `PSU_TELEMETRY_HZ=5`), MCP server name/version. `secrets.h`: `WIFI_SSID`, `WIFI_PASS`, `GATEWAY_HOST` (e.g. `gateway.huynle.com`), `GATEWAY_PORT` (443), `TUNNEL_TOKEN` (the `mgt_...` bearer token, NEVER committed), `MQTT_HOST/PORT/USER/PASS`, `OTA_PASSWORD`.

## 7. MCP server (JSON-RPC 2.0, Streamable HTTP, single JSON response, no SSE, stateless)

Implement in `mcp_server`:

- `initialize`: echo the client's `protocolVersion` if in {`2025-06-18`, `2025-03-26`, `2024-11-05`} else `2025-06-18`. Result: `{protocolVersion, capabilities:{tools:{listChanged:false}}, serverInfo:{name:"zk10022b-psu", version}}`.
- `notifications/initialized` and other notifications (no `id`): no JSON-RPC response; the HTTP layer answers **202 with empty body**.
- `ping` -> `{}`. `tools/list`, `tools/call`. Unknown method -> error `-32601`. Invalid params/unknown tool -> `-32602`. Malformed JSON -> `-32700` (HTTP 400). Batches (JSON arrays) -> HTTP 400.
- Tool call result: `{content:[{type:"text", text:<compact JSON string>}], structuredContent:<same object>, isError:false}`. Business failures (rejected by safety rules, device errors) are **tool results with `isError:true`** and a text explaining why, NOT JSON-RPC errors.
- Every tool has `inputSchema` (JSON Schema, `additionalProperties:false`) and `annotations`: read tools `readOnlyHint:true`; write tools `readOnlyHint:false`, `destructiveHint:false` except `psu_output_on` and `psu_set_protection` (`destructiveHint:true`), `idempotentHint` where true, `openWorldHint:false`.

Tools (names are exact):

| Tool | Kind | Input | Output |
|---|---|---|---|
| `psu_status` | read | none | `{v_set, i_set, v_out, i_out, p_out, output_on, mode:"off"|"CV"|"CC", fault:int, fault_name:"none"|"OVP"|"OCP"|"unknown", on_time_s, v_in, temp_c, charge_mah, energy_mwh, ovp_v, ocp_a, lease_remaining_s, link_ok, link_age_ms, uptime_s, wifi_rssi, fw_version}` (V/A/W as numbers) |
| `psu_recent_samples` | read | `{count:int 1..200 (default 50), step:int>=1 (default 1)}` (v2 adds `since`) | `{period_ms, samples:[[age_ms,v_out,i_out,p_out,flags]...]}` newest last (v2: `{boot_id,period_ms,latest_seq,oldest_seq,dropped,samples:[[seq,age_ms,...]]}`); `flags` bit0 output_on, bit1 CC, bits2-3 fault code |
| `psu_limits` | read | none | `{max_v_set,max_i_set,max_lease_s,default_lease_s,protection_raise_enabled,device_ovp_v,device_ocp_a, ...}` (v2 adds margins, charge/cutoff/ramp ranges, ring size; see `mcp-tools.md`) |
| `psu_set_voltage` | write | `{volts:number}` | `{v_set, verified:true}` or error |
| `psu_set_current` | write | `{amps:number}` | `{i_set, verified:true}` or error |
| `psu_output_on` | write (destructiveHint) | `{lease_s?:int}` | status after switching on, or error with reason |
| `psu_output_off` | write | none | status after switching off (verified) |
| `psu_keepalive` | write | `{lease_s?:int}` | `{lease_remaining_s}` or error if output is off |
| `psu_clear_fault` | write | none | `{cleared:bool, fault_before, fault_after, output_on}` |
| `psu_set_protection` | write (destructiveHint) | `{ovp_v?:number, ocp_a?:number}` | tighten-only; always listed (v2). New tools `psu_info`, `psu_start`, `psu_ramp`, `psu_charge`, `psu_job_cancel` and the sample `seq/since` contract: see `esp32-tools-v2.md` and `mcp-tools.md` |

## 8. Gateway tunnel client (legacy tunnel wire v1; reference: the gateway's `internal/federation/tunnel/wire.go` and `docs/tunnel.md`)

- Connect `wss://<GATEWAY_HOST>:<port>/tunnel/connect` with header `Authorization: Bearer <TUNNEL_TOKEN>` and WebSocket subprotocol `mcp-gateway-tunnel.v1`. Reconnect with exponential backoff + jitter (1 s .. 60 s), reset after a successful connection. Stop reconnecting hard (log) on close code **4003 (revoked)**; on **4001 (replaced)** back off longer. WebSocket pings must be answered (library default).
- All messages are JSON **text** frames. Gateway -> client:
  - `{"t":"req","id":N,"m":"POST","p":"/mcp","h":{"Name":["v"]},"d":"<base64 body>"}`
  - `{"t":"cancel","id":N}` (ignore; requests are short)
  - Client -> gateway, for each request: `{"t":"head","id":N,"s":200,"h":{"Content-Type":["application/json"]}}`, then 0..n `{"t":"data","id":N,"d":"<base64, <=32 KiB chunk>"}`, then `{"t":"end","id":N}`. Optional `"e":"<class>"` on `end` for errors.
  - Headers are `map<string, array<string>>`. `d` fields are standard base64 of raw bytes.
- Routing of `req`: path starting with `/mcp` (query allowed) and method `POST` -> decode body -> `McpServer` -> 200 + JSON body, or 202 + no data for notifications, 400 for bad JSON, 413 if the decoded body > 16 KiB. `GET` -> 405 (`Allow: POST`). `DELETE` -> 200 empty (session end, stateless). Anything else -> 404. Unknown `t` values are ignored. Responses stay well below the frame limits.
- `tunnel_session` is pure logic: `void onFrame(const char* text, size_t len)` and a callback `send(const std::string& frame)`; the WebSocket and TLS live in `main.cpp`. Must be exercised by host tests with recorded-style fixtures.

## 9. Simulated supply (`lib/zk_sim`)

Register-level model of the ZK10022B behaviour learned in §4, used by unit tests and the `sim` env:
- Holding registers as in §4 incl. mirrors 0x001F/0x0020 of V/I-SET; 0x0016=10022; illegal addresses (0x21, 0x23-0x4F, 0xFF, anything > 0xFE) return exception 0x02; unmodelled valid addresses read 0.
- FC06 on 0x0012 is accepted but has no effect. FC16 on 0x0012 follows §4: value 1 with fault!=0 clears the fault and leaves the output off; value 1 on clean state turns the output on; value 0 turns it off. Writes to V-SET/I-SET/OVP/OCP take effect immediately.
- Optional resistive load `R_load_ohm` (default 18.3): in CV `Iout = Vout/R`; if that exceeds I-SET the sim goes CC (flag 0x11=1, Vout = I-SET*R). OVP trip when V-SET > OVP at turn-on: output off, fault=1. OCP trip when load current > OCP: output off, fault=2. Output voltage decays after OFF (model as immediate step to 0 is acceptable; add a hook to inject decay).
- Fault injection hooks for tests: drop the next N transactions (timeout), corrupt CRC once, force a write to be ignored (readback mismatch), make a write turn the output on unexpectedly.
- Deterministic: time comes from an injected clock; no wall-clock dependence.

## 10. Telemetry (MQTT, optional) - contract as of fw 0.3.1

Publish-only: **no subscriptions, no callback, no command topic** (control exists only through the MCP tunnel). Topics are `<prefix>/...` with `<prefix>` = `mqtt_prefix` or `psu/<device_name>` when empty (valid prefix: 1..64 chars of letters, digits, `_`, `-` and single `/`; no `+`/`#`, no leading/trailing `/`). The broker used by the lab is `mqtt.huynle.com:8883` (TLS), user `lab-psu`, allowed to write `psu/lab-psu/#` only.

| Topic | Retained | QoS | Payload |
|---|---|---|---|
| `<prefix>/online` | yes (also the LWT) | 0 | `"1"` on connect, `"0"` as LWT |
| `<prefix>/telemetry` | no | 0 | one JSON object per new ring sample, at most 5 Hz |
| `<prefix>/status` | yes | 0 | the `psu_status` document, every 10 s (not ingested by the v1 ingester) |

Telemetry payload (exact key order, numbers in V / A / W):
```
{"t":1700000000123,"seq":7,"boot":"1a2b3c4d","v":12.34,"i":0.5,"p":6.2,"on":1,"cc":1,"fault":0}
```
- `v`, `i`, `p`: output voltage, current, power of that sample. `on`: output on. `cc`: constant-current mode (only while on). `fault`: the exact supply fault register (0 none, 1 OVP, 2 OCP, other codes such as 6 are passed through). These seven keys and their meaning are the contract the Telegraf ingester already consumes; unknown keys are ignored by it.
- `seq` (added 0.3.1): the sample-ring sequence number of the published sample, the same `seq` that `psu_recent_samples` returns for that sample, so the two paths can be joined. Only the newest unpublished sample is published each time: a gap in `seq` means samples were skipped (recover them with `psu_recent_samples since=`).
- `boot` (added 0.3.1): the `boot_id` string of `psu_recent_samples` (8 hex chars, random per boot). `seq` restarts at 1 when it changes.
- `t` (epoch milliseconds of the sample = now - sample age): **omitted until SNTP time is valid** (it used to fall back to uptime milliseconds, which corrupts a time series database). An ingester must use its own receive time when `t` is absent.

Transport: TLS (default when the port is 8883) uses the same CA bundle as the tunnel (contains ISRG Root X1/X2), connects by host name (SNI + certificate host name check) and **never** disables verification; plain TCP is used only when `mqtt_tls` is switched off and is shown as `PLAIN TCP (unencrypted)` on the console, `show` and the portal. TLS also waits for valid time. Packet buffer 2048 B (measured worst-case status 870 B; a status that does not fit is counted in `psu_info.mqtt.dropped`, never truncated). Failures back off 10 s, 20 s, ... 5 min and are logged once per step; MQTT never blocks Modbus polling or the tunnel loop, is not started until the tunnel has settled, and is shed first when the largest free heap block drops below 10 KB (the MCP guard refuses at 8 KB).

## 11. Firmware main loop (`main.cpp`)

Single Arduino task structure, non-blocking: poll Modbus on schedule, service the lease/dead-man, feed samples into the ring, pump the WebSocket, MQTT (if enabled), ArduinoOTA. Hardware watchdog enabled with a timeout that comfortably exceeds the slowest blocking call. NTP via `configTime` (needed for TLS validation and timestamps); do not attempt the tunnel until time is valid. The USB CDC console prints a one-line status every 5 s (no secrets). **Must not print the tunnel token or WiFi password anywhere.**

## 12. Acceptance criteria

1. `pio test -e native` passes; tests cover: CRC16 + frame vectors (§12.1), register scaling, every safety rule in §5 (including each rejection path, readback mismatch, retries, lease expiry, boot lease adoption, clear_fault race, address allow-list), MCP methods/errors/annotations/tool schemas (§7, including protection tool hidden by default), tunnel routing (§8) with base64 bodies, notification 202, GET 405, bad JSON 400, oversized 413, chunking.
2. `pio run -e sim` builds a binary that works as a stdio MCP server: piping `initialize`, `tools/list`, `tools/call psu_status` returns valid JSON-RPC.
3. `pio run -e esp32c3` compiles and links for ESP32-C3 with no secrets committed (`secrets.example.h` only) and reports flash/RAM usage.
4. No Arduino headers inside `lib/psu_core` or `lib/zk_sim`.
5. README for the firmware (build, flash, secrets, tests, running the sim against the gateway) and `docs/mcp-tools.md` (tool reference) exist.

### 12.1 Modbus test vectors (CRC16/Modbus, little-endian on the wire)

- Read holding, slave 1, addr 0x0000, count 1: `01 03 00 00 00 01 84 0A`
- Response value 1200 (0x04B0): `01 03 02 04 B0 xx xx` (compute and assert the CRC in tests; do not hard-code a guess)
- FC16 write 0x0012 = 1: `01 10 00 12 00 01 02 00 01 CRC CRC` (compute and assert)
- Exception response (illegal address): `01 83 02 CRC CRC`
