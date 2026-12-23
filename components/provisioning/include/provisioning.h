#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "config_store.h"

/*
 * Configuration web UI (and captive portal while the setup SoftAP is active).
 *
 *  - HTTP server on port 80 (listens on every interface):
 *      GET  /      setup page (WiFi + RS485 settings)
 *      GET  /scan  JSON array of nearby SSIDs
 *      POST /save  validate, store to NVS, then call on_saved
 *      every other path is 303-redirected to "/"
 *  - With captive_dns = true (SoftAP mode) additionally:
 *      wildcard DNS server: every A query is answered with the SoftAP IP,
 *      DHCP option 114 points clients at http://192.168.4.1.
 *
 * The same UI is served in station mode (captive_dns = false) at the adapter's
 * DHCP/static IP, so settings can be changed without factory resetting.
 */

/*
 * Invoked from the HTTP server task after the configuration was stored and the reply sent.
 *   cfg             : the newly stored configuration
 *   restart_required: true when the adapter must reboot (WiFi/static-IP changed, or the
 *                     portal was running in SoftAP mode); false when only RS485/gateway/
 *                     emulation settings changed and they can be applied live without
 *                     touching the WiFi connection.
 */
typedef void (*provisioning_saved_cb_t)(const app_config_t *cfg, bool restart_required);

esp_err_t provisioning_start(const app_config_t *current, provisioning_saved_cb_t on_saved,
                             bool captive_dns);
void provisioning_stop(void);
bool provisioning_is_running(void);
