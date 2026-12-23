#pragma once

#include <stdbool.h>
#include "esp_err.h"

/*
 * Onboard addressable RGB LED of the ESP32-C6-Zero-M (WS2812 style, 1 pixel).
 * Default data pin: GPIO8.
 */
#define STATUS_LED_GPIO 8

typedef enum {
    STATUS_LED_MODE_AP = 0,       /* setup access point / portal active: blue fast blink */
    STATUS_LED_MODE_CONNECTING,   /* joining WiFi / reconnecting: yellow slow blink */
    STATUS_LED_MODE_CONNECTED,    /* gateway running: green solid */
    STATUS_LED_MODE_OFF,
} status_led_mode_t;

esp_err_t status_led_init(void);
void status_led_set_mode(status_led_mode_t mode);
/* While the factory-reset button is held: red rapid strobe (overrides the mode). */
void status_led_set_hold(bool holding);
