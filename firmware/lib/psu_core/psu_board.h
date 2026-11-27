// The board as the runtime sees it: the status / identify LED. Only build flags describe it (config.h: PSU_LED_PIN, PSU_LED_KIND).
// The ZK10022B controller board's LED is not known, so the default is none (PSU_LED_PIN -1): `identify` then answers
// "no LED on this board" and still prints its console line. An ESP32-C3-DevKitM-1 has a WS2812 on GPIO 8:
//   build_flags = ${env:esp32c3.build_flags} -DPSU_LED_PIN=8 -DPSU_LED_KIND=LedKind::Ws2812
// PSU_LED_KIND is a LedKind (esp-device-core edc/identify.h): LedKind::ActiveHigh (default), LedKind::ActiveLow or LedKind::Ws2812.
#pragma once
#include "config.h"
#include "edc/identify.h"

struct PsuLed {
    int pin;
    LedKind kind;
};
inline constexpr PsuLed kPsuLed{PSU_LED_PIN, PSU_LED_KIND};
