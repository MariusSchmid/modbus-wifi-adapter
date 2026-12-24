/*
 * Modbus RS485 -> WiFi adapter
 * ESP32-C6-Zero-M + MAX485
 *
 * Boot flow:
 *   - No WiFi configured (first boot / after factory reset):
 *       open setup AP "ModbusAdapter-XXXX" + captive portal at http://192.168.4.1
 *   - WiFi configured:
 *       station mode -> automatic connect -> Modbus TCP gateway on port 502
 *       (RTU over TCP optional). If WiFi is unreachable for ~60 s, the setup AP returns.
 *   - Onboard BOOT button (GPIO9) held for 5 s:
 *       erase all settings from NVS and reboot into setup AP mode.
 */
#include <stdio.h>
#include <string.h>

#include "button.h"
#include "config_store.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "foxess_emulator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "modbus_gateway.h"
#include "nvs.h"
#include "provisioning.h"
#include "rs485.h"
#include "status_led.h"
#include "wifi_manager.h"

static const char *TAG = "app";

typedef enum {
    EV_WIFI_CONNECTED = 0,
    EV_WIFI_FALLBACK,
    EV_CONFIG_CHANGED, /* RS485/gateway/emulation settings changed: apply live, keep WiFi */
} app_event_type_t;

typedef struct {
    app_event_type_t type;
    char ip[16];
} app_event_t;

static app_config_t s_cfg;
static QueueHandle_t s_event_queue;

/* Forward declarations for callbacks used before their definitions */
static void apply_rs485_config(const app_config_t *cfg);
static void start_setup_portal(void);

/* ------------------------------------------------------------------------- */
/* Callbacks (called from other tasks; only post events / restart)           */
/* ------------------------------------------------------------------------- */

static void on_wifi_connected(const char *ip)
{
    app_event_t ev = {.type = EV_WIFI_CONNECTED};
    strlcpy(ev.ip, ip, sizeof(ev.ip));
    if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full, dropping connected event");
    }
}

static void on_wifi_fallback(void)
{
    app_event_t ev = {.type = EV_WIFI_FALLBACK};
    if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full, dropping fallback event");
    }
}

static void restart_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Rebooting into station mode...");
    esp_restart();
}

/* Set by the HTTP task when only non-WiFi settings changed; consumed by the supervisor. */
static app_config_t s_pending_cfg;

/* Called from the HTTP server task after new settings were stored and the page was sent. */
static void on_settings_saved(const app_config_t *cfg, bool restart_required)
{
    if (!restart_required) {
        /* RS485 / protocol / filter / emulation changed: apply live, WiFi stays connected */
        s_pending_cfg = *cfg;
        app_event_t ev = {.type = EV_CONFIG_CHANGED};
        if (xQueueSend(s_event_queue, &ev, 0) != pdTRUE) {
            ESP_LOGW(TAG, "event queue full, dropping config change event");
        }
        return;
    }

    static esp_timer_handle_t s_restart_timer;
    if (s_restart_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = restart_timer_cb,
            .name = "restart",
        };
        if (esp_timer_create(&args, &s_restart_timer) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
    }
    esp_timer_stop(s_restart_timer); /* ignore if not running */
    esp_timer_start_once(s_restart_timer, 1500 * 1000);
    ESP_LOGI(TAG, "WiFi settings changed, restarting in 1.5 s");
}

/* Factory reset: wipe everything and reboot into the setup AP. Runs in the button task. */
static void on_factory_reset_hold(void)
{
    ESP_LOGW(TAG, "Factory reset: erasing all settings");
    esp_err_t err = config_store_erase();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to erase settings: %s", esp_err_to_name(err));
    }
    status_led_set_hold(false);
    status_led_set_mode(STATUS_LED_MODE_OFF);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void on_button_state(bool pressed)
{
    status_led_set_hold(pressed);
}

/* ------------------------------------------------------------------------- */
/* Setup helpers                                                             */
/* ------------------------------------------------------------------------- */

static void apply_rs485_config(const app_config_t *cfg)
{
    rs485_config_t rcfg = {
        .baud = cfg->baud,
        .parity = cfg->parity,
        .stop_bits = cfg->stop_bits,
        .timeout_ms = cfg->rtu_timeout_ms,
    };
    if (rs485_init(&rcfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to configure RS485 UART");
    }
}

static void start_setup_portal(void)
{
    status_led_set_mode(STATUS_LED_MODE_AP);
    esp_err_t err = wifi_manager_start_ap();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start setup AP: %s", esp_err_to_name(err));
        return;
    }
    err = provisioning_start(&s_cfg, on_settings_saved, true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start captive portal: %s", esp_err_to_name(err));
    }
}

/* ------------------------------------------------------------------------- */
/* Supervisor: handles wifi events in task context (may block)               */
/* ------------------------------------------------------------------------- */

static void supervisor_task(void *arg)
{
    (void)arg;
    while (1) {
        app_event_t ev;
        if (xQueueReceive(s_event_queue, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (ev.type == EV_WIFI_CONNECTED) {
            ESP_LOGI(TAG, "WiFi connected, IP %s", ev.ip);
            ESP_LOGI(TAG, "Configuration page: http://%s/", ev.ip);
            status_led_set_mode(STATUS_LED_MODE_CONNECTED);
            /* Keep the configuration UI available on the station IP as well (no captive DNS) */
            if (!provisioning_is_running()) {
                provisioning_start(&s_cfg, on_settings_saved, false);
            }
            if (!modbus_gateway_is_running()) {
                /* Settings can only change via the portal, which restarts the device,
                 * so s_cfg matches what was used to connect. */
                modbus_gateway_start(&s_cfg);
            }
        } else if (ev.type == EV_CONFIG_CHANGED) {
            s_cfg = s_pending_cfg;
            ESP_LOGI(TAG, "Applying new settings live (baud=%lu parity=%u stop=%u, %s%s)",
                     (unsigned long)s_cfg.baud, s_cfg.parity, s_cfg.stop_bits,
                     (s_cfg.protocol == GW_PROTOCOL_RTU_OVER_TCP) ? "RTU over TCP" : "Modbus TCP",
                     s_cfg.emulate_foxess ? ", EMULATION" : "");
            apply_rs485_config(&s_cfg);
            if (s_cfg.emulate_foxess) {
                foxess_emulator_init();
            }
            /* Restart the gateway so protocol / filter / emulation changes take effect.
             * Existing Modbus clients are disconnected and will reconnect automatically. */
            if (modbus_gateway_is_running()) {
                modbus_gateway_stop();
                modbus_gateway_start(&s_cfg);
            }
        } else if (ev.type == EV_WIFI_FALLBACK) {
            ESP_LOGW(TAG, "WiFi unreachable, returning to setup AP");
            modbus_gateway_stop();
            provisioning_stop();
            start_setup_portal();
        }
    }
}

/* ------------------------------------------------------------------------- */
/* app_main                                                                  */
/* ------------------------------------------------------------------------- */

void app_main(void)
{
    ESP_LOGI(TAG, "Modbus RS485 -> WiFi adapter starting");

    ESP_ERROR_CHECK(config_store_init());

    config_store_defaults(&s_cfg);
    esp_err_t load_err = config_store_load(&s_cfg);
    if (load_err == ESP_OK) {
        ESP_LOGI(TAG, "Configuration loaded from NVS");
    } else {
        if (load_err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "No usable configuration (%s), using defaults", esp_err_to_name(load_err));
        }
        config_store_defaults(&s_cfg);
    }

    status_led_init();

    /* Factory reset button: onboard BOOT button (GPIO9), hold 5 s */
    ESP_ERROR_CHECK(button_init(BUTTON_DEFAULT_PIN, BUTTON_DEFAULT_HOLD_MS,
                                on_factory_reset_hold, on_button_state));

    apply_rs485_config(&s_cfg);

    if (s_cfg.emulate_foxess) {
        foxess_emulator_init();
    }

    ESP_ERROR_CHECK(wifi_manager_init());
    wifi_manager_set_callbacks(on_wifi_connected, on_wifi_fallback);

    s_event_queue = xQueueCreate(4, sizeof(app_event_t));
    if (s_event_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create event queue");
        esp_restart();
    }
    if (xTaskCreate(supervisor_task, "supervisor", 4096, NULL, 8, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create supervisor task");
        esp_restart();
    }

    if (config_store_has_wifi(&s_cfg)) {
        status_led_set_mode(STATUS_LED_MODE_CONNECTING);
        ESP_LOGI(TAG, "Connecting to WiFi '%s'", s_cfg.wifi_ssid);
        esp_err_t err = wifi_manager_start_sta(&s_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start station mode (%s), opening setup AP", esp_err_to_name(err));
            start_setup_portal();
        }
    } else {
        ESP_LOGI(TAG, "No WiFi configured, starting setup AP '%s'", wifi_manager_ap_ssid());
        start_setup_portal();
    }
}
