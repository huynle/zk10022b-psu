// Compile-time configuration. Every value is overridable with -D build flags,
// but NONE of the safety limits can be changed at run time or by the remote side.
#pragma once

// ---- Modbus link to the supply (CON1 header, TTL) ----
#ifndef PSU_UART_RX
#define PSU_UART_RX 4
#endif
#ifndef PSU_UART_TX
#define PSU_UART_TX 5
#endif
#ifndef PSU_BAUD
#define PSU_BAUD 115200
#endif
#ifndef PSU_SLAVE_ID
#define PSU_SLAVE_ID 1
#endif
#ifndef PSU_MODBUS_TIMEOUT_MS
#define PSU_MODBUS_TIMEOUT_MS 100   // per transaction (a 0x00-0x1F read takes ~26 ms)
#endif
#ifndef PSU_RETRY_GAP_MS
#define PSU_RETRY_GAP_MS 30         // between read retries (spec: 3 tries, <=100 ms apart)
#endif

// ---- Safety caps (spec section 5). Raw units: V-SET/OVP in 0.01 V, I-SET/OCP in 0.01 A ----
#ifndef PSU_MAX_VSET_CV
#define PSU_MAX_VSET_CV 12500       // 125.00 V (the module's full range; v0.3.0, was 20.00 V)
#endif
#ifndef PSU_MAX_ISET_CA
#define PSU_MAX_ISET_CA 2200        // 22.00 A (the module's full range; v0.3.0, was 5.00 A)
#endif
#ifdef PSU_ALLOW_PROTECTION_WRITE
#error "PSU_ALLOW_PROTECTION_WRITE was replaced by PSU_ALLOW_PROTECTION_RAISE (tools v2: protection is tighten-only)"
#endif
#ifndef PSU_ALLOW_PROTECTION_RAISE
#define PSU_ALLOW_PROTECTION_RAISE 0   // 1 = psu_set_protection may RAISE limits (development only)
#endif
#ifndef PSU_MAX_OVP_CV
#define PSU_MAX_OVP_CV 2500         // 25.00 V (ceiling for raising; only used when PSU_ALLOW_PROTECTION_RAISE=1)
#endif
#ifndef PSU_MAX_OCP_CA
#define PSU_MAX_OCP_CA 600          // 6.00 A  (ceiling for raising; only used when PSU_ALLOW_PROTECTION_RAISE=1)
#endif
// A set-point must sit at least this far below its own protection limit (tools v2 section 2)
#ifndef PSU_PROT_MARGIN_V
#define PSU_PROT_MARGIN_V 50        // 0.50 V (raw 0.01 V units)
#endif
#ifndef PSU_PROT_MARGIN_A
#define PSU_PROT_MARGIN_A 10        // 0.10 A (raw 0.01 A units)
#endif

// ---- Absolute ceilings: runtime (provisioned) limits can never exceed these ----
#ifndef PSU_ABS_MAX_VSET_CV
#define PSU_ABS_MAX_VSET_CV 12500   // 125.00 V: ZK-10022B rated output, a STEP-DOWN converter (owner decision yc63gmfx)
#endif
#ifndef PSU_ABS_MAX_ISET_CA
#define PSU_ABS_MAX_ISET_CA 2200    // 22.00 A
#endif
// Power cap on the SET-POINT product V-SET * I-SET (not a measurement). The module is rated 1500 W.
#ifndef PSU_ABS_MAX_POWER_W
#define PSU_ABS_MAX_POWER_W 1500
#endif
#ifndef PSU_MAX_POWER_W
#define PSU_MAX_POWER_W 1500        // default runtime cap; configurable 1..PSU_ABS_MAX_POWER_W
#endif
// Input-limited output of the step-down converter: V-SET <= 0.95 * Vin - 1.00 V (live Vin, 0.01 V units; floor division)
#ifndef PSU_VIN_FACTOR_PCT
#define PSU_VIN_FACTOR_PCT 95
#endif
#ifndef PSU_VIN_OFFSET_CV
#define PSU_VIN_OFFSET_CV 100
#endif
#ifndef PSU_ABS_MAX_LEASE_S
#define PSU_ABS_MAX_LEASE_S 3600
#endif

// ---- Lease / dead-man (seconds) ----
#ifndef PSU_DEFAULT_LEASE_S
#define PSU_DEFAULT_LEASE_S 60
#endif
#ifndef PSU_MAX_LEASE_S
#define PSU_MAX_LEASE_S 3600
#endif
#ifndef PSU_MIN_LEASE_S
#define PSU_MIN_LEASE_S 5
#endif
#ifndef PSU_BOOT_LEASE_S
#define PSU_BOOT_LEASE_S 60
#endif

// ---- Polling / sampling ----
#ifndef PSU_POLL_MS
#define PSU_POLL_MS 100             // V/I/P block 0x02-0x04
#endif
#ifndef PSU_SLOW_POLL_MS
#define PSU_SLOW_POLL_MS 1000       // status block 0x00-0x1F (+ OVP/OCP)
#endif
#ifndef PSU_RING_SAMPLES
#define PSU_RING_SAMPLES 1200       // 16-byte samples: 18.75 KB, 4 minutes at 200 ms (was 2400 / 8 min until 0.3.1: halved to free heap)
#endif
#ifndef PSU_SAMPLE_MS
#define PSU_SAMPLE_MS 200
#endif

// ---- Run control: cutoffs and jobs (tools v2 sections 3-5) ----
#ifndef PSU_CHARGE_MAX_TIME_S
#define PSU_CHARGE_MAX_TIME_S 86400  // psu_charge max_time_s upper bound
#endif
#ifndef PSU_CUTOFF_MAX_TIME_S
#define PSU_CUTOFF_MAX_TIME_S 86400  // max_time_s upper bound for psu_start
#endif
#ifndef PSU_CHARGE_MIN_ON_S
#define PSU_CHARGE_MIN_ON_S 30       // taper_complete never fires before this many seconds on
#endif

// ---- Memory (tools-list-oom): the response path is streamed in small chunks; a request is refused (503) when the
// largest free heap block is smaller than this. psu_output_off / notifications are never refused.
#ifndef PSU_MIN_FREE_BLOCK
#define PSU_MIN_FREE_BLOCK 8192
#endif

// ---- MQTT over TLS (v0.3.1). All sizes are ESTIMATES to be confirmed on hardware (docs/esp32-implementation-notes.md). ----
// mbedTLS here: CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN=16384, no variable/dynamic buffers => one TLS session keeps two ~16.7 KB record
// buffers (~34 KB) plus ~6 KB of context, with a ~15-20 KB transient peak during the handshake (certificate chain, ECDSA/ECDHE).
// The tunnel already holds one such session, so a second one is only started when plenty of heap AND a big contiguous block are left.
#ifndef PSU_MQTT_BUFFER
#define PSU_MQTT_BUFFER 2048                // PubSubClient packet buffer: one allocation, sized from the measured worst-case status
#endif
#ifndef PSU_MQTT_TLS_START_BLOCK
#define PSU_MQTT_TLS_START_BLOCK 24576      // largest free block needed to START a TLS session (2 x 16.7 KB buffers are separate blocks)
#endif
#ifndef PSU_MQTT_TLS_START_FREE
#define PSU_MQTT_TLS_START_FREE 72000       // total free heap needed to start TLS (~55 KB peak + headroom for the MCP path)
#endif
#ifndef PSU_MQTT_PLAIN_START_BLOCK
#define PSU_MQTT_PLAIN_START_BLOCK 14336
#endif
#ifndef PSU_MQTT_PLAIN_START_FREE
#define PSU_MQTT_PLAIN_START_FREE 30000
#endif
#ifndef PSU_MQTT_DROP_BLOCK
#define PSU_MQTT_DROP_BLOCK 10240           // a connected MQTT session is shed below this: ABOVE the 8 KB MCP guard, so MQTT goes first
#endif
#ifndef PSU_MQTT_DROP_FREE
#define PSU_MQTT_DROP_FREE 20000
#endif

// ---- Telemetry (MQTT, publish-only) ----
#ifndef PSU_MQTT
#define PSU_MQTT 1
#endif
#ifndef PSU_TELEMETRY_HZ
#define PSU_TELEMETRY_HZ 5
#endif

// ---- Provisioning ----
#ifndef PSU_SEED_FROM_SECRETS
#define PSU_SEED_FROM_SECRETS 0     // 1: seed an empty config from include/secrets.h (DEV ONLY)
#endif
#ifndef PSU_BUTTON_PIN
#define PSU_BUTTON_PIN 9            // BOOT button on most ESP32-C3 boards; active low
#endif
#ifndef PSU_LED_PIN
#define PSU_LED_PIN -1              // status / identify LED; -1 = none (the controller board's LED is unknown; lib/psu_core/psu_board.h)
#endif
#ifndef PSU_LED_KIND
#define PSU_LED_KIND LedKind::ActiveHigh   // LedKind::ActiveHigh | LedKind::ActiveLow | LedKind::Ws2812 (ESP32-C3-DevKitM-1: GPIO 8, Ws2812)
#endif
#ifndef PSU_AP_WINDOW_S
#define PSU_AP_WINDOW_S 600         // how long a requested setup AP stays open
#endif
#ifndef PSU_STA_FALLBACK_S
#define PSU_STA_FALLBACK_S 180      // no WiFi after this long => open the setup AP
#endif
#ifndef PSU_BUTTON_PORTAL_MS
#define PSU_BUTTON_PORTAL_MS 5000
#endif
#ifndef PSU_BUTTON_RESET_MS
#define PSU_BUTTON_RESET_MS 15000
#endif

// ---- Identity ----
#ifndef PSU_MCP_NAME
#define PSU_MCP_NAME "zk10022b-psu"
#endif
// Product id: the OTA manifest path segment (fw.huynle.com/<product>/...) and "product" in the retained MQTT status.
#define PSU_PRODUCT "zk10022b-psu"
// Board id: "board" in the retained MQTT status; the same string the release manifests name (FOTA_BOARD in the ESP envs).
#ifdef FOTA_BOARD
#define PSU_BOARD FOTA_BOARD
#else
#define PSU_BOARD "esp32-c3-devkitm-1"
#endif
#ifndef PSU_FW_VERSION
#define PSU_FW_VERSION "0.4.4"      // MUST be valid semver and equal the release manifest version (esp-fleet-ota)
#endif

// ---- Signed pull OTA (esp-fleet-ota, docs/ota.md) ----
#ifndef PSU_OTA_SELFTEST_DEADLINE_S
#define PSU_OTA_SELFTEST_DEADLINE_S 180      // after an update reboot: WiFi + tunnel + supply link must be up within this, else rollback
#endif
// A build whose OTA self-test ALWAYS fails, to prove the rollback on real hardware. Only env:esp32c3-rollbacktest may enable it:
// it must also define PSU_ROLLBACKTEST_ENV, otherwise the build stops here (belt and braces next to a native lint of platformio.ini).
#ifndef PSU_OTA_SELFTEST_FORCE_FAIL
#define PSU_OTA_SELFTEST_FORCE_FAIL 0
#endif
#if PSU_OTA_SELFTEST_FORCE_FAIL && !defined(PSU_ROLLBACKTEST_ENV)
#error "PSU_OTA_SELFTEST_FORCE_FAIL is only allowed in env:esp32c3-rollbacktest (it also defines PSU_ROLLBACKTEST_ENV)"
#endif
// ---- Build flavour: esp32c3-bench is the ONLY env that defines PSU_BENCH_ENV (native lint). It differs from the production image in exactly
// two ways, both keyed on PSU_BENCH_BUILD: the OTA channel `dev` may be selected (ProductProfile.allow_dev_channel, esp-device-core D17), and
// the dev signing key esp-fleet-ota-dev is trusted (include/ota_keys.h). Same version, limits, self-test and NVS layout as production.
#ifdef PSU_BENCH_BUILD
#error "PSU_BENCH_BUILD is derived from PSU_BENCH_ENV; set -DPSU_BENCH_ENV=1 (env:esp32c3-bench only)"
#endif
#ifdef PSU_BENCH_ENV
#define PSU_BENCH_BUILD 1
#else
#define PSU_BENCH_BUILD 0
#endif
// ---- Debug only. TLS certificate validation stays ON unless this is defined to 1. ----
#ifndef PSU_TLS_INSECURE
#define PSU_TLS_INSECURE 0
#endif
