# Signed pull OTA (fw 0.4.0, updated for fw 0.4.3)

The unit updates itself from `https://fw.huynle.com` when the owner asks (`ota_check`, then `ota_update`). It uses the shared
library **esp-fleet-ota** (https://github.com/huynle/esp-fleet-ota, pinned to commit
`ecf779377e5a232b3ecf6b68fea16140a3db7100` in `firmware/platformio.ini` since fw 0.4.3: the same code as `80a45a7` (fw 0.4.2), plus the published dev key
`keys/esp-fleet-ota-dev-v1.pem`; 0.4.0/0.4.1 used `2adb81a`). The OTA service, the tools and the console around it are esp-device-core's (`2e72067`, 0.5.2, since fw 0.4.3). The library owns the manifest, signature, download,
write and rollback logic; this repository adds the PSU policy around it (`firmware/lib/psu_core/ota_logic.*`). The library's
own docs (`docs/design.md`, `docs/integration.md`, `docs/release.md`) are the reference for the protocol.

The existing LAN push OTA (ArduinoOTA with `ota_password`) is unchanged and stays the way to put the **first** 0.4.0 image on a
unit that does not have pull OTA yet.

## What the device trusts

| Item | Value |
|---|---|
| Product | `zk10022b-psu` |
| Chip / board | `esp32c3` (from `FOTA_CHIP`) / `esp32-c3-devkitm-1` (`-DFOTA_BOARD`, in `platformio.ini`) |
| Channel | `stable` (default) or `beta`, setting `ota_channel`; `dev` only in the bench build (see "Bench build") |
| Manifest | `https://fw.huynle.com/zk10022b-psu/esp32c3/<channel>/manifest.json` and `.sig` |
| Allowed hosts | `fw.huynle.com` only (the manifest's image URL must be https on that host) |
| Trusted key | key_id `esp-fleet-ota`, OpenBao transit key version **1**, ECDSA P-256 |
| Key fingerprint | SHA-256 of the DER SPKI = `c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e` |
| Dev key (bench build only) | key_id `esp-fleet-ota-dev`, version **1**, fingerprint `d9601240ee1ad5c40bebc0a4487f803360aceb53c2547ba007785c5e94aa392b`; never in production (see "Bench build") |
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
ota_update {"version":"0.4.3"}    the exact version ota_check reported; returns "started" at once
ota_update {"version":"0.4.3","force":true}    the same, for a version that rolled back here before (see "Rejected versions")
```

1. `ota_check` → `{"update_available":true,"available_version":"0.4.3"}`. `not_newer` is a normal "up to date"; any other code
   (`signature_invalid`, `manifest_fetch_failed`, `below_floor`, `host_not_allowed`, ...) is an error result.
2. Switch the output **off**, no job running, no lease (`psu_output_off`).
3. `ota_update {"version":"0.4.3"}`. No `latest`, no prefix match: anything but the verified available version is refused
   (`version_required`, `version_mismatch`, `no_update_available`). The reply comes back immediately; the device then closes MQTT, re-fetches
   and re-verifies the manifest (so a release published after your check is not installed unseen), downloads into the spare slot,
   checks the SHA-256, and reboots by itself about 2 s later. Poll `ota_status` (`state` `downloading`, `progress`/`total`, then the
   tunnel drops).
4. The new image boots in state `pending_verify` and has **180 s** to bring up WiFi, the gateway tunnel and the supply link (a
   Modbus read must succeed). Then it marks itself valid and `ota_status` shows `state ok`, `last_result` `ok|none|0.4.3`. If it
   fails or runs out of time the device marks it invalid and the bootloader boots the previous image (`last_result`
   `rolled_back|self_test_failed|...` or `self_test_timeout`).

Console, same semantics: `ota status`, `ota check [force]`, `ota update <version> [force]` (update only with the exact version). The 5 s status line
shows ` ota=<state>` while something is happening (`ota=available 0.4.3`, `ota=downloading 45%`, `ota=pending_verify`; nothing when idle).
`psu_info.ota` is `{version, slot, state, last_result, available}` (`null` when the firmware has no OTA service, e.g. the sim without it); the retained
MQTT `status` document carries `ota{state, last_result, available}`.

### Rejected versions (fw 0.4.2, esp-fleet-ota D23)

When an installed image fails its self-test, misses the 180 s deadline or is rolled back by the bootloader, the library remembers its
version (NVS namespace `fleet_ota`, key `rejected`, the last 8). From then on that version is refused when it is offered again, even if it is
re-signed or re-hosted:

- `ota_check` answers `code: "rejected"` (an error result with a `hint` that explains `force`);
- `ota_update {"version":"<that version>"}` answers `code: "rejected"`, `detail: "<version> failed here before (rolled back)"`;
- `ota_status` lists them: `"rejected":["0.4.5-rollbacktest"]` (only present when the list is not empty, oldest first); since fw 0.4.3 the console
  `ota status` shows the same list;
- a newer release is offered and installs as usual, and a confirmed install forgets every remembered version <= the installed one.

**Retrying on purpose: `force` (fw 0.4.3, esp-device-core 0.5.1 D18).** `ota_update {"version":"<v>","force":true}` (console:
`ota update <v> force`; `ota check force` names the rejected version the server offers) installs a remembered version anyway. `force` is an
optional boolean, default **false**; the PSU's wrapper (`PsuOtaApi`, `lib/psu_core/ota_logic.cpp`) passes it unchanged to the runtime's OTA
service, which passes it to the library's `update(version, force)`. It skips **only** the `rejected` refusal:

- the PSU policy still applies: refused with `device_refused` (`output_on`, `job_running`, `lease_active`) exactly like a normal update, and
  `force` never switches a running output off by itself;
- the forced path runs a check first and accepts only the version the server offers; the library's own forced re-check refuses anything but
  the exact manifest version, and every other check (signature, product, chip, board, channel, newer, anti-downgrade floor, host) stays;
- auto-install never forces, so a rejected version is never installed unattended.

Tests: `test_ota` (force reaches the library's `update()`, default false, refused while the output is on / a job runs / a lease is active),
`test_mcp` (the `force` property, its default, a non-boolean refused), `native-ota` (`test_force_retries_a_rejected_version_through_the_real_library_...`,
the real library downloads the forced version only once the output is off, no job, no lease).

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
mkdir -p /tmp/rel/zk10022b-psu-0.4.3-esp32c3 && cp .pio/build/esp32c3/firmware.bin /tmp/rel/zk10022b-psu-0.4.3-esp32c3/
sh ../scripts/check_dev_key.sh --absent .pio/build/esp32c3/firmware.bin        # must print "no dev key (ok)": see "Release checklist"

# 2. manifest, with the library's tool (https://github.com/huynle/esp-fleet-ota, tools/fota_release.py; pip install cryptography)
tools/fota_release.py manifest --bin /tmp/rel/zk10022b-psu-0.4.3-esp32c3/firmware.bin \
  --product zk10022b-psu --chip esp32c3 --board esp32-c3-devkitm-1 --channel stable \
  --version 0.4.3 --min-version 0.4.0 --base-url https://fw.huynle.com \
  -o /tmp/rel/zk10022b-psu-0.4.3-esp32c3/manifest.json     # key_id defaults to esp-fleet-ota

# 3. sign manifest.json with the transit key (vault:v1:...), write manifest.json.sig next to it, upload both and the
#    image to the firmware host, then compare the published bytes with the local ones (use your own publishing tooling;
#    the library's docs/release.md describes the expected layout)

# 4. check
curl -s https://fw.huynle.com/zk10022b-psu/esp32c3/stable/manifest.json | jq .      # or your own OTA_HOST
```

Do not edit the manifest after signing (the signature covers its exact bytes). `--min-version` raises the device's anti-downgrade floor once the
release has passed its self-test: later manifests below it are refused (`below_floor`); the floor only ever rises after a *confirmed* install, so a
rolled-back release does not move it. Test on one unit first (`ota_check`, `ota_update`, then `ota_status` after the reboot shows `ok|none|0.4.3`), then let others follow.

### Release checklist (fw 0.4.4)

1. `pio test -e native` and `pio test -e native-ota` pass (they include `test_public` and the per-flavour key-table tests).
2. `sh scripts/check_public.sh` exits 0 (the repository is public).
3. Build all three images from a clean tree with the pinned platform (`pio run -e esp32c3 -e esp32c3-rollbacktest`, and the bench image with its dev version: `FW_VERSION=X.Y.Z-dev.N pio run -e esp32c3-bench`).
4. **Dev key gate on the built images** (from `firmware/`):
   ```sh
   sh ../scripts/check_dev_key.sh --absent  .pio/build/esp32c3/firmware.bin               # production: must NOT contain the dev key
   sh ../scripts/check_dev_key.sh --absent  .pio/build/esp32c3-rollbacktest/firmware.bin  # rollback test image: neither
   sh ../scripts/check_dev_key.sh --present .pio/build/esp32c3-bench/firmware.bin         # bench image: must contain it
   ```
   Exit 0 = as expected, 1 = wrong (do not publish), 2 = image missing. The script looks for the dev PEM's base64 lines (and, for `--absent`,
   the key id `esp-fleet-ota-dev`) in the binary; a native test runs it against images built from the embedded PEM, so it cannot drift from the key.
5. `nm .pio/build/esp32c3/firmware.elf | grep -E '__wrap_esp_panic_handler|verifyRollbackLater'` prints two `T` symbols.
6. Only the `esp32c3` image goes to `stable`/`beta`; the bench image only to `dev`, signed with the dev key; the rollback image never to `stable`.

**First install.** Pull OTA only exists from 0.4.0 on. Put 0.4.0 on each unit with USB (`pio run -e esp32c3 -t upload`) or the LAN push OTA; the NVS
configuration (WiFi, token, limits) survives an app-only flash. Settings added in 0.4.0 default to off/stable.

**Key rotation / break-glass.** Follow the library's `docs/release.md`: new key versions must be added to
`include/ota_keys.h` *next to* the old one and shipped before they are used; the break-glass entry is added the same way.

## Rollback test (`esp32c3-rollbacktest`)

`pio run -e esp32c3-rollbacktest` builds an image whose self-test **always fails** (`PSU_OTA_SELFTEST_FORCE_FAIL=1`), version `0.4.5-rollbacktest` (a
prerelease: newer than the 0.4.3 release, and never mistaken for a real 0.4.4; it was `0.4.3-rollbacktest` in fw 0.4.2 and `0.4.2-rollbacktest` up to fw 0.4.1). It proves on real hardware that a bad image rolls back. The flag is reachable only
from that env: `config.h` stops the build (`#error`) if it is set without `PSU_ROLLBACKTEST_ENV`, and a native test fails if any other env in
`platformio.ini` mentions it. Never publish it to `stable`.

1. Pick one test unit. `set ota_channel beta`, `save`, `reboot`.
2. Build the rollback image, make a manifest for **channel `beta`** (`--channel beta --version 0.4.5-rollbacktest`), and sign and publish it like a release (step 3 above) on channel `beta`.
3. `ota check` → `0.4.5-rollbacktest` available. Output off. `ota update 0.4.5-rollbacktest`.
4. Expect: download, reboot into the test image, its self-test fails on the first pass, the unit reboots by itself into 0.4.3.
   `ota status`: `current_version 0.4.3`, `last_result {"kind":"rolled_back","reason":"self_test_failed","version":"0.4.5-rollbacktest"}`.
   Since 0.4.2 also: `ota_check` now answers `rejected` for it, and `ota_status` shows `"rejected":["0.4.5-rollbacktest"]`.
5. Back to normal: `set ota_channel stable`, `save`, `reboot`. Remove the test manifest from the `beta` channel.
6. Running the test again with the same version is refused (`rejected`). Since fw 0.4.3 either retry it on purpose
   (`ota update 0.4.5-rollbacktest force`, output off) or build a new prerelease, e.g. `-DPSU_FW_VERSION=\"0.4.5-rollbacktest.2\"`
   (still newer than 0.4.3; the native test checks it stays a newer prerelease).

Optional second case (the 180 s deadline): publish a normal build and `ota_update` it while the supply's serial cable is unplugged (or the gateway unreachable); after
180 s the unit rolls back with `self_test_timeout`.

## Bench build (`esp32c3-bench`, fw 0.4.3; after the 0.4.4 release bench images are `0.4.5-dev.N`)

**Version.** A bench image is always versioned `X.Y.Z-dev.N`, taken from the build: `FW_VERSION=0.4.3-dev.1 pio run -e esp32c3-bench`
(the fleet builder exports the requested version). It does not compile with anything else (`lib/psu_core/fw_version.h`): a bench unit
that reported a release version such as `0.4.3` would refuse every later `0.4.3-dev.N` as a downgrade. Bench versions only grow:
`0.4.3-dev.1 < 0.4.3-dev.2 < 0.4.3`; after the 0.4.3 release, bench builds use `0.4.4-dev.N`. The production image keeps its
reviewed version in `include/config.h` and ignores `FW_VERSION`.

`pio run -e esp32c3-bench` builds the same firmware as `esp32c3` (same version, safety limits, self-test, NVS layout) with one marker,
`-DPSU_BENCH_ENV=1`, for units on the bench. `include/config.h` turns the marker into `PSU_BENCH_BUILD`, and exactly two things hang on it:

1. **Channel `dev` can be selected** (`set ota_channel dev`, `save`, `reboot`): `registerPsuProduct()` sets
   `ProductProfile.allow_dev_channel = PSU_BENCH_BUILD` (esp-device-core 0.5.1 D17). The manifest is then
   `https://fw.huynle.com/zk10022b-psu/esp32c3/dev/manifest.json`. A production build refuses `dev` everywhere: the console answers
   "not available in this build", validation says `ota_channel: must be stable or beta`, and a `dev` stored in NVS by a bench image flashed
   earlier is used as `stable` for that boot (console line `[config] warning: stored ota_channel 'dev' is not available in this build; using stable`;
   NVS is not rewritten until the next `save`).
2. **The dev signing key is trusted** in addition to the release key: key_id `esp-fleet-ota-dev`, OpenBao transit key version 1 (`vault:v1:...`
   signatures), copied verbatim from esp-fleet-ota `keys/esp-fleet-ota-dev-v1.pem` at `ecf7793`, DER SHA-256 fingerprint
   `d9601240ee1ad5c40bebc0a4487f803360aceb53c2547ba007785c5e94aa392b` (in `include/ota_keys.h`, behind `#if PSU_BENCH_BUILD`). It signs
   dev-channel manifests only. A production image that contained it would accept anything signed for the bench, so:
   - `test_ota` compiles the key table of **both** flavours (the native tests themselves are the production flavour): production = only
     `esp-fleet-ota v1`; bench = `esp-fleet-ota v1` then `esp-fleet-ota-dev v1`, whose fingerprint is computed from the embedded PEM and
     must equal the pinned one, and whose PEM must equal the library's file byte for byte;
   - the **release checklist** runs `scripts/check_dev_key.sh` on the built images (absent from `esp32c3` and `esp32c3-rollbacktest`,
     present in `esp32c3-bench`).

A native lint pins that only `env:esp32c3-bench` defines `PSU_BENCH_ENV` and that it adds nothing else (no version, no self-test flag, no
key in `platformio.ini`); `PSU_BENCH_BUILD` cannot be set directly (`config.h` `#error`). The bench image is about 224 B larger than production
(the second key and its table entry).

Typical bench flow: flash `esp32c3-bench` over USB, `set ota_channel dev`, `save`, `reboot`; publish bench images to `dev` signed with the dev
key; `ota_check` / `ota_update` as usual. To put the unit back into the field, flash or OTA a production `esp32c3` image: it ignores the stored
`dev` (stable for that boot) and no longer trusts the dev key; `set ota_channel stable`, `save` to clear the warning.

## Platform pin (fw 0.4.3)

Every ESP env builds with `platform = https://github.com/pioarduino/platform-espressif32/releases/download/55.03.312/platform-espressif32.zip`
(set in `env:esp32c3`; bench and rollbacktest extend it and may not override it). The moving `.../releases/download/stable/...` URL resolved to
61.04.00 in late 2026, which no longer ships `mbedtls/sha256.h` (esp-fleet-ota's verifier includes it), so a clean machine or a build sandbox
failed without any change in this repository (esp-device-core D19). A native test (`test_every_esp32_env_pins_the_platform_release`) fails if
the `stable` URL comes back. Bump the pin deliberately, with a full test run and a hardware check.

## WiFi TX power during the download (fw 0.4.3, esp-device-core 0.5.1 D20)

While a pull OTA download runs, the runtime lowers the WiFi TX power to **11 dBm** (the library default; the PSU keeps it, `ota_tx_power_dbm` is
not changed) and restores the previous value if the download ends without a reboot. Console lines (and `device_logs`):
`[ota] wifi tx power 11 dBm for the download (was 19.5 dBm)` / `[ota] wifi tx power restored to 19.5 dBm`.

Why: the controller has been powered from the supply's **CON1 +5 V**, and that rail sagged during a 1.6 MB download until the unit wedged; the
radio's transmit peaks are the largest current draw of a download. Less TX power means smaller peaks. It is a **mitigation**: the real fix is a
separate, adequate 5 V supply for the controller. A lower power also means less range: a unit far from its access point downloads more slowly
or fails (and then retries like any failed download). Whether 11 dBm keeps a unit on CON1 alive is not verified yet (needs hardware).

## Finding a unit: `identify` (fw 0.4.3, esp-device-core 0.5.1)

The runtime registers the MCP tool `identify {seconds?: 1..60, default 10}` and the console `identify [seconds]`: the LED blinks three fast
blinks and a pause, and the console prints `[identify] <device_id> <device_name> for <n> s`. The ZK10022B controller board's LED is not known,
so the default is **no LED** (`PSU_LED_PIN -1`): `identify` answers `{"blinking":false,"reason":"no LED on this board",...}` and still prints the
line (find the unit by its console or `device_logs`). The LED is configured by build flags only (`include/config.h`, `lib/psu_core/psu_board.h`):

| Flag | Values | Default |
|---|---|---|
| `PSU_LED_PIN` | GPIO number, -1 = none | -1 |
| `PSU_LED_KIND` | `LedKind::ActiveHigh`, `LedKind::ActiveLow`, `LedKind::Ws2812` (addressable RGB) | `LedKind::ActiveHigh` |

An **ESP32-C3-DevKitM-1** has a WS2812 on GPIO 8. Add to the env you build (e.g. a local copy of `esp32c3`, not the shipped envs: a native lint
keeps `platformio.ini` free of LED flags until the controller board's LED is known):

```ini
build_flags =
    ${env:esp32c3.build_flags}
    -DPSU_LED_PIN=8
    -DPSU_LED_KIND=LedKind::Ws2812
```

The same LED then shows the runtime's status pattern (dim white on a WS2812).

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
(`last_crash`) and the RTC record surviving a panic and a watchdog reset; the 180 s self-test with a real WiFi / tunnel / Modbus link; a forced update of a really rolled-back version; the `dev` channel and the dev key
against a real dev manifest on a bench unit; the TX power really dropping to 11 dBm (and whether that keeps a unit on CON1 +5 V alive); the LED; the heap during the download
(`heap_min_largest_block` with the MQTT session closed, and that MQTT reconnects after a failed update); the watchdog during the blocking manifest fetch
(15 s task watchdog vs. the library's 15 s fetch timeout: the library suspends/feeds it around the TLS handshake); the rollback test above; image size on the slot.
The host tests cover everything else, including the real library state machine against fakes (`pio test -e native-ota`).
