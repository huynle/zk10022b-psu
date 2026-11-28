# ESP32-C3 firmware: provisioning layer (addendum to esp32-design.md)

Status: owner scope addition. Everything in `docs/esp32-design.md` still applies except where this addendum says otherwise.

## Why
One firmware binary must work at any site (e.g. a friend's house with HIS gateway, several units in the lab) WITHOUT recompiling. So ALL site-specific configuration is runtime (stored in flash/NVS), not compile-time. secrets.h is demoted to an optional DEV SEED: if built with PSU_SEED_FROM_SECRETS=1 and secrets.h exists, the values seed the config on first boot only. Default build has no secrets at all.

## 1. DeviceConfig + ConfigStore (lib/psu_core, platform independent, fully unit-tested)
Fields: device_name (default `psu-<last 4 hex of MAC>`; charset [a-z0-9-], 1..32), wifi_ssid, wifi_pass, gateway_host, gateway_port (default 443), gateway_auth (enum: TUNNEL_TOKEN now; ENROLL_CODE reserved/unimplemented), tunnel_token, mqtt_enabled, mqtt_host, mqtt_port (1883), mqtt_user, mqtt_pass, mqtt_tls (v0.3.1; bool, see "MQTT with TLS" below), mqtt_prefix (default `psu/<device_name>`), ota_password, runtime limits: max_vset_cv, max_iset_ca, max_power_w (v0.3.0), max_lease_s, default_lease_s, **OTA settings (fw 0.4.0, see `ota.md`): `ota_auto` (`off`|`check`|`install`, default `off`), `ota_interval_h` (1..8760, default 24), `ota_channel` (`stable`|`beta`, default `stable`)**, setup_pin (8 digits, generated from the hardware RNG on first boot, never changes unless factory reset).
- Abstract `IConfigStore { load(DeviceConfig&), save(const DeviceConfig&), erase() }`; `NvsConfigStore` in src (firmware only; use the Preferences/NVS API; if feasible mark the namespace for encryption but do not require it) and `MemConfigStore` for tests.
- Validation (`validate(DeviceConfig&) -> list of errors`): lengths, hostname/IP syntax, port ranges, token shape (`mgt_` prefix, 8..128 printable chars), runtime limits must be > 0 and **<= compile-time absolute ceilings** `PSU_ABS_MAX_VSET_CV=12500` (125.00 V), `PSU_ABS_MAX_ISET_CA=2200` (22.00 A) and `max_power_w` 1..`PSU_ABS_MAX_POWER_W=1500`, `default_lease_s <= max_lease_s <= 3600`. **Defaults (v0.3.0, were 2000 / 500 / - / 3600 / 60): 12500 / 2200 / 1500 / 3600 / 60: the default caps equal the ceilings.** NVS configs written by older firmware keep their stored values (20 V / 5 A): no silent migration; the owner raises them with `limits 125 22 1500` + `save` + `reboot`. The power cap is a check on the set-point product V-SET x I-SET, not a measurement. The psu_controller must take its limits from the config at construction AND re-clamp to the ceilings itself (defense in depth: a corrupted/hostile config can never exceed the ceilings). Protection-limit writes stay compile-time disabled.
- Secrets are never output: any `show/status/log/portal` rendering masks wifi_pass, tunnel_token, mqtt_pass, ota_password, setup_pin as `set`/`unset` (the setup_pin is revealed ONLY by the explicit console command `pin`, console only, never over the network).

## 2. Boot / mode logic (pure, tested): `decideMode(config, now, wifiState, flags)`
- No valid config -> PROVISIONING mode (SoftAP portal + console).
- Valid config -> NORMAL mode. If STA has not connected within 180 s of boot, open the setup AP for 600 s (AP+STA) so credentials can be fixed, then close it.
- Physical button (pin in config.h, default GPIO9 = BOOT on most C3 boards): hold >= 5 s -> start the setup AP for 600 s without erasing anything; hold >= 15 s -> factory reset (erase config incl. setup_pin, reboot). Make the hold detection a pure state machine fed with (pressed, now) so it is unit-tested.
- Safety interaction: entering provisioning or factory reset must NOT change the supply state, except that factory reset first writes the verified OFF sequence (best effort) before erasing. Provisioning mode does not start the tunnel/MQTT.

## 3. USB console (USB-CDC serial; line parser is pure logic in lib/psu_core and unit-tested)

fw 0.4.4: `provision {json}` sets every field in one line (all or nothing, JSON reply without values; refused while the output is on, a job runs
or a lease is active). It is what the fw.huynle.com flash page sends after flashing; contract in esp-device-core `docs/integration.md`
"Provisioning over USB".
Commands: `help`, `status`, `show` (masked), `set <key> <value>` (keys = config fields), `save` (validate then persist; errors listed, nothing saved on error), `wifi <ssid> <pass>`, `gateway <host> [port]`, `token <mgt_...>`, `mqtt <host> [port] [user] [pass]`, `mqtt off`, `name <device_name>`, `limits <vmax> <imax> [pmax watts]`, `pin`, `portal` (start setup AP 600 s), `ota status|check|update <version>` (fw 0.4.0: signed pull OTA, `update` only with the exact version `ota check` found; see `ota.md`), `reboot`, `factory-reset` (requires the user to type `factory-reset CONFIRM <device_name>`). Unknown command -> helpful error. Input lines over 256 chars rejected. Secrets typed on the console are never echoed back or stored in command history/log lines.

## 4. SoftAP captive portal (firmware glue small; request parsing/validation/render logic pure and tested)
- AP SSID `psu-setup-<mac4>`, WPA2, password = setup_pin (8 digits, so only someone holding the sticker/console value can join). Max 2 stations. Closed after save, timeout (600 s) (there is no PIN form; the WPA2 password IS the pin, so no brute-force counter is needed on HTTP; still rate-limit /save to 1 per 2 s).
- DNS catch-all so phones open the portal; HTTP server on port 80 with ONLY: `GET /` (single embedded HTML form, no external assets: device name, WiFi SSID with a scan dropdown + manual entry, WiFi password, gateway host/port, tunnel token (type=password), MQTT optional block, limits), `POST /save` (application/x-www-form-urlencoded, body <= 2 KiB, validate then persist, show result page then reboot after 3 s), `GET /status` (read-only masked config + firmware version), everything else 404. No control endpoints for the supply whatsoever. Password fields are never echoed back (show `set`/`unset` and a keep-existing option when left empty).
- Escape all values rendered into HTML (tested). Response headers: no-store.

## 5. Other
- Device name feeds: MQTT prefix, mDNS hostname `<device_name>.local` (optional), MCP serverInfo name suffix, and the gateway-facing identity (for the future enrollment phase).
- LED (optional, pin in config.h): patterns for unconfigured / WiFi connecting / tunnel connected / fault / portal open (pure pattern generator, tested).
- main.cpp flow: load config -> decideMode -> start portal or normal services; seed from secrets.h only if PSU_SEED_FROM_SECRETS=1 and config empty.
- Docs: provisioning section in firmware/README.md and this document, including how to label a unit with its setup pin and how a friend sets one up on a different gateway (create a tunnel token in HIS portal, enter it in the setup page).
- Machine enrollment (device-code / enrollment code, Ed25519) is a LATER phase: only reserve the `gateway_auth` enum value and keep the tunnel-session code transport-agnostic. Do not implement it now.

## OTA settings (fw 0.4.0)
`set ota_auto off|check|install` (default `off`: no automatic traffic to the firmware server; `check` only records that an update is available; `install` installs when the output is off, no job runs and no lease is active), `set ota_interval_h <1..8760>` (default 24), `set ota_channel stable|beta` (default `stable`), then `save` and `reboot` to apply. Enum words are case-insensitive on the console and stored lowercase. They are plain settings (not secrets), shown by `show` and the portal's read-only `/status`, stored in NVS (`oauto`, `oint`, `ochan`; a unit configured before 0.4.0 has none of them and gets the defaults), and not editable in the setup portal. Full guide: `ota.md`.

## Acceptance additions
`pio test -e native` includes tests for: config validation (every field, ceilings), defaults, secret masking in every renderer, console parser (each command, error paths, confirm requirement), portal form parsing/validation/escaping, mode decision + button state machine + WiFi-fail AP window, safety controller honoring runtime limits AND ceilings. `pio run -e esp32c3` must still compile/link.

---

# Implementation notes and operations guide

(Written by the implementer; the text above is the owner's addendum.)

## Interpretation decisions
- `validate()` checks the syntax/range of every non-empty field, and `missingRequired()` lists the fields a unit needs to leave setup mode (`wifi_ssid`, `gateway_host`, `tunnel_token`). A config is *complete* when both are clean. The first-boot config (name + setup pin only) is persisted so the pin survives reboots, but is incomplete, so the unit stays in PROVISIONING mode.
- `mqtt_prefix` is stored empty by default and resolved to `psu/<device_name>` at use time, so renaming a unit moves its topics unless a prefix was set explicitly. Topics are `<prefix>/telemetry`, `<prefix>/status`, `<prefix>/online` (this replaces the fixed `psu/zk10022b/...` of the design spec).
- An empty `ota_password` disables ArduinoOTA (no unauthenticated OTA, ever). Otherwise 8..64 characters. It is settable from the console only, not from the portal.
- In PROVISIONING mode (no complete config) the setup AP stays open until a config is saved, because the unit has nothing else to do and the AP is WPA2 with the setup pin. The 600 s timeout applies to every *requested* window (button, `portal` command, WiFi-failure fallback) on a configured unit.
- Config changes made with the console `save` take effect after `reboot`. The portal reboots by itself 3 s after a successful save.
- The captive-portal probe URLs of phones (`/generate_204`, `/hotspot-detect.html`, ...) get the specified 404; phones treat any non-expected answer as "captive" and open the sign-in sheet pointing at the DNS-hijacked address.
- Runtime limits are volts/amps (and watts for `max_power`) in the portal form and console `limits`, stored as 0.01 units (watts as whole numbers; NVS key `pmax`).

## Labelling a unit with its setup pin
1. Flash the unit and open the USB console (115200, any terminal; the device speaks on the native USB-CDC port).
2. Type `pin`. The 8 digits are printed on the console only (never over WiFi/HTTP/MQTT).
3. Print a label such as `psu-1a2b  setup WiFi: psu-setup-1a2b  password: 12345678` and stick it on the case. The AP SSID suffix equals the last 4 hex digits of the MAC (also the default device name `psu-1a2b`).
4. The pin never changes unless a factory reset (button hold >= 15 s, or `factory-reset CONFIRM <device_name>`) is done; then print a new label.

## Setting up a unit at another site (e.g. a friend's gateway)
1. In HIS mcp-gateway portal create a tunnel token (`mgt_...`) and note the gateway host name (port 443).
2. Power the unit. With no config it opens the AP `psu-setup-xxxx` (password = the label's pin). To re-open the AP on a configured unit: hold the button 5 s, or type `portal` on the console. It stays open 600 s.
3. Join that WiFi with a phone/laptop; the setup page opens (or browse to `http://192.168.4.1/`).
4. Pick the home WiFi from the dropdown (or type it), enter its password, the gateway host, the tunnel token, optionally MQTT, and the voltage/current limits (cannot exceed the compile-time ceilings 125 V / 22 A / 1500 W).
5. Press Save. The unit reboots after 3 s and connects; the gateway shows the tunnel as connected.
6. Without a phone: the same can be done on the console: `wifi "My SSID" mypass`, `gateway gateway.example.org`, `token mgt_xxx`, `save`, `reboot`.

## Safety guarantees of this layer
- Entering the portal, saving a config, or rebooting does not switch the output on. Factory reset first runs the verified OFF sequence (best effort), then erases.
- Config can raise the voltage/current caps only up to the compile-time ceilings, and the controller clamps again on its own.
- The setup pin is only ever printed by the console `pin` command.

## MQTT with TLS (fw 0.3.1)
Example: a broker at `mqtt.huynle.com:8883` (the documented default; use your own host) with TLS 1.2/1.3, a Let's Encrypt chain to ISRG Root X1/X2, SNI required and anonymous access refused, where the user `lab-psu` may write `psu/lab-psu/#` only. Console setup (the password is typed here, never put in a file or a build):
```
mqtt mqtt.huynle.com 8883 lab-psu        # host, port (8883 => TLS on), user
set mqtt_pass <password>                 # not echoed, not logged, masked in show/status
set mqtt_prefix psu/lab-psu              # must match the broker ACL; empty would publish to psu/<device_name>
show                                     # mqtt_tls = yes (TLS, server certificate and host name verified)
save
reboot
```
Portal: the same fields (MQTT section: enable, **use TLS**, host, port, user, password, topic prefix). Rules:
- `mqtt_tls` defaults to **on** for new configurations (default port 8883). The console `mqtt <host> [port]` sets TLS from the port (8883 = on, anything else = off, with a loud "PLAIN TCP - unencrypted" notice); `set mqtt_tls on|off` overrides explicitly. Plain MQTT stays possible for a trusted LAN broker but is flagged on the console (`show`, `status`) and on the portal page.
- **Existing NVS configs without the `mtls` key** (written by firmware < 0.3.1): TLS is on iff `mqtt_port` is 8883, so a unit that used `mqtt host 1883` keeps working in plain TCP and a unit already on 8883 starts verifying TLS. A stored `mtls` value always wins.
- The server certificate is validated against the CA bundle shared with the tunnel and the host name must equal `mqtt_host` (SNI + hostname check). Use the **host name**, not an IP address (an IP never matches the certificate). Certificate checks are never disabled for MQTT, not even by the debug flag `PSU_TLS_INSECURE` (that flag only exists for the tunnel). TLS waits for valid SNTP time.
- Portal form submits the TLS checkbox together with a hidden marker, so an unchecked box means off only for a real form submit; a partial post never downgrades a unit to plain TCP.
- `mqtt_prefix`: 1..64 chars of letters, digits, `_`, `-`, `/` (single, not leading or trailing); empty = `psu/<device_name>`; `set mqtt_prefix ""` clears it.
- **Setting the password without it touching files, shell history or the screen:** `scripts/set_mqtt_password.py` (needs `pyserial`, finds the C3 on `/dev/cu.usbmodem*`, enables MQTT, saves and reboots). It reads the password from stdin or a hidden prompt and never echoes it; `--check` prints only the length and whether it is lowercase hex (the broker file is 48 hex characters) and sends nothing. Pipe it from wherever it is stored (for example over ssh from the broker host; **quote the remote path**, an unquoted `~` expands on the local machine):
```
ssh <broker-host> 'cat <path-to-password-file>' | python3 scripts/set_mqtt_password.py --check
ssh <broker-host> 'cat <path-to-password-file>' | python3 scripts/set_mqtt_password.py
```
  Run the `--check` form first, then the same command without `--check`.
- Memory: a second concurrent TLS session (tunnel + MQTT) costs about 34 KB of record buffers plus ~6 KB context and a ~15-20 KB handshake peak (estimates from the sdkconfig: 16 KB max record length, no variable buffers). MQTT TLS therefore starts only when >= 72 KB heap is free and the largest block is >= 24 KB, and is dropped (and retried later with backoff) when the largest block falls below 10 KB or free heap below 20 KB. Plain TCP needs 30 KB / 14 KB. The tunnel is never stopped for MQTT and the 8 KB MCP guard is above the drop threshold.
