# esp-device-core: the shared runtime under this firmware (fw 0.4.1 and later)

Everything in this firmware that is not about the ZK10022B moved into the library **esp-device-core** (`../esp-device-core`, MIT, no PSU code). The PSU is its first
consumer, and the move changed no behaviour: the MCP tool list, `psu_status`, `psu_limits` and the error replies are byte-identical to fw 0.4.1 (sim transcript compared), the
`test_memory` golden hashes are unchanged, and a unit flashed with 0.4.1 loads its stored configuration unchanged (`test_registry` loads the exact flash image 0.4.1 wrote and checks that
saving writes it back identically).

## What lives where

| In esp-device-core | In this repository (`firmware/`) |
|---|---|
| config registry, `CoreConfig`, console, setup portal, NVS mapping | the five safety limits (`max_vset_cv` ... `default_lease_s`), their validation, the `limits` console command, the portal "Safety limits" fieldset (`lib/psu_core/device_config.*`) |
| MCP server core, tool registry, tunnel session, WebSocket codec | the `psu_*` tools and their handlers (`lib/psu_core/psu_mcp_server.cpp`), the controller, Modbus, limits, charge/ramp/cutoffs/jobs |
| MQTT session, backoff, heap shedding, telemetry publisher | the telemetry payload (`psu_json`, `RingTelemetrySource`), the retained status document |
| OTA service, scheduler, status/console/tools, LAN push OTA | the OTA policy (`ota_logic`: no update while the output is on, a job runs or a lease is active; self-test needs the supply link), the trusted key, the product identity |
| WiFi, setup AP, tunnel client, MQTT client, console loop, button, LED, watchdog (`DeviceRuntime`) | `src/main.cpp`: the Modbus UART, the controller, and the hooks that plug them in |
| memory-budget harness (`edc/testing/memory_budget.h`) | `test_memory`: the PSU's goldens and budgets, using that harness |

## How the PSU consumes it (pinned commit)

The library is public at https://github.com/huynle/esp-device-core. `platformio.ini` pins it to an exact commit, like esp-fleet-ota
(a moving ref would change what the device runs and trusts):

```ini
[device_core]
lib = https://github.com/huynle/esp-device-core.git#<40-hex commit>
```

To develop against a local checkout, put an override in the git-ignored `firmware/device_core.local.ini`:

```ini
[device_core]
lib = symlink:///absolute/path/to/esp-device-core
```

A firmware built with a local override is a different firmware from the pinned one: never release from it. Bump the pin (and run the
full test suite) to take a new library commit.

`include/edc_user_config.h` maps the PSU's build knobs (`PSU_AP_WINDOW_S`, `PSU_MQTT_*`, `PSU_TLS_INSECURE`, ...) onto the library's `EDC_*` ones. `lib/psu_core/base64.*`,
`ws_codec`, `tunnel_session`, `console*`, `portal`, `mode_logic`, `heap_watch`, `body_sink`, `psu_platform` and `mcp_server` are gone from this tree: include `edc/<name>.h`.

## Settings

The PSU's five limits are registered with the library's config registry when the first `DeviceConfig` is created. All five are `safety` settings and none is `remote_settable`: the library refuses
to register a safety setting as remotely settable, and `test_registry` pins both facts. No setting of this firmware can be changed remotely today.

## fw 0.4.2: esp-device-core 0.3.0

The pin moved to `0097ccc` (0.3.0): the retained MQTT status gets the fleet identity (`ProductProfile.product`/`board` are set by the PSU), every product
gets the `device_logs` tool and the 4 KB console log ring (the PSU prints through `edcLog()`), and the crash record (`last_crash`, needs
`-Wl,--wrap=esp_panic_handler`) is shown in `psu_info`. Details, sizes and what 0.3.0 cannot do yet (OTA `force`, the `dev` channel):
`esp32-implementation-notes.md` "fw 0.4.2" and `ota.md`.

## fw 0.4.3: esp-device-core 0.5.1

The pin moved to `2e72067` (0.5.2): `ota_update` takes `force` (the PSU's `PsuOtaApi` passes it through), the console `ota status` shows the rejected
versions, `dev` is selectable when the product opts in (the PSU does in `esp32c3-bench` only), the runtime registers `identify` and accepts the LED kind
in `DeviceBoard` (the PSU's LED stays "none" by default, configurable by `PSU_LED_PIN` / `PSU_LED_KIND`), and it lowers the WiFi TX power to 11 dBm
during OTA downloads (library default, kept). Details: `esp32-implementation-notes.md` "fw 0.4.3" and `ota.md`.

## fw 0.4.5: esp-device-core 0.7.0

The pin moved to `99478c1` (0.7.0): the runtime registers `config_get` and `config_set` (esp-device-core `docs/integration.md` "Remote
settings", D25). Remotely changeable are exactly `mqtt_enabled`, `mqtt_host`, `mqtt_port`, `ota_auto`, `ota_interval_h` and `ota_channel`
(`stable|beta` only); every PSU setting (the limits are safety settings), every secret and the gateway and identity keys stay console-only.
`config_set` is all or nothing, guarded by `expect_config_hash`, and is meant to run behind one owner approval in the gateway.

## fw 0.4.4: esp-device-core 0.6.1

The pin moved to `794b5e3` (0.6.1):
- `provision {json}` (0.6.0): a flash page (or a script) sets a unit up in one USB console line, all or nothing, with a JSON reply that never
  contains a value (contract: esp-device-core `docs/integration.md` "Provisioning over USB"). The PSU refuses it like an update while the output is
  on, a job runs or a lease is active (`DeviceHooks::provisionRefusal` -> `PsuOtaHooks::canUpdateNow`). The console RX buffer holds the 1024-char line.
- MQTT returns after a low-memory shed without a reboot (0.6.1, D24): the TLS start rule follows mbedTLS's two 16717 B record buffers (largest
  block >= 18432 B, free >= 72000 B, plus a short probe that both buffers fit), with one log line on shed and on resume. Found on lab-psu (fw 0.4.3):
  MQTT was shed at a 7.2 KB largest block and could never restart (21.5 KB block < the old 24 KB rule) until a power cycle.
- The PSU's loop stack is 12 KB (was 16 KB in fw 0.4.3; measured peak 8212 B on a forced update, 4076 B left): 4 KB more heap for the two TLS sessions.

## Known differences

- The binary grew by 33,072 B (1,589,824 -> 1,622,896, +2.1%) and static RAM shrank by 80 B (49,272 -> 49,192): the generic layers use virtual functions, `std::function` hooks and the registry, which
  the hand-written original did not. Headroom in the 1,966,080 B slot is 343,184 B.
- The console `help` line for `ota update` no longer says "(output must be off)" in the library's text; the PSU sets it through `ProductProfile::ota_update_note`, so the output is the same.
- The 5 s status line and the console `status` text are produced by the runtime from two product hooks; their format is unchanged.
