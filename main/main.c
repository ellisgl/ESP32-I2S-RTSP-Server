#include "driver/i2s_std.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "soc/soc_caps.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "app_settings.h"
#include "improv_serial.h"
#include "rtsp_audio_server.h"
#include "wifi.h"

static const char *TAG = "main";

#define STATS_INTERVAL_US (5 * 1000000)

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

// ── Improv provisioning ────────────────────────────────────────────────────

static void stream_url(char *url, size_t len) {
    char ip[16];
    wifi_get_ip(ip, sizeof(ip));
    if (ip[0]) {
        snprintf(url, len, "rtsp://%s:%d/stream", ip, RTSP_PORT);
    }
}

static bool improv_connect(const char *ssid, const char *password, char *url, size_t url_len) {
    if (!wifi_try_credentials(ssid, password)) {
        return false;
    }
    stream_url(url, url_len);
    return true;
}

static improv_state_t improv_get_state(char *url, size_t url_len) {
    char ip[16];
    wifi_get_ip(ip, sizeof(ip));
    if (!ip[0]) {
        return IMPROV_STATE_READY;
    }
    stream_url(url, url_len);
    return IMPROV_STATE_PROVISIONED;
}

// ── Entry point ────────────────────────────────────────────────────────────

void app_main(void) {
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "ESP32 I2S→RTSP audio streamer %s", app->version);

    // NVS holds the Wi-Fi credentials and is required by the Wi-Fi driver.
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    wifi_start();

    // Improv stays available after provisioning so the network can be changed.
    const improv_serial_config_t improv_cfg = {
        .firmware_name    = "ESP32 I2S RTSP Server",
        .firmware_version = app->version,
        .chip_family      = "ESP32",
        .device_name      = "ESP32 RTSP Mic",
        .connect          = improv_connect,
        .get_state        = improv_get_state,
        .scan             = wifi_scan,
    };
    ESP_ERROR_CHECK(improv_serial_start(&improv_cfg));

    wifi_wait_connected();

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
