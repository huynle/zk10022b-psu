// The PSU's OTA glue against the REAL esp-fleet-ota state machine (FleetOta), with fake network / flash / NVS and OpenSSL crypto.
// Runs only in env:native-ota (needs libcrypto, like the library's own host tests):   pio test -e native-ota
// What this proves that test_ota (scripted engine) cannot: the real library really calls the PSU hooks in the order the PSU relies on
// (canUpdateNow -> onBeforeUpdate -> download), really rolls back on a failed / late self-test, and the PSU's key table + URL + hosts are
// what the library enforces. What it cannot prove: mbedTLS, esp_ota_*, the bootloader, WiFi, the supply (hardware).
#include <unity.h>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include "fleet_ota.h"
#include "host/fota_openssl.h"
#include "ota_keys.h"
#include "ota_logic.h"

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

void setUp() {}
void tearDown() {}

static const char* kManifestUrl = "https://fw.huynle.com/zk10022b-psu/esp32c3/stable/manifest.json";
static const char* kSigUrl = "https://fw.huynle.com/zk10022b-psu/esp32c3/stable/manifest.json.sig";
static const char* kImageUrl = "https://fw.huynle.com/zk10022b-psu/0.9.0/esp32c3/firmware.bin";

// ---------------------------------------------------------------- test-only signer (in memory, never a real key)
struct Signer {
    EC_KEY* key = nullptr;
    std::vector<uint8_t> spki;
    Signer() {
        key = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
        EC_KEY_generate_key(key);
        EVP_PKEY* pk = EVP_PKEY_new();
        EVP_PKEY_set1_EC_KEY(pk, key);
        int n = i2d_PUBKEY(pk, nullptr);
        spki.resize((size_t)n);
        uint8_t* p = spki.data();
        i2d_PUBKEY(pk, &p);
        EVP_PKEY_free(pk);
    }
    ~Signer() { EC_KEY_free(key); }
    static std::string b64(const uint8_t* d, size_t n) {
        static const char* A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string o;
        for (size_t i = 0; i < n; i += 3) {
            uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
            o += A[(v >> 18) & 63]; o += A[(v >> 12) & 63]; o += i + 1 < n ? A[(v >> 6) & 63] : '='; o += i + 2 < n ? A[v & 63] : '=';
        }
        return o;
    }
    std::string signVault(const std::string& msg, unsigned version) const {
        uint8_t h[32]; SHA256((const uint8_t*)msg.data(), msg.size(), h);
        uint8_t sig[80]; unsigned n = sizeof sig;
        ECDSA_sign(0, h, 32, sig, &n, key);
        return "vault:v" + std::to_string(version) + ":" + b64(sig, n);
    }
};
static std::string sha256hex(const std::string& b) {
    uint8_t h[32]; SHA256((const uint8_t*)b.data(), b.size(), h);
    char out[65];
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
    return out;
}

// ---------------------------------------------------------------- fakes for the library's device interfaces
struct DevFake : IOtaDevice {
    bool out = false, job = false, lease = false, wifi = true, tunnel = true, link = true, held = false;
    std::vector<std::string> log;
    bool outputOn() override { return out; }
    bool jobRunning() override { return job; }
    bool leaseActive() override { return lease; }
    bool outputOffVerified() override { log.push_back("output_off"); out = false; return true; }
    void mqttHold(bool h) override { held = h; log.push_back(h ? "hold" : "release"); }
    bool wifiUp() override { return wifi; }
    bool tunnelUp() override { return tunnel; }
    bool supplyLinkOk() override { return link; }
    int count(const char* s) const { int n = 0; for (auto& l : log) n += l == s; return n; }
};
struct ClockFake : fota::IClock {
    uint64_t now = 1000;
    uint64_t nowMs() override { return now; }
    void idle() override { now += 50; }
};
struct HttpFake : fota::IHttpSource {
    std::map<std::string, std::string> routes;
    std::vector<std::string> opened;
    std::vector<bool> heldWhenOpened;
    DevFake* dev = nullptr;
    const std::string* cur = nullptr;
    size_t pos = 0;
    bool open(const char* url, int64_t& len) override {
        opened.push_back(url);
        heldWhenOpened.push_back(dev && dev->held);
        auto it = routes.find(url);
        if (it == routes.end()) return false;
        cur = &it->second; pos = 0; len = (int64_t)cur->size();
        return true;
    }
    int read(uint8_t* buf, size_t cap) override {
        if (!cur || pos >= cur->size()) return kEof;
        size_t n = cur->size() - pos;
        if (n > cap) n = cap;
        if (n > 700) n = 700;
        memcpy(buf, cur->data() + pos, n); pos += n;
        return (int)n;
    }
    void close() override {}
};
struct WriterFake : fota::IPartitionWriter {
    bool begun = false, committed = false, aborted = false;
    std::string data;
    uint32_t spareSize() override { return 0x1E0000; }
    bool begin(uint32_t) override { begun = true; data.clear(); return true; }
    bool write(const uint8_t* d, size_t n) override { data.append((const char*)d, n); return true; }
    bool commit() override { committed = true; return true; }
    void abort() override { aborted = true; }
};
struct PlatformFake : fota::IOtaPlatform {
    bool pending = false;
    int markValid_ = 0, markInvalid_ = 0, reboots = 0;
    const char* runningSlot() override { return "app0"; }
    bool pendingVerify() override { return pending; }
    bool markValid() override { markValid_++; pending = false; return true; }
    void markInvalidAndReboot() override { markInvalid_++; }
    void reboot() override { reboots++; }
};
struct StoreFake : fota::IStore {
    std::map<std::string, std::string> kv;
    bool get(const char* k, char* out, size_t cap) override {
        auto it = kv.find(k);
        if (it == kv.end() || it->second.size() + 1 > cap) return false;
        memcpy(out, it->second.c_str(), it->second.size() + 1);
        return true;
    }
    bool put(const char* k, const char* v) override { kv[k] = v; return true; }
    bool remove(const char* k) override { kv.erase(k); return true; }
};

// ---------------------------------------------------------------- the rig: PSU hooks + OtaService + REAL FleetOta
struct Release {
    std::string image = std::string(5000, 'F');
    std::string version = "0.9.0", minVersion = "0.4.0";
    std::string json() const {
        return "{\"schema\":1,\"product\":\"zk10022b-psu\",\"chip\":\"esp32c3\",\"board\":\"esp32-c3-devkitm-1\",\"channel\":\"stable\",\"version\":\"" +
               version + "\",\"min_version\":\"" + minVersion + "\",\"url\":\"" + kImageUrl + "\",\"size\":" + std::to_string(image.size()) + ",\"sha256\":\"" +
               sha256hex(image) + "\",\"key_id\":\"esp-fleet-ota\",\"released_at\":\"2026-11-22T10:00:00Z\"}";
    }
};

struct Rig {
    DevFake dev;
    ClockFake clock;
    HttpFake http;
    WriterFake writer;
    PlatformFake platform;
    StoreFake store;
    fota::OpensslSha256 sha;
    fota::OpensslEcdsaP256 ecdsa;
    Signer signer;
    fota::TrustedKey testKeys[1];
    PsuOtaHooks hooks;
    char url[128];
    fota::OtaConfig cfg;
    fota::DeviceIdentity id{OTA_PRODUCT, "esp32c3", "esp32-c3-devkitm-1", PSU_FW_VERSION};
    std::unique_ptr<fota::FleetOta> lib;
    std::unique_ptr<FleetOtaEngine> engine;
    std::unique_ptr<OtaService> svc;
    Release rel;

    explicit Rig(bool forceFail = false, bool useRealKeyTable = false) : hooks(dev, forceFail) {
        cfg = otaMakeConfig("esp32c3", "stable", url, sizeof url);
        testKeys[0] = fota::TrustedKey{"esp-fleet-ota", 1, signer.spki.data(), signer.spki.size()};
        if (!useRealKeyTable) { cfg.keys = testKeys; cfg.key_count = 1; }       // everything else stays exactly what the PSU ships
        cfg.reboot_delay_ms = 100;
        http.dev = &dev;
        publish();
    }
    void publish() {
        const std::string m = rel.json();
        http.routes[kManifestUrl] = m;
        http.routes[kSigUrl] = signer.signVault(m, 1) + "\n";
        http.routes[kImageUrl] = rel.image;
    }
    void boot() {
        lib.reset(new fota::FleetOta(cfg, id, fota::OtaDeps{http, writer, platform, store, hooks, clock, sha, ecdsa}));
        engine.reset(new FleetOtaEngine(*lib));
        svc.reset(new OtaService(*engine, dev, hooks, "stable"));
        svc->begin(clock.now);
    }
    // advance simulated time and run the service loop
    void run(uint32_t ms, uint32_t step = 100) {
        for (uint32_t t = 0; t < ms; t += step) { clock.now += step; svc->tick(clock.now); }
    }
    std::string status() { char b[768]; svc->statusJson(b, sizeof b); return b; }
};
static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

// ================================================================ the shipped configuration
void test_the_shipped_config_is_what_the_library_enforces() {
    char url[128];
    fota::OtaConfig c = otaMakeConfig("esp32c3", "stable", url, sizeof url);
    TEST_ASSERT_EQUAL_STRING(kManifestUrl, c.manifest_url);
    TEST_ASSERT_EQUAL(180000, (int)c.self_test_deadline_ms);
    TEST_ASSERT_FALSE(c.auto_check.enabled);
    // a manifest signed by anybody but the trusted key is refused by the REAL key table
    Rig r(false, true);
    r.boot();
    OtaCallResult c1 = r.svc->check();
    TEST_ASSERT_FALSE(c1.ok);
    TEST_ASSERT_EQUAL_STRING("signature_invalid", c1.code);
    // an unknown key id and a bare (break-glass style) signature are refused too: only esp-fleet-ota vault v1 is trusted for now
    std::string m = r.rel.json();
    r.http.routes[kSigUrl] = "vault:v2:" + r.signer.signVault(m, 1).substr(9) + "\n";
    TEST_ASSERT_EQUAL_STRING("key_version_mismatch", r.svc->check().code);
    r.http.routes[kSigUrl] = r.signer.signVault(m, 1).substr(9) + "\n";
    TEST_ASSERT_EQUAL_STRING("key_version_mismatch", r.svc->check().code);
}

// ================================================================ check
void test_check_with_the_real_library_closes_mqtt_before_the_first_connection_and_installs_nothing() {
    Rig r; r.boot();
    OtaCallResult c = r.svc->check();
    TEST_ASSERT_TRUE_MESSAGE(c.ok, c.code);
    TEST_ASSERT_TRUE(c.update_available);
    TEST_ASSERT_EQUAL_STRING("0.9.0", c.available);
    TEST_ASSERT_TRUE(r.http.opened.size() >= 2);
    for (bool h : r.http.heldWhenOpened) TEST_ASSERT_TRUE_MESSAGE(h, "MQTT must be closed before ANY connection to the firmware server opens");
    TEST_ASSERT_FALSE(r.dev.held);
    TEST_ASSERT_FALSE(r.writer.begun);
    TEST_ASSERT_TRUE(has(r.status(), "\"state\":\"available\""));
    TEST_ASSERT_TRUE(has(r.status(), "\"available_version\":\"0.9.0\""));
    for (const std::string& u : r.http.opened) TEST_ASSERT_TRUE_MESSAGE(u.compare(0, 24, "https://fw.huynle.com/zk") == 0, u.c_str());
}
void test_check_up_to_date_and_downgrade_are_refused_with_the_library_reason() {
    Rig r;
    r.rel.version = "0.4.0"; r.publish(); r.boot();
    TEST_ASSERT_EQUAL_STRING("not_newer", r.svc->check().code);
    r.rel.version = "0.3.9"; r.rel.minVersion = "0.3.0"; r.publish();
    TEST_ASSERT_EQUAL_STRING("not_newer", r.svc->check().code);
}

// ================================================================ update, end to end
void test_update_downloads_after_output_off_and_mqtt_closed_then_reboots_and_confirms_after_the_self_test() {
    Rig r; r.boot();
    TEST_ASSERT_TRUE(r.svc->check().ok);
    OtaCallResult u = r.svc->update("0.9.0");
    TEST_ASSERT_TRUE_MESSAGE(u.ok, u.code);
    TEST_ASSERT_FALSE_MESSAGE(r.writer.begun, "nothing is written before the loop runs");
    const size_t openedBefore = r.http.opened.size();
    r.run(200);                                                            // loop: re-check, hooks, download starts
    TEST_ASSERT_TRUE(r.writer.begun);
    TEST_ASSERT_TRUE(r.dev.held);
    TEST_ASSERT_EQUAL(1, r.dev.count("output_off"));                       // onBeforeUpdate ran
    TEST_ASSERT_TRUE(r.http.opened.size() > openedBefore);
    for (size_t i = openedBefore; i < r.http.opened.size(); i++) TEST_ASSERT_TRUE_MESSAGE(r.http.heldWhenOpened[i], r.http.opened[i].c_str());
    r.run(3000);
    TEST_ASSERT_TRUE(r.writer.committed);
    TEST_ASSERT_TRUE(r.writer.data == r.rel.image);
    TEST_ASSERT_EQUAL(1, r.platform.reboots);
    TEST_ASSERT_TRUE_MESSAGE(r.dev.held, "MQTT stays closed until the reboot");
    TEST_ASSERT_TRUE(r.store.kv.count("pending") == 1);
    // ---- the reboot: a new FleetOta on the same NVS, the bootloader reports the image as awaiting confirmation
    r.platform.pending = true;
    r.dev.held = false;
    r.dev.tunnel = false;
    r.boot();
    r.run(2000);
    TEST_ASSERT_TRUE(has(r.status(), "\"state\":\"pending_verify\""));
    TEST_ASSERT_TRUE(has(r.status(), "\"self_test_waiting\":\"tunnel\""));
    TEST_ASSERT_EQUAL_MESSAGE(0, r.platform.markValid_, "no confirmation without the tunnel");
    r.dev.tunnel = true;
    r.run(500);
    TEST_ASSERT_EQUAL(1, r.platform.markValid_);
    TEST_ASSERT_EQUAL(0, r.platform.markInvalid_);
    TEST_ASSERT_TRUE(has(r.status(), "\"state\":\"ok\""));
    TEST_ASSERT_TRUE(has(r.status(), "\"kind\":\"ok\""));
}
void test_a_failed_download_gives_mqtt_back_and_never_commits() {
    Rig r; r.boot();
    r.svc->check();
    r.http.routes[kImageUrl] = r.rel.image + "tampered";                   // size/hash differ from the signed manifest
    TEST_ASSERT_TRUE(r.svc->update("0.9.0").ok);
    r.run(5000);
    TEST_ASSERT_FALSE(r.writer.committed);
    TEST_ASSERT_EQUAL(0, r.platform.reboots);
    TEST_ASSERT_FALSE_MESSAGE(r.dev.held, "a failed download gives MQTT back");
    TEST_ASSERT_TRUE(has(r.status(), "\"state\":\"failed\""));
    TEST_ASSERT_TRUE(has(r.status(), "\"kind\":\"failed\""));
}
void test_the_real_library_refuses_when_the_output_comes_on_after_the_request() {
    Rig r; r.boot();
    r.svc->check();
    TEST_ASSERT_TRUE(r.svc->update("0.9.0").ok);
    r.dev.out = true;
    r.run(500);
    TEST_ASSERT_FALSE(r.writer.begun);
    TEST_ASSERT_TRUE_MESSAGE(r.dev.out, "an update never switches a running output off by itself");
    TEST_ASSERT_EQUAL(0, r.dev.count("output_off"));
    TEST_ASSERT_FALSE(r.dev.held);
    TEST_ASSERT_TRUE(has(r.status(), "\"kind\":\"refused\""));
    TEST_ASSERT_TRUE(has(r.status(), "\"reason\":\"device_refused\""));
}
void test_a_job_or_a_lease_also_stops_the_real_library() {
    for (int which = 0; which < 2; which++) {
        Rig r; r.boot();
        r.svc->check();
        TEST_ASSERT_TRUE(r.svc->update("0.9.0").ok);
        (which ? r.dev.lease : r.dev.job) = true;
        r.run(500);
        TEST_ASSERT_FALSE(r.writer.begun);
        TEST_ASSERT_TRUE(has(r.status(), "\"reason\":\"device_refused\""));
    }
}
void test_the_update_must_match_the_freshly_verified_version() {
    Rig r; r.boot();
    r.svc->check();
    TEST_ASSERT_TRUE(r.svc->update("0.9.0").ok);
    r.rel.version = "0.9.1"; r.publish();                                   // a newer release appears between request and download
    r.run(500);
    TEST_ASSERT_FALSE(r.writer.begun);
    TEST_ASSERT_TRUE(has(r.status(), "\"reason\":\"version_mismatch\""));
    TEST_ASSERT_FALSE(r.dev.held);
}

// ================================================================ rollback
static void bootPending(Rig& r) {
    r.store.kv["pending"] = "0.9.0|0.4.0";
    r.platform.pending = true;
    r.boot();
}
void test_forced_self_test_failure_rolls_back_through_the_real_library() {
    Rig r(true);
    bootPending(r);
    r.run(500);
    TEST_ASSERT_EQUAL(1, r.platform.markInvalid_);
    TEST_ASSERT_EQUAL(0, r.platform.markValid_);
    TEST_ASSERT_EQUAL_STRING("rolled_back|self_test_failed|0.9.0", r.store.kv["last_result"].c_str());
}
void test_a_self_test_that_never_completes_rolls_back_at_180_seconds() {
    Rig r;
    bootPending(r);
    r.dev.link = false;                                                     // everything else is up
    r.run(179000, 1000);
    TEST_ASSERT_EQUAL_MESSAGE(0, r.platform.markInvalid_, "still waiting at 179 s");
    TEST_ASSERT_TRUE(has(r.status(), "\"self_test_waiting\":\"supply_link\""));
    r.run(3000, 1000);
    TEST_ASSERT_EQUAL(1, r.platform.markInvalid_);
    TEST_ASSERT_EQUAL(0, r.platform.markValid_);
    TEST_ASSERT_EQUAL_STRING("rolled_back|self_test_timeout|0.9.0", r.store.kv["last_result"].c_str());
}
void test_an_image_with_wifi_tunnel_and_link_up_is_confirmed_and_raises_the_floor() {
    Rig r;
    bootPending(r);
    r.run(500);
    TEST_ASSERT_EQUAL(1, r.platform.markValid_);
    TEST_ASSERT_EQUAL_STRING("0.4.0", r.store.kv["floor"].c_str());
    TEST_ASSERT_TRUE(r.store.kv["last_result"].compare(0, 3, "ok|") == 0);
}
// esp-fleet-ota D23 end to end: the version that rolled back is remembered by the REAL library, the next check refuses it as `rejected`,
// ota_update (through PsuOtaApi, what the tools use) says so, and ota_status lists it. A newer release still installs.
void test_a_rolled_back_version_is_remembered_and_refused_on_re_offer() {
    Rig r(true);
    bootPending(r);
    r.run(500);
    TEST_ASSERT_EQUAL(1, r.platform.markInvalid_);
    TEST_ASSERT_EQUAL_STRING("0.9.0", r.store.kv["rejected"].c_str());
    // after the bootloader's rollback: the old image boots again, same store
    Rig again(false);
    again.store = r.store;
    again.boot();
    PsuOtaApi api(*again.svc, [&again]() { return again.lib->status().rejected; });
    OtaCallResult c = api.check();
    TEST_ASSERT_FALSE(c.ok);
    TEST_ASSERT_EQUAL_STRING("rejected", c.code);
    OtaCallResult u = api.update("0.9.0");
    TEST_ASSERT_EQUAL_STRING("rejected", u.code);
    TEST_ASSERT_FALSE(again.writer.begun);
    char b[768];
    TEST_ASSERT_TRUE(api.statusJson(b, sizeof b) > 0);
    TEST_ASSERT_TRUE_MESSAGE(has(b, ",\"rejected\":[\"0.9.0\"]}"), b);
    // a re-signed manifest of the same version is still refused (the library compares versions, not signatures)
    again.publish();
    TEST_ASSERT_EQUAL_STRING("rejected", api.check().code);
    // a newer release is offered and installs as usual
    again.rel.version = "0.9.1"; again.publish();
    OtaCallResult n = api.check();
    TEST_ASSERT_TRUE_MESSAGE(n.ok, n.code);
    TEST_ASSERT_TRUE(api.update("0.9.1").ok);
    again.run(500);
    TEST_ASSERT_TRUE(again.writer.begun);
}

// fw 0.4.3: `force` goes through PsuOtaApi and the runtime's OtaService into the REAL library's update(version, force). It skips only the
// rejected refusal: the PSU policy still refuses with the output on / a job / a lease, and the library still verifies everything.
void test_force_retries_a_rejected_version_through_the_real_library_and_the_psu_policy_still_applies() {
    Rig r(true);
    bootPending(r);
    r.run(500);
    TEST_ASSERT_EQUAL_STRING("0.9.0", r.store.kv["rejected"].c_str());
    Rig again(false);
    again.store = r.store;
    again.boot();
    PsuOtaApi api(*again.svc, [&again]() { return again.lib->status().rejected; });
    OtaCallResult c = api.check(true);
    TEST_ASSERT_EQUAL_STRING("rejected", c.code);
    TEST_ASSERT_EQUAL_STRING("0.9.0", c.rejected_offer);
    TEST_ASSERT_EQUAL_STRING("rejected", api.update("0.9.0").code);          // default: not forced
    for (int i = 0; i < 3; i++) {
        again.dev.out = i == 0; again.dev.job = i == 1; again.dev.lease = i == 2;
        OtaCallResult u = api.update("0.9.0", true);
        TEST_ASSERT_EQUAL_STRING("device_refused", u.code);
        again.run(500);
        TEST_ASSERT_FALSE(again.writer.begun);
    }
    again.dev.out = again.dev.job = again.dev.lease = false;
    OtaCallResult u = api.update("0.9.0", true);
    TEST_ASSERT_TRUE_MESSAGE(u.ok, u.code);
    TEST_ASSERT_TRUE(u.forced);
    again.run(500);
    TEST_ASSERT_TRUE_MESSAGE(again.writer.begun, "the library downloaded the forced version");
    TEST_ASSERT_EQUAL(1, again.dev.count("output_off"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_the_shipped_config_is_what_the_library_enforces);
    RUN_TEST(test_check_with_the_real_library_closes_mqtt_before_the_first_connection_and_installs_nothing);
    RUN_TEST(test_check_up_to_date_and_downgrade_are_refused_with_the_library_reason);
    RUN_TEST(test_update_downloads_after_output_off_and_mqtt_closed_then_reboots_and_confirms_after_the_self_test);
    RUN_TEST(test_a_failed_download_gives_mqtt_back_and_never_commits);
    RUN_TEST(test_the_real_library_refuses_when_the_output_comes_on_after_the_request);
    RUN_TEST(test_a_job_or_a_lease_also_stops_the_real_library);
    RUN_TEST(test_the_update_must_match_the_freshly_verified_version);
    RUN_TEST(test_forced_self_test_failure_rolls_back_through_the_real_library);
    RUN_TEST(test_a_self_test_that_never_completes_rolls_back_at_180_seconds);
    RUN_TEST(test_an_image_with_wifi_tunnel_and_link_up_is_confirmed_and_raises_the_floor);
    RUN_TEST(test_a_rolled_back_version_is_remembered_and_refused_on_re_offer);
    RUN_TEST(test_force_retries_a_rejected_version_through_the_real_library_and_the_psu_policy_still_applies);
    return UNITY_END();
}
