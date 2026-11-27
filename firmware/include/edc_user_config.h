// Maps this product's build knobs (include/config.h, PSU_* names, overridable with -D flags) onto esp-device-core's EDC_* knobs.
// esp-device-core includes this header automatically (edc/edc_config.h) before applying its own defaults.
#pragma once
#include "config.h"

#define EDC_AP_WINDOW_S PSU_AP_WINDOW_S
#define EDC_STA_FALLBACK_S PSU_STA_FALLBACK_S
#define EDC_BUTTON_PORTAL_MS PSU_BUTTON_PORTAL_MS
#define EDC_BUTTON_RESET_MS PSU_BUTTON_RESET_MS
#define EDC_MQTT_BUFFER PSU_MQTT_BUFFER
#define EDC_MQTT_TLS_START_BLOCK PSU_MQTT_TLS_START_BLOCK
#define EDC_MQTT_TLS_START_FREE PSU_MQTT_TLS_START_FREE
#define EDC_MQTT_PLAIN_START_BLOCK PSU_MQTT_PLAIN_START_BLOCK
#define EDC_MQTT_PLAIN_START_FREE PSU_MQTT_PLAIN_START_FREE
#define EDC_MQTT_DROP_BLOCK PSU_MQTT_DROP_BLOCK
#define EDC_MQTT_DROP_FREE PSU_MQTT_DROP_FREE
#define EDC_MIN_FREE_BLOCK PSU_MIN_FREE_BLOCK
#define EDC_TLS_INSECURE PSU_TLS_INSECURE
#define EDC_MQTT PSU_MQTT
