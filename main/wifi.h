#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "improv_serial.h"

/**
 * Start Wi-Fi in station mode. Connects straight away if credentials are
 * stored in NVS (from Improv) or compiled in (WIFI_SSID in app_config.h).
 */
void wifi_start(void);

/** Block until the station has an IP address. */
void wifi_wait_connected(void);

/** True if credentials are available (stored or compiled in). */
bool wifi_has_credentials(void);

/** Current IPv4 address as text, or "" when not connected. */
void wifi_get_ip(char *out, size_t len);

/**
 * Try new credentials, waiting up to ~20 s. On success they are saved to
 * NVS. On failure the previous credentials (if any) are restored.
 */
bool wifi_try_credentials(const char *ssid, const char *password);

/** Scan for networks, strongest first. Returns the number written. */
int wifi_scan(improv_network_t *out, int max);
