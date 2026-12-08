#pragma once

/*
 * Build-time settings. main/app_config.h (copied from app_config.h.example)
 * is optional: anything it doesn't define gets the default below, so the
 * project also builds without it (e.g. release builds in CI).
 */

#include "driver/gpio.h"

#if __has_include("app_config.h")
#include "app_config.h"
#endif

// ── Wi-Fi ────────────────────────────────────────────────────────────────
// Leave empty to provision over USB serial with Improv (ESP Web Tools).
// Credentials saved by Improv take precedence over these.
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif

// ── I2S pins ─────────────────────────────────────────────────────────────
#ifndef I2S_SCK_PIN
#define I2S_SCK_PIN GPIO_NUM_14 // BCLK
#endif
#ifndef I2S_WS_PIN
#define I2S_WS_PIN GPIO_NUM_15 // LRCLK / WS
#endif
#ifndef I2S_SD_PIN
#define I2S_SD_PIN GPIO_NUM_13 // Data in
#endif

// Set to 1 for LEFT slot (L/R pin to GND), 0 for RIGHT slot (L/R pin to VDD).
#ifndef MIC_USE_LEFT_SLOT
#define MIC_USE_LEFT_SLOT 1
#endif

// ── Audio ────────────────────────────────────────────────────────────────
#ifndef SAMPLE_RATE
#define SAMPLE_RATE 44100
#endif
#ifndef FRAME_SAMPLES
#define FRAME_SAMPLES 512
#endif
#ifndef INPUT_BITS
#define INPUT_BITS 32
#endif
#ifndef OUTPUT_BITS
#define OUTPUT_BITS 16
#endif
#ifndef DC_BLOCK_SHIFT
#define DC_BLOCK_SHIFT 10
#endif

// Digital gain before the 24→16-bit conversion, in 6 dB steps (0..7).
// The mic only reaches full scale at 120 dB SPL, so room sound sits low in the
// 16-bit range; 1–2 (+6/+12 dB) usually helps. Watch "clipped" in the log.
#ifndef AUDIO_GAIN_SHIFT
#define AUDIO_GAIN_SHIFT 0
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

// ── RTSP ─────────────────────────────────────────────────────────────────
#ifndef RTSP_PORT
#define RTSP_PORT 554
#endif

// ── Checks ───────────────────────────────────────────────────────────────
#if (SAMPLE_RATE < 8000) || (SAMPLE_RATE > 48000)
#error "SAMPLE_RATE out of supported range (8000..48000). Did you mean 44100 instead of 441000?"
#endif
#if (FRAME_SAMPLES < 128) || (FRAME_SAMPLES > 2048)
#error "FRAME_SAMPLES out of supported range (128..2048)."
#endif
#if (INPUT_BITS != 32) || (OUTPUT_BITS != 16)
#error "The processing chain expects 24-bit data in 32-bit I2S slots (INPUT_BITS 32) and 16-bit output."
#endif
#if (AUDIO_GAIN_SHIFT < 0) || (AUDIO_GAIN_SHIFT > 7)
#error "AUDIO_GAIN_SHIFT must be 0..7"
#endif
