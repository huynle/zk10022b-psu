// PSU-side glue of the signed pull OTA (esp-fleet-ota): device hooks, the OtaService around the library's state machine, settings,
// the pinned trusted key, and lints of the build files. The REAL library state machine runs in test_ota_integration (env native-ota,
// needs OpenSSL); here the engine is scripted (FakeOtaEngine) so every PSU-side guard can be provoked one at a time.
#include <unity.h>
#include "fw_version.h"
#include <ArduinoJson.h>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include "config.h"
#include "fake_ota.h"
#include "fota_semver.h"
#include "fota_signature.h"
#include "ota_keys.h"
#include "ota_logic.h"
#include "device_config.h"
#include "psu_board.h"
#include "edc/config_registry.h"

void setUp() {}
void tearDown() {}

static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static std::string readFile(const char* path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// ================================================================ fakes
struct FakeDev : IOtaDevice {
    bool out = false, job = false, lease = false, wifi = true, tunnel = true, link = true, offOk = true, held = false;
    std::vector<std::string> log;
    bool outputOn() override { return out; }
    bool jobRunning() override { return job; }
    bool leaseActive() override { return lease; }
    bool outputOffVerified() override { log.push_back("output_off"); out = false; return offOk; }
    void mqttHold(bool h) override { held = h; log.push_back(h ? "mqtt_hold" : "mqtt_release"); }
    bool wifiUp() override { return wifi; }
    bool tunnelUp() override { return tunnel; }
    bool supplyLinkOk() override { return link; }
    int count(const char* s) const { int n = 0; for (auto& l : log) n += l == s; return n; }
};

struct Rig {
    FakeDev dev;
    PsuOtaHooks hooks;
    FakeOtaEngine eng;
    OtaService svc;
    bool heldAtCall = false;
    explicit Rig(bool forceFail = false, const char* channel = "stable")
        : hooks(dev, forceFail), svc(eng, dev, hooks, channel) {
        eng.hooks = &hooks;
        eng.onCall = [this](const char*) { heldAtCall = dev.held; };
        svc.begin(0);
    }
};

// ================================================================ settings helpers
void test_manifest_url_is_built_from_product_chip_channel_on_the_allowed_host() {
    TEST_ASSERT_EQUAL_STRING("https://fw.huynle.com/zk10022b-psu/esp32c3/stable/manifest.json", otaManifestUrl("esp32c3", "stable").c_str());
    TEST_ASSERT_EQUAL_STRING("https://fw.huynle.com/zk10022b-psu/esp32c3/beta/manifest.json", otaManifestUrl("esp32c3", "beta").c_str());
    TEST_ASSERT_EQUAL_STRING("", otaManifestUrl("esp32c3", "nightly").c_str());          // never a URL for an unknown channel
    TEST_ASSERT_EQUAL_STRING("zk10022b-psu", OTA_PRODUCT);
    TEST_ASSERT_EQUAL_STRING("fw.huynle.com", OTA_HOST);
    const char* const* hosts = otaAllowedHosts();
    TEST_ASSERT_EQUAL(1, (int)otaAllowedHostCount());
    TEST_ASSERT_EQUAL_STRING("fw.huynle.com", hosts[0]);
    TEST_ASSERT_TRUE(fota::urlHostAllowed(otaManifestUrl("esp32c3", "stable").c_str(), hosts, otaAllowedHostCount()));
}
void test_make_config_wires_channel_url_hosts_keys_and_the_180s_deadline() {
    char url[128];
    fota::OtaConfig c = otaMakeConfig("esp32c3", "beta", url, sizeof url);
    TEST_ASSERT_EQUAL_STRING("https://fw.huynle.com/zk10022b-psu/esp32c3/beta/manifest.json", c.manifest_url);
    TEST_ASSERT_EQUAL_STRING("beta", c.channel);
    TEST_ASSERT_EQUAL(1, (int)c.allowed_host_count);
    TEST_ASSERT_EQUAL_STRING("fw.huynle.com", c.allowed_hosts[0]);
    TEST_ASSERT_TRUE(c.keys == kOtaKeys);
    TEST_ASSERT_EQUAL((int)kOtaKeyCount, (int)c.key_count);
    TEST_ASSERT_EQUAL(180000, (int)c.self_test_deadline_ms);
    TEST_ASSERT_EQUAL(PSU_OTA_SELFTEST_DEADLINE_S * 1000, (int)c.self_test_deadline_ms);
    TEST_ASSERT_FALSE_MESSAGE(c.auto_check.enabled, "the library's own auto-check also INSTALLS: the PSU scheduler is used instead");
    TEST_ASSERT_TRUE(c.signature_url == nullptr);                     // <manifest_url>.sig
    fota::OtaConfig st = otaMakeConfig("esp32c3", "stable", url, sizeof url);
    TEST_ASSERT_EQUAL_STRING("stable", st.channel);
    TEST_ASSERT_EQUAL_STRING("https://fw.huynle.com/zk10022b-psu/esp32c3/stable/manifest.json", st.manifest_url);
    // an unknown channel or a too small buffer falls back to a config that can never check (no URL), never to another channel
    fota::OtaConfig bad = otaMakeConfig("esp32c3", "nightly", url, sizeof url);
    TEST_ASSERT_EQUAL_STRING("", bad.manifest_url);
    char tiny[10];
    TEST_ASSERT_EQUAL_STRING("", otaMakeConfig("esp32c3", "stable", tiny, sizeof tiny).manifest_url);
}

// ================================================================ canUpdateNow
void test_can_update_when_idle_even_if_the_supply_link_is_down() {
    FakeDev d; PsuOtaHooks h(d, false);
    char why[64] = "x";
    d.link = false;
    TEST_ASSERT_TRUE(h.canUpdateNow(why, sizeof why));
}
void test_can_update_refuses_output_on_with_a_reason_code() {
    FakeDev d; PsuOtaHooks h(d, false);
    char why[64] = "";
    d.out = true;
    TEST_ASSERT_FALSE(h.canUpdateNow(why, sizeof why));
    TEST_ASSERT_EQUAL_STRING("output_on", why);
}
void test_can_update_refuses_a_running_job() {
    FakeDev d; PsuOtaHooks h(d, false);
    char why[64] = "";
    d.job = true;
    TEST_ASSERT_FALSE(h.canUpdateNow(why, sizeof why));
    TEST_ASSERT_EQUAL_STRING("job_running", why);
}
void test_can_update_refuses_an_active_lease_even_with_output_off() {
    FakeDev d; PsuOtaHooks h(d, false);
    char why[64] = "";
    d.lease = true;
    TEST_ASSERT_FALSE(h.canUpdateNow(why, sizeof why));
    TEST_ASSERT_EQUAL_STRING("lease_active", why);
}
void test_can_update_reports_the_first_reason_and_survives_a_tiny_buffer() {
    FakeDev d; PsuOtaHooks h(d, false);
    d.out = d.job = d.lease = true;
    char why[64];
    h.canUpdateNow(why, sizeof why);
    TEST_ASSERT_EQUAL_STRING("output_on", why);
    char tiny[4];
    TEST_ASSERT_FALSE(h.canUpdateNow(tiny, sizeof tiny));
    TEST_ASSERT_EQUAL(3, (int)strlen(tiny));
    TEST_ASSERT_FALSE(h.canUpdateNow(nullptr, 0));
}

// ================================================================ onBeforeUpdate / selfTest
void test_before_update_switches_the_output_off_then_closes_mqtt() {
    FakeDev d; PsuOtaHooks h(d, false);
    d.out = true;
    h.onBeforeUpdate();
    TEST_ASSERT_FALSE(d.out);
    TEST_ASSERT_TRUE(d.held);
    TEST_ASSERT_EQUAL(2, (int)d.log.size());
    TEST_ASSERT_EQUAL_STRING("output_off", d.log[0].c_str());           // OFF first, then free the heap
    TEST_ASSERT_EQUAL_STRING("mqtt_hold", d.log[1].c_str());
}
void test_before_update_still_closes_mqtt_when_the_off_cannot_be_confirmed() {
    FakeDev d; PsuOtaHooks h(d, false);
    d.offOk = false;
    h.onBeforeUpdate();
    TEST_ASSERT_TRUE(d.held);
    TEST_ASSERT_FALSE(h.lastOffConfirmed());                             // visible to ota_status
}
void test_self_test_needs_wifi_tunnel_and_supply_link() {
    FakeDev d; PsuOtaHooks h(d, false);
    TEST_ASSERT_TRUE(h.selfTest() == fota::SelfTest::pass);
    TEST_ASSERT_EQUAL_STRING("", h.selfTestWaitingFor());
    d.wifi = false;
    TEST_ASSERT_TRUE(h.selfTest() == fota::SelfTest::pending);
    TEST_ASSERT_EQUAL_STRING("wifi", h.selfTestWaitingFor());
    d.wifi = true; d.tunnel = false;
    TEST_ASSERT_TRUE_MESSAGE(h.selfTest() == fota::SelfTest::pending, "an image that cannot reach the gateway must not be confirmed");
    TEST_ASSERT_EQUAL_STRING("tunnel", h.selfTestWaitingFor());
    d.tunnel = true; d.link = false;
    TEST_ASSERT_TRUE_MESSAGE(h.selfTest() == fota::SelfTest::pending, "an image that cannot talk to the supply must not be confirmed");
    TEST_ASSERT_EQUAL_STRING("supply_link", h.selfTestWaitingFor());
    d.wifi = d.tunnel = d.link = false;
    TEST_ASSERT_TRUE(h.selfTest() == fota::SelfTest::pending);
    d.wifi = d.tunnel = d.link = true;
    TEST_ASSERT_TRUE(h.selfTest() == fota::SelfTest::pass);
}
void test_force_fail_always_fails_even_when_everything_is_up() {
    FakeDev d; PsuOtaHooks h(d, true);
    TEST_ASSERT_TRUE(h.forceFail());
    TEST_ASSERT_TRUE(h.selfTest() == fota::SelfTest::fail);
    TEST_ASSERT_EQUAL_STRING("forced_fail", h.selfTestWaitingFor());
    d.wifi = d.tunnel = d.link = false;
    TEST_ASSERT_TRUE(h.selfTest() == fota::SelfTest::fail);
    PsuOtaHooks normal(d, false);
    TEST_ASSERT_FALSE(normal.forceFail());
}

// ================================================================ OtaService: status
static JsonObject parse(JsonDocument& d, const std::string& s) {
    TEST_ASSERT_FALSE_MESSAGE(deserializeJson(d, s), s.c_str());
    return d.as<JsonObject>();
}
static std::string statusOf(Rig& r) {
    char b[768];
    size_t n = r.svc.statusJson(b, sizeof b);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL((int)strlen(b), (int)n);
    return std::string(b, n);
}
// ================================================================ OtaService: check
// ================================================================ OtaService: update (exact version, asynchronous)
void test_update_refused_up_front_while_the_output_is_on_a_job_runs_or_a_lease_is_active() {
    struct { const char* name; bool FakeDev::* flag; const char* why; } cases[] = {
        {"output", &FakeDev::out, "output_on"}, {"job", &FakeDev::job, "job_running"}, {"lease", &FakeDev::lease, "lease_active"}};
    for (auto& c : cases) {
        Rig r;
        r.svc.check();
        r.dev.*c.flag = true;
        r.dev.log.clear();
        OtaCallResult u = r.svc.update("0.4.1");
        TEST_ASSERT_FALSE_MESSAGE(u.ok, c.name);
        TEST_ASSERT_EQUAL_STRING_MESSAGE("device_refused", u.code, c.name);
        TEST_ASSERT_TRUE_MESSAGE(has(u.detail, c.why), u.detail);
        r.svc.tick(100);
        TEST_ASSERT_EQUAL_MESSAGE(0, r.eng.count("update"), c.name);
        TEST_ASSERT_EQUAL_MESSAGE(0, r.dev.count("mqtt_hold"), c.name);
    }
}
void test_output_switched_on_between_the_request_and_the_loop_is_still_refused() {
    Rig r;
    r.svc.check();
    TEST_ASSERT_TRUE(r.svc.update("0.4.1").ok);
    r.dev.out = true;                                                    // someone starts the supply before the loop runs the update
    r.svc.tick(100);                                                     // the engine asks canUpdateNow again (as the real library does)
    TEST_ASSERT_TRUE(r.eng.state != fota::State::downloading);
    TEST_ASSERT_TRUE(r.dev.out);                                         // and nothing switched it off
    TEST_ASSERT_EQUAL(0, r.dev.count("output_off"));
    TEST_ASSERT_FALSE_MESSAGE(r.dev.held, "a refused update gives MQTT back");
    TEST_ASSERT_EQUAL_STRING("refused", fota::resultKindName(r.eng.last.kind));
}
// ================================================================ OtaService: self-test through the loop
void test_after_an_update_reboot_the_image_is_confirmed_only_with_everything_up() {
    Rig r;
    r.eng.state = fota::State::pending_verify;
    r.dev.tunnel = false;
    for (int i = 0; i < 10; i++) r.svc.tick(1000 + i * 1000);
    TEST_ASSERT_TRUE(r.eng.state == fota::State::pending_verify);
    TEST_ASSERT_FALSE(r.eng.rolledBack);
    r.dev.tunnel = true;
    r.svc.tick(20000);
    TEST_ASSERT_TRUE(r.eng.state == fota::State::ok);
    TEST_ASSERT_EQUAL_STRING("ok", fota::resultKindName(r.eng.last.kind));
}
void test_forced_failure_rolls_back_through_the_service() {
    Rig r(true);
    r.eng.state = fota::State::pending_verify;
    r.svc.tick(1000);
    TEST_ASSERT_TRUE(r.eng.rolledBack);
    TEST_ASSERT_EQUAL_STRING("rolled_back", fota::resultKindName(r.eng.last.kind));
    TEST_ASSERT_EQUAL_STRING("self_test_failed", fota::reasonName(r.eng.last.reason));
}

// ================================================================ auto check / install
static const uint64_t H = 3600000ULL;
// ================================================================ console + status line helpers
// ================================================================ the pinned trusted key
// Independent SHA-256 (FIPS 180-4), verified against the "abc" vector below, so the fingerprint test needs no crypto library.
static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static std::string sha256hex(const uint8_t* d, size_t len) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
        0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
        0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
        0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::vector<uint8_t> m(d, d + len);
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 7; i >= 0; i--) m.push_back((uint8_t)(((uint64_t)len * 8) >> (i * 8)));
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)m[off + i * 4] << 24 | (uint32_t)m[off + i * 4 + 1] << 16 | (uint32_t)m[off + i * 4 + 2] << 8 | m[off + i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], dd = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25), ch = (e & f) ^ (~e & g), t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22), mj = (a & b) ^ (a & c) ^ (b & c), t2 = S0 + mj;
            hh = g; g = f; f = e; e = dd + t1; dd = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += dd; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    char hex[65];
    for (int i = 0; i < 8; i++) snprintf(hex + i * 8, 9, "%08x", h[i]);
    return hex;
}
static std::string pemFingerprint(const char* pem) {
    std::string b64;
    std::istringstream in(pem);
    std::string line;
    while (std::getline(in, line)) if (line.rfind("-----", 0) != 0) b64 += line;
    uint8_t der[256];
    size_t n = 0;
    TEST_ASSERT_TRUE(fota::base64Decode(b64.data(), b64.size(), der, sizeof der, n));
    return sha256hex(der, n);
}

void test_test_sha256_matches_the_fips_vector() {
    TEST_ASSERT_EQUAL_STRING("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", sha256hex((const uint8_t*)"abc", 3).c_str());
}
void test_trusted_key_fingerprint_is_pinned() {
    TEST_ASSERT_EQUAL_STRING("c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e", pemFingerprint(kOtaKeyEspFleetOtaV1Pem).c_str());
    TEST_ASSERT_EQUAL_STRING(kOtaKeyEspFleetOtaV1Fingerprint, pemFingerprint(kOtaKeyEspFleetOtaV1Pem).c_str());
}
void test_key_table_has_exactly_the_one_vault_key() {
    TEST_ASSERT_EQUAL(1, (int)kOtaKeyCount);
    TEST_ASSERT_EQUAL_STRING("esp-fleet-ota", kOtaKeys[0].key_id);
    TEST_ASSERT_EQUAL(1, (int)kOtaKeys[0].key_version);
    TEST_ASSERT_TRUE(kOtaKeys[0].public_key == (const uint8_t*)kOtaKeyEspFleetOtaV1Pem);
    TEST_ASSERT_EQUAL((int)strlen(kOtaKeyEspFleetOtaV1Pem), (int)kOtaKeys[0].public_key_len);
    TEST_ASSERT_TRUE(fota::findTrustedKey("esp-fleet-ota", 1, kOtaKeys, kOtaKeyCount) != nullptr);
    TEST_ASSERT_TRUE_MESSAGE(fota::findTrustedKey("esp-fleet-ota", 0, kOtaKeys, kOtaKeyCount) == nullptr, "no bare (break-glass style) signatures yet");
    TEST_ASSERT_TRUE(fota::findTrustedKey("esp-fleet-ota-breakglass", 0, kOtaKeys, kOtaKeyCount) == nullptr);
    TEST_ASSERT_TRUE(fota::findTrustedKey("test-only-esp-fleet-ota", 1, kOtaKeys, kOtaKeyCount) == nullptr);
    std::string h = readFile("include/ota_keys.h");
    TEST_ASSERT_TRUE_MESSAGE(has(h, "esp-fleet-ota-breakglass"), "the header must say a break-glass key is planned");
    TEST_ASSERT_TRUE(has(h, "c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e"));
    TEST_ASSERT_FALSE_MESSAGE(has(h, "PRIVATE"), "public keys only");
}

// ================================================================ trusted keys per build flavour
// The dev key (esp-fleet-ota-dev v1, esp-fleet-ota keys/esp-fleet-ota-dev-v1.pem at ecf7793) is trusted ONLY by esp32c3-bench.
static const char kDevKeyFingerprint[] = "d9601240ee1ad5c40bebc0a4487f803360aceb53c2547ba007785c5e94aa392b";
static const char kFotaSrc[] = ".pio/libdeps/native/esp-fleet-ota/src";            // the project's pin (ecf7793)
static const char kFotaDevPem[] = ".pio/libdeps/native/esp-fleet-ota/keys/esp-fleet-ota-dev-v1.pem";
struct Flavour { int bench = -1; std::vector<std::string> keys; std::string devPem, devFp; bool built = false; };
// Builds include/ota_keys.h + config.h into a tiny host program with the given flags and reads back what it trusts: the native tests are
// one flavour (production), so the other one is compiled separately.
static Flavour keyTableOf(const char* flags) {
    char dir[] = "/tmp/psu_keys_XXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(dir));
    const std::string d = dir;
    {
        std::ofstream f(d + "/dump.cpp");
        f << "#include <cstdio>\n#include \"ota_keys.h\"\nint main() {\n"
             "  printf(\"bench %d\\n\", (int)PSU_BENCH_BUILD);\n"
             "  for (size_t i = 0; i < kOtaKeyCount; i++) printf(\"key %s %u %zu %d\\n\", kOtaKeys[i].key_id, (unsigned)kOtaKeys[i].key_version,"
             " kOtaKeys[i].public_key_len, (int)(kOtaKeys[i].public_key_len == __builtin_strlen((const char*)kOtaKeys[i].public_key)));\n"
             "#if PSU_BENCH_BUILD\n  printf(\"devfp %s\\n\", kOtaKeyEspFleetOtaDevV1Fingerprint);\n  fputs(kOtaKeyEspFleetOtaDevV1Pem, stderr);\n#endif\n"
             "  return 0;\n}\n";
    }
    Flavour fl;
    const std::string cc = "c++ -std=gnu++17 -Wall -Wextra -Werror -I include -I " + std::string(kFotaSrc) + " " + flags + " " + d + "/dump.cpp -o " + d + "/dump";
    fl.built = std::system((cc + " > /dev/null 2>&1").c_str()) == 0;
    if (fl.built && std::system((d + "/dump > " + d + "/out 2> " + d + "/pem").c_str()) == 0) {
        std::istringstream out(readFile((d + "/out").c_str()));
        std::string w;
        while (out >> w) {
            if (w == "bench") out >> fl.bench;
            else if (w == "key") { std::string id, ver, len, ok; out >> id >> ver >> len >> ok; fl.keys.push_back(id + " v" + ver + (ok == "1" ? "" : " BADLEN")); }
            else if (w == "devfp") out >> fl.devFp;
        }
        fl.devPem = readFile((d + "/pem").c_str());
    }
    std::system(("rm -rf " + d).c_str());
    return fl;
}
void test_production_flavour_trusts_only_the_release_key() {
    TEST_ASSERT_EQUAL(0, PSU_BENCH_BUILD);                                        // the native tests ARE the production flavour
    TEST_ASSERT_EQUAL(1, (int)kOtaKeyCount);
    TEST_ASSERT_TRUE(fota::findTrustedKey("esp-fleet-ota-dev", 1, kOtaKeys, kOtaKeyCount) == nullptr);
    Flavour p = keyTableOf("");
    TEST_ASSERT_TRUE_MESSAGE(p.built, "ota_keys.h compiles on its own");
    TEST_ASSERT_EQUAL(0, p.bench);
    TEST_ASSERT_EQUAL(1, (int)p.keys.size());
    TEST_ASSERT_EQUAL_STRING("esp-fleet-ota v1", p.keys[0].c_str());
    TEST_ASSERT_EQUAL_STRING("", p.devPem.c_str());
}
void test_bench_flavour_also_trusts_the_dev_key_copied_verbatim_with_its_pinned_fingerprint() {
    Flavour b = keyTableOf("-DPSU_BENCH_ENV=1");
    TEST_ASSERT_TRUE(b.built);
    TEST_ASSERT_EQUAL(1, b.bench);
    TEST_ASSERT_EQUAL(2, (int)b.keys.size());
    TEST_ASSERT_EQUAL_STRING("esp-fleet-ota v1", b.keys[0].c_str());              // the release key stays first and unchanged
    TEST_ASSERT_EQUAL_STRING("esp-fleet-ota-dev v1", b.keys[1].c_str());          // vault version 1: signatures "vault:v1:..."
    TEST_ASSERT_EQUAL_STRING_MESSAGE(kDevKeyFingerprint, pemFingerprint(b.devPem.c_str()).c_str(), "SHA-256 of the DER computed from the embedded PEM");
    TEST_ASSERT_EQUAL_STRING(kDevKeyFingerprint, b.devFp.c_str());
    const std::string lib = readFile(kFotaDevPem);
    TEST_ASSERT_TRUE_MESSAGE(!lib.empty(), kFotaDevPem);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(lib.c_str(), b.devPem.c_str(), "byte for byte the PEM esp-fleet-ota publishes");
    std::string h = readFile("include/ota_keys.h");
    TEST_ASSERT_TRUE_MESSAGE(has(h, kDevKeyFingerprint), "the fingerprint is written next to the key");
}
void test_the_dev_channel_and_the_dev_key_hang_on_the_same_bench_marker() {
    std::string c = readFile("lib/psu_core/device_config.cpp");
    TEST_ASSERT_TRUE(has(c, "p.allow_dev_channel = PSU_BENCH_BUILD != 0;"));
    std::string h = readFile("include/ota_keys.h");
    TEST_ASSERT_TRUE(has(h, "#if PSU_BENCH_BUILD"));
    TEST_ASSERT_FALSE_MESSAGE(has(h, "PSU_BENCH_ENV"), "only config.h reads the env marker");
    std::string k = readFile("include/config.h");
    TEST_ASSERT_TRUE(has(k, "#ifdef PSU_BENCH_ENV\n#define PSU_BENCH_BUILD 1"));
    int direct = std::system("c++ -std=gnu++17 -fsyntax-only -x c++ -I include -DPSU_BENCH_BUILD=1 include/config.h > /dev/null 2>&1");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, direct, "PSU_BENCH_BUILD cannot be set around the env marker");
}
// scripts/check_dev_key.sh: the release-checklist gate on the BUILT images (docs/ota.md). Its needles must be the embedded dev key.
static int checkDevKey(const std::string& mode, const std::string& file) {
    int r = std::system(("sh ../scripts/check_dev_key.sh " + mode + " '" + file + "' > /dev/null 2>&1").c_str());
    return WIFEXITED(r) ? WEXITSTATUS(r) : -1;
}
void test_dev_key_image_check_finds_the_key_in_a_binary_and_its_absence() {
    Flavour b = keyTableOf("-DPSU_BENCH_ENV=1");
    char tmpl[] = "/tmp/psu_devkey_XXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(tmpl));
    const std::string d = tmpl;
    { std::ofstream f(d + "/with.bin", std::ios::binary); f << std::string("\x00\x01\xe9junk", 7) << b.devPem << std::string("\x00\xff", 2); }
    { std::ofstream f(d + "/without.bin", std::ios::binary); f << std::string("\x00\x01\xe9junk", 7) << kOtaKeyEspFleetOtaV1Pem << std::string("\x00\xff", 2); }
    TEST_ASSERT_EQUAL(0, checkDevKey("--absent", d + "/without.bin"));
    TEST_ASSERT_EQUAL(1, checkDevKey("--absent", d + "/with.bin"));
    TEST_ASSERT_EQUAL(0, checkDevKey("--present", d + "/with.bin"));
    TEST_ASSERT_EQUAL(1, checkDevKey("--present", d + "/without.bin"));
    TEST_ASSERT_EQUAL_MESSAGE(2, checkDevKey("--absent", d + "/missing.bin"), "a missing image is an error, never a pass");
    TEST_ASSERT_EQUAL(2, checkDevKey("--bogus", d + "/with.bin"));
    std::system(("rm -rf " + d).c_str());
}

// ================================================================ the status / identify LED (esp-device-core 0.5.0 DeviceBoard.ledKind)
// The ZK10022B controller board's LED is unknown: no LED by default, so `identify` answers "no LED on this board". A board that has one
// is described with build flags only, e.g. ESP32-C3-DevKitM-1: -DPSU_LED_PIN=8 -DPSU_LED_KIND=LedKind::Ws2812 (docs/ota.md, README).
static int compileBoard(const char* flags, const char* asserts) {
    char tmpl[] = "/tmp/psu_led_XXXXXX";
    TEST_ASSERT_NOT_NULL(mkdtemp(tmpl));
    const std::string d = tmpl;
    { std::ofstream f(d + "/led.cpp"); f << "#include \"psu_board.h\"\n" << asserts << "\n"; }
    int r = std::system(("c++ -std=gnu++17 -fsyntax-only -I include -I lib/psu_core -I .pio/libdeps/native/esp-device-core/src "
                         "-I .pio/libdeps/native/ArduinoJson/src " + std::string(flags) + " " + d + "/led.cpp > /dev/null 2>&1").c_str());
    std::system(("rm -rf " + d).c_str());
    return r;
}
void test_the_led_defaults_to_none_and_is_configurable_by_build_flags() {
    TEST_ASSERT_EQUAL(-1, kPsuLed.pin);
    TEST_ASSERT_TRUE(kPsuLed.kind == LedKind::ActiveHigh);
    TEST_ASSERT_EQUAL(0, compileBoard("", "static_assert(kPsuLed.pin == -1 && kPsuLed.kind == LedKind::ActiveHigh, \"default\");"));
    TEST_ASSERT_EQUAL(0, compileBoard("-DPSU_LED_PIN=8 -DPSU_LED_KIND=LedKind::Ws2812",
                                      "static_assert(kPsuLed.pin == 8 && kPsuLed.kind == LedKind::Ws2812, \"devkitm-1\");"));
    TEST_ASSERT_EQUAL(0, compileBoard("-DPSU_LED_PIN=2 -DPSU_LED_KIND=LedKind::ActiveLow",
                                      "static_assert(kPsuLed.pin == 2 && kPsuLed.kind == LedKind::ActiveLow, \"active low\");"));
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, compileBoard("-DPSU_LED_PIN=8 -DPSU_LED_KIND=7", ""), "the kind is a LedKind, not a number");
    // the runtime gets exactly this, and no env claims an LED the controller board may not have
    TEST_ASSERT_TRUE(has(readFile("src/main.cpp"), "DeviceBoard{PSU_BUTTON_PIN, kPsuLed.pin, 15000, kPsuLed.kind}"));
    TEST_ASSERT_FALSE(has(readFile("platformio.ini"), "-DPSU_LED_PIN"));
    TEST_ASSERT_FALSE(has(readFile("platformio.ini"), "-DPSU_LED_KIND"));
}

// ================================================================ rejected versions (esp-fleet-ota D23) through PsuOtaApi
struct RejRig : Rig {
    fota::RejectedVersions rej;
    PsuOtaApi api{svc, [this]() { return &rej; }};
    RejRig() { eng.rejected = &rej; }                        // the engine (like the library) knows the same list
};
void test_the_loop_task_has_12_kb_of_stack_and_reports_its_headroom() {
    // A forced OTA update runs the manifest check (TLS + Ed25519) synchronously inside the console/MCP call, a few frames deeper
    // than `ota check`: on the default 8 KB loopTask it intermittently hit a stack protection fault (bench, 2026-11-28).
    const std::string m = readFile("src/main.cpp");
    // fw 0.4.4: 16 -> 12 KB. The measured peak is 8196 B (forced update); 16 KB cost the heap that let MQTT be shed and never come back
    // on lab-psu (only ~37 KB free with two TLS sessions). 12 KB keeps ~4 KB headroom, watched via stk= in the status line.
    TEST_ASSERT_TRUE_MESSAGE(has(m, "#define PSU_LOOP_STACK (12 * 1024)"), "12 KB by default");
    TEST_ASSERT_TRUE_MESSAGE(has(m, "SET_LOOP_TASK_STACK_SIZE(PSU_LOOP_STACK);"), "applied to the Arduino loop task");
    TEST_ASSERT_TRUE_MESSAGE(has(m, "uxTaskGetStackHighWaterMark(nullptr)"), "the status line reports the loop stack headroom");
}

void test_provisioning_is_refused_like_an_update_while_the_output_is_on_a_job_runs_or_a_lease_is_active() {
    // esp-device-core 0.6.0 `provision {json}` (USB setup from a flash page) asks DeviceHooks::provisionRefusal first. The PSU uses the
    // same rule as an OTA update (output on, job, lease -> refused with that reason): one place decides, host-tested in canUpdateNow.
    const std::string m = readFile("src/main.cpp");
    TEST_ASSERT_TRUE_MESSAGE(has(m, "h.provisionRefusal = []() {"), "the hook is set");
    TEST_ASSERT_TRUE_MESSAGE(has(m, "gOtaHooks.canUpdateNow(why, sizeof why)"), "through the OTA refusal rule");
}

void test_ota_status_lists_the_rejected_versions_only_when_there_are_some() {
    RejRig r;
    char a[768], b[768];
    size_t n = r.api.statusJson(a, sizeof a);
    size_t m = r.svc.statusJson(b, sizeof b);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(b, a, "empty list: ota_status is byte-identical to the service's");
    TEST_ASSERT_EQUAL(m, n);
    r.rej.add("0.4.3-rollbacktest"); r.rej.add("0.5.0");
    n = r.api.statusJson(a, sizeof a);
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, std::string(a, n)));
    TEST_ASSERT_EQUAL(2, d["rejected"].size());
    TEST_ASSERT_EQUAL_STRING("0.4.3-rollbacktest", d["rejected"][0].as<const char*>());   // oldest first
    TEST_ASSERT_EQUAL_STRING("0.5.0", d["rejected"][1].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("idle", d["state"].as<const char*>());                     // the service's keys are all still there
    TEST_ASSERT_EQUAL(n, strlen(a));
}
void test_ota_status_with_the_longest_rejected_list_fits_the_768_byte_tool_buffer() {
    RejRig r;
    r.eng.state = fota::State::pending_verify;
    r.eng.shown = "10.20.30-rollbacktest.1234567890";
    snprintf(r.eng.last.version, sizeof r.eng.last.version, "%s", "10.20.30-rollbacktest.1234567890");
    r.eng.last.kind = fota::ResultKind::rolled_back; r.eng.last.reason = fota::Reason::crypto_self_check_failed;
    r.eng.lastCheck = fota::Reason::crypto_self_check_failed;
    r.eng.progress = 1966080; r.eng.total = 1966080;
    r.dev.link = false;                                       // self_test_waiting = "supply_link"
    for (int i = 0; i < 8; i++) { char v[40]; snprintf(v, sizeof v, "10.20.%d-rollbacktest.123456789%d", 30 + i, i); r.rej.add(v); }
    TEST_ASSERT_EQUAL(8, r.rej.count);
    char a[768];
    size_t n = r.api.statusJson(a, sizeof a);
    char msg[80]; snprintf(msg, sizeof msg, "worst-case ota_status %zu B", n); TEST_MESSAGE(msg);
    TEST_ASSERT_TRUE_MESSAGE(n > 0 && n < sizeof a, msg);
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, std::string(a, n)));
    TEST_ASSERT_EQUAL(8, d["rejected"].size());
}
void test_ota_status_too_small_buffer_is_zero_never_truncated_json() {
    RejRig r;
    r.rej.add("0.5.0");
    char full[768];
    size_t n = r.api.statusJson(full, sizeof full);
    char small[768];
    TEST_ASSERT_EQUAL(0, r.api.statusJson(small, n));        // one byte short (no room for the NUL)
    TEST_ASSERT_EQUAL(0, (int)small[0]);
    TEST_ASSERT_EQUAL(n, r.api.statusJson(small, n + 1));
    TEST_ASSERT_EQUAL(0, r.api.statusJson(small, 40));       // the service's own part does not fit
}
void test_without_a_rejected_source_ota_status_is_the_services() {
    Rig r;
    PsuOtaApi api(r.svc, nullptr);
    char a[768], b[768];
    TEST_ASSERT_EQUAL(r.svc.statusJson(b, sizeof b), api.statusJson(a, sizeof a));
    TEST_ASSERT_EQUAL_STRING(b, a);
}
void test_ota_update_of_a_version_that_failed_here_is_refused_as_rejected() {
    RejRig r;
    r.rej.add("0.4.3");
    r.eng.checkResult = fota::Reason::rejected;              // the library refuses the offer of a remembered version
    OtaCallResult c = r.api.check();
    TEST_ASSERT_FALSE(c.ok);
    TEST_ASSERT_EQUAL_STRING("rejected", c.code);
    TEST_ASSERT_TRUE(strstr(c.detail, "before") != nullptr);
    OtaCallResult u = r.api.update("0.4.3");
    TEST_ASSERT_FALSE(u.ok);
    TEST_ASSERT_EQUAL_STRING("rejected", u.code);
    TEST_ASSERT_TRUE_MESSAGE(strstr(u.detail, "0.4.3") != nullptr, u.detail);
    TEST_ASSERT_EQUAL_MESSAGE(0, r.eng.count("update"), "nothing reached the library");
    OtaCallResult other = r.api.update("0.4.4");              // not remembered: the service's own answer (esp-device-core 0.5.0: the last
    TEST_ASSERT_EQUAL_STRING("rejected", other.code);         // check was refused as rejected, retry only with force)
    TEST_ASSERT_TRUE_MESSAGE(strstr(other.detail, "force") != nullptr, other.detail);
    TEST_ASSERT_EQUAL(0, r.eng.count("update"));
}
void test_ota_update_passes_everything_else_through_unchanged() {
    RejRig r;
    r.rej.add("0.4.3");
    r.eng.availableVersion = "0.4.1";
    TEST_ASSERT_TRUE(r.api.check().ok);
    r.dev.out = true;                                        // the PSU policy still refuses with the output on
    OtaCallResult u = r.api.update("0.4.1");
    TEST_ASSERT_EQUAL_STRING("device_refused", u.code);
    TEST_ASSERT_EQUAL_STRING("output_on", u.detail);
    r.dev.out = false;
    u = r.api.update("0.4.1");
    TEST_ASSERT_TRUE(u.ok);
    TEST_ASSERT_EQUAL_STRING("started", u.code);
    TEST_ASSERT_EQUAL_STRING("version_required", r.api.update("").code);
}

// ================================================================ force (esp-device-core 0.5.0 D18): PsuOtaApi passes it through
// A version newer than the running one, remembered as rolled back here, offered again by the server.
static void offerRejected(RejRig& r, const char* v) { r.eng.availableVersion = v; r.rej.add(v); }
void test_ota_check_with_force_names_the_rejected_offer_and_never_makes_it_available() {
    RejRig r;
    offerRejected(r, "9.9.9");
    OtaCallResult plain = r.api.check();
    TEST_ASSERT_FALSE(plain.ok);
    TEST_ASSERT_EQUAL_STRING("rejected", plain.code);
    TEST_ASSERT_EQUAL_STRING("", plain.rejected_offer);
    OtaCallResult c = r.api.check(true);
    TEST_ASSERT_FALSE(c.ok);
    TEST_ASSERT_FALSE(c.update_available);
    TEST_ASSERT_EQUAL_STRING("rejected", c.code);
    TEST_ASSERT_EQUAL_STRING("9.9.9", c.rejected_offer);
    TEST_ASSERT_EQUAL(0, r.eng.count("update"));
}
void test_ota_update_with_force_retries_a_rejected_version_and_reaches_the_library_forced() {
    RejRig r;
    offerRejected(r, "9.9.9");
    OtaCallResult plain = r.api.update("9.9.9");             // default: no force, still refused
    TEST_ASSERT_FALSE(plain.ok);
    TEST_ASSERT_EQUAL_STRING("rejected", plain.code);
    OtaCallResult u = r.api.update("9.9.9", true);
    TEST_ASSERT_TRUE_MESSAGE(u.ok, u.code);
    TEST_ASSERT_EQUAL_STRING("started", u.code);
    TEST_ASSERT_TRUE(u.forced);
    r.svc.tick(1);                                           // the download starts from the loop
    TEST_ASSERT_EQUAL(1, r.eng.count("update"));
    TEST_ASSERT_TRUE_MESSAGE(r.eng.lastUpdateForce, "force reached the library's update()");
    TEST_ASSERT_EQUAL_STRING("9.9.9", r.eng.lastUpdateVersion.c_str());
    TEST_ASSERT_TRUE(r.eng.state == fota::State::downloading);
}
void test_ota_update_force_defaults_to_false() {
    RejRig r;
    r.eng.availableVersion = "9.9.8";
    TEST_ASSERT_TRUE(r.api.check().ok);
    OtaCallResult u = r.api.update("9.9.8");
    TEST_ASSERT_TRUE(u.ok);
    TEST_ASSERT_FALSE(u.forced);
    r.svc.tick(1);
    TEST_ASSERT_EQUAL(1, r.eng.count("update"));
    TEST_ASSERT_FALSE(r.eng.lastUpdateForce);
}
void test_forced_update_is_still_refused_while_the_output_is_on_a_job_runs_or_a_lease_is_active() {
    const char* reasons[] = {"output_on", "job_running", "lease_active"};
    for (int i = 0; i < 3; i++) {
        RejRig r;
        offerRejected(r, "9.9.9");
        r.dev.out = i == 0; r.dev.job = i == 1; r.dev.lease = i == 2;
        OtaCallResult u = r.api.update("9.9.9", true);
        TEST_ASSERT_FALSE_MESSAGE(u.ok, reasons[i]);
        TEST_ASSERT_EQUAL_STRING("device_refused", u.code);
        TEST_ASSERT_EQUAL_STRING(reasons[i], u.detail);
        r.svc.tick(1);
        TEST_ASSERT_EQUAL_MESSAGE(0, r.eng.count("update"), reasons[i]);
        TEST_ASSERT_EQUAL_MESSAGE(0, r.dev.count("output_off"), "force never switches a running output off by itself");
    }
}
// Two remembered versions: the service cannot tell which one the server offers (D18), so the library's own forced re-check decides,
// and it refuses anything but the exact manifest version. Nothing is downloaded.
void test_forced_update_of_a_version_the_server_does_not_offer_is_refused() {
    RejRig r;
    offerRejected(r, "9.9.9");
    r.rej.add("9.9.7");                                      // remembered, but not what the server offers now
    OtaCallResult one = r.api.update("1.0.0", true);         // not remembered and not offered: refused by the service itself
    TEST_ASSERT_FALSE(one.ok);
    TEST_ASSERT_EQUAL_STRING("version_mismatch", one.code);
    r.api.update("9.9.7", true);
    r.svc.tick(1);
    TEST_ASSERT_TRUE(r.eng.state != fota::State::downloading);
    TEST_ASSERT_TRUE(r.eng.last.reason == fota::Reason::version_mismatch);
    TEST_ASSERT_EQUAL(0, r.dev.count("output_off"));
}
// esp-device-core 0.5.0 (D17): `dev` is a known channel name, but only a build whose product opts in may SELECT it. The native tests are the
// production flavour (no PSU_BENCH_ENV): dev is refused by the console / validation and a stored dev falls back to stable.
void test_the_production_flavour_cannot_select_the_dev_channel() {
    registerPsuProduct();
    TEST_ASSERT_EQUAL(0, PSU_BENCH_BUILD);
    TEST_ASSERT_FALSE_MESSAGE(deviceRegistry().profile().allow_dev_channel, "only esp32c3-bench opts in");
    TEST_ASSERT_FALSE(otaChannelValid("dev"));
    TEST_ASSERT_FALSE(otaChannelValid("dev", deviceRegistry().profile().allow_dev_channel));
    TEST_ASSERT_EQUAL_STRING("stable", otaEffectiveChannel("dev", deviceRegistry().profile().allow_dev_channel));
    TEST_ASSERT_TRUE(otaChannelValid("beta", false));
    TEST_ASSERT_EQUAL_STRING("https://fw.huynle.com/zk10022b-psu/esp32c3/dev/manifest.json", otaManifestUrl("esp32c3", "dev").c_str());   // a name, not a choice
}

// ================================================================ lints of build files and sources
static std::string iniSection(const std::string& ini, const std::string& name) {
    size_t a = ini.find("[" + name + "]");
    if (a == std::string::npos) return "";
    size_t b = ini.find("\n[", a + 1);
    return ini.substr(a, b == std::string::npos ? std::string::npos : b - a);
}
void test_firmware_version_is_semver_0_4_4() {
    fota::SemVer v;
    TEST_ASSERT_TRUE_MESSAGE(fota::parseSemVer(PSU_FW_VERSION, v), "the library refuses every check with running_version_invalid otherwise");
    TEST_ASSERT_EQUAL_STRING("0.4.4", PSU_FW_VERSION);
}
void test_rollbacktest_version_is_a_newer_prerelease_that_is_never_a_release() {
    std::string ini = readFile("platformio.ini");
    std::string sec = iniSection(ini, "env:esp32c3-rollbacktest");
    TEST_ASSERT_TRUE(!sec.empty());
    size_t a = sec.find("-DPSU_FW_VERSION=\\\"");
    TEST_ASSERT_TRUE(a != std::string::npos);
    a += strlen("-DPSU_FW_VERSION=\\\"");
    std::string ver = sec.substr(a, sec.find('\\', a) - a);
    int cmp = 0;
    TEST_ASSERT_TRUE_MESSAGE(fota::compareVersions(ver.c_str(), PSU_FW_VERSION, cmp), ver.c_str());
    TEST_ASSERT_TRUE_MESSAGE(cmp > 0, "must be newer than the running release so the library accepts it");
    TEST_ASSERT_TRUE(has(ver, "rollbacktest"));
    TEST_ASSERT_EQUAL_STRING("0.4.5-rollbacktest", ver.c_str());
    fota::SemVer sv; fota::parseSemVer(ver.c_str(), sv);
    TEST_ASSERT_TRUE_MESSAGE(sv.pre[0] != 0, "a prerelease, so it can never be mistaken for a real release");
}
void test_library_is_pinned_to_the_exact_commit() {
    std::string env = iniSection(readFile("platformio.ini"), "env");
    TEST_ASSERT_TRUE(has(env, "https://github.com/huynle/esp-fleet-ota.git#ecf779377e5a232b3ecf6b68fea16140a3db7100"));
    TEST_ASSERT_TRUE(has(readFile("platformio.ini"), "\n[device_core]\nlib = https://github.com/huynle/esp-device-core.git#794b5e36340235efcf3c544a07328f5e9fc22917\n"));
}
// The pioarduino `stable` URL moves (61.04.00 lacks mbedtls/sha256.h): every ESP env builds with the exact 55.03.312 release (esp-device-core D19).
void test_every_esp32_env_pins_the_platform_release() {
    std::string ini = readFile("platformio.ini");
    TEST_ASSERT_FALSE_MESSAGE(has(ini, "releases/download/stable/"), "a moving platform URL");
    TEST_ASSERT_TRUE(has(iniSection(ini, "env:esp32c3"),
                         "\nplatform = https://github.com/pioarduino/platform-espressif32/releases/download/55.03.312/platform-espressif32.zip\n"));
    for (const char* env : {"env:esp32c3-rollbacktest", "env:esp32c3-bench"}) {
        std::string sec = iniSection(ini, env);
        TEST_ASSERT_TRUE_MESSAGE(has(sec, "extends = env:esp32c3"), env);       // inherits the pinned platform
        TEST_ASSERT_FALSE_MESSAGE(has(sec, "platform"), env);                   // and does not override it
    }
    for (const char* env : {"env:native", "env:native-ota", "env:sim"}) TEST_ASSERT_TRUE_MESSAGE(has(iniSection(ini, env), "\nplatform = native\n"), env);
    // no other env may appear without a platform decision: every [env:...] is one of the six above
    size_t n = 0;
    for (size_t p = ini.find("\n[env:"); p != std::string::npos; p = ini.find("\n[env:", p + 1)) n++;
    TEST_ASSERT_EQUAL(6, (int)n);
}
// esp-device-core's crash record (last_crash) needs the Arduino core's panic hook, which is only linked with this flag (its D15).
void test_every_esp32_env_links_the_panic_hook() {
    std::string ini = readFile("platformio.ini");
    TEST_ASSERT_TRUE(has(iniSection(ini, "env:esp32c3"), "-Wl,--wrap=esp_panic_handler"));
    for (const char* env : {"env:esp32c3-rollbacktest", "env:esp32c3-bench"}) {
        std::string sec = iniSection(ini, env);
        TEST_ASSERT_TRUE_MESSAGE(!sec.empty(), env);
        TEST_ASSERT_TRUE_MESSAGE(has(sec, "${env:esp32c3.build_flags}"), env);    // inherits the flag
        TEST_ASSERT_FALSE_MESSAGE(has(sec, "build_unflags"), env);              // and cannot drop it
    }
}
// The bench flavour is the production firmware plus PSU_BENCH_ENV, and nothing else may define that marker.
void test_bench_env_is_the_production_firmware_plus_the_bench_marker_only() {
    std::string ini = readFile("platformio.ini");
    std::string b = iniSection(ini, "env:esp32c3-bench");
    TEST_ASSERT_TRUE(!b.empty());
    TEST_ASSERT_TRUE(has(b, "extends = env:esp32c3"));
    TEST_ASSERT_TRUE(has(b, "-DPSU_BENCH_ENV=1"));
    // The bench image's version comes from the build (FW_VERSION=X.Y.Z-dev.N, set by the fleet builder or by hand), never a
    // release version: a bench unit reporting "0.4.3" would refuse every later 0.4.3-dev.N as a downgrade.
    TEST_ASSERT_TRUE_MESSAGE(has(b, "-DPSU_FW_VERSION=\\\"${sysenv.FW_VERSION}\\\""), "bench version from FW_VERSION");
    TEST_ASSERT_FALSE(has(b, "FORCE_FAIL"));
    TEST_ASSERT_FALSE(has(b, "ROLLBACKTEST"));
    TEST_ASSERT_FALSE_MESSAGE(has(b, "BEGIN PUBLIC KEY"), "the dev key lives in include/ota_keys.h, behind PSU_BENCH_BUILD");
    for (const char* env : {"env", "env:native", "env:native-ota", "env:sim", "env:esp32c3", "env:esp32c3-rollbacktest"})
        TEST_ASSERT_FALSE_MESSAGE(has(iniSection(ini, env), "PSU_BENCH_ENV"), env);
}
void test_dev_version_shape_is_checked_at_compile_time() {
    TEST_ASSERT_TRUE(psuIsDevVersion("0.4.3-dev.1"));
    TEST_ASSERT_TRUE(psuIsDevVersion("10.20.30-dev.123"));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3"));
    TEST_ASSERT_FALSE(psuIsDevVersion(""));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3-dev"));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3-dev."));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3-dev.01"));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3-beta.1"));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3-dev.1.2"));
    TEST_ASSERT_FALSE(psuIsDevVersion("00.4.3-dev.1"));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4-dev.1"));
    TEST_ASSERT_FALSE(psuIsDevVersion("0.4.3-dev.1 "));
    static_assert(psuIsDevVersion("1.2.3-dev.4"), "usable in constant expressions");
}
void test_a_bench_build_without_a_dev_version_does_not_compile() {
    const char* base = "c++ -std=gnu++17 -fsyntax-only -x c++ -I include -I lib/psu_core -DPSU_BENCH_ENV=1 ";
    std::string probe = "#include \"config.h\"\n#include \"fw_version.h\"\nint main(){return 0;}\n";
    std::ofstream("/tmp/psu_bench_probe.cpp") << probe;
    auto build = [&](const std::string& def) {
        return std::system((std::string(base) + def + " /tmp/psu_bench_probe.cpp > /dev/null 2>&1").c_str());
    };
    TEST_ASSERT_EQUAL_MESSAGE(0, build("-DPSU_FW_VERSION=\\\"0.4.3-dev.1\\\""), "a -dev.N version builds");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, build("-DPSU_FW_VERSION=\\\"\\\""), "FW_VERSION unset (empty) must not build");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, build("-DPSU_FW_VERSION=\\\"0.4.3\\\""), "a release version must not build as bench");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, build(""), "the bench build has no default version");
    // the production flavour keeps its reviewed default and any release version
    std::string prod = "c++ -std=gnu++17 -fsyntax-only -x c++ -I include -I lib/psu_core /tmp/psu_bench_probe.cpp > /dev/null 2>&1";
    TEST_ASSERT_EQUAL(0, std::system(prod.c_str()));
}
void test_force_fail_is_reachable_only_from_the_rollbacktest_env() {
    std::string ini = readFile("platformio.ini");
    std::string all = ini;
    for (const char* env : {"env", "env:native", "env:native-ota", "env:sim", "env:esp32c3", "env:esp32c3-bench"}) {
        std::string sec = iniSection(ini, env);
        TEST_ASSERT_TRUE_MESSAGE(!sec.empty(), env);
        TEST_ASSERT_FALSE_MESSAGE(has(sec, "FORCE_FAIL"), env);
        TEST_ASSERT_FALSE_MESSAGE(has(sec, "ROLLBACKTEST"), env);
    }
    std::string rb = iniSection(ini, "env:esp32c3-rollbacktest");
    TEST_ASSERT_TRUE(has(rb, "-DPSU_OTA_SELFTEST_FORCE_FAIL=1"));
    TEST_ASSERT_TRUE(has(rb, "-DPSU_ROLLBACKTEST_ENV=1"));
    TEST_ASSERT_TRUE(has(rb, "${env:esp32c3.build_flags}"));
    // exactly one place in the file mentions the flag
    size_t first = ini.find("PSU_OTA_SELFTEST_FORCE_FAIL");
    TEST_ASSERT_TRUE(first != std::string::npos);
    TEST_ASSERT_TRUE(ini.find("PSU_OTA_SELFTEST_FORCE_FAIL", ini.find("[env:esp32c3-rollbacktest]")) == first);
    TEST_ASSERT_TRUE(first > ini.find("[env:esp32c3-rollbacktest]"));
    // no extra scripts / hidden flag sources in the normal envs
    TEST_ASSERT_FALSE(has(iniSection(ini, "env:esp32c3"), "extra_scripts"));
    TEST_ASSERT_FALSE(has(iniSection(ini, "env:esp32c3"), "build_src_flags"));
}
void test_config_h_refuses_force_fail_without_the_rollbacktest_marker_and_defaults_to_off() {
    TEST_ASSERT_EQUAL_MESSAGE(0, PSU_OTA_SELFTEST_FORCE_FAIL, "the default build must have the self-test enabled");
    // compile config.h with the compiler: the flag alone must be a hard error, the flag plus the env marker must pass
    int alone = std::system("c++ -std=gnu++17 -fsyntax-only -x c++ -I include -DPSU_OTA_SELFTEST_FORCE_FAIL=1 include/config.h > /dev/null 2>&1");
    TEST_ASSERT_NOT_EQUAL_MESSAGE(0, alone, "PSU_OTA_SELFTEST_FORCE_FAIL=1 without PSU_ROLLBACKTEST_ENV must not compile");
    int both = std::system("c++ -std=gnu++17 -fsyntax-only -x c++ -I include -DPSU_OTA_SELFTEST_FORCE_FAIL=1 -DPSU_ROLLBACKTEST_ENV=1 include/config.h > /dev/null 2>&1");
    TEST_ASSERT_EQUAL(0, both);
    int normal = std::system("c++ -std=gnu++17 -fsyntax-only -x c++ -I include include/config.h > /dev/null 2>&1");
    TEST_ASSERT_EQUAL(0, normal);
    int zero = std::system("c++ -std=gnu++17 -fsyntax-only -x c++ -I include -DPSU_OTA_SELFTEST_FORCE_FAIL=0 include/config.h > /dev/null 2>&1");
    TEST_ASSERT_EQUAL(0, zero);
}
void test_firmware_boards_and_rollback_override_lints() {
    std::string ini = readFile("platformio.ini");
    TEST_ASSERT_TRUE(has(iniSection(ini, "env:esp32c3"), "-DFOTA_BOARD=\\\"esp32-c3-devkitm-1\\\""));
    TEST_ASSERT_FALSE_MESSAGE(has(ini, "FLEET_OTA_NO_ROLLBACK_OVERRIDE"), "the library's verifyRollbackLater() must stay");
    for (const char* f : {"src/main.cpp", "src/sim_main.cpp", "lib/psu_core/ota_logic.cpp", "lib/psu_core/ota_logic.h", "lib/psu_core/psu_mcp_server.cpp"})
        TEST_ASSERT_FALSE_MESSAGE(has(readFile(f), "verifyRollbackLater"), f);                  // defined by the library; a second definition = duplicate symbol
}
// Console lines of the PSU glue go through edcLog(), so they also reach the log ring (device_logs); only Serial1 (the Modbus UART) is used directly.
void test_glue_prints_only_through_edclog() {
    std::string m = readFile("src/main.cpp");
    for (const char* banned : {"Serial.print", "Serial.write", "Serial.printf", "Serial.println", "ets_printf", "log_i(", "log_e(", "ESP_LOG"})
        TEST_ASSERT_FALSE_MESSAGE(has(m, banned), banned);
    TEST_ASSERT_TRUE(has(m, "edcLog().println(\"[config] first boot: seeded from secrets.h (DEV build)\")"));
}
void test_glue_wires_the_psu_hooks_into_the_runtime_and_never_enables_the_librarys_installing_auto_check() {
    std::string m = readFile("src/main.cpp");
    TEST_ASSERT_TRUE(has(m, "#include \"edc/esp/device_runtime.h\""));
    TEST_ASSERT_TRUE(has(m, "PsuOtaHooks gOtaHooks(gOtaDevice, PSU_OTA_SELFTEST_FORCE_FAIL != 0)"));
    TEST_ASSERT_TRUE(has(m, "init.product = &psuOtaProduct()"));
    TEST_ASSERT_TRUE(has(m, "init.chip = FOTA_CHIP"));
    TEST_ASSERT_TRUE(has(m, "init.board = FOTA_BOARD"));
    TEST_ASSERT_TRUE(has(m, "init.version = PSU_FW_VERSION"));
    TEST_ASSERT_TRUE(has(m, "init.hooks = &gOtaHooks"));
    TEST_ASSERT_TRUE(has(m, "init.policy = &gOtaHooks"));
    TEST_ASSERT_FALSE(has(m, "setAutoCheck(true"));
    TEST_ASSERT_FALSE(has(m, "PSU_OTA_SELFTEST_FORCE_FAIL=1"));
    TEST_ASSERT_TRUE(has(m, "gRt->beginOta(init)"));
    TEST_ASSERT_TRUE(has(m, "gOtaApi.reset(new PsuOtaApi(*svc, []() { return gRt->ota().status().rejected; }))"));
    TEST_ASSERT_TRUE(has(m, "gMcp->setOta(gOtaApi.get())"));
    TEST_ASSERT_FALSE_MESSAGE(has(m, "ota().check("), "check/update only through OtaService (it closes MQTT first and queues the download)");
    TEST_ASSERT_FALSE(has(m, "ota().update("));
    TEST_ASSERT_TRUE_MESSAGE(has(m, "statusPayload(gCtl->status(), out, cap, nullptr, ota ? &ov : nullptr)"), "the retained MQTT status carries the OTA state");
    TEST_ASSERT_TRUE(has(m, "gRt->mqtt().hold(hold)"));
    // the device hooks read the real state: output, job, lease, verified OFF, WiFi, tunnel and the supply link
    TEST_ASSERT_TRUE(has(m, "gCtl->outputOff()"));
    TEST_ASSERT_TRUE(has(m, "gRt->tunnel().isOpen()"));
    TEST_ASSERT_TRUE(has(m, "link_ok"));
    TEST_ASSERT_TRUE(has(m, "lease_remaining_s"));
    // the OTA product identity and the PSU's trusted key still live in the PSU, and the PSU keeps its NVS namespace
    TEST_ASSERT_TRUE(has(m, "PreferencesKv gKv(\"psucfg\")"));
    std::string l = readFile("lib/psu_core/ota_logic.cpp");
    TEST_ASSERT_TRUE(has(l, "kOtaKeys"));
    TEST_ASSERT_TRUE(has(l, "PSU_OTA_SELFTEST_DEADLINE_S"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_manifest_url_is_built_from_product_chip_channel_on_the_allowed_host);
    RUN_TEST(test_make_config_wires_channel_url_hosts_keys_and_the_180s_deadline);
    RUN_TEST(test_can_update_when_idle_even_if_the_supply_link_is_down);
    RUN_TEST(test_can_update_refuses_output_on_with_a_reason_code);
    RUN_TEST(test_can_update_refuses_a_running_job);
    RUN_TEST(test_can_update_refuses_an_active_lease_even_with_output_off);
    RUN_TEST(test_can_update_reports_the_first_reason_and_survives_a_tiny_buffer);
    RUN_TEST(test_before_update_switches_the_output_off_then_closes_mqtt);
    RUN_TEST(test_before_update_still_closes_mqtt_when_the_off_cannot_be_confirmed);
    RUN_TEST(test_self_test_needs_wifi_tunnel_and_supply_link);
    RUN_TEST(test_force_fail_always_fails_even_when_everything_is_up);
    RUN_TEST(test_update_refused_up_front_while_the_output_is_on_a_job_runs_or_a_lease_is_active);
    RUN_TEST(test_output_switched_on_between_the_request_and_the_loop_is_still_refused);
    RUN_TEST(test_after_an_update_reboot_the_image_is_confirmed_only_with_everything_up);
    RUN_TEST(test_forced_failure_rolls_back_through_the_service);
    RUN_TEST(test_the_loop_task_has_12_kb_of_stack_and_reports_its_headroom);
    RUN_TEST(test_provisioning_is_refused_like_an_update_while_the_output_is_on_a_job_runs_or_a_lease_is_active);
    RUN_TEST(test_ota_status_lists_the_rejected_versions_only_when_there_are_some);
    RUN_TEST(test_ota_status_with_the_longest_rejected_list_fits_the_768_byte_tool_buffer);
    RUN_TEST(test_ota_status_too_small_buffer_is_zero_never_truncated_json);
    RUN_TEST(test_without_a_rejected_source_ota_status_is_the_services);
    RUN_TEST(test_ota_update_of_a_version_that_failed_here_is_refused_as_rejected);
    RUN_TEST(test_ota_update_passes_everything_else_through_unchanged);
    RUN_TEST(test_ota_check_with_force_names_the_rejected_offer_and_never_makes_it_available);
    RUN_TEST(test_ota_update_with_force_retries_a_rejected_version_and_reaches_the_library_forced);
    RUN_TEST(test_ota_update_force_defaults_to_false);
    RUN_TEST(test_forced_update_is_still_refused_while_the_output_is_on_a_job_runs_or_a_lease_is_active);
    RUN_TEST(test_forced_update_of_a_version_the_server_does_not_offer_is_refused);
    RUN_TEST(test_the_production_flavour_cannot_select_the_dev_channel);
    RUN_TEST(test_test_sha256_matches_the_fips_vector);
    RUN_TEST(test_trusted_key_fingerprint_is_pinned);
    RUN_TEST(test_key_table_has_exactly_the_one_vault_key);
    RUN_TEST(test_production_flavour_trusts_only_the_release_key);
    RUN_TEST(test_bench_flavour_also_trusts_the_dev_key_copied_verbatim_with_its_pinned_fingerprint);
    RUN_TEST(test_the_dev_channel_and_the_dev_key_hang_on_the_same_bench_marker);
    RUN_TEST(test_dev_key_image_check_finds_the_key_in_a_binary_and_its_absence);
    RUN_TEST(test_the_led_defaults_to_none_and_is_configurable_by_build_flags);
    RUN_TEST(test_firmware_version_is_semver_0_4_4);
    RUN_TEST(test_rollbacktest_version_is_a_newer_prerelease_that_is_never_a_release);
    RUN_TEST(test_library_is_pinned_to_the_exact_commit);
    RUN_TEST(test_every_esp32_env_pins_the_platform_release);
    RUN_TEST(test_every_esp32_env_links_the_panic_hook);
    RUN_TEST(test_bench_env_is_the_production_firmware_plus_the_bench_marker_only);
    RUN_TEST(test_dev_version_shape_is_checked_at_compile_time);
    RUN_TEST(test_a_bench_build_without_a_dev_version_does_not_compile);
    RUN_TEST(test_force_fail_is_reachable_only_from_the_rollbacktest_env);
    RUN_TEST(test_config_h_refuses_force_fail_without_the_rollbacktest_marker_and_defaults_to_off);
    RUN_TEST(test_firmware_boards_and_rollback_override_lints);
    RUN_TEST(test_glue_prints_only_through_edclog);
    RUN_TEST(test_glue_wires_the_psu_hooks_into_the_runtime_and_never_enables_the_librarys_installing_auto_check);
    return UNITY_END();
}
