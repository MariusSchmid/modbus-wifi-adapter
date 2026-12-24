#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/*
 * Byte-level UART wiring to a MAX485 (5 V part), ESP32-C6-Zero-M header pins:
 *   ESP32 TX  GPIO4 (left header)  -> MAX485 DI
 *   ESP32 RX  GPIO5 (left header)  <- MAX485 RO (through 10k/20k divider, 5 V -> 3.3 V)
 *   ESP32 RTS GPIO3 (left header)  -> MAX485 DE + RE (tied together, driven by UART RS485 mode)
 *
 * GPIO6 is only available as a rear solder pad on the ESP32-C6-Zero-M, so it is not used.
 */
#define RS485_UART_PORT  1
#define RS485_PIN_TX     4
#define RS485_PIN_RX     5
#define RS485_PIN_DE     3

#define RS485_RTU_MAX_FRAME 256

typedef struct {
    uint32_t baud;
    uint8_t  parity;     /* 0 = none, 1 = odd, 2 = even */
    uint8_t  stop_bits;  /* 1 or 2 */
    uint32_t timeout_ms; /* response timeout */
} rs485_config_t;

/* Standard Modbus CRC16 (poly 0xA001, init 0xFFFF). */
uint16_t rs485_crc16(const uint8_t *data, size_t len);

/* Install the UART driver and configure it with cfg (RS485 half-duplex, RTS = DE). */
esp_err_t rs485_init(const rs485_config_t *cfg);

/* Change baud rate / framing without reinstalling the driver. */
esp_err_t rs485_apply_config(const rs485_config_t *cfg);

/*
 * Perform one Modbus RTU transaction.
 *
 *   req/req_len : unit address + PDU (NO CRC; it is appended by this function)
 *   resp        : receives unit address + PDU of the reply (CRC stripped)
 *   resp_cap    : size of resp buffer (>= RS485_RTU_MAX_FRAME is safe)
 *   resp_len    : receives the length written to resp (0 for broadcast / no reply)
 *
 * Transactions are serialised internally with a mutex, so several TCP client tasks
 * may call this concurrently; at most one frame is ever on the RS485 bus.
 *
 * Returns:
 *   ESP_OK            reply received and CRC valid (or broadcast request sent)
 *   ESP_ERR_TIMEOUT   no (complete) reply within cfg.timeout_ms
 *   ESP_ERR_INVALID_CRC / ESP_ERR_INVALID_RESPONSE  malformed reply
 */
esp_err_t rs485_transact(const uint8_t *req, size_t req_len,
                         uint8_t *resp, size_t resp_cap, size_t *resp_len);
