#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Bench-test emulator for a FoxESS H3-10.0-E inverter (Modbus RTU slave).
 *
 * Implements the register subset of the "FOX Inverter Modbus definition V1.02.00.00"
 * (document V1.05.03.00, 2025-01-15) that nathanmarlor/foxess_modbus needs to
 * autodetect and poll an H3 inverter:
 *
 *   30000..30015  holding  model name " H3-10.0-E" (one ASCII char per register)
 *   39000..39423  holding  protocol version, identity, live PV/grid/battery/load data
 *   31024..31135  holding  battery/BMS block (SoC, voltage, current, temperature, ...)
 *
 * Any other holding/input register reads as 0; writes (FC6/FC16) are stored so that
 * settings such as charge periods read back correctly.
 *
 * Supported function codes: 0x03, 0x04, 0x06, 0x10. Other functions return Modbus
 * exception 0x01 (illegal function); bad start/count returns exception 0x02.
 */

/* Reset the register file to the simulated inverter's power-on state. */
void foxess_emulator_init(void);

/*
 * Handle one Modbus request.
 *   req/req_len : PDU (function code first, no unit address)
 *   resp        : receives the response PDU (function code first; including exceptions)
 *   resp_len    : receives the response PDU length
 * Returns true when a response was produced. (Always true for valid-length PDUs.)
 */
bool foxess_emulator_handle(uint8_t unit, const uint8_t *req, size_t req_len,
                            uint8_t *resp, size_t *resp_len);
