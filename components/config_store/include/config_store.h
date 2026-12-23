#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define CONFIG_STORE_NAMESPACE   "modbus_gw"
#define CONFIG_STORE_KEY         "cfg"
#define CONFIG_STORE_MAGIC       0x4D574157u /* "MWAW" */
#define CONFIG_STORE_VERSION     1

#define CONFIG_STORE_SSID_MAX    33
#define CONFIG_STORE_PASS_MAX    65
#define CONFIG_STORE_IP_MAX      16

typedef enum {
    GW_PROTOCOL_MODBUS_TCP = 0, /* MBAP framing on port 502 (foxess_modbus "TCP") */
    GW_PROTOCOL_RTU_OVER_TCP = 1, /* raw RTU frames over TCP (foxess_modbus "RTU over TCP") */
} gw_protocol_t;

/* Parity values stored in NVS / config */
#define CONFIG_PARITY_NONE 0
#define CONFIG_PARITY_ODD  1
#define CONFIG_PARITY_EVEN 2

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    char     wifi_ssid[CONFIG_STORE_SSID_MAX];
    char     wifi_pass[CONFIG_STORE_PASS_MAX];
    uint32_t baud;
    uint8_t  parity;              /* CONFIG_PARITY_* */
    uint8_t  stop_bits;           /* 1 or 2 */
    uint8_t  protocol;            /* gw_protocol_t */
    uint8_t  unit_filter_enabled; /* 0/1 */
    uint8_t  unit_filter_id;
    uint8_t  static_ip_enabled;   /* 0/1 */
    uint16_t rtu_timeout_ms;
    char     static_ip[CONFIG_STORE_IP_MAX];
    char     netmask[CONFIG_STORE_IP_MAX];
    char     gateway[CONFIG_STORE_IP_MAX];
    uint8_t  emulate_foxess;      /* 0/1: bench-test emulation of a FoxESS H3 inverter (RS485 bypassed) */
} app_config_t;

/* Initialise NVS flash (erases and retries on page exhaustion / version change). */
esp_err_t config_store_init(void);

/* Fill cfg with factory defaults (9600 8N1, RTU timeout 1000 ms, Modbus TCP, no WiFi). */
void config_store_defaults(app_config_t *cfg);

/*
 * Load configuration from NVS.
 * Returns ESP_ERR_NVS_NOT_FOUND when nothing is stored, ESP_ERR_INVALID_STATE when the
 * stored blob is incompatible (in both cases cfg is left untouched), ESP_OK otherwise.
 */
esp_err_t config_store_load(app_config_t *cfg);

/* Persist configuration to NVS. */
esp_err_t config_store_save(const app_config_t *cfg);

/* Erase the entire configuration namespace (factory reset). */
esp_err_t config_store_erase(void);

/* True when a usable WiFi SSID is stored. */
bool config_store_has_wifi(const app_config_t *cfg);
