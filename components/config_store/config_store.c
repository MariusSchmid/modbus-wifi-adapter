#include "config_store.h"

#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config_store";

esp_err_t config_store_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS unusable (%s), erasing and retrying", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

void config_store_defaults(app_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->magic = CONFIG_STORE_MAGIC;
    cfg->version = CONFIG_STORE_VERSION;
    cfg->size = (uint16_t)sizeof(app_config_t);
    cfg->baud = 9600;
    cfg->parity = CONFIG_PARITY_NONE;
    cfg->stop_bits = 1;
    cfg->protocol = GW_PROTOCOL_MODBUS_TCP;
    cfg->rtu_timeout_ms = 1000;
    cfg->unit_filter_enabled = 0;
    cfg->unit_filter_id = 247;
    cfg->static_ip_enabled = 0;
    strlcpy(cfg->netmask, "255.255.255.0", sizeof(cfg->netmask));
    strlcpy(cfg->gateway, "192.168.1.1", sizeof(cfg->gateway));
    cfg->wifi_ssid[0] = '\0';
    cfg->wifi_pass[0] = '\0';
    cfg->static_ip[0] = '\0';
}

esp_err_t config_store_load(app_config_t *cfg)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(CONFIG_STORE_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        /* Namespace does not exist yet -> nothing stored */
        return (err == ESP_ERR_NVS_NOT_FOUND) ? ESP_ERR_NVS_NOT_FOUND : err;
    }

    app_config_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    size_t len = sizeof(tmp);
    err = nvs_get_blob(handle, CONFIG_STORE_KEY, &tmp, &len);
    nvs_close(handle);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (err != ESP_OK) {
        return err;
    }
    /* Accept both the current layout and blobs written before emulate_foxess was appended */
    const size_t legacy_size = offsetof(app_config_t, emulate_foxess);
    bool is_legacy = (len == legacy_size);
    if ((!is_legacy && len != sizeof(tmp)) || tmp.magic != CONFIG_STORE_MAGIC ||
        tmp.version != CONFIG_STORE_VERSION || tmp.size != len) {
        ESP_LOGW(TAG, "Stored configuration is incompatible, ignoring it");
        return ESP_ERR_INVALID_STATE;
    }

    /* Basic sanitising so a corrupted blob cannot brick the adapter */
    tmp.wifi_ssid[sizeof(tmp.wifi_ssid) - 1] = '\0';
    tmp.wifi_pass[sizeof(tmp.wifi_pass) - 1] = '\0';
    tmp.static_ip[sizeof(tmp.static_ip) - 1] = '\0';
    tmp.netmask[sizeof(tmp.netmask) - 1] = '\0';
    tmp.gateway[sizeof(tmp.gateway) - 1] = '\0';
    if (tmp.baud == 0) {
        tmp.baud = 9600;
    }
    if (tmp.parity > CONFIG_PARITY_EVEN) {
        tmp.parity = CONFIG_PARITY_NONE;
    }
    if (tmp.stop_bits < 1 || tmp.stop_bits > 2) {
        tmp.stop_bits = 1;
    }
    if (tmp.protocol > GW_PROTOCOL_RTU_OVER_TCP) {
        tmp.protocol = GW_PROTOCOL_MODBUS_TCP;
    }
    if (tmp.rtu_timeout_ms < 100 || tmp.rtu_timeout_ms > 10000) {
        tmp.rtu_timeout_ms = 1000;
    }
    tmp.unit_filter_enabled = tmp.unit_filter_enabled ? 1 : 0;
    tmp.static_ip_enabled = tmp.static_ip_enabled ? 1 : 0;
    /* Old blobs do not contain this field (it lives past legacy_size) */
    tmp.emulate_foxess = (is_legacy || !tmp.emulate_foxess) ? 0 : 1;

    *cfg = tmp;
    return ESP_OK;
}

esp_err_t config_store_save(const app_config_t *cfg)
{
    app_config_t tmp = *cfg;
    tmp.magic = CONFIG_STORE_MAGIC;
    tmp.version = CONFIG_STORE_VERSION;
    tmp.size = (uint16_t)sizeof(tmp);

    nvs_handle_t handle;
    esp_err_t err = nvs_open(CONFIG_STORE_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, CONFIG_STORE_KEY, &tmp, sizeof(tmp));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_err_t config_store_erase(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(CONFIG_STORE_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(handle);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

bool config_store_has_wifi(const app_config_t *cfg)
{
    return cfg->wifi_ssid[0] != '\0';
}
