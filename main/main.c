#include "driver/i2s_std.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "soc/soc_caps.h"
#include <inttypes.h>
#include <string.h>

#include "app_config.h"
#include "rtsp_audio_server.h"

static const char *TAG = "main";

#if (SAMPLE_RATE < 8000) || (SAMPLE_RATE > 48000)
#error "SAMPLE_RATE out of supported range (8000..48000). Did you mean 44100 instead of 441000?"
#endif

#if (FRAME_SAMPLES < 128) || (FRAME_SAMPLES > 2048)
#error "FRAME_SAMPLES out of supported range (128..2048)."
#endif

#if (INPUT_BITS != 32) || (OUTPUT_BITS != 16)
#error "The processing chain expects 24-bit data in 32-bit I2S slots (INPUT_BITS 32) and 16-bit output."
#endif

// ── Defaults for options an older app_config.h may not define ──────────────

// Digital gain before the 24→16-bit conversion, in 6 dB steps (0..7).
// The mic only reaches full scale at 120 dB SPL, so room sound sits low in the
// 16-bit range; 1–2 (+6/+12 dB) usually helps. Watch "clipped" in the log.
#ifndef AUDIO_GAIN_SHIFT
#define AUDIO_GAIN_SHIFT 0
#endif
#if (AUDIO_GAIN_SHIFT < 0) || (AUDIO_GAIN_SHIFT > 7)
#error "AUDIO_GAIN_SHIFT must be 0..7"
#endif

#ifndef CLICK_LIMIT_DELTA
#define CLICK_LIMIT_DELTA 0
#endif

// Audio queued between capture and the network, absorbs Wi-Fi stalls.
#ifndef AUDIO_BUFFER_MS
#define AUDIO_BUFFER_MS 500
#endif

// I2S DMA ring: 8 × 511 frames ≈ 93 ms at 44.1 kHz (default driver ring: ~33 ms).
// 511 is the most frames that fit one 4092-byte DMA buffer at 32-bit stereo.
#ifndef I2S_DMA_DESC_NUM
#define I2S_DMA_DESC_NUM 8
#endif
#ifndef I2S_DMA_FRAME_NUM
#define I2S_DMA_FRAME_NUM 511
#endif

#define STATS_INTERVAL_US (5 * 1000000)

// ── Wi-Fi ─────────────────────────────────────────────────────────────────

static EventGroupHandle_t s_wifi_events;
#define WIFI_CONNECTED_BIT BIT0

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Disconnected — reconnecting…");
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *) data;
        ESP_LOGI(TAG, "IP: " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_start(void) {
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL));

    wifi_config_t wc = {};
    strlcpy((char *) wc.sta.ssid, WIFI_SSID, sizeof(wc.sta.ssid));
    strlcpy((char *) wc.sta.password, WIFI_PASSWORD, sizeof(wc.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    // Modem sleep (the default) holds transmissions until the next beacon,
    // adding ~100 ms stalls that a live audio stream can't absorb.
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "Connecting to %s…", WIFI_SSID);
    xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

// ── I2S ───────────────────────────────────────────────────────────────────

static i2s_chan_handle_t s_rx_chan;
static volatile uint32_t s_i2s_overflows;

// Runs in ISR context when the DMA ring fills before audio_task reads it:
// each overflow is lost audio, heard as a click.
static bool on_i2s_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx) {
    ++s_i2s_overflows;
    return false;
}

static void i2s_start_capture(void) {
    // Allocate an RX-only channel on I2S0.
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num      = I2S_DMA_DESC_NUM;
    chan_cfg.dma_frame_num     = I2S_DMA_FRAME_NUM;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &s_rx_chan));

    // Build slot config and override the slot mask.
    // INMP441 uses the Philips I2S format and places data on:
    // - LEFT slot when L/R pin is LOW (GND)
    // - RIGHT slot when L/R pin is HIGH (VDD)
    i2s_std_slot_config_t slot_cfg =
        I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
    slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = slot_cfg,
        .gpio_cfg =
            {
                .mclk = I2S_GPIO_UNUSED,
                .bclk = I2S_SCK_PIN,
                .ws = I2S_WS_PIN,
                .dout = I2S_GPIO_UNUSED,
                .din = I2S_SD_PIN,
            },
    };

#if SOC_I2S_SUPPORTS_APLL
    // The audio PLL generates 44.1/48 kHz clocks exactly; the default 160 MHz
    // PLL source can only approximate them with a fractional divider.
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
#endif

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_rx_chan, &std_cfg));

    i2s_event_callbacks_t cbs = {.on_recv_q_ovf = on_i2s_overflow};
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(s_rx_chan, &cbs, NULL));

    ESP_ERROR_CHECK(i2s_channel_enable(s_rx_chan));
    ESP_LOGI(TAG, "I2S capture started — %d Hz, 32-bit stereo (using %s slot)", SAMPLE_RATE,
#if MIC_USE_LEFT_SLOT
        "LEFT"
#else
        "RIGHT"
#endif
    );
}

// ── Audio streaming task ───────────────────────────────────────────────────

static void audio_task(void *pvParam) {
    // Static buffers keep these off the (small) task stack.
    static int32_t raw[FRAME_SAMPLES * 2];
    static int16_t pcm[FRAME_SAMPLES];

    // DC estimate in 24-bit units, scaled by 2^DC_BLOCK_SHIFT so the filter
    // keeps full precision (a plain 16-bit version has a ±1024 dead zone).
    int64_t dc_acc   = 0;
#if CLICK_LIMIT_DELTA > 0
    int32_t prev_pcm = 0;
#endif

    int32_t  peak    = 0;
    uint32_t clipped = 0;
    int64_t  next_stats_us = esp_timer_get_time() + STATS_INTERVAL_US;

    while (true) {
        size_t    bytes_read = 0;
        esp_err_t err        = i2s_channel_read(s_rx_chan, raw, sizeof(raw), &bytes_read, portMAX_DELAY);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "i2s_channel_read: %s", esp_err_to_name(err));
            continue;
        }

        const size_t frames = bytes_read / (2 * sizeof(int32_t));
        for (size_t i = 0; i < frames; ++i) {
#if MIC_USE_LEFT_SLOT
            const int32_t slot_raw = raw[i * 2];
#else
            const int32_t slot_raw = raw[i * 2 + 1];
#endif
            // 24-bit sample, MSB-aligned in the 32-bit slot.
            const int32_t x  = slot_raw >> 8;
            const int32_t dc = (int32_t) (dc_acc >> DC_BLOCK_SHIFT);
            dc_acc += x - dc;
            int32_t y = x - dc;

            // Gain and 24→16-bit conversion with rounding.
            const int shift = 8 - AUDIO_GAIN_SHIFT;
            y = (y + (1 << (shift - 1))) >> shift;

#if CLICK_LIMIT_DELTA > 0
            const int32_t delta = y - prev_pcm;
            if (delta > CLICK_LIMIT_DELTA) {
                y = prev_pcm + CLICK_LIMIT_DELTA;
            } else if (delta < -CLICK_LIMIT_DELTA) {
                y = prev_pcm - CLICK_LIMIT_DELTA;
            }
            prev_pcm = y;
#endif

            if (y > 32767) {
                y = 32767;
                ++clipped;
            } else if (y < -32768) {
                y = -32768;
                ++clipped;
            }
            pcm[i] = (int16_t) y;

            const int32_t abs_val = y >= 0 ? y : -y;
            if (abs_val > peak) {
                peak = abs_val;
            }
        }

        // Never blocks: the RTSP server sends from its own task.
        rtsp_audio_server_send_audio(pcm, frames);

        const int64_t now_us = esp_timer_get_time();
        if (now_us >= next_stats_us) {
            rtsp_audio_server_stats_t st;
            rtsp_audio_server_get_stats(&st);
            ESP_LOGI(TAG,
                     "peak=%" PRId32 " clipped=%" PRIu32 " | i2s_overflows=%" PRIu32 " net_dropped=%" PRIu32
                     " queued=%" PRIu32 " | clients=%" PRIu32 " playing=%" PRIu32 " | free_heap=%" PRIu32,
                     peak, clipped, s_i2s_overflows, st.dropped_samples, st.buffered_samples, st.clients,
                     st.playing_clients, esp_get_free_heap_size());
            peak          = 0;
            clipped       = 0;
            next_stats_us = now_us + STATS_INTERVAL_US;
        }
    }
}

// ── Entry point ────────────────────────────────────────────────────────────

void app_main(void) {
    ESP_LOGI(TAG, "ESP32 I2S→RTSP audio streamer");

    // NVS is required by the Wi-Fi driver.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    wifi_start();

    rtsp_audio_server_config_t rtsp_cfg = {
        .port        = RTSP_PORT,
        .sample_rate = SAMPLE_RATE,
        .buffer_ms   = AUDIO_BUFFER_MS,
    };
    ESP_ERROR_CHECK(rtsp_audio_server_start(&rtsp_cfg));

    i2s_start_capture();

    // Capture runs on APP_CPU (core 1) at high priority so it is never late
    // reading the DMA ring; Wi-Fi, lwIP and the RTSP tasks run on core 0.
    xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL, 10, NULL, 1);
}
