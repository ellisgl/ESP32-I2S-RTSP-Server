#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t port;         /**< RTSP TCP listen port (default 554)                      */
    uint32_t sample_rate;  /**< PCM sample rate in Hz (default 16000)                   */
    uint32_t buffer_ms;    /**< Audio queued between capture and network (default 500) */
} rtsp_audio_server_config_t;

typedef struct {
    uint32_t dropped_samples;  /**< Samples discarded because the send buffer was full */
    uint32_t buffered_samples; /**< Samples currently waiting to be sent                */
    uint32_t clients;          /**< Connected RTSP clients                              */
    uint32_t playing_clients;  /**< Clients currently receiving RTP                     */
} rtsp_audio_server_stats_t;

/**
 * Start the RTSP audio server.
 *
 * Must be called after the network interface is up.
 * Spawns the RTSP control task and the RTP sender task and returns immediately.
 * The stream is available at  rtsp://<device-ip>:<port>/<any-path>
 */
esp_err_t rtsp_audio_server_start(const rtsp_audio_server_config_t *cfg);

/**
 * Queue 16-bit mono PCM samples for all playing RTSP clients.
 *
 * Never blocks: samples are copied into a buffer that a separate task drains
 * to the network, so a slow client or a Wi-Fi stall cannot hold up the
 * caller (typically the I2S capture task). If the buffer is full the samples
 * are dropped and counted in rtsp_audio_server_stats_t::dropped_samples.
 * Call from a single task only.
 *
 * @param samples   PCM data in host byte order (little-endian on ESP32).
 * @param n_samples Number of int16_t elements in samples[].
 */
void rtsp_audio_server_send_audio(const int16_t *samples, size_t n_samples);

/** Read the server's counters. */
void rtsp_audio_server_get_stats(rtsp_audio_server_stats_t *out);

#ifdef __cplusplus
}
#endif
