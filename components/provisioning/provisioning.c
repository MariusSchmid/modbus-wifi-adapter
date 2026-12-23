#include "provisioning.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "wifi_manager.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "sdkconfig.h"

static const char *TAG = "provisioning";

#define DNS_PORT        53
#define HTTP_PORT       80
#define FORM_MAX_LEN    1024
#define PAGE_MAX_LEN    8192

static httpd_handle_t s_httpd;
static TaskHandle_t s_dns_task;
static volatile bool s_running;
static provisioning_saved_cb_t s_saved_cb;
static app_config_t s_current;
static bool s_captive_mode;
static uint32_t s_ap_ip; /* network byte order */
static const char *s_ap_ip_str = "192.168.4.1";
static int s_dns_sock = -1;

/* ------------------------------------------------------------------------- */
/* Small string helpers                                                      */
/* ------------------------------------------------------------------------- */

static void appendf(char *buf, size_t cap, size_t *off, const char *fmt, ...)
{
    if (*off >= cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t add = (size_t)n;
        /* If truncated, clamp to the buffer end (vsnprintf already null-terminated) */
        *off = (*off + add < cap) ? (*off + add) : (cap - 1);
    }
}

static void html_escape(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    for (const char *p = src; p != NULL && *p != '\0' && o + 1 < cap; p++) {
        const char *rep = NULL;
        switch (*p) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default: break;
        }
        if (rep != NULL) {
            size_t rl = strlen(rep);
            if (o + rl + 1 > cap) {
                break;
            }
            memcpy(dst + o, rep, rl);
            o += rl;
        } else if (o + 2 <= cap) {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s)
{
    char *o = s;
    for (char *p = s; *p != '\0'; p++) {
        if (*p == '+') {
            *o++ = ' ';
        } else if (*p == '%' && p[1] != '\0' && p[2] != '\0') {
            int hi = hex_val(p[1]);
            int lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                *o++ = (char)((hi << 4) | lo);
                p += 2;
            } else {
                *o++ = *p;
            }
        } else {
            *o++ = *p;
        }
    }
    *o = '\0';
}

/* Extract a urlencoded field value from body. Returns true if the key was present. */
static bool form_get(const char *body, const char *key, char *out, size_t out_cap)
{
    size_t key_len = strlen(key);
    const char *p = body;
    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t pair_len = amp ? (size_t)(amp - p) : strlen(p);
        if (pair_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            size_t val_len = pair_len - key_len - 1;
            if (val_len >= out_cap) {
                val_len = out_cap - 1;
            }
            memcpy(out, p + key_len + 1, val_len);
            out[val_len] = '\0';
            url_decode(out);
            return true;
        }
        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }
    if (out_cap > 0) {
        out[0] = '\0';
    }
    return false;
}

/* ------------------------------------------------------------------------- */
/* Captive portal: DNS server (all names -> AP IP)                           */
/* ------------------------------------------------------------------------- */

static void dns_handle_query(int sock, const uint8_t *req, int req_len,
                             const struct sockaddr_in *from, socklen_t from_len)
{
    if (req_len < 12) {
        return;
    }

    /* Find the end of the question name */
    int pos = 12;
    while (pos < req_len && req[pos] != 0) {
        if ((req[pos] & 0xC0) == 0xC0) {
            pos += 2;
            break;
        }
        int label_len = req[pos];
        if (label_len > 63) {
            return;
        }
        pos += 1 + label_len;
    }
    if (pos >= req_len) {
        return;
    }
    if (req[pos] == 0) {
        pos += 1;
    }
    if (pos + 4 > req_len) {
        return;
    }
    int qtype = (req[pos] << 8) | req[pos + 1];
    int qend = pos + 4;
    if (qend > req_len || qend > 512) {
        return;
    }

    uint8_t resp[512];
    memset(resp, 0, sizeof(resp));

    /* Header: same ID, QR=1, RD copied, RA=1, 1 question */
    resp[0] = req[0];
    resp[1] = req[1];
    resp[2] = (uint8_t)(0x80 | ((req[2] & 0x01) ? 0x01 : 0x00));
    resp[3] = 0x80;
    resp[4] = 0x00;
    resp[5] = 0x01; /* QDCOUNT = 1 */
    (void)qtype;
    resp[6] = 0x00;
    resp[7] = 0x01; /* ANCOUNT: every name (A, AAAA, ANY, ...) resolves to the AP IPv4 */
    uint8_t *name = resp + 12;
    memcpy(name, req + 12, (size_t)(qend - 12));

    size_t off = (size_t)qend;
    /* Answer: pointer to question name, type A, class IN, TTL 60, 4 byte IP */
    resp[off++] = 0xC0;
    resp[off++] = 0x0C;
    resp[off++] = 0x00;
    resp[off++] = 0x01;
    resp[off++] = 0x00;
    resp[off++] = 0x01;
    resp[off++] = 0x00;
    resp[off++] = 0x00;
    resp[off++] = 0x00;
    resp[off++] = 60;
    resp[off++] = 0x00;
    resp[off++] = 0x04;
    memcpy(resp + off, &s_ap_ip, 4);
    off += 4;

    sendto(sock, resp, off, 0, (const struct sockaddr *)from, from_len);
}

static void dns_task(void *arg)
{
    (void)arg;
    uint8_t buf[512];

    while (s_running) {
        if (s_dns_sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s_dns_sock, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
        int sel = select(s_dns_sock + 1, &rfds, NULL, NULL, &tv);
        if (sel <= 0 || !FD_ISSET(s_dns_sock, &rfds)) {
            continue;
        }
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int n = recvfrom(s_dns_sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (n > 0) {
            dns_handle_query(s_dns_sock, buf, n, &from, from_len);
        }
    }
    vTaskDelete(NULL);
}

static int dns_server_start(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket failed: errno %d", errno);
        return -1;
    }
    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed: errno %d", errno);
        close(sock);
        return -1;
    }
    return sock;
}

/* ------------------------------------------------------------------------- */
/* Portal HTML                                                               */
/* ------------------------------------------------------------------------- */

static const char *baud_options[] = {"9600", "19200", "38400", "57600", "115200"};

static void append_options(char *buf, size_t cap, size_t *off,
                           const char *const *values, const char *const *labels,
                           int count, const char *selected_value)
{
    for (int i = 0; i < count; i++) {
        appendf(buf, cap, off, "<option value=\"%s\"%s>%s</option>",
                values[i],
                (strcmp(values[i], selected_value) == 0) ? " selected" : "",
                labels[i]);
    }
}

static void build_portal_page(char *page, size_t cap, const app_config_t *cfg)
{
    size_t off = 0;
    char ssid_esc[128];
    html_escape(ssid_esc, sizeof(ssid_esc), cfg->wifi_ssid);

    char baud_sel[16];
    snprintf(baud_sel, sizeof(baud_sel), "%lu", (unsigned long)cfg->baud);
    char parity_sel[4];
    snprintf(parity_sel, sizeof(parity_sel), "%u", cfg->parity);
    char stop_sel[4];
    snprintf(stop_sel, sizeof(stop_sel), "%u", cfg->stop_bits);
    char proto_sel[4];
    snprintf(proto_sel, sizeof(proto_sel), "%u", cfg->protocol);

    static const char *const parity_vals[] = {"0", "1", "2"};
    static const char *const parity_lbls[] = {"None (N)", "Odd (O)", "Even (E)"};
    static const char *const stop_vals[] = {"1", "2"};
    static const char *const stop_lbls[] = {"1", "2"};
    static const char *const proto_vals[] = {"0", "1"};
    static const char *const proto_lbls[] = {"Modbus TCP (port 502)", "RTU over TCP (port 502)"};
    static const char *const baud_lbls[] = {"9600", "19200", "38400", "57600", "115200"};
    static const char *const baud_vals[] = {"9600", "19200", "38400", "57600", "115200"};

    appendf(page, cap, &off,
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Modbus WiFi Adapter Setup</title><style>"
        "body{font-family:system-ui,-apple-system,Segoe UI,Roboto,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:16px}"
        ".card{max-width:560px;margin:0 auto;background:#1e293b;border-radius:14px;padding:20px;box-shadow:0 6px 20px rgba(0,0,0,.45)}"
        "h1{font-size:1.2rem;margin:0 0 6px}h2{font-size:.95rem;margin:22px 0 4px;color:#93c5fd;text-transform:uppercase;letter-spacing:.04em}"
        "form{display:flex;flex-direction:column;gap:4px}"
        "label{display:flex;flex-direction:column;gap:4px;margin-top:10px;font-size:.88rem;color:#cbd5e1}"
        "input[type=text],input[type=password],input[type=number],select{box-sizing:border-box;align-self:stretch;background:#0f172a;color:#f1f5f9;border:1px solid #334155;border-radius:8px;padding:10px 12px;font-size:1rem}"
        ".row{display:grid;grid-template-columns:1fr 1fr;gap:10px}"
        ".check{flex-direction:row;align-items:center;gap:8px}"
        "button{margin-top:18px;background:#2563eb;color:#fff;border:0;border-radius:8px;padding:12px;font-size:1rem;font-weight:600;cursor:pointer}"
        "button.scan{background:#334155;margin-top:8px;padding:9px;font-weight:500}"
        ".hint{font-size:.78rem;color:#94a3b8;margin:4px 0 0}"
        "footer{margin-top:14px;font-size:.75rem;color:#64748b;text-align:center}"
        "</style></head><body><div class=\"card\">"
        "<h1>Modbus RS485 &rarr; WiFi Adapter</h1>"
        "<div class=\"hint\">ESP32-C6 setup portal</div>"
        "<form method=\"POST\" action=\"/save\">"
        "<h2>WiFi network</h2>"
        "<label>Network name (SSID)<input type=\"text\" name=\"ssid\" list=\"nets\" maxlength=\"32\" value=\"%s\" required></label>"
        "<datalist id=\"nets\"></datalist>"
        "<button type=\"button\" class=\"scan\" onclick=\"scan()\">Scan for networks</button>"
        "<div class=\"hint\" id=\"scanmsg\">Tap Scan to list nearby WiFi networks.</div>"
        "<label>Password<input type=\"password\" name=\"pass\" maxlength=\"64\" placeholder=\"leave empty to keep the current password\"></label>"
        "<label class=\"check\"><input type=\"checkbox\" name=\"open_net\" value=\"1\">Open network (no WiFi password)</label>"
        "<div class=\"hint\">Stored in flash; after saving the adapter connects automatically on every boot.</div>"
        "<h2>RS485 / Modbus</h2>"
        "<div class=\"row\">"
        "<label>Baud rate<select name=\"baud\">", ssid_esc);
    append_options(page, cap, &off, baud_vals, baud_lbls, 5, baud_sel);
    appendf(page, cap, &off, "</select></label><label>Parity<select name=\"parity\">");
    append_options(page, cap, &off, parity_vals, parity_lbls, 3, parity_sel);
    appendf(page, cap, &off, "</select></label></div><div class=\"row\"><label>Stop bits<select name=\"stop\">");
    append_options(page, cap, &off, stop_vals, stop_lbls, 2, stop_sel);
    appendf(page, cap, &off,
        "</select></label><label>Response timeout (ms)"
        "<input type=\"number\" name=\"timeout\" min=\"100\" max=\"5000\" step=\"50\" value=\"%u\"></label></div>"
        "<label>Gateway protocol<select name=\"protocol\">",
        (unsigned)cfg->rtu_timeout_ms);
    append_options(page, cap, &off, proto_vals, proto_lbls, 2, proto_sel);
    appendf(page, cap, &off,
        "</select></label>"
        "<label class=\"check\"><input type=\"checkbox\" name=\"unit_filter\" value=\"1\"%s>"
        "Only answer one unit (slave) ID</label>"
        "<label>Allowed unit ID (1-247)<input type=\"number\" name=\"unit_id\" min=\"1\" max=\"247\" value=\"%u\"></label>"
        "<div class=\"hint\">Leave the filter off so Modbus clients (e.g. foxess_modbus autodetect) can use any unit ID.</div>"
        "<h2>IP address (station mode)</h2>"
        "<label class=\"check\"><input type=\"checkbox\" name=\"static_enabled\" value=\"1\"%s>"
        "Use a static IP address (otherwise DHCP)</label>"
        "<div class=\"row\">"
        "<label>IP address<input type=\"text\" name=\"static_ip\" maxlength=\"15\" value=\"%s\"></label>"
        "<label>Netmask<input type=\"text\" name=\"netmask\" maxlength=\"15\" value=\"%s\"></label></div>"
        "<label>Gateway<input type=\"text\" name=\"gateway\" maxlength=\"15\" value=\"%s\"></label>"
        "<h2>Bench test</h2>"
        "<label class=\"check\"><input type=\"checkbox\" name=\"emulate\" value=\"1\"%s>"
        "Emulate a FoxESS H3-10.0-E inverter (ignore RS485)</label>"
        "<div class=\"hint\">The adapter answers Modbus TCP/RTU-over-TCP itself with simulated "
        "FoxESS register values, so Home Assistant / foxess_modbus can be tested without "
        "an inverter or RS485 wiring. Uncheck for normal operation.</div>"
        "<button type=\"submit\">Save and connect</button>"
        "</form>"
        "<footer>Hold the button for 5 seconds to erase all settings and return to this portal.</footer>"
        "</div><script>"
        "async function scan(){"
        "const m=document.getElementById('scanmsg');m.textContent='Scanning...';"
        "try{const r=await fetch('/scan');if(!r.ok)throw new Error(r.status);"
        "const a=await r.json();const d=document.getElementById('nets');d.innerHTML='';"
        "a.forEach(s=>{const o=document.createElement('option');o.value=s;d.appendChild(o);});"
        "m.textContent=a.length+' network(s) found - pick one above or type the SSID.';"
        "}catch(e){m.textContent='Scan failed, try again.';}}"
        "</script></body></html>",
        cfg->unit_filter_enabled ? " checked" : "",
        (unsigned)cfg->unit_filter_id,
        cfg->static_ip_enabled ? " checked" : "",
        cfg->static_ip, cfg->netmask, cfg->gateway,
        cfg->emulate_foxess ? " checked" : "");
}

/* ------------------------------------------------------------------------- */
/* HTTP handlers                                                             */
/* ------------------------------------------------------------------------- */

static esp_err_t send_page(httpd_req_t *req, const char *status, const char *html)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t get_root_handler(httpd_req_t *req)
{
    char *page = malloc(PAGE_MAX_LEN);
    if (page == NULL) {
        return httpd_resp_send_500(req);
    }
    build_portal_page(page, PAGE_MAX_LEN, &s_current);
    esp_err_t err = send_page(req, "200 OK", page);
    free(page);
    return err;
}

static void json_escape(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p != '\0' && o + 7 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            dst[o++] = '\\';
            dst[o++] = (char)*p;
        } else if (*p < 0x20) {
            o += (size_t)snprintf(dst + o, cap - o, "\\u%04x", *p);
        } else {
            dst[o++] = (char)*p;
        }
    }
    dst[o] = '\0';
}

static esp_err_t get_scan_handler(httpd_req_t *req)
{
    wifi_ap_record_t *records = NULL;
    uint16_t count = 0;
    esp_err_t err = wifi_manager_scan(&records, &count);

    char *json = malloc(2048);
    if (json == NULL) {
        return httpd_resp_send_500(req);
    }
    size_t off = 0;
    appendf(json, 2048, &off, "[");
    if (err == ESP_OK && records != NULL) {
        const char *last = NULL;
        for (uint16_t i = 0; i < count; i++) {
            const char *ssid = (const char *)records[i].ssid;
            if (ssid[0] == '\0') {
                continue;
            }
            if (last != NULL && strcmp(last, ssid) == 0) {
                continue;
            }
            char esc[128];
            json_escape(esc, sizeof(esc), ssid);
            appendf(json, 2048, &off, "%s\"%s\"", (off > 1) ? "," : "", esc);
            last = ssid;
        }
    }
    appendf(json, 2048, &off, "]");
    free(records);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t send_err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return send_err;
}

static bool parse_u32(const char *s, uint32_t min, uint32_t max, uint32_t *out)
{
    if (s == NULL || *s == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < min || v > max) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

static bool valid_ipv4(const char *s, char *out, size_t out_cap)
{
    esp_ip4_addr_t addr;
    if (s == NULL || s[0] == '\0' || esp_netif_str_to_ip4(s, &addr) != ESP_OK) {
        return false;
    }
    strlcpy(out, s, out_cap);
    return true;
}

static esp_err_t post_save_handler(httpd_req_t *req)
{
    char body[FORM_MAX_LEN];
    size_t total = req->content_len;
    if (total == 0 || total >= sizeof(body)) {
        return send_page(req, "400 Bad Request",
                         "<html><body><h2>Request too large</h2><a href=\"/\">Back</a></body></html>");
    }
    size_t got = 0;
    while (got < total) {
        int r = httpd_req_recv(req, body + got, total - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    body[got] = '\0';

    app_config_t cfg = s_current;
    char val[128];
    char errmsg[160] = "";

    if (!form_get(body, "ssid", val, sizeof(val)) || val[0] == '\0' || strlen(val) > 32) {
        snprintf(errmsg, sizeof(errmsg), "SSID must be 1 to 32 characters.");
    } else {
        strlcpy(cfg.wifi_ssid, val, sizeof(cfg.wifi_ssid));
    }

    if (errmsg[0] == '\0') {
        bool open_net = form_get(body, "open_net", val, sizeof(val));
        if (form_get(body, "pass", val, sizeof(val)) && !open_net && val[0] != '\0') {
            size_t plen = strlen(val);
            if (plen > 64) {
                snprintf(errmsg, sizeof(errmsg), "WiFi password is too long (max 64 characters).");
            } else if (plen < 8) {
                snprintf(errmsg, sizeof(errmsg), "WiFi password must be at least 8 characters (or tick 'Open network').");
            } else {
                strlcpy(cfg.wifi_pass, val, sizeof(cfg.wifi_pass));
            }
        } else if (open_net) {
            /* Explicitly requested an open network: drop the stored password */
            cfg.wifi_pass[0] = '\0';
        }
        /* Empty password without "Open network": keep the stored password */
    }

    uint32_t num = 0;
    if (errmsg[0] == '\0') {
        bool baud_ok = false;
        if (form_get(body, "baud", val, sizeof(val))) {
            for (size_t i = 0; i < sizeof(baud_options) / sizeof(baud_options[0]); i++) {
                if (strcmp(val, baud_options[i]) == 0) {
                    baud_ok = true;
                    break;
                }
            }
            if (baud_ok) {
                cfg.baud = (uint32_t)strtoul(val, NULL, 10);
            }
        }
        if (!baud_ok) {
            snprintf(errmsg, sizeof(errmsg), "Baud rate must be 9600, 19200, 38400, 57600 or 115200.");
        }
    }
    if (errmsg[0] == '\0') {
        if (!form_get(body, "parity", val, sizeof(val)) || !parse_u32(val, 0, 2, &num)) {
            snprintf(errmsg, sizeof(errmsg), "Invalid parity selection.");
        } else {
            cfg.parity = (uint8_t)num;
        }
    }
    if (errmsg[0] == '\0') {
        if (!form_get(body, "stop", val, sizeof(val)) || !parse_u32(val, 1, 2, &num)) {
            snprintf(errmsg, sizeof(errmsg), "Stop bits must be 1 or 2.");
        } else {
            cfg.stop_bits = (uint8_t)num;
        }
    }
    if (errmsg[0] == '\0') {
        if (!form_get(body, "timeout", val, sizeof(val)) || !parse_u32(val, 100, 5000, &num)) {
            snprintf(errmsg, sizeof(errmsg), "Response timeout must be between 100 and 5000 ms.");
        } else {
            cfg.rtu_timeout_ms = (uint16_t)num;
        }
    }
    if (errmsg[0] == '\0') {
        if (!form_get(body, "protocol", val, sizeof(val)) || !parse_u32(val, 0, 1, &num)) {
            snprintf(errmsg, sizeof(errmsg), "Invalid gateway protocol.");
        } else {
            cfg.protocol = (uint8_t)num;
        }
    }
    if (errmsg[0] == '\0') {
        cfg.emulate_foxess = form_get(body, "emulate", val, sizeof(val)) ? 1 : 0;
    }
    if (errmsg[0] == '\0') {
        cfg.unit_filter_enabled = form_get(body, "unit_filter", val, sizeof(val)) ? 1 : 0;
        if (!form_get(body, "unit_id", val, sizeof(val)) || !parse_u32(val, 1, 247, &num)) {
            snprintf(errmsg, sizeof(errmsg), "Unit ID must be between 1 and 247.");
        } else {
            cfg.unit_filter_id = (uint8_t)num;
        }
    }
    if (errmsg[0] == '\0') {
        cfg.static_ip_enabled = form_get(body, "static_enabled", val, sizeof(val)) ? 1 : 0;
        if (cfg.static_ip_enabled) {
            char ip[CONFIG_STORE_IP_MAX], mask[CONFIG_STORE_IP_MAX], gw[CONFIG_STORE_IP_MAX];
            bool ok = form_get(body, "static_ip", ip, sizeof(ip)) && valid_ipv4(ip, cfg.static_ip, sizeof(cfg.static_ip));
            ok = ok && form_get(body, "netmask", mask, sizeof(mask)) && valid_ipv4(mask, cfg.netmask, sizeof(cfg.netmask));
            ok = ok && form_get(body, "gateway", gw, sizeof(gw)) && valid_ipv4(gw, cfg.gateway, sizeof(cfg.gateway));
            if (!ok) {
                snprintf(errmsg, sizeof(errmsg), "Static IP, netmask and gateway must be valid IPv4 addresses.");
            }
        } else {
            /* Keep values as typed (if valid) so they are still shown after re-opening the portal */
            if (form_get(body, "static_ip", val, sizeof(val))) {
                valid_ipv4(val, cfg.static_ip, sizeof(cfg.static_ip));
            }
            if (form_get(body, "netmask", val, sizeof(val))) {
                valid_ipv4(val, cfg.netmask, sizeof(cfg.netmask));
            }
            if (form_get(body, "gateway", val, sizeof(val))) {
                valid_ipv4(val, cfg.gateway, sizeof(cfg.gateway));
            }
        }
    }

    if (errmsg[0] != '\0') {
        char page[1024];
        char esc[200];
        html_escape(esc, sizeof(esc), errmsg);
        snprintf(page, sizeof(page),
                 "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
                 "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                 "<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:24px}"
                 "a{color:#93c5fd}</style></head><body><h2>Settings not saved</h2><p>%s</p>"
                 "<p><a href=\"/\">Go back</a></p></body></html>", esc);
        return send_page(req, "400 Bad Request", page);
    }

    /* Only WiFi / static-IP changes need a reboot (and any save made through the SoftAP
     * portal, because the device has to switch to station mode afterwards). RS485, protocol,
     * unit filter and emulation changes are applied live without touching the WiFi link. */
    bool wifi_changed = (strcmp(cfg.wifi_ssid, s_current.wifi_ssid) != 0) ||
                        (strcmp(cfg.wifi_pass, s_current.wifi_pass) != 0) ||
                        (cfg.static_ip_enabled != s_current.static_ip_enabled) ||
                        (cfg.static_ip_enabled &&
                         (strcmp(cfg.static_ip, s_current.static_ip) != 0 ||
                          strcmp(cfg.netmask, s_current.netmask) != 0 ||
                          strcmp(cfg.gateway, s_current.gateway) != 0));
    bool restart_required = wifi_changed || s_captive_mode;

    esp_err_t err = config_store_save(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save configuration: %s", esp_err_to_name(err));
        return send_page(req, "500 Internal Server Error",
                         "<html><body><h2>Failed to save settings</h2><p><a href=\"/\">Go back</a></p></body></html>");
    }
    s_current = cfg;

    char page[1024];
    if (restart_required) {
        const char *ok_page =
            "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:24px}"
            "h2{color:#86efac}</style></head><body>"
            "<h2>Settings saved</h2>"
            "<p>The adapter is restarting and connecting to WiFi <b>"
            "\x01</b>.</p>"
            "<p>Once it is connected the Modbus gateway is available on port 502 and this "
            "configuration page stays reachable at the adapter's IP address. If the connection "
            "fails, the setup network (ModbusAdapter-XXXX) comes back after about 60 seconds.</p>"
            "<p>You can close this page now.</p></body></html>";
        /* Insert the (escaped) SSID */
        char ssid_esc[128];
        html_escape(ssid_esc, sizeof(ssid_esc), cfg.wifi_ssid);
        const char *placeholder = strstr(ok_page, "\x01");
        size_t prefix_len = placeholder ? (size_t)(placeholder - ok_page) : strlen(ok_page);
        snprintf(page, sizeof(page), "%.*s%s%s", (int)prefix_len, ok_page, ssid_esc,
                 placeholder ? placeholder + 1 : "");
    } else {
        snprintf(page, sizeof(page),
                 "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
                 "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                 "<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;padding:24px}"
                 "h2{color:#86efac}a{color:#93c5fd}</style></head><body>"
                 "<h2>Settings saved and applied</h2>"
                 "<p>RS485, protocol and emulation settings were applied and the Modbus gateway "
                 "was restarted. The WiFi connection was kept.</p>"
                 "<p><a href=\"/\">Back to settings</a></p></body></html>");
    }
    esp_err_t send_err = send_page(req, "200 OK", page);
    if (s_saved_cb != NULL) {
        s_saved_cb(&s_current, restart_required);
    }
    return send_err;
}

static esp_err_t http_404_handler(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    /* iOS needs a body with the redirect to detect the captive portal */
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, "<html><body>Redirecting to <a href=\"/\">setup</a>...</body></html>",
                           HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

static void set_captive_portal_dhcp_option(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (netif == NULL) {
        return;
    }
    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
        s_ap_ip = ip_info.ip.addr;
        static char ip_str[16];
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ip_info.ip));
        s_ap_ip_str = ip_str;
    }
    char uri[32];
    snprintf(uri, sizeof(uri), "http://%s", s_ap_ip_str);

    esp_netif_dhcps_stop(netif); /* ignore "already stopped" */
    esp_err_t err = esp_netif_dhcps_option(netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
                                           uri, strlen(uri));
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "DHCP option 114 not set: %s", esp_err_to_name(err));
    }
    esp_netif_dhcps_start(netif);
}

esp_err_t provisioning_start(const app_config_t *current, provisioning_saved_cb_t on_saved,
                             bool captive_dns)
{
    if (s_running) {
        return ESP_OK;
    }
    s_current = *current;
    s_saved_cb = on_saved;
    s_running = true;
    s_captive_mode = captive_dns;

    if (captive_dns) {
        set_captive_portal_dhcp_option();

        s_dns_sock = dns_server_start();
        if (s_dns_sock < 0) {
            s_running = false;
            return ESP_FAIL;
        }
        if (xTaskCreate(dns_task, "dns_server", 4096, NULL, 3, &s_dns_task) != pdPASS) {
            close(s_dns_sock);
            s_dns_sock = -1;
            s_running = false;
            return ESP_ERR_NO_MEM;
        }
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = HTTP_PORT;
    config.stack_size = 10240;
    config.max_uri_handlers = 6;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;

    esp_err_t err = httpd_start(&s_httpd, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        s_running = false;
        if (s_dns_sock >= 0) {
            close(s_dns_sock);
            s_dns_sock = -1;
        }
        return err;
    }

    const httpd_uri_t uri_root = {
        .uri = "/", .method = HTTP_GET, .handler = get_root_handler, .user_ctx = NULL,
    };
    const httpd_uri_t uri_scan = {
        .uri = "/scan", .method = HTTP_GET, .handler = get_scan_handler, .user_ctx = NULL,
    };
    const httpd_uri_t uri_save = {
        .uri = "/save", .method = HTTP_POST, .handler = post_save_handler, .user_ctx = NULL,
    };
    httpd_register_uri_handler(s_httpd, &uri_root);
    httpd_register_uri_handler(s_httpd, &uri_scan);
    httpd_register_uri_handler(s_httpd, &uri_save);
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, http_404_handler);

    ESP_LOGI(TAG, "%s running on port %d%s",
             captive_dns ? "Captive portal" : "Configuration web UI", HTTP_PORT,
             captive_dns ? " (http://192.168.4.1)" : " (adapter IP)");
    return ESP_OK;
}

bool provisioning_is_running(void)
{
    return s_running;
}

void provisioning_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (s_dns_sock >= 0) {
        close(s_dns_sock);
        s_dns_sock = -1;
    }
    s_dns_task = NULL;
}
