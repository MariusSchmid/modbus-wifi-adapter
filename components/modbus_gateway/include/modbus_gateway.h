#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "config_store.h"

/*
 * Modbus TCP -> Modbus RTU gateway.
 *
 * Listens on TCP port 502 for up to MODBUS_GATEWAY_MAX_CLIENTS simultaneous clients and
 * forwards every request to the RS485 bus (serialised, one RTU transaction at a time).
 *
 *  - cfg->protocol == GW_PROTOCOL_MODBUS_TCP   : MBAP framing (foxess_modbus "TCP")
 *  - cfg->protocol == GW_PROTOCOL_RTU_OVER_TCP : raw RTU frames over TCP
 *
 * The unit ID of each request is passed through unchanged. If cfg->unit_filter_enabled is
 * set, requests for other unit IDs are answered with exception 0x0B (gateway target failed
 * to respond). When the RTU side does not answer in time, exception 0x0B is returned too.
 */

#define MODBUS_GATEWAY_PORT        502
#define MODBUS_GATEWAY_MAX_CLIENTS 4

/* Start the gateway (no-op if already running). cfg is copied internally. */
esp_err_t modbus_gateway_start(const app_config_t *cfg);

/* Stop listening and close all client connections. */
void modbus_gateway_stop(void);

/* True while the listener is active. */
bool modbus_gateway_is_running(void);
