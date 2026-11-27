// Host-side stdio MCP server backed by the simulated ZK10022B (no hardware, no network).
//   one JSON-RPC message per line on stdin  ->  one JSON-RPC response per line on stdout
// Notifications produce no output (the HTTP layer would answer 202 with an empty body).
// Use with the gateway:  mcp-gateway tunnel --stdio <path-to-this-binary>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "psu_mcp_server.h"
#include "modbus_rtu.h"
#include "psu_controller.h"
#include "psu_limits.h"
#include "device_config.h"
#include "mqtt_logic.h"
#include "ota_logic.h"
#include "psu_board.h"
#include "psu_json.h"
#include "edc/platform_info.h"
#include "edc/log_ring.h"
#include "edc/log_tools.h"
#include "edc/identify.h"
#include <cstdarg>
#include <random>
#include "zk_sim.h"

namespace {

// The sim's console: stderr, and (like the device's edcLog()) the esp-device-core log ring that device_logs reads.
uint8_t gLogStorage[4096];
LogRing gLogRing(gLogStorage, sizeof gLogStorage);
SecretScrubber gLogScrubber;                      // the sim has no configuration, so no secret to mask
ConsoleLog gLog(gLogRing, &gLogScrubber);
uint64_t (*gLogNowMs)() = nullptr;
void simLog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void simLog(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1;
    fwrite(line, 1, len, stderr);
    gLog.write(line, len, gLogNowMs ? (uint32_t)gLogNowMs() : 0);
}

// Wall clock, optionally accelerated (--speed N: simulated time runs N times faster than real time) so that a
// charge that takes an hour can be driven through in seconds. Sleeps are scaled the same way.
class RealClock : public IClock {
public:
    uint64_t nowMs() override {
        using namespace std::chrono;
        double real = (double)duration_cast<microseconds>(steady_clock::now() - start_).count() / 1000.0;
        return (uint64_t)(real * speed) + skippedMs_;
    }
    void sleepMs(uint32_t ms) override {
        double real = (double)ms / speed;
        timespec ts{(time_t)(real / 1000.0), (long)(std::fmod(real, 1000.0) * 1000000.0)};
        nanosleep(&ts, nullptr);
    }
    void skip(uint64_t ms) { skippedMs_ += ms; }          // "#sim advance": jump simulated time forward
    double speed = 1.0;
private:
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    uint64_t skippedMs_ = 0;
};

// What psu_info reports on the host: fixed, obviously-simulated platform values (no secrets exist here).
class SimPlatform : public IPlatformInfo {
public:
    PlatformInfo get() override {
        PlatformInfo p;
        p.device_name = "psu-sim";
        p.build = std::string(PSU_FW_VERSION) + " sim " + __DATE__ + " " + __TIME__;
        p.reset_reason = "sim (host process start)";
        p.heap_free = 0; p.heap_min_free = 0;
        p.wifi_connected = false; p.wifi_ip = ""; p.wifi_ssid = "";
        p.tunnel_up = false; p.tunnel_reconnects = 0; p.tunnel_last_close_code = 0;
        p.gateway_host = "(stdio)"; p.mqtt_enabled = false;
        return p;
    }
};

// ---- OTA on the host --------------------------------------------------------------------------------------------------------
// The REAL OtaService and PsuOtaHooks (the PSU's own policy: refuse while the output is on / a job runs / a lease is active, output OFF
// before the download) run here on top of a SCRIPTED engine: it stands in for esp-fleet-ota's state machine, so no manifest, signature or
// image is involved (that is covered by test_ota_integration against the real library). Drive it with
//   #sim ota-available <version>|none     what the fake firmware server offers (default 0.4.1)
//   #sim ota-reset                        back to idle after a "reboot"
//   #sim ota-rejected <version>           remember <version> as rolled back here (esp-fleet-ota's rejected-version memory)
class SimOtaDevice : public IOtaDevice {
public:
    explicit SimOtaDevice(PsuController& c) : ctl_(c) {}
    bool outputOn() override { return ctl_.status().output_on; }
    bool jobRunning() override { const JobStatus j = ctl_.status().job; return j.type != JobType::None && j.state == JobState::Running; }
    bool leaseActive() override { return ctl_.status().lease_remaining_s > 0; }
    bool outputOffVerified() override { return ctl_.outputOff().ok; }
    void mqttHold(bool h) override { simLog("[sim] ota: MQTT %s\n", h ? "closed" : "allowed again"); }
    bool wifiUp() override { return true; }
    bool tunnelUp() override { return true; }
    bool supplyLinkOk() override { return ctl_.status().link_ok; }
private:
    PsuController& ctl_;
};

class SimOtaEngine : public IOtaEngine {
public:
    SimOtaEngine(RealClock& clock, fota::IDeviceHooks& hooks) : clock_(clock), hooks_(hooks) {}
    std::string available = "0.4.1";
    fota::RejectedVersions rejected;                // "#sim ota-rejected <version>": as if that version had rolled back here
    void begin() override {}
    void loop() override {
        if (state_ != fota::State::downloading && state_ != fota::State::verifying) return;
        const uint64_t now = clock_.nowMs();
        if (now < nextStepMs_) return;
        nextStepMs_ = now + 200;
        progress_ += 150000;
        if (progress_ >= kTotal) { progress_ = kTotal; state_ = state_ == fota::State::downloading ? fota::State::verifying : fota::State::rebooting; }
    }
    fota::Reason check() override {
        lastCheck_ = available.empty() ? fota::Reason::not_newer : rejected.contains(available.c_str()) ? fota::Reason::rejected : fota::Reason::none;
        if (lastCheck_ == fota::Reason::none) { shown_ = available; state_ = fota::State::available; }
        else shown_.clear();
        return lastCheck_;
    }
    fota::Reason update(const char* version, bool force) override {   // force: skips only the rejected refusal, like the library
        if (state_ == fota::State::downloading || state_ == fota::State::verifying || state_ == fota::State::rebooting) return fota::Reason::busy;
        auto refuse = [&](fota::Reason r) { last_.kind = fota::ResultKind::refused; last_.reason = r; snprintf(last_.version, sizeof last_.version, "%s", version ? version : ""); return r; };
        if (available.empty()) return refuse(fota::Reason::no_update_available);
        if (!force && rejected.contains(available.c_str())) return refuse(fota::Reason::rejected);
        if (!version || available != version) return refuse(fota::Reason::version_mismatch);
        char why[64];
        if (!hooks_.canUpdateNow(why, sizeof why)) return refuse(fota::Reason::device_refused);
        hooks_.onBeforeUpdate();
        progress_ = 0;
        nextStepMs_ = clock_.nowMs() + 200;
        state_ = fota::State::downloading;
        return fota::Reason::none;
    }
    fota::OtaStatus status() const override {
        const bool busy = state_ == fota::State::downloading || state_ == fota::State::verifying || state_ == fota::State::rebooting;
        return fota::OtaStatus{PSU_FW_VERSION, "app0", state_, last_, shown_.c_str(), lastCheck_, busy ? progress_ : 0, busy ? kTotal : 0, false, 0, &rejected};
    }
    fota::State currentState() const override { return state_; }
    void reset() { state_ = fota::State::idle; shown_.clear(); progress_ = 0; }
private:
    static constexpr uint32_t kTotal = 1500000;
    RealClock& clock_;
    fota::IDeviceHooks& hooks_;
    fota::State state_ = fota::State::idle;
    fota::LastResult last_;
    fota::Reason lastCheck_ = fota::Reason::none;
    std::string shown_;
    uint32_t progress_ = 0;
    uint64_t nextStepMs_ = 0;
};

void usage(const char* argv0) {
    fprintf(stderr,
            "usage: %s [--load OHMS | --no-load | --battery CELLS,AH,SOC[,RINT_OHM]] [--vset V] [--iset A] [--ovp V] [--ocp A] [--output-on]\n"
            "          [--vin V] [--max-power W] [--ideal] [--mqtt-dump]\n"
            "          [--speed N] [--allow-protection-raise]\n"
            "  Simulated ZK10022B behind the production MCP server (stdio, one JSON-RPC message per line).\n"
            "  --load OHMS   resistive load on the output (default 18.3)\n"
            "  --no-load     open circuit\n"
            "  --vset/--iset initial setpoints (default 12 V / 1 A)\n"
            "  --ovp/--ocp   device protection limits (default 130 V / 23 A)\n"
            "  --output-on   start with the output ON (exercises boot-lease adoption)\n"
            "  --battery C,AH,SOC[,R]  lithium pack instead of a resistor: C cells, AH capacity, SOC 0..1, optional pack resistance (default 0.15 ohm)\n"
            "  --vin V       supply input voltage (default 19.5 V); the output is limited to 0.95*Vin - 1 V like the real step-down converter\n"
            "  --ideal       do not limit the simulated output by Vin (psu_* still refuses V-SET above 0.95*Vin - 1 V)\n"
            "  --max-power W power cap on V-SET x I-SET (default 1500)\n"
            "  --mqtt-dump   print the MQTT payloads (online / telemetry with and without t / status) the firmware would publish, then exit\n"
            "  --speed N     run simulated time N times faster than real time (default 1)\n"
            "  --allow-protection-raise  development build behaviour: psu_set_protection may RAISE limits (default: tighten only)\n"
            "  stdin lines starting with '#sim ' control the simulator (not MCP): see README\n",
            argv0);
}

bool parseDouble(const char* s, double* out) {
    char* end = nullptr;
    *out = strtod(s, &end);
    return end && *end == '\0' && end != s;
}

} // namespace

// "#sim <command> [args]" lines drive the simulated hardware from a test script (never reachable through MCP).
std::string simControl(ZkSim& sim, RealClock& clock, const std::string& line) {
    char cmd[32] = {0};
    double a = 0, b = 0;
    int n = sscanf(line.c_str(), "#sim %31s %lf %lf", cmd, &a, &b);
    std::string c = cmd;
    if (n < 1) return "error: empty #sim command";
    if (c == "disconnect-battery") { sim.battery.connected = false; return "battery disconnected"; }
    if (c == "connect-battery") { sim.battery.connected = true; return "battery connected"; }
    if (c == "soc" && n >= 2) { sim.battery.soc = a; return "soc set"; }
    if (c == "ignore-writes" && n >= 3) { sim.ignoreWritesTo((uint16_t)a, (int)b); return "next writes to that register will be acked but ignored"; }
    if (c == "ignore-writes-skip" && n >= 3) { sim.ignoreWritesTo((uint16_t)a, 1000, (int)b); return "writes to that register ignored after the skip count"; }
    if (c == "clear-ignore") { sim.clearWriteHooks(); return "write hooks cleared"; }
    if (c == "drop" && n >= 2) { sim.dropNext((int)a); return "next transactions will time out"; }
    if (c == "panel-off") { sim.outputOn = false; return "output switched off at the front panel"; }
    if (c == "vset" && n >= 2) { sim.vset = (uint16_t)std::lround(a * 100.0); return "V-SET changed behind the firmware's back (front panel)"; }
    if (c == "vin" && n >= 2) { sim.vinRaw = (uint16_t)std::lround(a * 100.0); return "input voltage changed"; }
    if (c == "iset" && n >= 2) { sim.iset = (uint16_t)std::lround(a * 100.0); return "I-SET changed behind the firmware's back (front panel)"; }
    if (c == "ocp" && n >= 2) { sim.ocp = (uint16_t)std::lround(a * 100.0); return "device OCP changed (front panel)"; }
    if (c == "advance" && n >= 2) { clock.skip((uint64_t)(a * 1000.0)); return "simulated time advanced"; }
    return "error: unknown #sim command";
}

int main(int argc, char** argv) {
    RealClock clock;
    PsuLimits limits;
    ZkSim sim(clock);
    bool mqttDump = false;
    sim.limitOutputByVin = true;          // like the real converter; --ideal turns it off
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        double v = 0;
        auto next = [&](double* dst) { return i + 1 < argc && parseDouble(argv[++i], dst); };
        if (a == "--load") { if (!next(&sim.loadOhm)) { usage(argv[0]); return 2; } }
        else if (a == "--no-load") sim.loadOhm = 0;
        else if (a == "--vset") { if (!next(&v)) { usage(argv[0]); return 2; } sim.vset = (uint16_t)(v * 100 + 0.5); }
        else if (a == "--iset") { if (!next(&v)) { usage(argv[0]); return 2; } sim.iset = (uint16_t)(v * 100 + 0.5); }
        else if (a == "--ovp") { if (!next(&v)) { usage(argv[0]); return 2; } sim.ovp = (uint16_t)(v * 100 + 0.5); }
        else if (a == "--ocp") { if (!next(&v)) { usage(argv[0]); return 2; } sim.ocp = (uint16_t)(v * 100 + 0.5); }
        else if (a == "--output-on") sim.outputOn = true;
        else if (a == "--vin") { if (!next(&v)) { usage(argv[0]); return 2; } sim.vinRaw = (uint16_t)(v * 100 + 0.5); }
        else if (a == "--max-power") { if (!next(&v) || v < 1 || v > 65535) { usage(argv[0]); return 2; } limits.max_power_w = (uint16_t)v; }
        else if (a == "--ideal") sim.limitOutputByVin = false;
        else if (a == "--mqtt-dump") mqttDump = true;
        else if (a == "--allow-protection-raise") limits.allow_protection_raise = true;
        else if (a == "--speed") { if (!next(&clock.speed) || clock.speed <= 0) { usage(argv[0]); return 2; } }
        else if (a == "--battery") {
            double cells = 0, ah = 0, soc = 0, r = 0.15;
            int got = i + 1 < argc ? sscanf(argv[++i], "%lf,%lf,%lf,%lf", &cells, &ah, &soc, &r) : 0;
            if (got < 3) { usage(argv[0]); return 2; }
            sim.battery.enabled = true; sim.battery.cells = (int)cells; sim.battery.capacityAh = ah; sim.battery.soc = soc; sim.battery.rIntOhm = r;
        }
        else { usage(argv[0]); return a == "--help" || a == "-h" ? 0 : 2; }
    }

    ModbusMaster master(sim, clock, limits.slave_id, limits.modbus_timeout_ms, limits.retry_gap_ms,
                        limits.allow_protection_raise);
    PsuController ctl(master, clock, limits);
    PsuMcpServer mcp(ctl);
    SimPlatform platform;
    mcp.setPlatform(&platform);
    SimOtaDevice otaDevice(ctl);
    PsuOtaHooks otaHooks(otaDevice, false);
    SimOtaEngine otaEngine(clock, otaHooks);
    OtaService ota(otaEngine, otaDevice, otaHooks, "stable");
    PsuOtaApi otaApi(ota, [&otaEngine]() { return &otaEngine.rejected; });
    mcp.setOta(&otaApi);
    static RealClock* logClock = &clock;
    gLogNowMs = []() { return logClock->nowMs(); };
    addDeviceLogsTool(mcp, gLog);                   // as DeviceRuntime::attachMcp does on the device: after the product's tools
    // identify, as the device runtime registers it, with the PSU's board (psu_board.h: no LED unless the build flags name one)
    static IdentifyService identify([&clock]() { return clock.nowMs(); }, [](const char* line) { simLog("%s\n", line); });
    identify.configure(kPsuLed.pin >= 0, kPsuLed.kind, "", "psu-sim");
    addIdentifyTool(mcp, identify);
    ctl.setBootId(std::random_device{}());
    ctl.begin();
    ota.begin(clock.nowMs());
    if (mqttDump) {
        DeviceConfig dc = makeDefaultConfig("sim", "00000000");
        dc.device_name = "psu-sim";
        ctl.setBootId(0x1a2b3c4du);
        while (ctl.ring().size() < 4) { ctl.tick(); clock.sleepMs(20); }
        static char buf[MQTT_BUFFER_BYTES];
        MqttPublisher withTime, noTime;
        const uint64_t epoch = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        printf("%s %s\n", mqttTopic(dc, "online").c_str(), "1");
        size_t n = withTime.nextTelemetry(ctl.ring(), ctl.bootId(), epoch, (uint32_t)clock.nowMs(), buf, sizeof buf);
        printf("%s %.*s\n", mqttTopic(dc, "telemetry").c_str(), (int)n, buf);
        n = noTime.nextTelemetry(ctl.ring(), ctl.bootId(), std::nullopt, (uint32_t)clock.nowMs(), buf, sizeof buf);
        printf("%s %.*s   (SNTP not synced: no \"t\")\n", mqttTopic(dc, "telemetry").c_str(), (int)n, buf);
        const OtaOverview otaOv = ota.overview();
        n = statusPayload(ctl.status(), buf, sizeof buf, nullptr, &otaOv);
        printf("%s %.*s\n", mqttTopic(dc, "status").c_str(), (int)n, buf);
        printf("# status payload %zu B, buffer %zu B, packet fits: %s\n", n, (size_t)MQTT_BUFFER_BYTES, mqttPacketFits(mqttTopic(dc, "status").size(), n) ? "yes" : "NO");
        return 0;
    }
    simLog("zk10022b-psu sim: stdio MCP server ready (load %.1f ohm, V-SET %.2f V, I-SET %.2f A, Vin %.2f V -> max %.2f V, %u W cap)\n",
            sim.loadOhm, sim.vset / 100.0, sim.iset / 100.0, sim.vinRaw / 100.0, vmaxFromVinRaw(sim.vinRaw) / 100.0, (unsigned)limits.max_power_w);

    std::string buf;
    char chunk[4096];
    bool eof = false;
    auto handleLine = [&](std::string line) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty()) return;
        if (line.rfind("#sim ota-available ", 0) == 0) {
            const std::string v = line.substr(strlen("#sim ota-available "));
            otaEngine.available = v == "none" ? "" : v;
            simLog("[sim] fake firmware server now offers: %s\n", v.c_str());
            return;
        }
        if (line.rfind("#sim ota-rejected ", 0) == 0) {
            const std::string v = line.substr(strlen("#sim ota-rejected "));
            otaEngine.rejected.add(v.c_str());
            simLog("[sim] remembered as rejected (rolled back here): %s\n", v.c_str());
            return;
        }
        if (line == "#sim ota-reset") { otaEngine.reset(); simLog("[sim] ota state reset to idle\n"); return; }
        if (line.rfind("#sim ", 0) == 0) {            // simulator control, answered on stderr so stdout stays pure JSON-RPC
            simLog("[sim] %s\n", simControl(sim, clock, line).c_str());
            return;
        }
        ctl.tick();
        ota.tick(clock.nowMs());
        McpHttpResponse r = mcp.handlePost(line);
        if (r.status == 202 || r.body.empty()) return;
        fwrite(r.body.data(), 1, r.body.size(), stdout);
        fputc('\n', stdout);
        fflush(stdout);
    };

    while (!eof) {
        ctl.tick();
        ota.tick(clock.nowMs());
        pollfd p{STDIN_FILENO, POLLIN, 0};
        int rc = poll(&p, 1, clock.speed > 1.0 ? 1 : 20);   // accelerated runs need frequent ticks (<= ~60 ms simulated)
        if (rc > 0 && (p.revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(STDIN_FILENO, chunk, sizeof chunk);
            if (n <= 0) { eof = true; }
            else buf.append(chunk, (size_t)n);
        }
        size_t nl;
        while ((nl = buf.find('\n')) != std::string::npos) {
            handleLine(buf.substr(0, nl));
            buf.erase(0, nl + 1);
        }
    }
    handleLine(buf);   // last line without trailing newline
    return 0;
}
