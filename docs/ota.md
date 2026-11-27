# Signed pull OTA (fw 0.4.0, updated for fw 0.4.2)

The unit updates itself from `https://fw.huynle.com` when the owner asks (`ota_check`, then `ota_update`). It uses the shared
library **esp-fleet-ota** (https://github.com/huynle/esp-fleet-ota, pinned to commit
`80a45a7d3cb0c281dea305f20bb149ac5272a534` in `firmware/platformio.ini` since fw 0.4.2; 0.4.0/0.4.1 used `2adb81a`). The library owns the manifest, signature, download,
write and rollback logic; this repository adds the PSU policy around it (`firmware/lib/psu_core/ota_logic.*`). The library's
own docs (`docs/design.md`, `docs/integration.md`, `docs/release.md`) are the reference for the protocol.

The existing LAN push OTA (ArduinoOTA with `ota_password`) is unchanged and stays the way to put the **first** 0.4.0 image on a
unit that does not have pull OTA yet.

## What the device trusts

| Item | Value |
|---|---|
| Product | `zk10022b-psu` |
| Chip / board | `esp32c3` (from `FOTA_CHIP`) / `esp32-c3-devkitm-1` (`-DFOTA_BOARD`, in `platformio.ini`) |
| Channel | `stable` (default) or `beta`, setting `ota_channel` (`dev`: not selectable yet, see "Bench build") |
| Manifest | `https://fw.huynle.com/zk10022b-psu/esp32c3/<channel>/manifest.json` and `.sig` |
| Allowed hosts | `fw.huynle.com` only (the manifest's image URL must be https on that host) |
| Trusted key | key_id `esp-fleet-ota`, OpenBao transit key version **1**, ECDSA P-256 |
| Key fingerprint | SHA-256 of the DER SPKI = `c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e` |
| Slots | two 1.875 MB OTA slots (`partitions.csv`, unchanged) |

The key table is `firmware/include/ota_keys.h` (public key only). A native test pins the fingerprint, so the key cannot change
without a deliberate test change. A **break-glass** key `esp-fleet-ota-breakglass` (bare base64 DER signatures, no vault version)
will be added later as a second table entry; until then a bare signature is refused with `key_version_mismatch`.
The firmware version (`PSU_FW_VERSION` in `include/config.h`) must be valid semver and **equal the manifest `version`**.

The default firmware host is `fw.huynle.com` (change `OTA_HOST` in `firmware/lib/psu_core/ota_logic.h`, and the trusted key in
`firmware/include/ota_keys.h`, to use your own). That server is reachable only from the owner's network, so with the defaults a unit
must be on that network for `ota_check` to work.

## Using it

```
ota_status          read: version, slot, state, last_result, available version, channel, auto settings
ota_check           fetches + verifies the manifest (signature and policy), installs nothing
ota_update {"version":"0.4.2"}    the exact version ota_check reported; returns "started" at once
```

1. `ota_check` → `{"update_available":true,"available_version":"0.4.2"}`. `not_newer` is a normal "up to date"; any other code
   (`signature_invalid`, `manifest_fetch_failed`, `below_floor`, `host_not_allowed`, ...) is an error result.
2. Switch the output **off**, no job running, no lease (`psu_output_off`).
3. `ota_update {"version":"0.4.2"}`. No `latest`, no prefix match: anything but the verified available version is refused
   (`version_required`, `version_mismatch`, `no_update_available`). The reply comes back immediately; the device then closes MQTT, re-fetches
   and re-verifies the manifest (so a release published after your check is not installed unseen), downloads into the spare slot,
   checks the SHA-256, and reboots by itself about 2 s later. Poll `ota_status` (`state` `downloading`, `progress`/`total`, then the
   tunnel drops).
4. The new image boots in state `pending_verify` and has **180 s** to bring up WiFi, the gateway tunnel and the supply link (a
   Modbus read must succeed). Then it marks itself valid and `ota_status` shows `state ok`, `last_result` `ok|none|0.4.2`. If it
   fails or runs out of time the device marks it invalid and the bootloader boots the previous image (`last_result`
   `rolled_back|self_test_failed|...` or `self_test_timeout`).

Console, same semantics: `ota status`, `ota check`, `ota update <version>` (update only with the exact version). The 5 s status line
shows ` ota=<state>` while something is happening (`ota=available 0.4.2`, `ota=downloading 45%`, `ota=pending_verify`; nothing when idle).
`psu_info.ota` is `{version, slot, state, last_result, available}` (`null` when the firmware has no OTA service, e.g. the sim without it); the retained
MQTT `status` document carries `ota{state, last_result, available}`.

### Rejected versions (fw 0.4.2, esp-fleet-ota D23)

When an installed image fails its self-test, misses the 180 s deadline or is rolled back by the bootloader, the library remembers its
version (NVS namespace `fleet_ota`, key `rejected`, the last 8). From then on that version is refused when it is offered again, even if it is
re-signed or re-hosted:

- `ota_check` answers `code: "rejected"` (an error result: "the offered version already failed on this unit; wait for a newer release");
- `ota_update {"version":"<that version>"}` answers `code: "rejected"`, `detail: "<version> failed here before (rolled back)"`;
- `ota_status` lists them: `"rejected":["0.4.3-rollbacktest"]` (only present when the list is not empty, oldest first). The console `ota status`
  does not show the list yet (it is the library's text);
- a newer release is offered and installs as usual, and a confirmed install forgets every remembered version <= the installed one.

**No force flag yet.** esp-fleet-ota can install a remembered version anyway (`update(version, force = true)`), but esp-device-core 0.3.0
(`0097ccc`), which owns the OTA service, the `ota_update` tool and the console `ota update`, has no way to pass it on: `IOtaApi::update(version)`,
`OtaService` and `FleetOtaEngine` call `update(version)` only, and the service refuses a version that the last check did not make available.
`ota_update` therefore keeps refusing an unknown `force` property (`-32602`), and a rolled-back version cannot be retried until a later
esp-device-core release adds the flag (it is the safe default: nothing installs an image that already failed here). To retry today: publish the
same fix as a new version.

### When the device refuses (`canUpdateNow`)

An update is refused, with a reason, while the **output is ON**, a **job** (ramp/charge) runs, or a **lease** is active
(`output_on`, `job_running`, `lease_active`; `ota_update` returns `device_refused` with the reason in `detail`). It is checked
twice: when you call `ota_update` and again by the library right before the download. An update never switches a running output off
by itself. The supply link does *not* need to be up to start an update (it is needed for the self-test afterwards).

### Before the download (`onBeforeUpdate`)

1. The output is switched OFF (verified readback, 3 tries). The refusal rules above mean it is already off; this is belt and braces.
2. **MQTT is closed and stays closed until the reboot** (or until the update fails, then it is released). The download needs its own
   TLS session next to the gateway tunnel; with the MQTT session still open there is not enough heap. `ota_check` and the
   auto-check also close MQTT for the duration of the call and give it back afterwards. The retained `online` topic is set to `0`
   before the close.
3. Nothing else is stopped: the tunnel stays up (the reply to `ota_update` has to get out, and the status stays readable).

Expected heap (**documented, not measured**): the MQTT TLS session (~34 KB of TLS buffers plus ~6 KB of context, see `config.h`) is freed,
which is about what the download's TLS session needs; its handshake peaks ~15-20 KB higher for a moment. Confirm on hardware with `psu_info`
(`heap_min_largest_block`, `heap_min_free`) during an `ota_update` (see "Needs hardware" below).

## Automatic checks (OFF by default)

Settings (console `set`, saved in NVS, applied after `reboot`; not in the setup portal):

| Key | Values | Default |
|---|---|---|
| `ota_auto` | `off` \| `check` \| `install` | `off` |
| `ota_interval_h` | 1 .. 8760 (hours) | 24 |
| `ota_channel` | `stable` \| `beta` | `stable` |

- `off`: the device never contacts the firmware server on its own.
- `check`: every `ota_interval_h` hours (the first one an interval after boot, only while WiFi is up and no update is in flight) it
  runs the same check as `ota_check` and **only records** that an update is available (`ota_status.available_version`, the ` ota=available` suffix, `psu_info.ota`). It never installs.
- `install`: after a successful check it installs the newest version **only if `canUpdateNow` allows** (output off, no job, no lease);
  otherwise it simply tries again at the next interval. Turn this on only on units that are idle most of the time.

The library's own auto-check also installs and cannot close MQTT first, so it is never enabled; the PSU scheduler (`OtaService`) does this instead.

## Releasing (owner)

Signing and publishing are done by the owner of the signing key only. The private key lives in a Vault/OpenBao-compatible transit
engine (signatures look like `vault:v1:...`); it is never in this repository and never on a build machine.

```sh
# 1. build (version in include/config.h = the release version, semver)
cd firmware && pio run -e esp32c3 < /dev/null
mkdir -p /tmp/rel/zk10022b-psu-0.4.2-esp32c3 && cp .pio/build/esp32c3/firmware.bin /tmp/rel/zk10022b-psu-0.4.2-esp32c3/

# 2. manifest, with the library's tool (https://github.com/huynle/esp-fleet-ota, tools/fota_release.py; pip install cryptography)
tools/fota_release.py manifest --bin /tmp/rel/zk10022b-psu-0.4.2-esp32c3/firmware.bin \
  --product zk10022b-psu --chip esp32c3 --board esp32-c3-devkitm-1 --channel stable \
  --version 0.4.2 --min-version 0.4.0 --base-url https://fw.huynle.com \
  -o /tmp/rel/zk10022b-psu-0.4.2-esp32c3/manifest.json     # key_id defaults to esp-fleet-ota

# 3. sign manifest.json with the transit key (vault:v1:...), write manifest.json.sig next to it, upload both and the
#    image to the firmware host, then compare the published bytes with the local ones (use your own publishing tooling;
#    the library's docs/release.md describes the expected layout)

# 4. check
curl -s https://fw.huynle.com/zk10022b-psu/esp32c3/stable/manifest.json | jq .      # or your own OTA_HOST
```

Do not edit the manifest after signing (the signature covers its exact bytes). `--min-version` raises the device's anti-downgrade floor once the
release has passed its self-test: later manifests below it are refused (`below_floor`); the floor only ever rises after a *confirmed* install, so a
rolled-back release does not move it. Test on one unit first (`ota_check`, `ota_update`, then `ota_status` after the reboot shows `ok|none|0.4.2`), then let others follow.

**First install.** Pull OTA only exists from 0.4.0 on. Put 0.4.0 on each unit with USB (`pio run -e esp32c3 -t upload`) or the LAN push OTA; the NVS
configuration (WiFi, token, limits) survives an app-only flash. Settings added in 0.4.0 default to off/stable.

**Key rotation / break-glass.** Follow the library's `docs/release.md`: new key versions must be added to
`include/ota_keys.h` *next to* the old one and shipped before they are used; the break-glass entry is added the same way.

## Rollback test (`esp32c3-rollbacktest`)

`pio run -e esp32c3-rollbacktest` builds an image whose self-test **always fails** (`PSU_OTA_SELFTEST_FORCE_FAIL=1`), version `0.4.3-rollbacktest` (a
prerelease: newer than the 0.4.2 release, and never mistaken for a real 0.4.3; it was `0.4.2-rollbacktest` up to fw 0.4.1). It proves on real hardware that a bad image rolls back. The flag is reachable only
from that env: `config.h` stops the build (`#error`) if it is set without `PSU_ROLLBACKTEST_ENV`, and a native test fails if any other env in
`platformio.ini` mentions it. Never publish it to `stable`.

1. Pick one test unit. `set ota_channel beta`, `save`, `reboot`.
2. Build the rollback image, make a manifest for **channel `beta`** (`--channel beta --version 0.4.3-rollbacktest`), and sign and publish it like a release (step 3 above) on channel `beta`.
3. `ota check` → `0.4.3-rollbacktest` available. Output off. `ota update 0.4.3-rollbacktest`.
4. Expect: download, reboot into the test image, its self-test fails on the first pass, the unit reboots by itself into 0.4.2.
   `ota status`: `current_version 0.4.2`, `last_result {"kind":"rolled_back","reason":"self_test_failed","version":"0.4.3-rollbacktest"}`.
   Since 0.4.2 also: `ota_check` now answers `rejected` for it, and the `ota_status` tool shows `"rejected":["0.4.3-rollbacktest"]`.
5. Back to normal: `set ota_channel stable`, `save`, `reboot`. Remove the test manifest from the `beta` channel.
6. Running the test again with the same version is refused (`rejected`, there is no force flag yet): build it with a new prerelease, e.g.
   `-DPSU_FW_VERSION=\"0.4.3-rollbacktest.2\"` (still newer than 0.4.2; the native test checks it stays a newer prerelease).

Optional second case (the 180 s deadline): publish a normal build and `ota_update` it while the supply's serial cable is unplugged (or the gateway unreachable); after
180 s the unit rolls back with `self_test_timeout`.

## Bench build (`esp32c3-bench`, fw 0.4.2)

`pio run -e esp32c3-bench` builds the same firmware as `esp32c3` (same version, limits, keys, self-test) with one marker, `-DPSU_BENCH_ENV=1`, for
units on the bench. A native test pins that the marker is defined by that env only and that the env adds nothing else (no version, no
self-test flag, no key). It is meant to differ in two ways, neither of which is active yet:

1. **Channel `dev`.** esp-fleet-ota accepts `dev` (D22), but esp-device-core 0.3.0 owns the `ota_channel` setting and allows only
   `stable|beta` in every place that matters (`otaChannelValid`: the console `set ota_channel`, the config validation at boot, and the manifest URL,
   which is empty for any other channel; `otaBuildConfig` maps every channel but `beta` to `stable`). So **no build of this firmware can select or
   fetch `dev` today, bench or production**; a stored `dev` would fail validation. Enabling it for bench builds only needs an esp-device-core change
   (a build-time allow-list, e.g. dev accepted only when the product enables it) and then a PSU change keyed on `PSU_BENCH_ENV`. Production builds must
   keep refusing `dev` (a native test pins that `dev` gives no manifest URL).
2. **The dev signing key** (`esp-fleet-ota-dev`) will be added to this env only, once the key exists. There is no dev key in this
   firmware, and the production `esp32c3` image must never contain it.

## Crash record and device logs (fw 0.4.2, esp-device-core 0.3.0)

Not OTA as such, but what you look at after a bad update:

- **`device_logs`** (MCP tool, registered by the runtime): the recent console lines from a static 4 KB ring (boot, WiFi, tunnel, MQTT, OTA, the
  5 s status line, the PSU's own lines, which go through `edcLog()`). Poll with `{"since": <last seq>}`. Secrets are masked before a line is stored.
- **`last_crash`**: when the firmware panics (exception, `abort()`, assert, stack overflow, task or interrupt watchdog), the panic hook writes a
  record into RTC memory; the next boot reports it once: in full as `psu_info.last_crash`, as a summary (`reason`, `exc`, `pc`) in the retained MQTT
  `status`, on the console `status`, and as a `[crash] ...` line at boot (so `device_logs` has it). It survives resets but not a power cycle.
  The hook needs `-Wl,--wrap=esp_panic_handler` (in the `esp32c3` build flags, inherited by bench and rollbacktest, pinned by a native test).
  Check a build with `nm .pio/build/esp32c3/firmware.elf | grep __wrap_esp_panic_handler` (must print a `T` symbol). Decode addresses with
  `addr2line -e firmware.elf <pc> <bt...>` against the ELF of the exact release.
- The retained MQTT `status` also carries the fleet identity since 0.4.2: `device_id` (WiFi MAC), `device_name`, `product` `zk10022b-psu`, `chip`
  `esp32c3`, `board` `esp32-c3-devkitm-1`, `rssi`, `config_hash` (SHA-256 of the non-secret settings), `last_crash`.

## Recovery

- A bad image is handled by the bootloader (rollback is enabled in the sdkconfig): an image that never confirms itself is not kept.
- If a unit will not come up at all (power cut mid-write is safe: the spare slot is only activated after the hash check): flash over USB with
  `pio run -e esp32c3 -t upload` (hold BOOT while plugging in if the port does not appear). The configuration in NVS is not touched.
- `last_result` and the anti-downgrade floor live in NVS namespace `fleet_ota`; a `factory-reset` clears the PSU configuration but the floor stays with the NVS partition
  unless the whole flash is erased.

## Needs hardware (not verified by the host tests)

mbedTLS verification against `fw.huynle.com` with the real CA bundle; the actual download and `esp_ota_*` writes into the spare slot; the bootloader
rollback after `markInvalidAndReboot` and on a boot failure; the rejected-version memory on the real NVS after a real rollback; the panic hook
(`last_crash`) and the RTC record surviving a panic and a watchdog reset; the 180 s self-test with a real WiFi / tunnel / Modbus link; the heap during the download
(`heap_min_largest_block` with the MQTT session closed, and that MQTT reconnects after a failed update); the watchdog during the blocking manifest fetch
(15 s task watchdog vs. the library's 15 s fetch timeout: the library suspends/feeds it around the TLS handshake); the rollback test above; image size on the slot.
The host tests cover everything else, including the real library state machine against fakes (`pio test -e native-ota`).
