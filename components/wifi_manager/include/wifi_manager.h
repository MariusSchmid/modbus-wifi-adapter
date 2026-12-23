#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif_types.h"
#include "esp_wifi_types.h"
#include "config_store.h"

/*
 * WiFi lifecycle manager.
 *
 * The manager never blocks the WiFi event task: it reports state changes through the
 * registered callbacks, which are invoked from the event/timer task context and should
 * only post to a queue or set flags.
 */

/* STA obtained an IP address. */
typedef void (*wifi_mgr_connected_cb_t)(const char *ip);
/* STA could not connect for WIFI_MGR_FALLBACK_MS -> caller should switch to AP mode. */
typedef void (*wifi_mgr_fallback_cb_t)(void);

esp_err_t wifi_manager_init(void);

/* Start the open setup SoftAP (SSID ModbusAdapter-XXXX, IP 192.168.4.1). */
esp_err_t wifi_manager_start_ap(void);

/* Start station mode and connect using cfg->wifi_ssid / cfg->wifi_pass (+ static IP if set). */
esp_err_t wifi_manager_start_sta(const app_config_t *cfg);

void wifi_manager_set_callbacks(wifi_mgr_connected_cb_t on_connected,
                                wifi_mgr_fallback_cb_t on_fallback);

/* Current setup AP SSID (valid after wifi_manager_init). */
const char *wifi_manager_ap_ssid(void);

/* Blocking scan of nearby networks. Caller frees *results with free(). */
esp_err_t wifi_manager_scan(wifi_ap_record_t **results, uint16_t *count);
