#include "wifi.h"

#include <stdlib.h>
#include <string.h>

#include "app_settings.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "wifi";

#define NVS_NAMESPACE        "wifi"
#define CONNECTED_BIT        BIT0
#define FAIL_BIT             BIT1
#define TRY_TIMEOUT_MS       20000
#define TRY_MAX_DISCONNECTS  4

static EventGroupHandle_t s_events;
static SemaphoreHandle_t  s_lock; /* serialises credential attempts and scans */
static esp_netif_t       *s_netif;

static char          s_ssid[33];
static char          s_pass[65];
static volatile bool s_have_creds;
static volatile bool s_trying;
static volatile int  s_disconnects;

// ── Credentials ────────────────────────────────────────────────────────────

static bool load_credentials(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        size_t ssid_len = sizeof(s_ssid);
        size_t pass_len = sizeof(s_pass);
        bool   ok       = nvs_get_str(h, "ssid", s_ssid, &ssid_len) == ESP_OK &&
                  nvs_get_str(h, "pass", s_pass, &pass_len) == ESP_OK && s_ssid[0];
        nvs_close(h);
        if (ok) {
            ESP_LOGI(TAG, "Using saved network \"%s\"", s_ssid);
            return true;
        }
    }

    if (WIFI_SSID[0]) {
        strlcpy(s_ssid, WIFI_SSID, sizeof(s_ssid));
        strlcpy(s_pass, WIFI_PASSWORD, sizeof(s_pass));
        ESP_LOGI(TAG, "Using compiled-in network \"%s\"", s_ssid);
        return true;
    }
    return false;
}

static void save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "ssid", ssid);
        if (err == ESP_OK)
            err = nvs_set_str(h, "pass", pass);
        if (err == ESP_OK)
            err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Saving credentials failed: %s", esp_err_to_name(err));
}

static void apply_config(const char *ssid, const char *pass)
{
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
}

// ── Events ─────────────────────────────────────────────────────────────────

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_have_creds)
            esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        xEventGroupClearBits(s_events, CONNECTED_BIT);
        if (s_trying) {
            if (++s_disconnects >= TRY_MAX_DISCONNECTS)
                xEventGroupSetBits(s_events, FAIL_BIT);
            else
                esp_wifi_connect();
        } else if (s_have_creds) {
            ESP_LOGW(TAG, "Disconnected (reason %d) — reconnecting…", e->reason);
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        ESP_LOGI(TAG, "IP: " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_events, CONNECTED_BIT);
    }
}

// ── Public API ─────────────────────────────────────────────────────────────

void wifi_start(void)
{
    s_events = xEventGroupCreate();
    s_lock   = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    // We keep credentials in our own NVS namespace; stop the driver saving a
    // second copy, including failed provisioning attempts.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    s_have_creds = load_credentials();
    if (s_have_creds)
        apply_config(s_ssid, s_pass);
    else
        ESP_LOGW(TAG, "No Wi-Fi credentials — provision over USB serial with Improv (e.g. ESP Web Tools)");

    ESP_ERROR_CHECK(esp_wifi_start());

    // Modem sleep (the default) holds transmissions until the next beacon,
    // adding ~100 ms stalls that a live audio stream can't absorb.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

void wifi_wait_connected(void)
{
    xEventGroupWaitBits(s_events, CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

bool wifi_has_credentials(void)
{
    return s_have_creds;
}

void wifi_get_ip(char *out, size_t len)
{
    out[0] = '\0';
    esp_netif_ip_info_t ip;
    if ((xEventGroupGetBits(s_events) & CONNECTED_BIT) && esp_netif_get_ip_info(s_netif, &ip) == ESP_OK)
        esp_ip4addr_ntoa(&ip.ip, out, (int)len);
}

bool wifi_try_credentials(const char *ssid, const char *password)
{
    if (!ssid[0] || strlen(ssid) > 32 || strlen(password) > 64)
        return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    s_disconnects = 0;
    s_trying      = true;
    xEventGroupClearBits(s_events, CONNECTED_BIT | FAIL_BIT);
    esp_wifi_disconnect();
    apply_config(ssid, password);
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(s_events, CONNECTED_BIT | FAIL_BIT, pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(TRY_TIMEOUT_MS));
    const bool ok = (bits & CONNECTED_BIT) != 0;

    if (ok) {
        strlcpy(s_ssid, ssid, sizeof(s_ssid));
        strlcpy(s_pass, password, sizeof(s_pass));
        s_have_creds = true;
        s_trying     = false;
        save_credentials(ssid, password);
        ESP_LOGI(TAG, "Connected to \"%s\"; credentials saved", ssid);
    } else {
        ESP_LOGW(TAG, "Could not connect to \"%s\"", ssid);
        s_trying = false;
        esp_wifi_disconnect();
        if (s_have_creds) {
            apply_config(s_ssid, s_pass);
            esp_wifi_connect();
        }
    }

    xSemaphoreGive(s_lock);
    return ok;
}

static int compare_rssi(const void *a, const void *b)
{
    return ((const improv_network_t *)b)->rssi - ((const improv_network_t *)a)->rssi;
}

int wifi_scan(improv_network_t *out, int max)
{
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return 0;

    int count = 0;
    if (esp_wifi_scan_start(NULL, true) == ESP_OK) {
        uint16_t found = 0;
        esp_wifi_scan_get_ap_num(&found);
        if (found > 32)
            found = 32;
        wifi_ap_record_t *recs = calloc(found ? found : 1, sizeof(*recs));
        if (recs && esp_wifi_scan_get_ap_records(&found, recs) == ESP_OK) {
            for (int i = 0; i < found; ++i) {
                const char *name = (const char *)recs[i].ssid;
                if (!name[0])
                    continue; /* hidden network */
                int j = 0;
                while (j < count && strcmp(out[j].ssid, name) != 0)
                    ++j;
                if (j < count) { /* same SSID from several access points: keep the strongest */
                    if (recs[i].rssi > out[j].rssi)
                        out[j].rssi = recs[i].rssi;
                    continue;
                }
                if (count == max)
                    continue;
                strlcpy(out[count].ssid, name, sizeof(out[count].ssid));
                out[count].rssi   = recs[i].rssi;
                out[count].secure = recs[i].authmode != WIFI_AUTH_OPEN;
                ++count;
            }
        } else {
            esp_wifi_clear_ap_list();
        }
        free(recs);
    } else {
        ESP_LOGW(TAG, "Scan not possible right now");
    }

    xSemaphoreGive(s_lock);
    qsort(out, (size_t)count, sizeof(*out), compare_rssi);
    return count;
}
