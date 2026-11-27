# ESP32-C3 bring-up checklist (first power-on)

Goal: prove, in order and with the output **open (nothing connected)**, that the board talks to the supply, then to the gateway, then that writes behave. Stop at the first surprise and write it down.

Related: `docs/esp32-design.md` (design), `docs/esp32-provisioning.md` (setup), `docs/mcp-tools.md` (tools), `docs/esp32-implementation-notes.md` (deviations and what is unverified).

## 0. What you need
- ESP32-C3 board with a USB port, USB cable, **bidirectional level shifter** (3.3 V <-> supply TTL level), 4 jumper wires, multimeter.
- **USB isolator** if you can (the supply's serial GND is probably not isolated from its power stage; up to 140 V in). Without one, keep the supply on its current low-voltage input and nothing earthed on its output.
- PlatformIO Core >= 6.2.0 (for example in a Python venv; Homebrew 6.1.x is too old for the esp32c3 env).
- A **new dedicated tunnel** for this unit in the gateway portal (Servers -> Tunnels, security key). The token is shown once. **Never paste it into chat**; type it into the unit's console or setup page only.

## 1. Measure before connecting (supply powered, ESP not connected)
CON1 "communicate" header, pins +5V / TX / RX / GND (see `photos/pcb-top-closeup-communicate-header.jpg`).
1. Multimeter DC volts, black on GND: note **+5V pin**, **TX pin idle level** (expect ~3.3 V or ~5 V), **RX pin idle level**.
2. Record the numbers. Decision:
   - TX idles ~3.3 V and RX tolerates 3.3 V: direct is possible, but still use the shifter for protection.
   - TX idles ~5 V: **must** be level shifted before the C3 RX (C3 pins are not 5 V tolerant).
   - Supply RX may need > 3.5 V for a valid high: that is why the shifter HV side follows the supply's level.

## 2. Wiring (power everything off first)
| ESP32-C3 | Level shifter | Supply CON1 |
|---|---|---|
| GPIO4 (UART RX) | LV out <- HV | TX |
| GPIO5 (UART TX) | LV in -> HV | RX |
| GND | GND | GND |
| 3V3 | LV ref | - |
| - | HV ref | +5V pin (or the measured logic level) |
Do not power the C3 from the supply's +5V unless you have measured that rail can carry it. Power the C3 over USB (isolated if possible). Pins are configurable in `firmware/include/config.h` (`PSU_UART_RX/TX`).

## 3. Build and flash (no secrets in the binary)
```
cd firmware
pio test -e native        # host tests, optional sanity check
pio run -e esp32c3 -t upload
pio device monitor        # USB console at 115200
```
First boot with no config -> provisioning mode (setup AP + console). In the console:
```
pin                       # prints the 8-digit setup PIN: write it on a sticker
name psu-bench1
wifi <ssid> <password>
gateway <your-gateway-host> 443   # the documented default is gateway.huynle.com
token <mgt_...>           # typed here only; never echoed
mqtt off                  # enable later
save
reboot
```

## 4. Read-only checks (output stays OFF)
1. Console `status`: `link_ok` true, `v_set`/`i_set` equal the panel (12.00 V / 3.36 A as left), `v_out` 0, `fault` 0, model reads OK. Compare with the front panel (a timestamped photo helps).
2. If the link fails: swap TX/RX, re-check shifter reference voltages and common GND, baud 115200 / slave 1.
3. Watch for transient CRC errors (~1 %): the firmware should retry, `link_ok` should stay true.

## 5. Gateway
1. Console should show the tunnel connecting (no token printed). In the portal the tunnel shows online.
2. Add the server `psu-<name>` with url **`tunnel://<tunnel id>/mcp`** (the `/mcp` is required: the firmware answers only that path, and without it the gateway's refresh fails with "The server did not answer like an MCP server"; verified 2026-11-13), auth none, per user, **Refresh**, review the tool list:
   - 4 read tools (`psu_status`, `psu_recent_samples`, `psu_limits`, `psu_info`), 11 write tools (tools v2), and since fw 0.4.0 `ota_status` (read), `ota_check` and `ota_update` (18 tools in all). `psu_set_protection` IS listed but tighten-only. Keep `ota_update` at **always ask**; the OTA hardware steps are in `ota.md`.
   - Approve read tools first; keep write tools at **always ask**.
3. Call `psu_status` through the gateway and compare with the panel.
4. Call `psu_info`: **`heap_free` must stay >= 80 KB** (and `heap_min_free` as well) with WiFi + TLS tunnel up; that was the condition for the 2400-entry ring (37.5 KB); the ring is 1200 entries (18.75 KB) since 0.3.2 because the measured heap with both TLS sessions was far lower (see implementation notes). Watch `heap_min_largest_block` and `mqtt.sheds` over a day. Also record `heap_largest_block` (must stay >= 8 KB, otherwise requests get HTTP 503; watch `maxblk=` on the console status line while the gateway refreshes tools/list), `reset_reason`, `modbus.crc_errors/timeouts` and `tunnel.reconnects` as the baseline.

## 6. First writes (output open, caps default 20 V / 5 A)
In this order, confirming each on the panel (a timestamped photo of the display helps):
1. `psu_set_voltage` 12.50, then 12.00 (readback verified).
2. `psu_set_current` 3.00, then 3.36.
3. `psu_output_on` with `lease_s` 15 -> output turns on, then switches **off by itself** when the lease runs out. Check `psu_status.lease_remaining_s`.
4. `psu_output_off`.
5. Rejections: `psu_set_voltage` 24 (over cap), `psu_output_on` with `lease_s` 99999.
6. Unplug the C3's UART while the output is on: output must go off at lease expiry / link loss handling.
7. Fault path with the 18.3 ohm bank: lower OVP on the panel below V-SET, `psu_output_on` must refuse; then trip a fault on the panel and use `psu_clear_fault` (+ `psu_output_on`).
8. Tools v2 on the resistor bank (still no battery): `psu_set_protection` raise (refused, front panel needed) then tighten; `psu_start` with `max_time_s` 10 (cutoff fires, `stop_reason`), `psu_start` with the ESP's UART unplugged half way (rollback / link loss), `psu_ramp`, `psu_job_cancel`; compare `energy_wh`/`charge_ah` with the supply's own mWh/mAh registers and the panel (document the 0.05 A resolution undercount).
9. `psu_recent_samples` with `since`: poll every ~60 s for 20 minutes and confirm `dropped` stays 0 and `seq` is contiguous; unplug WiFi for 2 minutes and confirm the gap is covered by the ring (no `dropped`).
Only after this consider a battery load, with suitable precautions. `psu_charge` on a real lithium pack is **not** covered by any of the above: first run it on the resistor bank with a bench PSU as a fake "battery", then an expendable cell, with a fire-safe setup and someone present.

## 7. Record results
For each step: expected vs observed, photo names. Write a short report and update the unverified list from `docs/esp32-implementation-notes.md` (SoftAP, NVS persistence, USB console, TLS bundle covers the gateway CA, UART idle-gap framing, OTA, button/LED pins, RNG).

## 8. If something goes wrong
- Output unexpectedly on: press the supply's power button, then `psu_output_off`.
- Lost the console/config: hold BOOT 5 s (setup AP for 10 min) or 15 s (factory reset).
- Token exposed: revoke the tunnel in the portal and create a new one.
