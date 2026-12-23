#include "modbus_gateway.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "foxess_emulator.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "rs485.h"

static const char *TAG = "modbus_gw";

#define EXCEPTION_GATEWAY_TARGET_FAILED 0x0B
#define INTER_FRAME_GAP_MS              3

static app_config_t s_cfg;
static volatile bool s_running;
static int s_listen_fd = -1;
static TaskHandle_t s_listen_task;
static SemaphoreHandle_t s_clients_lock;
static int s_client_fds[MODBUS_GATEWAY_MAX_CLIENTS];

/* ------------------------------------------------------------------------- */
/* Socket helpers                                                            */
/* ------------------------------------------------------------------------- */

static int recv_all(int fd, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        int n = recv(fd, buf + got, len - got, 0);
        if (n == 0) {
            return 0; /* peer closed */
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        got += (size_t)n;
    }
    return 1;
}

static bool send_all(int fd, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static void client_register(int fd)
{
    xSemaphoreTake(s_clients_lock, portMAX_DELAY);
    for (int i = 0; i < MODBUS_GATEWAY_MAX_CLIENTS; i++) {
        if (s_client_fds[i] < 0) {
            s_client_fds[i] = fd;
            break;
        }
    }
    xSemaphoreGive(s_clients_lock);
}

static void client_unregister(int fd)
{
    xSemaphoreTake(s_clients_lock, portMAX_DELAY);
    for (int i = 0; i < MODBUS_GATEWAY_MAX_CLIENTS; i++) {
        if (s_client_fds[i] == fd) {
            s_client_fds[i] = -1;
        }
    }
    xSemaphoreGive(s_clients_lock);
}

static bool client_slot_available(void)
{
    bool free_slot = false;
    xSemaphoreTake(s_clients_lock, portMAX_DELAY);
    for (int i = 0; i < MODBUS_GATEWAY_MAX_CLIENTS; i++) {
        if (s_client_fds[i] < 0) {
            free_slot = true;
            break;
        }
    }
    xSemaphoreGive(s_clients_lock);
    return free_slot;
}

/* ------------------------------------------------------------------------- */
/* RTU bridge                                                                */
/* ------------------------------------------------------------------------- */

/*
 * Forward one request (unit + PDU) to the RS485 bus.
 * On success resp_pdu receives the response PDU (function byte first) and *resp_pdu_len
 * its length. Returns false on timeout / CRC error / filter rejection.
 */
static bool rtu_exchange(uint8_t unit, const uint8_t *pdu, size_t pdu_len,
                         uint8_t *resp_pdu, size_t *resp_pdu_len)
{
    if (pdu_len < 1 || pdu_len + 1 > RS485_RTU_MAX_FRAME - 2) {
        return false;
    }
    if (s_cfg.unit_filter_enabled && unit != 0 && unit != s_cfg.unit_filter_id) {
        ESP_LOGD(TAG, "unit %u rejected by filter (allowed: %u)", unit, s_cfg.unit_filter_id);
        return false;
    }

    if (s_cfg.emulate_foxess) {
        /* Bench-test mode: answer like a FoxESS H3 inverter, RS485 is not touched */
        *resp_pdu_len = 253;
        bool ok = foxess_emulator_handle(unit, pdu, pdu_len, resp_pdu, resp_pdu_len);
        ESP_LOGD(TAG, "emulator unit=%u func=0x%02X -> %u byte(s)", unit, pdu[0], (unsigned)*resp_pdu_len);
        return ok;
    }

    uint8_t req[RS485_RTU_MAX_FRAME];
    req[0] = unit;
    memcpy(req + 1, pdu, pdu_len);

    uint8_t resp[RS485_RTU_MAX_FRAME];
    size_t resp_len = 0;
    esp_err_t err = rs485_transact(req, pdu_len + 1, resp, sizeof(resp), &resp_len);
    /* Small silent interval so slaves see a proper frame gap before the next request */
    vTaskDelay(pdMS_TO_TICKS(INTER_FRAME_GAP_MS));

    if (err != ESP_OK) {
        ESP_LOGD(TAG, "RTU unit %u func 0x%02X: %s", unit, pdu[0], esp_err_to_name(err));
        return false;
    }
    if (resp_len < 2 || resp[0] != unit) {
        return false;
    }
    size_t len = resp_len - 1; /* strip unit address, keep PDU */
    if (len > *resp_pdu_len) {
        return false;
    }
    memcpy(resp_pdu, resp + 1, len);
    *resp_pdu_len = len;
    return true;
}

static void send_exception_tcp(int fd, uint16_t tid, uint8_t unit, uint8_t func, uint8_t code)
{
    uint8_t frame[9];
    frame[0] = (uint8_t)(tid >> 8);
    frame[1] = (uint8_t)(tid & 0xFF);
    frame[2] = 0x00;
    frame[3] = 0x00;
    frame[4] = 0x00;
    frame[5] = 0x03; /* unit + func + code */
    frame[6] = unit;
    frame[7] = (uint8_t)(func | 0x80);
    frame[8] = code;
    send_all(fd, frame, sizeof(frame));
}

/* ------------------------------------------------------------------------- */
/* Client handling: Modbus TCP (MBAP)                                        */
/* ------------------------------------------------------------------------- */

static void serve_modbus_tcp(int fd)
{
    uint8_t pdu[253];
    uint8_t resp_pdu[253];

    while (s_running) {
        uint8_t hdr[7];
        int r = recv_all(fd, hdr, sizeof(hdr));
        if (r <= 0) {
            break;
        }
        uint16_t tid = ((uint16_t)hdr[0] << 8) | hdr[1];
        uint16_t pid = ((uint16_t)hdr[2] << 8) | hdr[3];
        uint16_t mlen = ((uint16_t)hdr[4] << 8) | hdr[5];
        uint8_t unit = hdr[6];

        if (pid != 0 || mlen < 2 || mlen > 254) {
            ESP_LOGW(TAG, "invalid MBAP header (pid=%u len=%u), closing client", pid, mlen);
            break;
        }
        size_t pdu_len = (size_t)mlen - 1;
        if (recv_all(fd, pdu, pdu_len) <= 0) {
            break;
        }

        if (unit == 0) {
            /* Broadcast: forward, no response on Modbus TCP */
            size_t dummy_len = sizeof(resp_pdu);
            rtu_exchange(0, pdu, pdu_len, resp_pdu, &dummy_len);
            continue;
        }

        size_t resp_len = sizeof(resp_pdu);
        bool ok = rtu_exchange(unit, pdu, pdu_len, resp_pdu, &resp_len);
        if (!ok) {
            send_exception_tcp(fd, tid, unit, pdu[0], EXCEPTION_GATEWAY_TARGET_FAILED);
            continue;
        }

        uint8_t frame[7 + 253];
        frame[0] = (uint8_t)(tid >> 8);
        frame[1] = (uint8_t)(tid & 0xFF);
        frame[2] = 0x00;
        frame[3] = 0x00;
        frame[4] = (uint8_t)((resp_len + 1) >> 8);
        frame[5] = (uint8_t)((resp_len + 1) & 0xFF);
        frame[6] = unit;
        memcpy(frame + 7, resp_pdu, resp_len);
        if (!send_all(fd, frame, 7 + resp_len)) {
            break;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Client handling: RTU over TCP (raw RTU frames, no MBAP)                   */
/* ------------------------------------------------------------------------- */

static void serve_rtu_over_tcp(int fd)
{
    uint8_t frame[RS485_RTU_MAX_FRAME];
    uint8_t resp[RS485_RTU_MAX_FRAME];

    while (s_running) {
        /* Every RTU request starts with unit + function */
        uint8_t head[2];
        if (recv_all(fd, head, 2) <= 0) {
            break;
        }
        uint8_t unit = head[0];
        uint8_t func = head[1];
        size_t total = 0; /* whole RTU frame including CRC */
        size_t have = 2;

        if (func >= 0x01 && func <= 0x06) {
            total = 8; /* unit func addr(2) value(2) crc(2) */
        } else if (func == 0x0F || func == 0x10) {
            /* unit func start(2) qty(2) bytecount data(n) crc(2) */
            if (recv_all(fd, frame + have, 5) <= 0) {
                break;
            }
            have += 5;
            uint8_t byte_count = frame[6];
            total = 9 + (size_t)byte_count;
            if (total > sizeof(frame)) {
                break;
            }
        } else {
            ESP_LOGW(TAG, "unsupported RTU-over-TCP function 0x%02X, closing client", func);
            break;
        }

        if (have < total) {
            if (recv_all(fd, frame + have, total - have) <= 0) {
                break;
            }
        }

        /* frame[0..total-3] is unit + PDU (CRC is the last two bytes) */
        size_t req_len = total - 2;
        size_t resp_len = 0;
        esp_err_t err = rs485_transact(frame, req_len, resp, sizeof(resp), &resp_len);
        vTaskDelay(pdMS_TO_TICKS(INTER_FRAME_GAP_MS));
        if (unit == 0) {
            continue; /* broadcast: no reply */
        }
        if (err != ESP_OK) {
            /* Build an exception frame: unit, func|0x80, 0x0B, CRC */
            resp[0] = unit;
            resp[1] = (uint8_t)(func | 0x80);
            resp[2] = EXCEPTION_GATEWAY_TARGET_FAILED;
            resp_len = 3;
        }
        uint16_t crc = rs485_crc16(resp, resp_len);
        resp[resp_len++] = (uint8_t)(crc & 0xFF);
        resp[resp_len++] = (uint8_t)(crc >> 8);
        if (!send_all(fd, resp, resp_len)) {
            break;
        }
    }
}

static void client_task(void *arg)
{
    int fd = (int)(intptr_t)arg;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &peer_len) == 0) {
        ESP_LOGI(TAG, "client %s:%u connected", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
    }

    if (s_cfg.protocol == GW_PROTOCOL_RTU_OVER_TCP) {
        serve_rtu_over_tcp(fd);
    } else {
        serve_modbus_tcp(fd);
    }

    ESP_LOGI(TAG, "client disconnected");
    client_unregister(fd);
    shutdown(fd, SHUT_RDWR);
    close(fd);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------- */
/* Listener                                                                  */
/* ------------------------------------------------------------------------- */

static void listener_task(void *arg)
{
    (void)arg;
    while (s_running) {
        if (s_listen_fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s_listen_fd, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 500000};
        int sel = select(s_listen_fd + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0 || !FD_ISSET(s_listen_fd, &rfds)) {
            continue;
        }
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int fd = accept(s_listen_fd, (struct sockaddr *)&peer, &peer_len);
        if (fd < 0) {
            continue;
        }
        if (!client_slot_available()) {
            ESP_LOGW(TAG, "too many clients, rejecting connection");
            close(fd);
            continue;
        }
        client_register(fd);
        if (xTaskCreate(client_task, "mb_client", 6144, (void *)(intptr_t)fd, 6, NULL) != pdPASS) {
            ESP_LOGE(TAG, "failed to create client task");
            client_unregister(fd);
            close(fd);
        }
    }

    /* Cleanup on stop */
    if (s_listen_fd >= 0) {
        close(s_listen_fd);
        s_listen_fd = -1;
    }
    s_listen_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t modbus_gateway_start(const app_config_t *cfg)
{
    if (s_running || cfg == NULL) {
        return (cfg == NULL) ? ESP_ERR_INVALID_ARG : ESP_OK;
    }
    s_cfg = *cfg;

    if (s_clients_lock == NULL) {
        s_clients_lock = xSemaphoreCreateMutex();
        if (s_clients_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    for (int i = 0; i < MODBUS_GATEWAY_MAX_CLIENTS; i++) {
        s_client_fds[i] = -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
        return ESP_FAIL;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(MODBUS_GATEWAY_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind(:%d) failed: errno %d", MODBUS_GATEWAY_PORT, errno);
        close(fd);
        return ESP_FAIL;
    }
    if (listen(fd, MODBUS_GATEWAY_MAX_CLIENTS) < 0) {
        ESP_LOGE(TAG, "listen() failed: errno %d", errno);
        close(fd);
        return ESP_FAIL;
    }

    s_listen_fd = fd;
    s_running = true;
    if (xTaskCreate(listener_task, "mb_listen", 4096, NULL, 7, &s_listen_task) != pdPASS) {
        s_running = false;
        close(fd);
        s_listen_fd = -1;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Modbus %s gateway listening on port %d%s",
             (s_cfg.protocol == GW_PROTOCOL_RTU_OVER_TCP) ? "RTU-over-TCP" : "TCP",
             MODBUS_GATEWAY_PORT,
             s_cfg.emulate_foxess ? " [EMULATION: FoxESS H3-10.0-E, RS485 ignored]" : "");
    return ESP_OK;
}

void modbus_gateway_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;

    if (s_listen_fd >= 0) {
        shutdown(s_listen_fd, SHUT_RDWR);
    }
    xSemaphoreTake(s_clients_lock, portMAX_DELAY);
    for (int i = 0; i < MODBUS_GATEWAY_MAX_CLIENTS; i++) {
        if (s_client_fds[i] >= 0) {
            shutdown(s_client_fds[i], SHUT_RDWR);
        }
    }
    xSemaphoreGive(s_clients_lock);

    /* Give the tasks a moment to exit their recv()/select() loops */
    for (int i = 0; i < 50 && s_listen_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGI(TAG, "Modbus gateway stopped");
}

bool modbus_gateway_is_running(void)
{
    return s_running;
}
