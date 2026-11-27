#include "device_config.h"
#include <cstdio>
#include <cstdlib>
#include "edc/config_registry.h"
#include "edc/portal.h"

DeviceConfig::DeviceConfig() { registerPsuProduct(); }

bool DeviceConfig::equals(const CoreConfig& o) const {
    const DeviceConfig& d = static_cast<const DeviceConfig&>(o);
    return coreEquals(o) && max_vset_cv == d.max_vset_cv && max_iset_ca == d.max_iset_ca && max_power_w == d.max_power_w &&
           max_lease_s == d.max_lease_s && default_lease_s == d.default_lease_s;
}

DeviceConfig makeDefaultConfig(const std::string& mac4, const std::string& setupPin) {
    DeviceConfig c;
    initCoreDefaults(c, mac4, setupPin);
    return c;
}

PsuLimits limitsFromConfig(const DeviceConfig& c) {
    PsuLimits l;
    l.max_vset_cv = c.max_vset_cv;
    l.max_iset_ca = c.max_iset_ca;
    l.max_power_w = c.max_power_w;
    l.max_lease_s = c.max_lease_s;
    l.default_lease_s = c.default_lease_s;
    l.allow_protection_raise = PSU_ALLOW_PROTECTION_RAISE != 0;   // compile-time only, never from config
    return clampLimits(l);
}

namespace {

const DeviceConfig& D(const CoreConfig& c) { return static_cast<const DeviceConfig&>(c); }
DeviceConfig& D(CoreConfig& c) { return static_cast<DeviceConfig&>(c); }
std::string num(unsigned v) { return std::to_string(v); }
void add(std::vector<std::string>& e, const char* field, const std::string& msg) { e.push_back(std::string(field) + ": " + msg); }   // never includes the value

// ---- the five safety limits: never remote_settable (they are what keeps a remote caller from a lethal output) ----
SettingDef limit(const char* key, const char* nvs, SettingType t, const char* def, const char* hint, uint32_t max) {
    SettingDef d;
    d.key = key; d.nvs_key = nvs; d.type = t; d.def = def; d.hint = hint; d.max = max;
    d.safety = true;
    d.remote_settable = false;
    return d;
}

void registerSettings(ConfigRegistry& r) {
    SettingDef d;
    d = limit("max_vset_cv", "vmax", SettingType::U16, "12500", "a whole number of 0.01 V", 65535);
    d.get = [](const CoreConfig& c) { return num(D(c).max_vset_cv); };
    d.set = [](CoreConfig& c, const std::string& v) { D(c).max_vset_cv = (uint16_t)strtoul(v.c_str(), nullptr, 10); return true; };
    d.validate = [](const CoreConfig& c, std::vector<std::string>& e) {
        if (D(c).max_vset_cv == 0 || D(c).max_vset_cv > PSU_ABS_MAX_VSET_CV) add(e, "max_vset_cv", "must be > 0 and at most the compile-time ceiling of " + num(PSU_ABS_MAX_VSET_CV) + " (0.01 V units)");
    };
    d.show = [](const CoreConfig& c) { char b[40]; snprintf(b, sizeof b, "%u (%.2f V)", (unsigned)D(c).max_vset_cv, D(c).max_vset_cv / 100.0); return std::string(b); };
    d.json = [](const CoreConfig& c, JsonObject o) { o["max_vset_v"] = D(c).max_vset_cv / 100.0; };
    r.add(d);
    d = limit("max_iset_ca", "imax", SettingType::U16, "2200", "a whole number of 0.01 A", 65535);
    d.get = [](const CoreConfig& c) { return num(D(c).max_iset_ca); };
    d.set = [](CoreConfig& c, const std::string& v) { D(c).max_iset_ca = (uint16_t)strtoul(v.c_str(), nullptr, 10); return true; };
    d.validate = [](const CoreConfig& c, std::vector<std::string>& e) {
        if (D(c).max_iset_ca == 0 || D(c).max_iset_ca > PSU_ABS_MAX_ISET_CA) add(e, "max_iset_ca", "must be > 0 and at most the compile-time ceiling of " + num(PSU_ABS_MAX_ISET_CA) + " (0.01 A units)");
    };
    d.show = [](const CoreConfig& c) { char b[40]; snprintf(b, sizeof b, "%u (%.2f A)", (unsigned)D(c).max_iset_ca, D(c).max_iset_ca / 100.0); return std::string(b); };
    d.json = [](const CoreConfig& c, JsonObject o) { o["max_iset_a"] = D(c).max_iset_ca / 100.0; };
    r.add(d);
    d = limit("max_power_w", "pmax", SettingType::U16, "1500", "a whole number of watts", 65535);
    d.get = [](const CoreConfig& c) { return num(D(c).max_power_w); };
    d.set = [](CoreConfig& c, const std::string& v) { D(c).max_power_w = (uint16_t)strtoul(v.c_str(), nullptr, 10); return true; };
    d.validate = [](const CoreConfig& c, std::vector<std::string>& e) {
        if (D(c).max_power_w == 0 || D(c).max_power_w > PSU_ABS_MAX_POWER_W) add(e, "max_power_w", "must be 1.." + num(PSU_ABS_MAX_POWER_W) + " watts");
    };
    d.show = [](const CoreConfig& c) { return num(D(c).max_power_w) + " W"; };
    r.add(d);
    d = limit("max_lease_s", "lmax", SettingType::U32, "3600", "a whole number of seconds", 4000000000u);
    d.get = [](const CoreConfig& c) { return num(D(c).max_lease_s); };
    d.set = [](CoreConfig& c, const std::string& v) { D(c).max_lease_s = (uint32_t)strtoul(v.c_str(), nullptr, 10); return true; };
    d.validate = [](const CoreConfig& c, std::vector<std::string>& e) {
        if (D(c).max_lease_s == 0 || D(c).max_lease_s > PSU_ABS_MAX_LEASE_S) add(e, "max_lease_s", "must be 1.." + num(PSU_ABS_MAX_LEASE_S) + " seconds");
    };
    r.add(d);
    d = limit("default_lease_s", "ldef", SettingType::U32, "60", "a whole number of seconds", 4000000000u);
    d.get = [](const CoreConfig& c) { return num(D(c).default_lease_s); };
    d.set = [](CoreConfig& c, const std::string& v) { D(c).default_lease_s = (uint32_t)strtoul(v.c_str(), nullptr, 10); return true; };
    d.validate = [](const CoreConfig& c, std::vector<std::string>& e) {
        if (D(c).default_lease_s < PSU_MIN_LEASE_S || D(c).default_lease_s > D(c).max_lease_s) add(e, "default_lease_s", "must be between " + num(PSU_MIN_LEASE_S) + " and max_lease_s");
    };
    r.add(d);
}

// ---- console: limits <vmax volts> <imax amps> [pmax watts] ----
bool parseWholeU32(const std::string& s, uint32_t maxV, uint32_t& out) {
    if (s.empty() || s.size() > 10) return false;
    uint64_t v = 0;
    for (char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + (uint64_t)(c - '0'); }
    if (v > maxV) return false;
    out = (uint32_t)v;
    return true;
}
std::string limitsCommand(const ConsoleCommandCtx& ctx) {
    const std::vector<std::string>& t = ctx.words;
    const size_t argc = t.size() - 1;
    if (argc != 2 && argc != 3) return ctx.usage("limits <vmax volts> <imax amps> [pmax watts]");
    uint32_t v = 0, i = 0, pw = 0;
    if (!parseHundredths(t[1], v) || !parseHundredths(t[2], i)) return "error: limits: give plain decimal numbers, e.g. limits 15 3.5";
    if (argc == 3 && (!parseWholeU32(t[3], 65535, pw) || pw == 0 || pw > PSU_ABS_MAX_POWER_W))
        return "error: limits: pmax must be a whole number of watts, 1.." + std::to_string(PSU_ABS_MAX_POWER_W) + " (compile-time ceiling)";
    if (v == 0 || v > PSU_ABS_MAX_VSET_CV)
        return "error: limits: vmax must be > 0 and at most " + std::to_string(PSU_ABS_MAX_VSET_CV / 100) + " V (compile-time ceiling)";
    if (i == 0 || i > PSU_ABS_MAX_ISET_CA)
        return "error: limits: imax must be > 0 and at most " + std::to_string(PSU_ABS_MAX_ISET_CA / 100) + " A (compile-time ceiling)";
    return ctx.change([=](CoreConfig& cc) {
                          DeviceConfig& c = D(cc);
                          c.max_vset_cv = (uint16_t)v; c.max_iset_ca = (uint16_t)i;
                          if (argc == 3) c.max_power_w = (uint16_t)pw;
                      },
                      {"max_vset_cv", "max_iset_ca", "max_power_w"}, "ok: limits updated; unsaved - run 'save'");
}

// ---- setup portal: the "Safety limits" fieldset ----
class PsuPortalFields : public IPortalExtension {
public:
    std::string renderFields(const CoreConfig& cc) const override {
        const DeviceConfig& c = D(cc);
        std::string b = "<fieldset><legend>Safety limits</legend>";
        b += portalTextInput("Max voltage (V, up to " + portalTrimmedNumber(PSU_ABS_MAX_VSET_CV / 100.0) + ")", "max_vset", portalTrimmedNumber(c.max_vset_cv / 100.0), "inputmode=\"decimal\"");
        b += portalTextInput("Max current (A, up to " + portalTrimmedNumber(PSU_ABS_MAX_ISET_CA / 100.0) + ")", "max_iset", portalTrimmedNumber(c.max_iset_ca / 100.0), "inputmode=\"decimal\"");
        b += portalTextInput("Max power (W, up to " + std::to_string(PSU_ABS_MAX_POWER_W) + "; V-SET x I-SET)", "max_power", std::to_string(c.max_power_w), "inputmode=\"numeric\"");
        b += portalTextInput("Max lease (s)", "max_lease_s", std::to_string(c.max_lease_s), "inputmode=\"numeric\"");
        b += portalTextInput("Default lease (s)", "default_lease_s", std::to_string(c.default_lease_s), "inputmode=\"numeric\"");
        return b + "</fieldset>";
    }
    void applyForm(const std::map<std::string, std::string>& f, CoreConfig& cc, std::vector<std::string>& errors) const override {
        DeviceConfig& c = D(cc);
        auto nonEmpty = [&](const char* k) -> const std::string* { auto it = f.find(k); return (it == f.end() || it->second.empty()) ? nullptr : &it->second; };
        auto bad = [&](const char* field, const char* msg) { errors.push_back(std::string(field) + ": " + msg); };
        uint32_t h = 0;
        if (auto v = nonEmpty("max_vset")) { if (parseHundredths(*v, h) && h <= 65535) c.max_vset_cv = (uint16_t)h; else bad("max_vset_cv", "must be a plain decimal number of volts within the ceiling"); }
        if (auto v = nonEmpty("max_iset")) { if (parseHundredths(*v, h) && h <= 65535) c.max_iset_ca = (uint16_t)h; else bad("max_iset_ca", "must be a plain decimal number of amps within the ceiling"); }
        if (auto v = nonEmpty("max_power")) {
            bool ok = v->size() <= 5;
            for (char ch : *v) if (ch < '0' || ch > '9') ok = false;
            if (ok) { unsigned long w = strtoul(v->c_str(), nullptr, 10); if (w <= 65535) c.max_power_w = (uint16_t)w; else ok = false; }
            if (!ok) bad("max_power_w", "must be a whole number of watts within the ceiling");
        }
        auto secs = [&](const char* key, const char* field, uint32_t& dst) {
            if (auto v = nonEmpty(key)) {
                bool ok = v->size() <= 9;
                for (char ch : *v) if (ch < '0' || ch > '9') ok = false;
                if (ok) dst = (uint32_t)strtoul(v->c_str(), nullptr, 10); else bad(field, "must be a whole number of seconds");
            }
        };
        secs("max_lease_s", "max_lease_s", c.max_lease_s);
        secs("default_lease_s", "default_lease_s", c.default_lease_s);
    }
};
const PsuPortalFields kPortalFields;

} // namespace

void registerPsuProduct() {
    static bool done = false;
    if (done) return;
    done = true;
    ConfigRegistry& r = deviceRegistry();
    ProductProfile& p = r.profile();
    p.slug = "psu";
    p.product = PSU_PRODUCT;              // "product" of the retained MQTT status: the OTA product (manifest path segment)
    p.board = PSU_BOARD;                  // "board" of the retained MQTT status: the board id the release manifests name
    p.portal_title = "PSU setup";
    p.nvs_namespace = "psucfg";
    p.ota_update_note = "output must be off";
    p.allow_dev_channel = PSU_BENCH_BUILD != 0;   // channel `dev` only in the bench image (esp32c3-bench); production refuses it everywhere
    // ota_tx_power_dbm stays the library default (11 dBm during the download, docs/ota.md "TX power during the download")
    p.portal = &kPortalFields;
    p.commands.push_back({"limits", "  limits <vmax> <imax>              runtime caps in volts / amps (<= 30 V / 10 A)\n", &limitsCommand});
    registerSettings(r);
}
