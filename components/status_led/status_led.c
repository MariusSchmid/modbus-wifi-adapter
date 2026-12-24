#include "status_led.h"

#include <string.h>

#include "driver/rmt_encoder.h"
#include "driver/rmt_tx.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "status_led";

/* WS2812 timings on a 10 MHz RMT clock (1 tick = 0.1 us) */
#define LED_RMT_RESOLUTION_HZ 10000000
#define LED_T0H_TICKS 3  /* 0.3 us */
#define LED_T0L_TICKS 9  /* 0.9 us */
#define LED_T1H_TICKS 9  /* 0.9 us */
#define LED_T1L_TICKS 3  /* 0.3 us */

static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_encoder;
static bool s_ready;
static volatile status_led_mode_t s_mode = STATUS_LED_MODE_OFF;
static volatile bool s_hold;

static void led_task(void *arg);

static esp_err_t led_write(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    /* The RGB LED fitted on the ESP32-C6-Zero-M is RGB-ordered (not the usual GRB):
     * sending GRB made "connected" (green) show up red. Send R, G, B in that order. */
    uint8_t rgb[3] = {r, g, b};
    rmt_transmit_config_t tx_cfg = {
        .loop_count = 0,
        .flags = {.eot_level = 0},
    };
    esp_err_t err = rmt_transmit(s_chan, s_encoder, rgb, sizeof(rgb), &tx_cfg);
    if (err == ESP_OK) {
        rmt_tx_wait_all_done(s_chan, pdMS_TO_TICKS(50));
    }
    return err;
}

esp_err_t status_led_init(void)
{
    rmt_tx_channel_config_t chan_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .gpio_num = STATUS_LED_GPIO,
        .mem_block_symbols = 48,
        .resolution_hz = LED_RMT_RESOLUTION_HZ,
        .trans_queue_depth = 4,
    };
    esp_err_t err = rmt_new_tx_channel(&chan_cfg, &s_chan);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RMT channel unavailable (%s), LED disabled", esp_err_to_name(err));
        return err;
    }

    rmt_bytes_encoder_config_t bytes_cfg = {
        .bit0 = {
            .level0 = 1, .duration0 = LED_T0H_TICKS,
            .level1 = 0, .duration1 = LED_T0L_TICKS,
        },
        .bit1 = {
            .level0 = 1, .duration0 = LED_T1H_TICKS,
            .level1 = 0, .duration1 = LED_T1L_TICKS,
        },
        .flags = {.msb_first = 1},
    };
    err = rmt_new_bytes_encoder(&bytes_cfg, &s_encoder);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RMT encoder unavailable (%s)", esp_err_to_name(err));
        rmt_del_channel(s_chan);
        s_chan = NULL;
        return err;
    }
    err = rmt_enable(s_chan);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RMT enable failed (%s)", esp_err_to_name(err));
        return err;
    }
    s_ready = true;
    led_write(0, 0, 0);
    if (xTaskCreate(led_task, "status_led", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Failed to start LED task");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Status LED (WS2812) on GPIO%d", STATUS_LED_GPIO);
    return ESP_OK;
}

void status_led_set_mode(status_led_mode_t mode)
{
    s_mode = mode;
}

void status_led_set_hold(bool holding)
{
    s_hold = holding;
}

static void led_task(void *arg)
{
    (void)arg;
    const int TICK_MS = 20;
    int elapsed_ms = 0;
    int64_t last_us = esp_timer_get_time();
    status_led_mode_t last_mode = STATUS_LED_MODE_OFF;
    bool last_hold = false;
    bool last_on = false;
    bool have_state = false;

    led_write(0, 0, 0);

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        int64_t now = esp_timer_get_time();
        elapsed_ms += (int)((now - last_us) / 1000);
        last_us = now;

        status_led_mode_t mode = s_mode;
        bool hold = s_hold;
        if (mode != last_mode || hold != last_hold) {
            elapsed_ms = 0;
            last_mode = mode;
            last_hold = hold;
            have_state = false; /* force refresh */
        }

        uint8_t r = 0, g = 0, b = 0;
        if (hold) {
            /* rapid red strobe */
            if ((elapsed_ms / 60) % 2 == 0) {
                r = 60;
            }
        } else {
            switch (mode) {
            case STATUS_LED_MODE_AP: {
                /* blue fast blink (5 Hz) */
                int phase = (elapsed_ms / 100) % 2;
                if (phase == 0) {
                    b = 48;
                }
                break;
            }
            case STATUS_LED_MODE_CONNECTING: {
                /* yellow slow blink (1 Hz) */
                int phase = (elapsed_ms / 500) % 2;
                if (phase == 0) {
                    r = 40;
                    g = 28;
                }
                break;
            }
            case STATUS_LED_MODE_CONNECTED: {
                /* green solid */
                g = 32;
                break;
            }
            case STATUS_LED_MODE_OFF:
            default:
                break;
            }
        }

        bool on = (r | g | b) != 0;
        if (!have_state || on != last_on || hold) {
            led_write(r, g, b);
            last_on = on;
            have_state = true;
        }
    }
}
