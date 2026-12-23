#include "button.h"

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "button";

#define POLL_PERIOD_MS   10
#define DEBOUNCE_MS      40

typedef struct {
    gpio_num_t pin;
    uint32_t hold_ms;
    button_hold_cb_t on_hold;
    button_state_cb_t on_state;
} button_ctx_t;

static button_ctx_t s_ctx;

static void button_task(void *arg)
{
    (void)arg;
    bool stable_pressed = false;
    bool candidate = false;
    int candidate_ms = 0;
    bool hold_fired = false;
    int64_t pressed_at_us = 0;

    while (1) {
        bool raw_pressed = (gpio_get_level(s_ctx.pin) == 0);

        if (raw_pressed != candidate) {
            candidate = raw_pressed;
            candidate_ms = 0;
        } else if (candidate_ms < DEBOUNCE_MS) {
            candidate_ms += POLL_PERIOD_MS;
        }

        if (candidate_ms >= DEBOUNCE_MS && candidate != stable_pressed) {
            stable_pressed = candidate;
            if (stable_pressed) {
                pressed_at_us = esp_timer_get_time();
                hold_fired = false;
                if (s_ctx.on_state != NULL) {
                    s_ctx.on_state(true);
                }
            } else {
                if (!hold_fired && s_ctx.on_state != NULL) {
                    s_ctx.on_state(false);
                }
            }
        }

        if (stable_pressed && !hold_fired) {
            int64_t held_us = esp_timer_get_time() - pressed_at_us;
            if (held_us >= (int64_t)s_ctx.hold_ms * 1000) {
                hold_fired = true;
                ESP_LOGW(TAG, "Button held for %lu ms -> factory reset", (unsigned long)s_ctx.hold_ms);
                if (s_ctx.on_hold != NULL) {
                    s_ctx.on_hold();
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_PERIOD_MS));
    }
}

esp_err_t button_init(gpio_num_t pin, uint32_t hold_ms,
                      button_hold_cb_t on_hold, button_state_cb_t on_state)
{
    s_ctx.pin = pin;
    s_ctx.hold_ms = hold_ms;
    s_ctx.on_hold = on_hold;
    s_ctx.on_state = on_state;

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ok = xTaskCreate(button_task, "button", 3072, NULL, 5, NULL);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Button on GPIO%d, factory reset hold time %lu ms",
             (int)pin, (unsigned long)hold_ms);
    return ESP_OK;
}
