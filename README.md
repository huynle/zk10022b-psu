# zk10022b-psu

Firmware and tooling for an **ESP32-C3 controller of a Wuzhi ZK10022B bench power supply**, over the supply's Modbus RTU
serial header. The ESP32 serves MCP tools (set voltage/current, switch the output with a dead-man lease, run cutoff-guarded
jobs, read samples) through an outbound gateway tunnel, publishes optional MQTT telemetry (TLS-verified, publish-only) and
updates itself with signed pull OTA.

The ZK10022B is a **step-down (buck) converter**, not buck-boost: rated output 0-125 V, 0-22 A, **1500 W**, input 11-140 V, and
the output can never exceed about **0.95 x Vin - 1 V** (e.g. 19.56 V in -> 17.58 V max). The firmware exposes the full range and
enforces that input limit and a 1500 W set-point cap on the device.

> **Safety:** the firmware lets a remote caller (through the gateway) set up to 125 V / 22 A. 60 V and above is dangerous and can be lethal. If a computer is connected to the supply or the ESP32 while the output can exceed 60 V, use a USB isolator. The owner decided against any 60 V guard; lower the caps at the console if you want one.

## Build and test

Needs PlatformIO Core >= 6.2.0 (see `firmware/README.md`).

```sh
cd firmware
pio test -e native        # host unit tests (Unity), no hardware
pio test -e native-ota    # the OTA glue against the real esp-fleet-ota state machine (needs OpenSSL 3)
pio run  -e sim           # stdio MCP server on a simulated supply
pio run  -e esp32c3       # the firmware
```

`scripts/check_public.sh` fails if a private host, local path or internal identifier has crept into the tree; it also runs as
part of `pio test -e native` (`test_public`).

## Libraries

- [huynle/esp-device-core](https://github.com/huynle/esp-device-core): shared device runtime (config registry, console, setup
  portal, gateway tunnel, MQTT, MCP core, crash record, device logs).
- [huynle/esp-fleet-ota](https://github.com/huynle/esp-fleet-ota): signed pull over-the-air updates.

Both are pinned to exact commits in `firmware/platformio.ini`.

## Defaults you will want to change

The compiled-in defaults point at the author's servers: the default firmware host is `fw.huynle.com` (change `OTA_HOST` in
`firmware/lib/psu_core/ota_logic.h`, and the trusted key in `firmware/include/ota_keys.h`, to use your own). The gateway host
and the MQTT broker are runtime settings (documented examples: `gateway.huynle.com`, `mqtt.huynle.com`). See `docs/ota.md`
and `docs/esp32-provisioning.md`.

## Hardware

- Header: **CON1 "communicate"** (+5V / TX / RX / GND, TTL); see `photos/` and `docs/esp32-bringup.md` (level shifter, wiring).
- Link: Modbus RTU, 115200 8N1, slave 1, FC03 reads, FC16 writes. Register map and measured behaviour: `docs/esp32-design.md`.
- The serial GND is probably not isolated from the power stage.

## Layout

- `firmware/` ESP32-C3 firmware, simulator and host tests (`firmware/README.md`)
- `docs/` design, tools, provisioning, OTA and bring-up notes. The vendor manual (ZK-SK150C: menu/baud/address; no register
  table) is not redistributed here.
- `recorder/` host-side recorder for long runs (SQLite, plots, a history MCP server)
- `scripts/` the original bench scripts (Python + minimalmodbus over a USB-TTL adapter; set `PSU_PORT`) and provisioning helpers
- `data/` raw output and display photos of the register scans and write/protection tests
- `photos/` device photos

## License

MIT, see `LICENSE`. Security issues: see `SECURITY.md`.
