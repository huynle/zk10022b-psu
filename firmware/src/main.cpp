// ZK10022B bench power supply firmware. Everything generic (WiFi, setup portal, gateway tunnel, MQTT, signed OTA, console, watchdog) is the
// esp-device-core DeviceRuntime; this file only wires the PSU's own pieces into it: the Modbus link to the supply, the controller and its MCP tools,
// the telemetry samples, and the OTA policy. Everything with logic lives in lib/psu_core (host-tested).
// It must never print or log the tunnel token, WiFi/MQTT/OTA passwords or the setup PIN (except the explicit console `pin` command).
#include <Arduino.h>
#include "config.h"
#include "fw_version.h"   // bench builds: PSU_FW_VERSION must be X.Y.Z-dev.N
#include <esp_random.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <memory>
#include <string>

#include "device_config.h"
#include "edc/esp/device_runtime.h"
#include "modbus_rtu.h"
#include "mqtt_logic.h"
#include "ota_logic.h"
#include "psu_board.h"
#include "psu_controller.h"
#include "psu_json.h"
#include "psu_mcp_server.h"
#if PSU_SEED_FROM_SECRETS
#if __has_include("secrets.h")
#include "secrets.h"
#else
#error "PSU_SEED_FROM_SECRETS=1 needs include/secrets.h (copy secrets.example.h)"
#endif
#endif

// ============================================================================ platform adapters
class ArduinoClock : public IClock {
public:
    uint64_t nowMs() override { return (uint64_t)(esp_timer_get_time() / 1000); }
    void sleepMs(uint32_t ms) override {                      // blocking delay that keeps the watchdog fed
        while (ms) {
            uint32_t s = ms > 10 ? 10 : ms;
            delay(s);
            esp_task_wdt_reset();
            ms -= s;
        }
    }
};

class UartTransport : public IModbusTransport {
public:
    size_t transact(const uint8_t* req, size_t reqLen, uint8_t* resp, size_t cap, uint32_t timeoutMs) override {
        while (Serial1.available()) Serial1.read();
        Serial1.write(req, reqLen);
        Serial1.flush();
        uint32_t t0 = millis(), last = t0;
        size_t n = 0;
        for (;;) {
            while (Serial1.available() && n < cap) { resp[n++] = (uint8_t)Serial1.read(); last = millis(); }
            uint32_t now = millis();
            if (n >= cap) break;
            if (n && now - last >= 3) break;                  // idle gap = end of frame
            if (!n && now - t0 >= timeoutMs) break;
            delay(1);
        }
        return n;
    }
};

// ============================================================================ globals
static ArduinoClock gClock;
static UartTransport gUart;
static DeviceConfig gBootCfg;        // what the unit booted with (drives mode decisions)
static DeviceConfig gWorkCfg;        // console editing copy
static DeviceConfig gPortalCfg;      // portal's live copy
static PreferencesKv gKv("psucfg");  // NVS namespace: unchanged since fw 0.1, so an upgraded unit keeps its configuration
static RegistryConfigStore gStore(gKv);
static DeviceRuntime* gRt = nullptr;
static std::unique_ptr<ModbusMaster> gMaster;
static std::unique_ptr<PsuController> gCtl;
static std::unique_ptr<PsuMcpServer> gMcp;
static std::unique_ptr<RingTelemetrySource> gTelemetry;
static std::unique_ptr<PsuOtaApi> gOtaApi;        // the OTA tools' view: the runtime's OtaService + esp-fleet-ota's rejected versions

// ============================================================================ psu_info platform values (no secrets by construction)
class ArduinoPlatform : public IPlatformInfo {
public:
    PlatformInfo get() override {
        PlatformInfo p;
        gRt->fillPlatform(p);
        p.build = std::string(PSU_FW_VERSION) + " " + __DATE__ + " " + __TIME__;
        return p;
    }
};
static ArduinoPlatform gPlatform;

// ============================================================================ signed pull OTA (esp-fleet-ota, docs/ota.md)
// The runtime builds the library stack and the generic OtaService; lib/psu_core/ota_logic (host-tested) decides what the PSU refuses: an update
// is refused while the output is on, a job runs or a lease is active; the self-test needs WiFi, the tunnel and a working supply link.
class PsuOtaDevice : public IOtaDevice {
public:
    bool outputOn() override { return gCtl->status().output_on; }
    bool jobRunning() override { const JobStatus j = gCtl->status().job; return j.type != JobType::None && j.state == JobState::Running; }
    bool leaseActive() override { return gCtl->status().lease_remaining_s > 0; }
    bool outputOffVerified() override { return gCtl->outputOff().ok; }       // switches OFF and reads it back (3 tries)
    bool wifiUp() override { return gRt->wifiUp(); }
    bool tunnelUp() override { return gRt->tunnel().isOpen(); }
    bool supplyLinkOk() override { return gCtl->status().link_ok; }          // the last Modbus poll succeeded
    void mqttHold(bool hold) override { gRt->mqtt().hold(hold); }            // frees the MQTT TLS session before the download opens its own
};
static PsuOtaDevice gOtaDevice;
static PsuOtaHooks gOtaHooks(gOtaDevice, PSU_OTA_SELFTEST_FORCE_FAIL != 0);

static void otaSetup() {
    OtaRuntimeInit init;
    init.product = &psuOtaProduct();
    init.hostList = otaAllowedHosts();
    init.chip = FOTA_CHIP;
    init.board = FOTA_BOARD;
    init.version = PSU_FW_VERSION;
    init.hooks = &gOtaHooks;
    init.host = &gOtaDevice;
    init.policy = &gOtaHooks;
    gRt->beginOta(init);
    OtaService* svc = gRt->otaService();
    if (svc) gOtaApi.reset(new PsuOtaApi(*svc, []() { return gRt->ota().status().rejected; }));
    gMcp->setOta(gOtaApi.get());
}

// ============================================================================ the PSU, built once the configuration is loaded
static void build() {
    PsuLimits limits = limitsFromConfig(static_cast<const DeviceConfig&>(gRt->bootConfig()));   // runtime caps, clamped to the compile-time ceilings
    gMaster.reset(new ModbusMaster(gUart, gClock, limits.slave_id, limits.modbus_timeout_ms, limits.retry_gap_ms, limits.allow_protection_raise));
    gCtl.reset(new PsuController(*gMaster, gClock, limits));
    gMcp.reset(new PsuMcpServer(*gCtl));
    gRt->attachMcp(*gMcp, &gPlatform, PSU_MIN_FREE_BLOCK);
    gCtl->setBootId(esp_random());                             // per-boot id: a recorder detects reboots (sample seq restarts)

    gTelemetry.reset(new RingTelemetrySource(gCtl->ring()));
    MqttRuntimeHooks mh;
    mh.telemetry = gTelemetry.get();
    mh.bootId = []() { return gCtl->bootId(); };
    mh.now32Ms = []() { return (uint32_t)gCtl->nowMs(); };
    mh.statusPayload = [](char* out, size_t cap) {
        const OtaService* ota = gRt->otaService();
        const OtaOverview ov = ota ? ota->overview() : OtaOverview();
        return statusPayload(gCtl->status(), out, cap, nullptr, ota ? &ov : nullptr);
    };
    gRt->mqtt().setHooks(mh);

    gCtl->begin();                                             // reads the supply; adopts a boot lease if it is found ON
    otaSetup();
}

// ============================================================================ Arduino entry points
// A forced OTA update runs the manifest check (TLS + Ed25519) inside the console/MCP call: the default 8 KB loop stack overflowed
// intermittently (stack protection fault, bench 2026-11-28; measured peak 8196 B). fw 0.4.3 used 16 KB, which cost the heap that let MQTT
// be shed and stay down on lab-psu; fw 0.4.4: 12 KB (~4 KB headroom). `stk=` in the status line is the headroom left.
#ifndef PSU_LOOP_STACK
#define PSU_LOOP_STACK (12 * 1024)
#endif
SET_LOOP_TASK_STACK_SIZE(PSU_LOOP_STACK);

void setup() {
    registerPsuProduct();
    DeviceHooks h;
    h.boardInit = []() { Serial1.begin(PSU_BAUD, SERIAL_8N1, PSU_UART_RX, PSU_UART_TX); };
    h.build = build;
    h.tick = [](uint64_t) {
        gCtl->tick();
        if (gRt->wifiUp()) gCtl->setWifiRssi(WiFi.RSSI());
    };
    h.faulted = []() { PsuStatus s = gCtl->status(); return s.fault != 0 || !s.link_ok; };
    h.beforeFactoryReset = []() { gCtl->outputOff(); };         // verified OFF sequence, best effort
    h.beforeLanOta = []() { gCtl->outputOff(); };               // never leave the output on across a firmware update
    h.provisionRefusal = []() {                                 // `provision {json}` over USB: refused like an update (output on, job, lease)
        char why[48];
        return gOtaHooks.canUpdateNow(why, sizeof why) ? std::string() : std::string(why);
    };
    h.statusLineMiddle = []() {
        PsuStatus s = gCtl->status();
        char b[96];
        snprintf(b, sizeof b, " link=%d out=%d v=%.2f i=%.2f fault=%d stk=%u", s.link_ok, s.output_on, s.v_out, s.i_out, s.fault,
                 (unsigned)uxTaskGetStackHighWaterMark(nullptr));   // bytes of loop stack never used since boot
        return std::string(b);
    };
    h.consoleStatusLine = []() {
        PsuStatus s = gCtl->status();
        char b[200];
        snprintf(b, sizeof b, "psu: link=%s output=%s mode=%s v=%.2f i=%.2f fault=%s lease=%us", s.link_ok ? "ok" : "DOWN", s.output_on ? "ON" : "off", s.mode,
                 s.v_out, s.i_out, s.fault_name, (unsigned)s.lease_remaining_s);
        return std::string(b);
    };
    static DeviceRuntime rt(PSU_FW_VERSION, DeviceBoard{PSU_BUTTON_PIN, kPsuLed.pin, 15000, kPsuLed.kind}, gStore, gBootCfg, gWorkCfg, gPortalCfg, h);
    gRt = &rt;
#if PSU_SEED_FROM_SECRETS
    rt.setup([](CoreConfig& cc) {
        DeviceConfig& c = static_cast<DeviceConfig&>(cc);
        c.wifi_ssid = WIFI_SSID; c.wifi_pass = WIFI_PASS; c.gateway_host = GATEWAY_HOST; c.gateway_port = GATEWAY_PORT;
        c.tunnel_token = TUNNEL_TOKEN;
        if (strlen(MQTT_HOST)) { c.mqtt_enabled = true; c.mqtt_host = MQTT_HOST; c.mqtt_port = MQTT_PORT; c.mqtt_tls = mqttDefaultTls(MQTT_PORT); c.mqtt_user = MQTT_USER; c.mqtt_pass = MQTT_PASS; }
        c.ota_password = OTA_PASSWORD;
        edcLog().println("[config] first boot: seeded from secrets.h (DEV build)");
    });
#else
    rt.setup();
#endif
}

void loop() { gRt->loop(); }
