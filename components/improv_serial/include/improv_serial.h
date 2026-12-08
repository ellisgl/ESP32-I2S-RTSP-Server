#pragma once

/*
 * Improv Wi-Fi over serial (https://www.improv-wifi.com/serial/).
 *
 * Lets a browser (ESP Web Tools) or any Improv client send Wi-Fi credentials
 * over the USB serial port. The protocol shares the console UART with log
 * output; clients skip anything that isn't an Improv packet.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    IMPROV_STATE_READY        = 0x02, /**< Waiting for credentials       */
    IMPROV_STATE_PROVISIONING = 0x03, /**< Trying the credentials        */
    IMPROV_STATE_PROVISIONED  = 0x04, /**< Connected                     */
} improv_state_t;

typedef struct {
    char   ssid[33];
    int8_t rssi;
    bool   secure;
} improv_network_t;

typedef struct {
    const char *firmware_name;
    const char *firmware_version;
    const char *chip_family;  /**< e.g. "ESP32" */
    const char *device_name;

    /**
     * Try the credentials. Blocks until connected or failed.
     * On success fill url (may be left empty) and return true.
     */
    bool (*connect)(const char *ssid, const char *password, char *url, size_t url_len);

    /** Current state; when provisioned, fill url (may be left empty). */
    improv_state_t (*get_state)(char *url, size_t url_len);

    /** Scan for networks. Return the number written to out (0 if unsupported). */
    int (*scan)(improv_network_t *out, int max);
} improv_serial_config_t;

/** Install the console UART driver and start the Improv task. */
esp_err_t improv_serial_start(const improv_serial_config_t *cfg);

#ifdef __cplusplus
}
#endif
