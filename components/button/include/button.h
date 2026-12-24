#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "driver/gpio.h"

/*
 * Active-low push button between the GPIO and GND.
 * Default pin: GPIO9 = onboard BOOT button of the ESP32-C6-Zero-M.
 * Note: GPIO9 is also a strapping pin - holding BOOT while RESET/power-on enters
 * download mode. During normal operation holding it for 5 s triggers the factory reset.
 */
#define BUTTON_DEFAULT_PIN    GPIO_NUM_9
#define BUTTON_DEFAULT_HOLD_MS 5000

typedef void (*button_hold_cb_t)(void);
typedef void (*button_state_cb_t)(bool pressed);

/*
 * Start polling the button (debounced, 10 ms tick).
 *   on_hold : called once per press when the button has been held for hold_ms
 *   on_state: optional, called on debounced press/release (for LED feedback)
 */
esp_err_t button_init(gpio_num_t pin, uint32_t hold_ms,
                      button_hold_cb_t on_hold, button_state_cb_t on_state);
