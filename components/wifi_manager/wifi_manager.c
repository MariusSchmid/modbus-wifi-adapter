#include "wifi_manager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "wifi_manager";

/* Fall back to AP mode after this long without a successful STA connection */
#define WIFI_MGR_FALLBACK_MS 60000
#define WIFI_MGR_RETRY_MS    3000

typedef enum {
    MODE_NONE = 0,
    MODE_AP,
    MODE_STA,
} mgr_mode_t;

static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static esp_timer_handle_t s_retry_timer;
static volatile mgr_mode_t s_mode = MODE_NONE;
static volatile bool s_connected;
static volatile bool s_started;
static volatile bool s_fallback_notified;
static int64_t s_disconnected_since_us;
static char s_ap_ssid[33];
static wifi_mgr_connected_cb_t s_on_connected;
static wifi_mgr_fallback_cb_t s_on_fallback;

static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (s_mode != MODE_STA || s_connected) {
        return;
    }
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        ESP_LOGD(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    }
}

static void handle_sta_got_ip(const ip_event_got_ip_t *event)
{
    char ip[16];
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&event->ip_info.ip));
    s_connected = true;
    s_disconnected_since_us = 0;
    s_fallback_notified = false;
    ESP_LOGI(TAG, "Connected to '%s', IP %s", "WiFi", ip);
    if (s_on_connected != NULL) {
        s_on_connected(ip);
    }
}

static void handle_sta_disconnected(const wifi_event_sta_disconnected_t *event)
{
    s_connected = false;
    if (s_mode != MODE_STA) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (s_disconnected_since_us == 0) {
        s_disconnected_since_us = now;
    }
    ESP_LOGW(TAG, "Disconnected (reason %d), will retry", (int)event->reason);

    if (!s_fallback_notified &&
        (now - s_disconnected_since_us) >= (int64_t)WIFI_MGR_FALLBACK_MS * 1000) {
        s_fallback_notified = true;
        ESP_LOGW(TAG, "WiFi unavailable for %d s -> falling back to setup AP", WIFI_MGR_FALLBACK_MS / 1000);
        if (s_on_fallback != NULL) {
            s_on_fallback();
        }
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_DISCONNECTED:
            handle_sta_disconnected((const wifi_event_sta_disconnected_t *)data);
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        handle_sta_got_ip((const ip_event_got_ip_t *)data);
    }
}

const char *wifi_manager_ap_ssid(void)
{
    return s_ap_ssid;
}

esp_err_t wifi_manager_init(void)
{
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "ModbusAdapter-%02X%02X", mac[4], mac[5]);

    /* esp_wifi_init must come before the default netifs: they install default WiFi handlers */
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        return err;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_ap_netif == NULL || s_sta_netif == NULL) {
        return ESP_FAIL;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, NULL));

    const esp_timer_create_args_t timer_args = {
        .callback = retry_timer_cb,
        .name = "wifi_retry",
    };
    err = esp_timer_create(&timer_args, &s_retry_timer);
    if (err != ESP_OK) {
        return err;
    }
    return ESP_OK;
}

void wifi_manager_set_callbacks(wifi_mgr_connected_cb_t on_connected,
                                wifi_mgr_fallback_cb_t on_fallback)
{
    s_on_connected = on_connected;
    s_on_fallback = on_fallback;
}

esp_err_t wifi_manager_start_ap(void)
{
    esp_timer_stop(s_retry_timer);
    s_mode = MODE_NONE;
    if (s_started) {
        esp_wifi_stop();
        s_started = false;
    }

    wifi_config_t ap_cfg = {0};
    strlcpy((char *)ap_cfg.ap.ssid, s_ap_ssid, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.pmf_cfg.required = false;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }
    s_started = true;
    s_mode = MODE_AP;
    ESP_LOGI(TAG, "Setup AP '%s' started (open, http://192.168.4.1)", s_ap_ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_start_sta(const app_config_t *cfg)
{
    esp_timer_stop(s_retry_timer);
    s_mode = MODE_NONE;
    s_connected = false;
    s_fallback_notified = false;
    s_disconnected_since_us = 0;

    if (s_started) {
        esp_wifi_stop();
        s_started = false;
    }

    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, cfg->wifi_ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, cfg->wifi_pass, sizeof(sta_cfg.sta.password));
    /* Threshold OPEN: accept WPA/WPA2/WPA3 and open networks; the real auth is negotiated */
    sta_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    sta_cfg.sta.pmf_cfg.capable = true;
    sta_cfg.sta.pmf_cfg.required = false;

    esp_netif_set_hostname(s_sta_netif, "modbus-adapter");

    if (cfg->static_ip_enabled && cfg->static_ip[0] != '\0') {
        esp_netif_dhcpc_stop(s_sta_netif); /* ignore "already stopped" */
        esp_netif_ip_info_t ip_info = {0};
        ip_info.ip.addr = esp_ip4addr_aton(cfg->static_ip);
        ip_info.netmask.addr = esp_ip4addr_aton(cfg->netmask);
        ip_info.gw.addr = esp_ip4addr_aton(cfg->gateway);
        esp_err_t ip_err = esp_netif_set_ip_info(s_sta_netif, &ip_info);
        if (ip_err != ESP_OK) {
            ESP_LOGW(TAG, "Static IP config rejected (%s), using DHCP", esp_err_to_name(ip_err));
            esp_netif_dhcpc_start(s_sta_netif);
        } else {
            ESP_LOGI(TAG, "Using static IP %s", cfg->static_ip);
        }
    } else {
        esp_netif_dhcpc_start(s_sta_netif); /* ignore "already started" */
    }

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        return err;
    }
    s_started = true;
    s_mode = MODE_STA;
    esp_timer_start_periodic(s_retry_timer, (uint64_t)WIFI_MGR_RETRY_MS * 1000);
    ESP_LOGI(TAG, "Connecting to '%s'", cfg->wifi_ssid);
    return ESP_OK;
}

esp_err_t wifi_manager_scan(wifi_ap_record_t **results, uint16_t *count)
{
    if (results == NULL || count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *results = NULL;
    *count = 0;

    bool was_ap = (s_mode == MODE_AP);
    if (was_ap) {
        /* Scanning requires the station interface to be active */
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    bool scan_ok = false;
    for (int attempt = 0; attempt < 3 && !scan_ok; attempt++) {
        scan_ok = (esp_wifi_scan_start(&scan_cfg, true) == ESP_OK);
        if (!scan_ok) {
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }

    uint16_t ap_count = 0;
    esp_err_t err = scan_ok ? esp_wifi_scan_get_ap_num(&ap_count) : ESP_FAIL;
    if (err == ESP_OK && ap_count > 0) {
        if (ap_count > 20) {
            ap_count = 20;
        }
        wifi_ap_record_t *records = calloc(ap_count, sizeof(wifi_ap_record_t));
        if (records == NULL) {
            err = ESP_ERR_NO_MEM;
        } else {
            uint16_t got = ap_count;
            err = esp_wifi_scan_get_ap_records(&got, records);
            if (err == ESP_OK) {
                *results = records;
                *count = got;
            } else {
                free(records);
            }
        }
    }
    /* Drain the scan result list if it was not consumed */
    esp_wifi_clear_ap_list();

    if (was_ap) {
        esp_wifi_set_mode(WIFI_MODE_AP);
    }
    return err;
}
