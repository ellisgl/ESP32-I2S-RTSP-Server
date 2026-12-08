/*
 * improv_serial.c — Improv Wi-Fi serial protocol, version 1.
 *
 * Packet: "IMPROV" | version | type | length | data[length] | checksum
 * checksum = low byte of the sum of every preceding byte.
 */

#include "improv_serial.h"

#include <stdio.h>
#include <string.h>

#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "improv";

#define IMPROV_UART        UART_NUM_0
#define IMPROV_VERSION     0x01
#define IMPROV_HEADER      "IMPROV"
#define IMPROV_HEADER_LEN  6
#define MAX_PACKET_DATA    255
#define MAX_SCAN_RESULTS   20
#define URL_MAX            128

#define TYPE_CURRENT_STATE 0x01
#define TYPE_ERROR_STATE   0x02
#define TYPE_RPC_COMMAND   0x03
#define TYPE_RPC_RESULT    0x04

#define CMD_WIFI_SETTINGS  0x01
#define CMD_GET_STATE      0x02
#define CMD_GET_INFO       0x03
#define CMD_SCAN           0x04

#define ERR_NONE           0x00
#define ERR_INVALID_RPC    0x01
#define ERR_UNKNOWN_RPC    0x02
#define ERR_UNABLE_CONNECT 0x03

static improv_serial_config_t s_cfg;

// ── Sending ────────────────────────────────────────────────────────────────

static void send_packet(uint8_t type, const uint8_t *data, size_t len)
{
    uint8_t pkt[IMPROV_HEADER_LEN + 3 + MAX_PACKET_DATA + 2];
    if (len > MAX_PACKET_DATA)
        return;

    size_t n = 0;
    memcpy(pkt, IMPROV_HEADER, IMPROV_HEADER_LEN);
    n           = IMPROV_HEADER_LEN;
    pkt[n++]    = IMPROV_VERSION;
    pkt[n++]    = type;
    pkt[n++]    = (uint8_t)len;
    memcpy(pkt + n, data, len);
    n += len;

    uint8_t sum = 0;
    for (size_t i = 0; i < n; ++i)
        sum += pkt[i];
    pkt[n++] = sum;
    pkt[n++] = '\n';

    // One write call, so log output from other tasks can't land mid-packet.
    uart_write_bytes(IMPROV_UART, pkt, n);
}

static void send_state(improv_state_t state)
{
    uint8_t s = (uint8_t)state;
    send_packet(TYPE_CURRENT_STATE, &s, 1);
}

static void send_error(uint8_t err)
{
    send_packet(TYPE_ERROR_STATE, &err, 1);
}

/* RPC result: command | data length | (string length | string)... */
static void send_result(uint8_t cmd, const char *const *strings, size_t count)
{
    uint8_t data[MAX_PACKET_DATA];
    size_t  n = 2;
    for (size_t i = 0; i < count; ++i) {
        size_t len = strlen(strings[i]);
        if (len > 255 || n + 1 + len > sizeof(data))
            break;
        data[n++] = (uint8_t)len;
        memcpy(data + n, strings[i], len);
        n += len;
    }
    data[0] = cmd;
    data[1] = (uint8_t)(n - 2);
    send_packet(TYPE_RPC_RESULT, data, n);
}

// ── Commands ───────────────────────────────────────────────────────────────

static void handle_wifi_settings(const uint8_t *p, size_t len)
{
    char ssid[33];
    char pass[65];

    if (len < 1 || p[0] > 32 || (size_t)p[0] + 2 > len) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    const size_t ssid_len = p[0];
    const size_t pass_len = p[1 + ssid_len];
    if (pass_len > 64 || 2 + ssid_len + pass_len > len) {
        send_error(ERR_INVALID_RPC);
        return;
    }
    memcpy(ssid, p + 1, ssid_len);
    ssid[ssid_len] = '\0';
    memcpy(pass, p + 2 + ssid_len, pass_len);
    pass[pass_len] = '\0';

    ESP_LOGI(TAG, "Received credentials for \"%s\"", ssid);
    send_error(ERR_NONE);
    send_state(IMPROV_STATE_PROVISIONING);

    char url[URL_MAX] = "";
    bool ok           = s_cfg.connect(ssid, pass, url, sizeof(url));
    memset(pass, 0, sizeof(pass));

    if (ok) {
        send_state(IMPROV_STATE_PROVISIONED);
        const char *urls[] = {url};
        send_result(CMD_WIFI_SETTINGS, urls, url[0] ? 1 : 0);
    } else {
        send_error(ERR_UNABLE_CONNECT);
        send_state(IMPROV_STATE_READY);
    }
}

static void handle_get_state(void)
{
    char           url[URL_MAX] = "";
    improv_state_t state        = s_cfg.get_state(url, sizeof(url));
    send_state(state);
    if (state == IMPROV_STATE_PROVISIONED) {
        const char *urls[] = {url};
        send_result(CMD_GET_STATE, urls, url[0] ? 1 : 0);
    }
}

static void handle_get_info(void)
{
    const char *info[] = {s_cfg.firmware_name, s_cfg.firmware_version, s_cfg.chip_family, s_cfg.device_name};
    send_result(CMD_GET_INFO, info, 4);
}

static void handle_scan(void)
{
    static improv_network_t nets[MAX_SCAN_RESULTS];
    int                     count = s_cfg.scan ? s_cfg.scan(nets, MAX_SCAN_RESULTS) : 0;

    for (int i = 0; i < count; ++i) {
        char rssi[8];
        snprintf(rssi, sizeof(rssi), "%d", nets[i].rssi);
        const char *fields[] = {nets[i].ssid, rssi, nets[i].secure ? "YES" : "NO"};
        send_result(CMD_SCAN, fields, 3);
    }
    send_result(CMD_SCAN, NULL, 0); /* empty result ends the list */
}

static void handle_packet(uint8_t type, const uint8_t *data, size_t len)
{
    if (type != TYPE_RPC_COMMAND)
        return;
    if (len < 2 || (size_t)data[1] + 2 > len) {
        send_error(ERR_INVALID_RPC);
        return;
    }

    const uint8_t  cmd      = data[0];
    const uint8_t *payload  = data + 2;
    const size_t   plen     = data[1];

    switch (cmd) {
    case CMD_WIFI_SETTINGS:
        handle_wifi_settings(payload, plen);
        break;
    case CMD_GET_STATE:
        handle_get_state();
        break;
    case CMD_GET_INFO:
        handle_get_info();
        break;
    case CMD_SCAN:
        handle_scan();
        break;
    default:
        send_error(ERR_UNKNOWN_RPC);
        break;
    }
}

// ── Receiving ──────────────────────────────────────────────────────────────

static void improv_task(void *arg)
{
    static uint8_t pkt[IMPROV_HEADER_LEN + 3 + MAX_PACKET_DATA + 1];
    size_t         pos = 0;
    uint8_t        rx[64];

    while (true) {
        int n = uart_read_bytes(IMPROV_UART, rx, sizeof(rx), pdMS_TO_TICKS(100));
        for (int i = 0; i < n; ++i) {
            const uint8_t b = rx[i];

            if (pos < IMPROV_HEADER_LEN) {
                if (b == (uint8_t)IMPROV_HEADER[pos]) {
                    pkt[pos++] = b;
                } else {
                    pos = (b == (uint8_t)IMPROV_HEADER[0]) ? 1 : 0;
                    if (pos)
                        pkt[0] = b;
                }
                continue;
            }

            pkt[pos++] = b;
            if (pos < IMPROV_HEADER_LEN + 3)
                continue;

            const size_t len   = pkt[IMPROV_HEADER_LEN + 2];
            const size_t total = IMPROV_HEADER_LEN + 3 + len + 1;
            if (pos < total)
                continue;

            uint8_t sum = 0;
            for (size_t k = 0; k < total - 1; ++k)
                sum += pkt[k];

            if (sum == pkt[total - 1])
                handle_packet(pkt[IMPROV_HEADER_LEN + 1], pkt + IMPROV_HEADER_LEN + 3, len);
            else
                send_error(ERR_INVALID_RPC);
            pos = 0;
        }
    }
}

esp_err_t improv_serial_start(const improv_serial_config_t *cfg)
{
    if (!cfg || !cfg->connect || !cfg->get_state)
        return ESP_ERR_INVALID_ARG;
    s_cfg = *cfg;

    // Take over the console UART: the driver gives us RX, and routing the
    // console through it serialises log writes with our packet writes.
    esp_err_t err = uart_driver_install(IMPROV_UART, 1024, 0, 0, NULL, 0);
    if (err != ESP_OK)
        return err;
    uart_vfs_dev_use_driver(IMPROV_UART);

    if (xTaskCreate(improv_task, "improv", 4096, NULL, 4, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "Improv Wi-Fi serial ready");
    return ESP_OK;
}
