// DEV SEED ONLY. Normal units are provisioned at runtime (setup AP / USB console) and need no
// secrets in the firmware image. If you build with -DPSU_SEED_FROM_SECRETS=1 and copy this file to
// secrets.h (gitignored), these values seed an EMPTY configuration on first boot only.
// NEVER commit secrets.h. The firmware never prints any of these values.
#pragma once

#define WIFI_SSID      "your-wifi-ssid"
#define WIFI_PASS      "your-wifi-password"

#define GATEWAY_HOST   "gateway.example.org"
#define GATEWAY_PORT   443
#define TUNNEL_TOKEN   "mgt_REPLACE_ME"      // tunnel bearer token issued by mcp-gateway

#define MQTT_HOST      ""                    // empty: MQTT stays disabled
#define MQTT_PORT      8883                  // TLS port: TLS is on by default for 8883 (verified against the CA bundle)
#define MQTT_USER      ""
#define MQTT_PASS      ""

#define OTA_PASSWORD   ""                    // empty: OTA disabled
