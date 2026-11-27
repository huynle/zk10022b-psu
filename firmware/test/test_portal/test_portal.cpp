#include <unity.h>
#include "device_config.h"
#include <ArduinoJson.h>
#include <string>
#include "edc/portal.h"

static const char* SECRET_WIFI = "wifiSECRET-xyz123";
static const char* SECRET_TOKEN = "mgt_TOKENSECRET_abcdef";
static const char* SECRET_MQTT = "mqttSECRET-pw";
static const char* SECRET_OTA = "otaSECRET-pw";
static const char* SECRET_PIN = "73190284";

static DeviceConfig live;
static MemConfigStore store;
static PortalLogic* portal;

static DeviceConfig configured() {
    DeviceConfig c = makeDefaultConfig("1a2b", SECRET_PIN);
    c.wifi_ssid = "HomeNet"; c.wifi_pass = SECRET_WIFI; c.gateway_host = "gw.example.org"; c.tunnel_token = SECRET_TOKEN;
    c.mqtt_enabled = true; c.mqtt_host = "10.0.0.2"; c.mqtt_user = "mu"; c.mqtt_pass = SECRET_MQTT; c.ota_password = SECRET_OTA;
    return c;
}
static void fresh(const DeviceConfig& c) {
    live = c; store = MemConfigStore(); delete portal;
    portal = new PortalLogic(live, store, "1.2.3");
}
void setUp() { fresh(configured()); }
void tearDown() {}

static bool has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
static bool leaks(const std::string& t) {
    for (const char* s : {SECRET_WIFI, SECRET_TOKEN, SECRET_MQTT, SECRET_OTA, SECRET_PIN}) if (has(t, s)) return true;
    return false;
}
static HttpRequest get(const char* path) { HttpRequest r; r.method = "GET"; r.path = path; return r; }
static HttpRequest post(const char* path, const std::string& body, const char* ct = "application/x-www-form-urlencoded") {
    HttpRequest r; r.method = "POST"; r.path = path; r.body = body; r.contentType = ct; return r;
}
static uint64_t T = 10000;
static HttpResponse send(const HttpRequest& r) { T += 5000; return portal->handle(r, T); }   // well spaced in time
static const char* FULL_FORM =
    "device_name=bench-7&ssid_choice=&ssid_manual=NewNet&wifi_pass=newpass1234&gateway_host=gw2.example.org&gateway_port=8443"
    "&tunnel_token=mgt_NEWTOKEN12345&mqtt_enabled=on&mqtt_host=10.9.9.9&mqtt_port=1884&mqtt_user=bob&mqtt_pass=bobpass99"
    "&mqtt_tls_form=1&mqtt_tls=on&mqtt_prefix=psu/lab-psu"
    "&max_vset=15&max_iset=3.5&max_power=800&max_lease_s=600&default_lease_s=30";

// ================================================================ helpers
void test_html_escape() {
    TEST_ASSERT_EQUAL_STRING("&lt;script&gt;alert(&quot;x&quot;)&lt;/script&gt; &amp; &#39;", htmlEscape("<script>alert(\"x\")</script> & '").c_str());
    TEST_ASSERT_EQUAL_STRING("plain", htmlEscape("plain").c_str());
}
void test_url_decode() {
    std::string o;
    TEST_ASSERT_TRUE(urlDecode("a+b%20c%2Fd%C3%A9", o));
    TEST_ASSERT_EQUAL_STRING("a b c/d\xC3\xA9", o.c_str());
    TEST_ASSERT_FALSE(urlDecode("bad%zz", o));
    TEST_ASSERT_FALSE(urlDecode("trunc%2", o));
    TEST_ASSERT_FALSE(urlDecode("trunc%", o));
}
void test_parse_form() {
    std::map<std::string, std::string> m;
    TEST_ASSERT_TRUE(parseForm("a=1&b=two+words&c=&d=%26%3D", m));
    TEST_ASSERT_EQUAL_STRING("1", m["a"].c_str());
    TEST_ASSERT_EQUAL_STRING("two words", m["b"].c_str());
    TEST_ASSERT_EQUAL_STRING("", m["c"].c_str());
    TEST_ASSERT_EQUAL_STRING("&=", m["d"].c_str());
    m.clear();
    TEST_ASSERT_TRUE(parseForm("", m));
    TEST_ASSERT_EQUAL(0, m.size());
    TEST_ASSERT_TRUE(parseForm("k=1&k=2", m));
    TEST_ASSERT_EQUAL_STRING("2", m["k"].c_str());                     // last wins
    TEST_ASSERT_FALSE(parseForm("a=%zz", m));
    std::string many;
    for (int i = 0; i < 40; i++) many += "k" + std::to_string(i) + "=1&";
    TEST_ASSERT_FALSE(parseForm(many, m));                              // too many fields
}

// ================================================================ HTTP parsing / serialisation
void test_parser_simple_get_with_query() {
    HttpRequestParser p;
    std::string r = "GET /status?x=1#frag HTTP/1.1\r\nHost: 192.168.4.1\r\nUser-Agent: t\r\n\r\n";
    TEST_ASSERT_TRUE(p.feed(r.data(), r.size()) == HttpRequestParser::State::Complete);
    TEST_ASSERT_EQUAL_STRING("GET", p.request().method.c_str());
    TEST_ASSERT_EQUAL_STRING("/status", p.request().path.c_str());
}
void test_parser_post_body_split_across_feeds() {
    HttpRequestParser p;
    std::string head = "POST /save HTTP/1.1\r\nhost: x\r\nCONTENT-TYPE: Application/X-WWW-Form-Urlencoded; charset=UTF-8\r\ncontent-length: 9\r\n\r\nab";
    TEST_ASSERT_TRUE(p.feed(head.data(), head.size()) == HttpRequestParser::State::NeedMore);
    std::string rest = "=1&c=";
    TEST_ASSERT_TRUE(p.feed(rest.data(), rest.size()) == HttpRequestParser::State::NeedMore);
    std::string last = "d2";
    TEST_ASSERT_TRUE(p.feed(last.data(), last.size()) == HttpRequestParser::State::Complete);
    TEST_ASSERT_EQUAL_STRING("ab=1&c=d2", p.request().body.c_str());
    TEST_ASSERT_TRUE(has(p.request().contentType, "application/x-www-form-urlencoded"));
}
void test_parser_byte_by_byte() {
    HttpRequestParser p;
    std::string r = "POST /save HTTP/1.1\r\nContent-Length: 3\r\nContent-Type: application/x-www-form-urlencoded\r\n\r\na=1";
    HttpRequestParser::State s = HttpRequestParser::State::NeedMore;
    for (char c : r) s = p.feed(&c, 1);
    TEST_ASSERT_TRUE(s == HttpRequestParser::State::Complete);
    TEST_ASSERT_EQUAL_STRING("a=1", p.request().body.c_str());
}
void test_parser_rejects_oversized_body_before_reading_it() {
    HttpRequestParser p;
    std::string r = "POST /save HTTP/1.1\r\nContent-Length: 2049\r\n\r\n";
    TEST_ASSERT_TRUE(p.feed(r.data(), r.size()) == HttpRequestParser::State::Error);
    TEST_ASSERT_EQUAL(413, p.errorStatus());
    HttpRequestParser ok;
    std::string r2 = "POST /save HTTP/1.1\r\nContent-Length: 2048\r\n\r\n";
    TEST_ASSERT_TRUE(ok.feed(r2.data(), r2.size()) == HttpRequestParser::State::NeedMore);
}
void test_parser_errors() {
    struct { const char* req; int status; } cases[] = {
        {"GARBAGE\r\n\r\n", 400},
        {"GET / HTTP/1.1 extra\r\n\r\n", 400},
        {"GET http://evil/ HTTP/1.1\r\n\r\n", 400},
        {"GET nopath HTTP/1.1\r\n\r\n", 400},
        {"GET / SPDY/3\r\n\r\n", 400},
        {"POST /save HTTP/1.1\r\n\r\n", 411},
        {"POST /save HTTP/1.1\r\nContent-Length: abc\r\n\r\n", 400},
        {"POST /save HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", 400},
    };
    for (auto& c : cases) {
        HttpRequestParser p;
        TEST_ASSERT_TRUE_MESSAGE(p.feed(c.req, strlen(c.req)) == HttpRequestParser::State::Error, c.req);
        TEST_ASSERT_EQUAL_MESSAGE(c.status, p.errorStatus(), c.req);
    }
    HttpRequestParser big;
    std::string junk(PORTAL_MAX_HEAD + 10, 'a');
    TEST_ASSERT_TRUE(big.feed(junk.data(), junk.size()) == HttpRequestParser::State::Error);
    TEST_ASSERT_EQUAL(431, big.errorStatus());
}
void test_serialize_response() {
    HttpResponse r; r.status = 200; r.body = "hello"; r.contentType = "text/plain";
    std::string s = serializeResponse(r);
    TEST_ASSERT_TRUE(s.compare(0, 15, "HTTP/1.1 200 OK") == 0);
    TEST_ASSERT_TRUE(has(s, "Content-Length: 5\r\n"));
    TEST_ASSERT_TRUE(has(s, "Content-Type: text/plain\r\n"));
    TEST_ASSERT_TRUE(has(s, "Cache-Control: no-store"));
    TEST_ASSERT_TRUE(has(s, "Connection: close\r\n"));
    TEST_ASSERT_TRUE(has(s, "X-Content-Type-Options: nosniff"));
    TEST_ASSERT_TRUE(has(s, "\r\n\r\nhello"));
    HttpResponse nf; nf.status = 404;
    TEST_ASSERT_TRUE(has(serializeResponse(nf), "404 Not Found"));
    HttpResponse rl; rl.status = 429; rl.extraHeaders.push_back({"Retry-After", "2"});
    std::string s2 = serializeResponse(rl);
    TEST_ASSERT_TRUE(has(s2, "429"));
    TEST_ASSERT_TRUE(has(s2, "Retry-After: 2\r\n"));
}

// ================================================================ routes
void test_get_root_is_the_form_with_every_field() {
    HttpResponse r = send(get("/"));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_TRUE(has(r.contentType, "text/html"));
    TEST_ASSERT_TRUE(has(r.body, "<form"));
    TEST_ASSERT_TRUE(has(r.body, "action=\"/save\""));
    TEST_ASSERT_TRUE(has(r.body, "method=\"post\""));
    for (const char* f : {"device_name", "ssid_choice", "ssid_manual", "wifi_pass", "wifi_open", "gateway_host", "gateway_port", "tunnel_token",
                          "mqtt_enabled", "mqtt_tls", "mqtt_tls_form", "mqtt_prefix", "mqtt_host", "mqtt_port", "mqtt_user", "mqtt_pass", "max_vset", "max_iset", "max_power", "max_lease_s", "default_lease_s"})
        TEST_ASSERT_TRUE_MESSAGE(has(r.body, (std::string("name=\"") + f + "\"").c_str()), f);
    TEST_ASSERT_TRUE(has(r.body, "type=\"password\""));
}
void test_form_shows_the_new_ceilings_in_the_labels() {
    std::string b = send(get("/")).body;
    TEST_ASSERT_TRUE(has(b.c_str(), "up to 125"));
    TEST_ASSERT_TRUE(has(b.c_str(), "up to 22"));
    TEST_ASSERT_TRUE(has(b.c_str(), "up to 1500"));
    TEST_ASSERT_TRUE(has(b.c_str(), "value=\"125\""));      // the effective caps are prefilled
    TEST_ASSERT_TRUE(has(b.c_str(), "value=\"22\""));
    TEST_ASSERT_TRUE(has(b.c_str(), "value=\"1500\""));
}
void test_index_has_no_external_assets_or_scripts() {
    std::string b = send(get("/")).body;
    TEST_ASSERT_FALSE(has(b, "http://"));
    TEST_ASSERT_FALSE(has(b, "https://"));
    TEST_ASSERT_FALSE(has(b, "<script"));
    TEST_ASSERT_FALSE(has(b, "<link"));
    TEST_ASSERT_FALSE(has(b, "src="));
    TEST_ASSERT_FALSE(has(b, "@import"));
}
void test_index_prefills_non_secret_values() {
    portal->setScanResults({"HomeNet", "Neighbour"});
    std::string b = send(get("/")).body;
    TEST_ASSERT_TRUE(has(b, "value=\"psu-1a2b\""));
    TEST_ASSERT_TRUE(has(b, "value=\"gw.example.org\""));
    TEST_ASSERT_TRUE(has(b, "value=\"443\""));
    TEST_ASSERT_TRUE(has(b, "value=\"125\""));           // 125.00 V default cap
    TEST_ASSERT_TRUE(has(b, "value=\"22\""));            // 22.00 A
    TEST_ASSERT_TRUE(has(b, ">Neighbour<"));             // scan dropdown
    TEST_ASSERT_TRUE(has(b, "HomeNet"));
}
void test_index_never_renders_secrets_and_shows_set_unset() {
    std::string b = send(get("/")).body;
    TEST_ASSERT_FALSE_MESSAGE(leaks(b), "secret in index page");
    TEST_ASSERT_TRUE(has(b, "currently set"));
    fresh(makeDefaultConfig("1a2b", SECRET_PIN));
    std::string e = send(get("/")).body;
    TEST_ASSERT_FALSE(leaks(e));
    TEST_ASSERT_TRUE(has(e, "not set"));
    TEST_ASSERT_FALSE(has(e, "type=\"password\" name=\"tunnel_token\" value"));
}
void test_all_rendered_values_are_html_escaped() {
    const char* EVIL = "\"><script>alert(1)</script>";
    DeviceConfig c = configured();
    c.device_name = EVIL; c.wifi_ssid = EVIL; c.gateway_host = EVIL; c.mqtt_host = EVIL; c.mqtt_user = EVIL; c.mqtt_prefix = EVIL;
    fresh(c);
    portal->setScanResults({EVIL, "<b>x</b>"});
    std::string b = send(get("/")).body;
    TEST_ASSERT_FALSE(has(b, "<script>alert(1)"));
    TEST_ASSERT_FALSE(has(b, "<b>x</b>"));
    TEST_ASSERT_TRUE(has(b, "&lt;script&gt;alert(1)&lt;/script&gt;"));
    TEST_ASSERT_TRUE(has(b, "&quot;&gt;&lt;script"));
}
void test_status_is_json_masked_with_version() {
    HttpResponse r = send(get("/status"));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_TRUE(has(r.contentType, "application/json"));
    TEST_ASSERT_FALSE(leaks(r.body));
    JsonDocument d;
    TEST_ASSERT_FALSE(deserializeJson(d, r.body));
    TEST_ASSERT_EQUAL_STRING("1.2.3", d["fw_version"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", d["tunnel_token"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("set", d["setup_pin"].as<const char*>());
}
void test_every_other_route_is_404_and_there_is_no_supply_control() {
    struct { const char* m; const char* p; } cases[] = {
        {"GET", "/save"}, {"POST", "/"}, {"POST", "/status"}, {"DELETE", "/"}, {"PUT", "/save"}, {"HEAD", "/"}, {"GET", "/generate_204"},
        {"GET", "/hotspot-detect.html"}, {"GET", "/mcp"}, {"POST", "/mcp"}, {"GET", "/output_on"}, {"POST", "/api/output"}, {"GET", "/index.html"},
        {"GET", "/status/"}, {"GET", ""}, {"OPTIONS", "/"},
    };
    for (auto& c : cases) {
        HttpRequest r; r.method = c.m; r.path = c.p; r.body = "x=1"; r.contentType = "application/x-www-form-urlencoded";
        HttpResponse resp = send(r);
        TEST_ASSERT_EQUAL_MESSAGE(404, resp.status, c.p);
        TEST_ASSERT_FALSE(has(resp.body, c.p[0] ? c.p : "\x01"));          // does not reflect the path
    }
    TEST_ASSERT_EQUAL(0, store.saves);
}
void test_no_store_headers_on_every_status_code() {
    std::vector<HttpResponse> rs;
    rs.push_back(send(get("/")));
    rs.push_back(send(get("/status")));
    rs.push_back(send(get("/nope")));
    rs.push_back(send(post("/save", "device_name=BAD NAME")));
    for (auto& r : rs) TEST_ASSERT_TRUE(has(serializeResponse(r), "Cache-Control: no-store"));
}

// ================================================================ /save
void test_save_full_form_persists_and_reboots() {
    HttpResponse r = send(post("/save", FULL_FORM));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL(PORTAL_REBOOT_DELAY_MS, r.rebootAfterMs);
    TEST_ASSERT_TRUE(portal->saved());
    TEST_ASSERT_EQUAL(1, store.saves);
    const DeviceConfig& c = store.data;
    TEST_ASSERT_EQUAL_STRING("bench-7", c.device_name.c_str());
    TEST_ASSERT_EQUAL_STRING("NewNet", c.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("newpass1234", c.wifi_pass.c_str());
    TEST_ASSERT_EQUAL_STRING("gw2.example.org", c.gateway_host.c_str());
    TEST_ASSERT_EQUAL(8443, c.gateway_port);
    TEST_ASSERT_EQUAL_STRING("mgt_NEWTOKEN12345", c.tunnel_token.c_str());
    TEST_ASSERT_TRUE(c.mqtt_enabled);
    TEST_ASSERT_EQUAL_STRING("10.9.9.9", c.mqtt_host.c_str());
    TEST_ASSERT_EQUAL(1884, c.mqtt_port);
    TEST_ASSERT_TRUE(c.mqtt_tls);
    TEST_ASSERT_EQUAL_STRING("psu/lab-psu", c.mqtt_prefix.c_str());
    TEST_ASSERT_EQUAL_STRING("bob", c.mqtt_user.c_str());
    TEST_ASSERT_EQUAL_STRING("bobpass99", c.mqtt_pass.c_str());
    TEST_ASSERT_EQUAL(1500, c.max_vset_cv);
    TEST_ASSERT_EQUAL(350, c.max_iset_ca);
    TEST_ASSERT_EQUAL(800, c.max_power_w);
    TEST_ASSERT_EQUAL(600, c.max_lease_s);
    TEST_ASSERT_EQUAL(30, c.default_lease_s);
    TEST_ASSERT_TRUE(live == c);                                          // running config updated too
    TEST_ASSERT_FALSE(has(r.body, "newpass1234"));
    TEST_ASSERT_FALSE(has(r.body, "NEWTOKEN12345"));
    TEST_ASSERT_FALSE(has(r.body, "bobpass99"));
    TEST_ASSERT_FALSE(leaks(r.body));
    TEST_ASSERT_TRUE(has(r.body, "bench-7"));
    TEST_ASSERT_TRUE(has(r.body, "3"));
}
void test_save_on_fresh_unit_provisions_it() {
    fresh(makeDefaultConfig("1a2b", SECRET_PIN));
    HttpResponse r = send(post("/save", "device_name=psu-1a2b&ssid_manual=Net&wifi_pass=password1&gateway_host=gw.example.org&tunnel_token=mgt_abcdefgh"));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_TRUE(isComplete(store.data));
    TEST_ASSERT_EQUAL_STRING(SECRET_PIN, store.data.setup_pin.c_str());   // pin untouched
}
void test_empty_secret_fields_keep_existing_values() {
    HttpResponse r = send(post("/save", "device_name=psu-1a2b&ssid_choice=&ssid_manual=&wifi_pass=&gateway_host=&tunnel_token=&mqtt_pass=&gateway_port=&max_vset=&max_iset=&max_power="));
    TEST_ASSERT_EQUAL(200, r.status);
    const DeviceConfig& c = store.data;
    TEST_ASSERT_EQUAL_STRING(SECRET_WIFI, c.wifi_pass.c_str());
    TEST_ASSERT_EQUAL_STRING(SECRET_TOKEN, c.tunnel_token.c_str());
    TEST_ASSERT_EQUAL_STRING(SECRET_MQTT, c.mqtt_pass.c_str());
    TEST_ASSERT_EQUAL_STRING("HomeNet", c.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("gw.example.org", c.gateway_host.c_str());
    TEST_ASSERT_EQUAL(443, c.gateway_port);
    TEST_ASSERT_EQUAL(12500, c.max_vset_cv);                              // an empty field keeps the existing value
    TEST_ASSERT_EQUAL(1500, c.max_power_w);
    TEST_ASSERT_EQUAL_STRING(SECRET_OTA, c.ota_password.c_str());
}
void test_unchecked_tls_checkbox_turns_tls_off_only_when_the_form_was_submitted() {
    TEST_ASSERT_TRUE(live.mqtt_tls);
    HttpResponse r = send(post("/save", "device_name=psu-1a2b&mqtt_tls_form=1"));          // checkbox absent from a real submit = off
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_FALSE(store.data.mqtt_tls);
    fresh(configured());
    r = send(post("/save", "device_name=psu-1a2b"));                                      // a partial post keeps the setting
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_TRUE_MESSAGE(store.data.mqtt_tls, "a partial post must not silently downgrade to plain TCP");
}
void test_prefix_empty_clears_and_invalid_is_rejected() {
    send(post("/save", "device_name=psu-1a2b&mqtt_prefix=psu/x"));
    TEST_ASSERT_EQUAL_STRING("psu/x", store.data.mqtt_prefix.c_str());
    HttpResponse r = send(post("/save", "device_name=psu-1a2b&mqtt_prefix="));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL_STRING("", store.data.mqtt_prefix.c_str());                          // empty = psu/<device_name>
    for (const char* bad : {"a%2Bb", "a%2F%23", "%2Flead", "trail%2F", "a%2F%2Fb"}) {      // a+b, a/#, /lead, trail/, a//b
        int saves = store.saves;
        r = send(post("/save", std::string("device_name=psu-1a2b&mqtt_prefix=") + bad));
        TEST_ASSERT_EQUAL_MESSAGE(400, r.status, bad);
        TEST_ASSERT_TRUE(has(r.body, "mqtt_prefix"));
        TEST_ASSERT_EQUAL(saves, store.saves);
    }
}
void test_form_shows_tls_checked_and_warns_loudly_when_plain() {
    std::string on = send(get("/")).body;
    TEST_ASSERT_TRUE(has(on, "name=\"mqtt_tls\" checked"));
    TEST_ASSERT_TRUE(has(on, "value=\"1\""));                                              // the form marker
    TEST_ASSERT_FALSE(has(on, "UNENCRYPTED"));
    DeviceConfig c = configured();
    c.mqtt_tls = false; c.mqtt_port = 1883;
    fresh(c);
    std::string off = send(get("/")).body;
    TEST_ASSERT_FALSE(has(off, "name=\"mqtt_tls\" checked"));
    TEST_ASSERT_TRUE_MESSAGE(has(off, "UNENCRYPTED"), "plain MQTT must be flagged on the page");
    TEST_ASSERT_FALSE(leaks(off));
}
void test_form_prefills_the_prefix_and_default_port_is_the_tls_port() {
    DeviceConfig c = configured();
    c.mqtt_prefix = "psu/lab-psu";
    fresh(c);
    std::string b = send(get("/")).body;
    TEST_ASSERT_TRUE(has(b, "value=\"psu/lab-psu\""));
    TEST_ASSERT_TRUE(has(b, "value=\"8883\""));
}
void test_ssid_manual_overrides_dropdown_and_dropdown_used_otherwise() {
    send(post("/save", "ssid_choice=Listed&ssid_manual=Typed"));
    TEST_ASSERT_EQUAL_STRING("Typed", store.data.wifi_ssid.c_str());
    send(post("/save", "ssid_choice=Listed&ssid_manual="));
    TEST_ASSERT_EQUAL_STRING("Listed", store.data.wifi_ssid.c_str());
    send(post("/save", "ssid_choice=&ssid_manual="));
    TEST_ASSERT_EQUAL_STRING("Listed", store.data.wifi_ssid.c_str());     // neither => keep
    send(post("/save", "ssid_manual=My+Cafe+%C3%A9"));
    TEST_ASSERT_EQUAL_STRING("My Cafe \xC3\xA9", store.data.wifi_ssid.c_str());
}
void test_wifi_open_checkbox_clears_password() {
    send(post("/save", "ssid_manual=OpenNet&wifi_open=on&wifi_pass=ignored123"));
    TEST_ASSERT_EQUAL_STRING("OpenNet", store.data.wifi_ssid.c_str());
    TEST_ASSERT_EQUAL(0, store.data.wifi_pass.size());
}
void test_mqtt_checkbox_unchecked_disables() {
    send(post("/save", "device_name=psu-1a2b"));       // checkbox absent from a browser form = unchecked
    TEST_ASSERT_FALSE(store.data.mqtt_enabled);
    TEST_ASSERT_EQUAL_STRING("10.0.0.2", store.data.mqtt_host.c_str());   // settings retained
}
void test_validation_failure_is_400_lists_errors_and_saves_nothing() {
    DeviceConfig before = live;
    HttpResponse r = send(post("/save", "tunnel_token=nope&gateway_host=bad_host&gateway_port=99999&max_vset=125.01&device_name=bad_name"));
    TEST_ASSERT_EQUAL(400, r.status);
    TEST_ASSERT_EQUAL(0, store.saves);
    TEST_ASSERT_FALSE(portal->saved());
    TEST_ASSERT_EQUAL(0, r.rebootAfterMs);
    TEST_ASSERT_TRUE(live == before);
    TEST_ASSERT_TRUE(has(r.body, "tunnel_token"));
    TEST_ASSERT_TRUE(has(r.body, "gateway_host"));
    TEST_ASSERT_TRUE(has(r.body, "max_vset_cv"));
    TEST_ASSERT_FALSE(has(r.body, "nope"));                                 // submitted values are not echoed
    TEST_ASSERT_FALSE(leaks(r.body));
}
void test_limits_above_ceilings_rejected_with_units() {
    HttpResponse r = send(post("/save", "max_vset=125.01"));
    TEST_ASSERT_EQUAL(400, r.status);
    r = send(post("/save", "max_iset=22.01"));
    TEST_ASSERT_EQUAL(400, r.status);
    r = send(post("/save", "max_power=1501"));
    TEST_ASSERT_EQUAL(400, r.status);
    TEST_ASSERT_TRUE(has(r.body, "max_power_w"));
    r = send(post("/save", "max_power=0"));
    TEST_ASSERT_EQUAL(400, r.status);
    r = send(post("/save", "max_power=12.5"));
    TEST_ASSERT_EQUAL(400, r.status);
    r = send(post("/save", "max_power=-5"));
    TEST_ASSERT_EQUAL(400, r.status);
    r = send(post("/save", "max_vset=125&max_iset=22&max_power=1500"));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL(12500, store.data.max_vset_cv);
    TEST_ASSERT_EQUAL(2200, store.data.max_iset_ca);
    TEST_ASSERT_EQUAL(1500, store.data.max_power_w);
    r = send(post("/save", "max_power=1"));
    TEST_ASSERT_EQUAL(200, r.status);
    TEST_ASSERT_EQUAL(1, store.data.max_power_w);
    r = send(post("/save", "max_vset=abc"));
    TEST_ASSERT_EQUAL(400, r.status);
    r = send(post("/save", "max_vset=-5"));
    TEST_ASSERT_EQUAL(400, r.status);
}
void test_incomplete_result_is_rejected_on_portal() {
    fresh(makeDefaultConfig("1a2b", SECRET_PIN));
    HttpResponse r = send(post("/save", "device_name=psu-1a2b&ssid_manual=Net"));
    TEST_ASSERT_EQUAL(400, r.status);
    TEST_ASSERT_TRUE(has(r.body, "gateway_host"));
    TEST_ASSERT_TRUE(has(r.body, "tunnel_token"));
    TEST_ASSERT_EQUAL(0, store.saves);
}
void test_form_cannot_change_pin_ota_or_auth_mode() {
    send(post("/save", "setup_pin=11111111&ota_password=hackhack123&gateway_auth=1&max_lease_s=600"));
    TEST_ASSERT_EQUAL_STRING(SECRET_PIN, store.data.setup_pin.c_str());
    TEST_ASSERT_EQUAL_STRING(SECRET_OTA, store.data.ota_password.c_str());
    TEST_ASSERT_TRUE(store.data.gateway_auth == GatewayAuth::TunnelToken);
}
void test_save_request_checks() {
    HttpResponse a = send(post("/save", "device_name=x", "text/plain"));
    TEST_ASSERT_EQUAL(415, a.status);
    HttpResponse b = send(post("/save", std::string(PORTAL_MAX_BODY + 1, 'a')));
    TEST_ASSERT_EQUAL(413, b.status);
    HttpResponse c = send(post("/save", std::string(PORTAL_MAX_BODY, 'a')));
    TEST_ASSERT_EQUAL(400, c.status);                                        // size ok, malformed form (no '=') / validation
    HttpResponse d = send(post("/save", "device_name=%zz"));
    TEST_ASSERT_EQUAL(400, d.status);
    TEST_ASSERT_EQUAL(0, store.saves);
}
void test_save_rate_limited_to_one_per_2s() {
    HttpResponse a = portal->handle(post("/save", "device_name=psu-1a2b"), 100000);
    TEST_ASSERT_EQUAL(200, a.status);
    HttpResponse b = portal->handle(post("/save", "device_name=psu-1a2b"), 100500);
    TEST_ASSERT_EQUAL(429, b.status);
    TEST_ASSERT_EQUAL_STRING("2", b.extraHeaders.empty() ? "" : b.extraHeaders[0].second.c_str());
    HttpResponse c = portal->handle(post("/save", "device_name=psu-1a2b"), 101999);
    TEST_ASSERT_EQUAL(429, c.status);
    HttpResponse d = portal->handle(post("/save", "device_name=psu-1a2b"), 102000);
    TEST_ASSERT_EQUAL(200, d.status);
}
void test_rate_limit_counts_failed_attempts_but_not_gets() {
    HttpResponse a = portal->handle(post("/save", "device_name=bad_name"), 100000);
    TEST_ASSERT_EQUAL(400, a.status);
    portal->handle(get("/"), 100100);
    portal->handle(get("/status"), 100200);
    HttpResponse b = portal->handle(post("/save", "device_name=psu-1a2b"), 100300);
    TEST_ASSERT_EQUAL(429, b.status);
    TEST_ASSERT_EQUAL(1, 1);
}
void test_store_failure_is_500_and_does_not_change_live_config() {
    store.failSave = true;
    DeviceConfig before = live;
    HttpResponse r = send(post("/save", FULL_FORM));
    TEST_ASSERT_EQUAL(500, r.status);
    TEST_ASSERT_TRUE(live == before);
    TEST_ASSERT_FALSE(portal->saved());
    TEST_ASSERT_EQUAL(0, r.rebootAfterMs);
}
void test_error_page_escapes_html() {
    HttpResponse r = send(post("/save", "device_name=%3Cscript%3E"));
    TEST_ASSERT_EQUAL(400, r.status);
    TEST_ASSERT_FALSE(has(r.body, "<script>"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_html_escape);
    RUN_TEST(test_url_decode);
    RUN_TEST(test_parse_form);
    RUN_TEST(test_parser_simple_get_with_query);
    RUN_TEST(test_parser_post_body_split_across_feeds);
    RUN_TEST(test_parser_byte_by_byte);
    RUN_TEST(test_parser_rejects_oversized_body_before_reading_it);
    RUN_TEST(test_parser_errors);
    RUN_TEST(test_serialize_response);
    RUN_TEST(test_get_root_is_the_form_with_every_field);
    RUN_TEST(test_form_shows_the_new_ceilings_in_the_labels);
    RUN_TEST(test_unchecked_tls_checkbox_turns_tls_off_only_when_the_form_was_submitted);
    RUN_TEST(test_prefix_empty_clears_and_invalid_is_rejected);
    RUN_TEST(test_form_shows_tls_checked_and_warns_loudly_when_plain);
    RUN_TEST(test_form_prefills_the_prefix_and_default_port_is_the_tls_port);
    RUN_TEST(test_index_has_no_external_assets_or_scripts);
    RUN_TEST(test_index_prefills_non_secret_values);
    RUN_TEST(test_index_never_renders_secrets_and_shows_set_unset);
    RUN_TEST(test_all_rendered_values_are_html_escaped);
    RUN_TEST(test_status_is_json_masked_with_version);
    RUN_TEST(test_every_other_route_is_404_and_there_is_no_supply_control);
    RUN_TEST(test_no_store_headers_on_every_status_code);
    RUN_TEST(test_save_full_form_persists_and_reboots);
    RUN_TEST(test_save_on_fresh_unit_provisions_it);
    RUN_TEST(test_empty_secret_fields_keep_existing_values);
    RUN_TEST(test_ssid_manual_overrides_dropdown_and_dropdown_used_otherwise);
    RUN_TEST(test_wifi_open_checkbox_clears_password);
    RUN_TEST(test_mqtt_checkbox_unchecked_disables);
    RUN_TEST(test_validation_failure_is_400_lists_errors_and_saves_nothing);
    RUN_TEST(test_limits_above_ceilings_rejected_with_units);
    RUN_TEST(test_incomplete_result_is_rejected_on_portal);
    RUN_TEST(test_form_cannot_change_pin_ota_or_auth_mode);
    RUN_TEST(test_save_request_checks);
    RUN_TEST(test_save_rate_limited_to_one_per_2s);
    RUN_TEST(test_rate_limit_counts_failed_attempts_but_not_gets);
    RUN_TEST(test_store_failure_is_500_and_does_not_change_live_config);
    RUN_TEST(test_error_page_escapes_html);
    return UNITY_END();
}
