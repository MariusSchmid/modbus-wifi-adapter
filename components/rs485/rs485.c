#include "rs485.h"

#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "rs485";

static SemaphoreHandle_t s_lock;
static rs485_config_t s_cfg;
static bool s_installed;

uint16_t rs485_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 1) {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

static uart_parity_t parity_to_uart(uint8_t parity)
{
    switch (parity) {
    case 1: return UART_PARITY_ODD;
    case 2: return UART_PARITY_EVEN;
    default: return UART_PARITY_DISABLE;
    }
}

static uart_stop_bits_t stop_bits_to_uart(uint8_t stop_bits)
{
    return (stop_bits == 2) ? UART_STOP_BITS_2 : UART_STOP_BITS_1;
}

static esp_err_t apply_uart_params(const rs485_config_t *cfg)
{
    uart_config_t uart_cfg = {
        .baud_rate = (int)cfg->baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = parity_to_uart(cfg->parity),
        .stop_bits = stop_bits_to_uart(cfg->stop_bits),
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_param_config(RS485_UART_PORT, &uart_cfg);
    if (err != ESP_OK) {
        return err;
    }
    /* Keep the RS485 half-duplex mode (RTS = DE) after a parameter change */
    return uart_set_mode(RS485_UART_PORT, UART_MODE_RS485_HALF_DUPLEX);
}

esp_err_t rs485_init(const rs485_config_t *cfg)
{
    if (s_installed) {
        return rs485_apply_config(cfg);
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    s_cfg = *cfg;

    esp_err_t err = uart_driver_install(RS485_UART_PORT, 512, 512, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install failed: %s", esp_err_to_name(err));
        return err;
    }
    err = uart_param_config(RS485_UART_PORT, &(uart_config_t){
        .baud_rate = (int)cfg->baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = parity_to_uart(cfg->parity),
        .stop_bits = stop_bits_to_uart(cfg->stop_bits),
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    });
    if (err != ESP_OK) {
        goto fail;
    }
    err = uart_set_pin(RS485_UART_PORT, RS485_PIN_TX, RS485_PIN_RX, RS485_PIN_DE,
                       UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        goto fail;
    }
    /* RTS pin = DE/RE, asserted automatically while bytes are shifted out */
    err = uart_set_mode(RS485_UART_PORT, UART_MODE_RS485_HALF_DUPLEX);
    if (err != ESP_OK) {
        goto fail;
    }
    s_installed = true;
    ESP_LOGI(TAG, "RS485 ready: %lu baud, parity=%u, stop=%u, timeout=%lu ms",
             (unsigned long)cfg->baud, cfg->parity, cfg->stop_bits,
             (unsigned long)cfg->timeout_ms);
    return ESP_OK;

fail:
    uart_driver_delete(RS485_UART_PORT);
    ESP_LOGE(TAG, "RS485 init failed: %s", esp_err_to_name(err));
    return err;
}

esp_err_t rs485_apply_config(const rs485_config_t *cfg)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = *cfg;
    esp_err_t err = ESP_OK;
    if (s_installed) {
        uart_wait_tx_done(RS485_UART_PORT, pdMS_TO_TICKS(100));
        err = apply_uart_params(cfg);
    }
    xSemaphoreGive(s_lock);
    return err;
}

static int64_t remaining_us(int64_t deadline_us)
{
    int64_t rem = deadline_us - esp_timer_get_time();
    return (rem > 0) ? rem : 0;
}

/*
 * Read exactly len bytes before deadline. Returns true on success.
 * got_total (optional) accumulates all bytes read, for diagnostics on partial reads.
 */
static bool read_exact(uint8_t *buf, size_t len, int64_t deadline_us, size_t *got_total)
{
    size_t got = 0;
    while (got < len) {
        int64_t rem = remaining_us(deadline_us);
        if (rem <= 0) {
            return false;
        }
        TickType_t ticks = pdMS_TO_TICKS((rem + 999) / 1000);
        if (ticks == 0) {
            ticks = 1;
        }
        int n = uart_read_bytes(RS485_UART_PORT, buf + got, len - got, ticks);
        if (n > 0) {
            got += (size_t)n;
            if (got_total != NULL) {
                *got_total += (size_t)n;
            }
        }
    }
    return true;
}

/* Expected total RTU response length (including address and CRC) once 2 bytes are known. */
static bool expected_response_len(const uint8_t *head, size_t *total_out, size_t *prefix_out)
{
    uint8_t func = head[1];
    if (func & 0x80) {
        *prefix_out = 2;
        *total_out = 5; /* addr, func|0x80, exception, crc(2) */
        return true;
    }
    switch (func) {
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x04:
        *prefix_out = 3; /* need the byte-count byte */
        *total_out = 0;  /* computed later */
        return true;
    case 0x05:
    case 0x06:
    case 0x0F:
    case 0x10:
        *prefix_out = 2;
        *total_out = 8;
        return true;
    default:
        return false;
    }
}

esp_err_t rs485_transact(const uint8_t *req, size_t req_len,
                         uint8_t *resp, size_t resp_cap, size_t *resp_len)
{
    if (resp_len != NULL) {
        *resp_len = 0;
    }
    if (s_lock == NULL || !s_installed || req == NULL || req_len < 2 ||
        req_len + 2 > RS485_RTU_MAX_FRAME) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t result = ESP_OK;
    uint8_t rx[RS485_RTU_MAX_FRAME];
    size_t rx_got = 0;

    uint8_t frame[RS485_RTU_MAX_FRAME];
    size_t frame_len = req_len + 2;
    memcpy(frame, req, req_len);
    uint16_t crc = rs485_crc16(req, req_len);
    frame[req_len] = (uint8_t)(crc & 0xFF);
    frame[req_len + 1] = (uint8_t)(crc >> 8);

    uint8_t unit = req[0];
    uint32_t timeout_ms = s_cfg.timeout_ms;
    if (timeout_ms < 50) {
        timeout_ms = 50;
    }

    /* Drop stale bytes from earlier transactions before talking */
    uart_flush_input(RS485_UART_PORT);

    int written = uart_write_bytes(RS485_UART_PORT, (const char *)frame, frame_len);
    if (written != (int)frame_len) {
        result = ESP_FAIL;
        goto out;
    }
    /* Wait until the frame (and the RTS/DE release) has fully gone out */
    if (uart_wait_tx_done(RS485_UART_PORT, pdMS_TO_TICKS(timeout_ms)) != ESP_OK) {
        result = ESP_ERR_TIMEOUT;
        goto out;
    }

    if (unit == 0) {
        /* Broadcast: slaves must not answer */
        goto out;
    }

    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    if (!read_exact(rx, 2, deadline, &rx_got)) {
        result = ESP_ERR_TIMEOUT;
        goto out;
    }

    size_t prefix = 0;
    size_t total = 0;
    if (!expected_response_len(rx, &total, &prefix)) {
        result = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }
    if (prefix == 3) {
        if (!read_exact(rx + 2, 1, deadline, &rx_got)) {
            result = ESP_ERR_TIMEOUT;
            goto out;
        }
        total = 3 + (size_t)rx[2] + 2;
    }
    if (total > sizeof(rx) || total < 5) {
        result = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }
    if (!read_exact(rx + prefix, total - prefix, deadline, &rx_got)) {
        result = ESP_ERR_TIMEOUT;
        goto out;
    }

    uint16_t got_crc = (uint16_t)rx[total - 2] | ((uint16_t)rx[total - 1] << 8);
    uint16_t calc_crc = rs485_crc16(rx, total - 2);
    if (got_crc != calc_crc) {
        result = ESP_ERR_INVALID_CRC;
        goto out;
    }
    /* Accept the normal reply function and the Modbus exception form (func | 0x80) */
    if (rx[0] != unit || (rx[1] != req[1] && rx[1] != (req[1] | 0x80))) {
        result = ESP_ERR_INVALID_RESPONSE;
        goto out;
    }

    size_t payload_len = total - 2;
    if (resp == NULL || resp_cap < payload_len) {
        result = ESP_ERR_INVALID_SIZE;
        goto out;
    }
    memcpy(resp, rx, payload_len);
    if (resp_len != NULL) {
        *resp_len = payload_len;
    }

out:
    xSemaphoreGive(s_lock);
    if (result != ESP_OK) {
        /* Diagnostics: how many bytes came back and what they were */
        char hex[3 * 16 + 1];
        size_t shown = (rx_got < 16) ? rx_got : 16;
        size_t ho = 0;
        hex[0] = '\0';
        for (size_t i = 0; i < shown; i++) {
            ho += (size_t)snprintf(hex + ho, sizeof(hex) - ho, "%02X ", rx[i]);
        }
        ESP_LOGW(TAG, "unit=%u func=0x%02X failed (%s), %u byte(s) received: %s",
                 req[0], req[1], esp_err_to_name(result), (unsigned)rx_got, hex);
    } else if (unit != 0) {
        ESP_LOGD(TAG, "unit=%u func=0x%02X ok, %u byte(s)", req[0], req[1], (unsigned)rx_got);
    }
    return result;
}
