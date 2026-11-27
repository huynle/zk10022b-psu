# ZK10022B ESP32-C3 firmware

An ESP32-C3 on the supply's CON1 header (Modbus RTU over TTL, 115200 8N1, slave 1) that
1. serves MCP tools through an mcp-gateway **tunnel** (it is the bridge: outbound `wss://`, no separate process),
2. enforces every safety rule on the device itself, and
3. optionally publishes telemetry to MQTT, TLS-verified by default (publish-only: there is **no** command topic).

Shared runtime: `../docs/device-core.md`. Specs: `../docs/esp32-design.md` (device/tools/protocol), `../docs/esp32-tools-v2.md` (recording, tighten-only protection, cutoffs, jobs), `../docs/esp32-provisioning.md` (runtime configuration, setup portal, console), `../docs/mcp-tools.md` (tool reference), `../docs/esp32-implementation-notes.md` (deviations), `../docs/ota.md` (signed pull OTA).

## Layout

```
platformio.ini            envs: esp32c3 (firmware), esp32c3-bench (bench units), esp32c3-rollbacktest, native / native-ota (unit tests), sim (stdio MCP server + simulated supply)
partitions.csv            4 MB flash, two 1.875 MB OTA slots
include/config.h          compile-time limits, ceilings and pins
include/secrets.example.h DEV SEED only (see "Dev seed")
lib/psu_core/             platform independent C++17 (no Arduino headers): Modbus, controller, the psu_* MCP tools, the PSU's safety-limit
                          settings and limits console command, the OTA policy. Everything generic (config registry, console, portal, tunnel,
                          WebSocket codec, MQTT, MCP core, runtime) is esp-device-core: see ../docs/device-core.md
lib/zk_sim/               simulated supply + test rig (no Arduino headers)
src/main.cpp              wires the PSU into the esp-device-core DeviceRuntime (Modbus UART, controller, hooks)
src/sim_main.cpp          stdio MCP server on the simulator
test/test_*/              Unity tests (host); test_memory = heap budget of every response path with a tracking allocator, test_run = cutoffs, psu_start rollback, jobs, charge on the battery model
tools/sim_transcript.py   drives the sim binary through every tool (see below)
```

## Build and test

```sh
pio test -e native         # all host unit tests (Unity), 684 cases here (incl. `test_public`, the publication check) + the library's own (esp-device-core: pio test -e native there)
pio run  -e sim            # host stdio MCP server against the simulated supply
pio run  -e esp32c3        # firmware (first run downloads the pioarduino toolchain, ~1 GB)
pio test -e native-ota     # the OTA glue against the real esp-fleet-ota state machine (needs OpenSSL), 13 cases
```

The ESP envs pin the platform to the exact pioarduino release **55.03.312** (`platformio.ini`, `env:esp32c3`); never use the moving
`.../releases/download/stable/...` URL, which since 61.04.00 lacks `mbedtls/sha256.h` (a native test refuses it).

The `esp32c3` environment uses the **pioarduino** platform (Arduino-ESP32 3.x), which needs **PlatformIO Core >= 6.2.0**. With an older Core (e.g. Homebrew 6.1.x) install a newer one in a venv: `python3 -m venv .venv && .venv/bin/pip install platformio`.
Run tests non-interactively (`pio test -e native < /dev/null`) when scripting; a stray tty read makes PlatformIO stop the test process (SIGTTIN).

### Flash and monitor
```sh
pio run -e esp32c3 -t upload        # USB (native USB-CDC on the C3)
pio device monitor                  # console, 115200
```
After the first flash the unit has **no configuration** and opens a setup WiFi (see Provisioning). LAN push OTA (ArduinoOTA) works only if you set an `ota_password`. **Signed pull OTA from `fw.huynle.com` (fw 0.4.0+):** `ota status|check|update <version>` on the console or the `ota_status` / `ota_check` / `ota_update` tools; automatic checks are off by default (`set ota_auto off|check|install`). Releasing, signing and the rollback test: `../docs/ota.md`. `pio run -e esp32c3-rollbacktest` builds the deliberately failing self-test image (never publish it to `stable`); `pio run -e esp32c3-bench` builds the bench flavour (production firmware plus the OTA channel `dev` and the dev signing key `esp-fleet-ota-dev`; never ship it to units in the field; release gate `../scripts/check_dev_key.sh`, see `../docs/ota.md` "Bench build" and "Release checklist"); `ota update <version> force` / `ota_update {"version":...,"force":true}` retries a version that rolled back here (still refused while the output is on, a job runs or a lease is active); `pio test -e native-ota` runs the integration test against the real library (needs OpenSSL).

### Hardware
UART1 RX=GPIO4, TX=GPIO5 (change in `include/config.h`), 3.3 V logic; a level shifter/isolator sits between the ESP and the supply TTL. Button = GPIO9 (BOOT on most C3 boards, active low); status / `identify` LED optional, build flags only: `PSU_LED_PIN` (default -1 = none: the controller board's LED is unknown, so `identify` answers "no LED on this board") and `PSU_LED_KIND` (`LedKind::ActiveHigh` default, `LedKind::ActiveLow`, `LedKind::Ws2812`). On an ESP32-C3-DevKitM-1 (WS2812 on GPIO 8) add `-DPSU_LED_PIN=8 -DPSU_LED_KIND=LedKind::Ws2812` to the env's `build_flags`. Power the controller from its own 5 V supply rather than the supply's CON1 +5 V: that rail sagged during a 1.6 MB OTA download (the firmware lowers the WiFi TX power to 11 dBm during downloads as a mitigation, `../docs/ota.md`).

## Provisioning (one binary, any site)

All site configuration (WiFi, gateway, tunnel token, MQTT, limits) is stored in NVS at runtime. The firmware image contains **no** secrets.

1. A unit with no complete configuration starts the open-ended setup AP **`psu-setup-<mac4>`** (WPA2). The AP password is the unit's **setup PIN**, 8 digits generated from the hardware RNG at first boot.
2. Read the PIN on the USB console with `pin` (console only; never shown over WiFi/MQTT) and put it on a label on the unit, together with `psu-<mac4>` and the SSID.
3. Join the AP, the setup page opens (or browse to `http://192.168.4.1/`), fill in device name, WiFi, gateway host/port, the **tunnel token** created in the target gateway's portal, optional MQTT and limits, press Save. The unit reboots after 3 s and connects.
4. Re-opening the AP on a configured unit: hold the button 5 s, or type `portal`. It stays open 600 s. If WiFi does not connect within 180 s of boot the AP opens automatically for 600 s so credentials can be corrected.
5. Factory reset: hold the button 15 s, or `factory-reset CONFIRM <device_name>` on the console. The verified OFF sequence runs first; the setup PIN is regenerated.

Console (USB-CDC, 115200): `help`, `status`, `show`, `set <key> <value>`, `save`, `wifi <ssid> [pass]`, `gateway <host> [port]`, `token <mgt_...>`, `mqtt <host> [port] [user] [pass]`, `mqtt off`, `name <n>`, `limits <vmax> <imax> [pmax]`, `ota status`, `ota check [force]`, `ota update <version> [force]`, `identify [seconds]`, `pin`, `portal`, `reboot`, `factory-reset`. Quote values containing spaces. Secrets typed on the console are never echoed or logged. Changes are RAM-only until `save`; `reboot` applies them.

Runtime limits (max voltage/current/power/lease) cannot exceed the compile-time ceilings (`PSU_ABS_MAX_VSET_CV` **125 V**, `PSU_ABS_MAX_ISET_CA` **22 A**, `PSU_ABS_MAX_POWER_W` **1500 W**, lease 3600 s); since v0.3.0 the **default caps equal the ceilings**. A unit provisioned earlier keeps its stored values (20 V / 5 A, no silent migration); raise them at the console: `limits 125 22 1500`, then `save` and `reboot` (or `set max_vset_cv 12500`, `set max_iset_ca 2200`, `set max_power_w 1500`). On top of the caps the device refuses a V-SET above the live input limit 0.95 x Vin - 1 V (`vin_limited`) and any V-SET x I-SET above `max_power_w` (`over_power`). **Lethal voltages are reachable remotely: use a USB isolator if a computer is connected while the output can exceed 60 V.** the controller re-clamps on its own. Protection limits can only be **tightened** remotely (`psu_set_protection`); raising is possible only on the supply's front panel (or in a development build with `-DPSU_ALLOW_PROTECTION_RAISE=1`). Full details: `../docs/esp32-provisioning.md`.

### Dev seed
`-DPSU_SEED_FROM_SECRETS=1` plus `include/secrets.h` (copy of `secrets.example.h`, gitignored) seeds an **empty** configuration on first boot only. Never commit `secrets.h`.

## Gateway tunnel

The unit connects `wss://<gateway_host>:<port>/tunnel/connect` with `Authorization: Bearer <token>` and subprotocol `mcp-gateway-tunnel.v1`, validating the server certificate against the Arduino-ESP32 certificate bundle (`PSU_TLS_INSECURE=1` exists for debugging only). Reconnects use exponential backoff with jitter (1..60 s); close code 4003 (revoked) stops reconnecting until reboot, 4001 (replaced) backs off 30 s+, an HTTP 401/403 on the upgrade backs off 5 min. The unit does not start the tunnel until NTP time is valid. The WebSocket client is `lib/psu_core/ws_codec` (the stock Arduino WebSocket libraries discard the close code, which this protocol needs).

## Running the simulator (no hardware)

```sh
pio run -e sim
./.pio/build/sim/program --help
# as a stdio MCP server through the gateway tunnel client:
mcp-gateway tunnel --gateway https://<gateway-host> --token "$MCP_GATEWAY_TUNNEL_TOKEN" \
    --stdio "$PWD/.pio/build/sim/program --load 18.3"
# by hand:
printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"tools/list"}' | ./.pio/build/sim/program
```
Since fw 0.4.2 the firmware also serves `device_logs` (recent console lines) and reports a crash of the previous boot in `psu_info.last_crash` (`../docs/ota.md` "Crash record and device logs"); since fw 0.4.3 also `identify` (the sim has no LED, so it answers `blinking:false`).

One JSON-RPC message per line on stdin, one response per line on stdout (notifications produce no output). Options: `--load OHMS | --no-load | --battery CELLS,AH,SOC[,R]` (a lithium pack with an OCV curve 3.0-4.2 V/cell, for `psu_charge`), `--vset V`, `--iset A`, `--ovp V`, `--ocp A`, `--output-on` (exercises boot-lease adoption), `--vin V` (input voltage, default 19.5 V: the simulated converter limits its output to 0.95 x Vin - 1 V; `--ideal` turns that off), `--max-power W`, `--mqtt-dump` (prints the online/telemetry/status MQTT payloads the firmware would publish, with and without `t`, then exits), `--speed N` (simulated time N times faster, so a charge that takes minutes runs in seconds), `--allow-protection-raise`.

Host-only control channel: stdin lines starting with `#sim ` drive the simulated hardware (answered on stderr, never part of MCP): `disconnect-battery`, `connect-battery`, `soc F`, `ignore-writes ADDR N` (ack but ignore the next N writes to a register, e.g. `18` = 0x0012 to force a mid-way `psu_start` failure and see the rollback), `ignore-writes-skip ADDR SKIP`, `clear-ignore`, `drop N` (the next N Modbus transactions time out), `panel-off`, `vset V`, `ocp A`, `advance S`; OTA: `ota-available V|none`, `ota-reset`, `ota-rejected V` (as if V had rolled back here).

`python3 tools/sim_transcript.py` runs the sim through every tool (sequence/since, tighten-only, psu_start + rollback, each cutoff, ramp, charge to `taper_complete`, disconnected battery, cancel, link loss, psu_info) and prints a transcript; a committed run is `../docs/esp32-tools-v2-sim-transcript.txt`.

## Safety summary
Caps are rejected, never clamped, and writes are verified by readback; protection limits can only be tightened remotely and a set-point must stay 0.5 V / 0.1 A below the supply's own OVP/OCP; cutoffs (`psu_start`) and jobs (`psu_ramp`, `psu_charge`) run on the device and keep running if WiFi/the gateway drop (a charge ends on supply-link loss, fault, cutoff, `max_time_s` or cancel); `psu_output_on` re-checks link/fault/set-points/protection against the device right before switching on; every ON has a lease (default 60 s, max 3600 s) and expiry switches OFF (verified, retried); `psu_output_off` is always allowed; on boot an output found ON gets a 60 s lease, and the ESP never switches ON by itself; link loss while ON retries OFF every second; only registers 0x0000/0x0001/0x0012 are ever written through the allow-list, 0x0053/0x0054 only through the tighten-only `writeProtection()`; MQTT is telemetry-only. Entering setup mode or saving a configuration never changes the supply state.

## Not verified without hardware
SoftAP/captive-DNS behaviour on real phones, NVS persistence across power loss, USB-CDC console behaviour, real TLS against a live gateway, the Modbus UART timing on the real supply, OTA, and the button/LED pins. See the verification notes in the project report.

## MQTT (v0.3.1)
TLS by default (port 8883): same CA bundle as the tunnel, SNI + host name check, never insecure; plain TCP only with `mqtt_tls` off and flagged as unencrypted. Console: `mqtt <host> [port] [user] [pass]` (port 8883 => TLS), `set mqtt_pass ...`, `set mqtt_tls on|off`, `set mqtt_prefix psu/lab-psu`. Telemetry contract (`seq`, `boot`, `t` only when time is valid) in `../docs/esp32-design.md` section 10, setup with the lab broker in `../docs/esp32-provisioning.md`, `psu_info.mqtt` in `../docs/mcp-tools.md`.
