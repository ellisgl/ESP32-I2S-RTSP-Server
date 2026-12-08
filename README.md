# ESP32-I2S-RTSP-Server

An RTSP/RTP audio streaming server for the ESP32. It captures audio from an I2S MEMS microphone (ICS-43434, INMP441 or similar) and streams it as uncompressed 16-bit PCM to up to 4 RTSP clients. It is built to feed [Frigate](https://frigate.video/) through go2rtc, which adds the video track Frigate needs (see [Using with Frigate](#using-with-frigate)).

## Features

- RTSP 1.0 (RFC 2326) with RTP over UDP or interleaved over TCP
- RTP payload type 96: L16 PCM mono, 16-bit big-endian, 10 ms packets
- Capture never waits on the network: a buffer (500 ms by default) between the I2S task and the sender task absorbs Wi-Fi stalls
- Exact 44.1/48 kHz I2S clock from the ESP32 audio PLL
- High-precision DC blocker and optional digital gain
- Session timeouts, TCP keepalive and GET_PARAMETER keepalives, so dead clients don't hold slots
- Health counters in the log every 5 seconds (dropouts, clipping, clients, free heap)

## Requirements

- ESP32 (tested on ESP32-D0WD-V3, 4 MB flash)
- I2S MEMS microphone
- To build from source: ESP-IDF v6.1 or later (v5.x should work but is untested)

### Wiring

Pins are set in `main/app_config.h`:

| Signal | ESP32 GPIO | Mic pin |
|---|---|---|
| `I2S_SCK_PIN` | 14 | SCK / BCLK |
| `I2S_WS_PIN` | 15 | WS / LRCLK |
| `I2S_SD_PIN` | 13 | SD / DOUT |

Tie the mic's L/R pin to GND for the left slot (`MIC_USE_LEFT_SLOT 1`) or to VDD for the right slot (`0`).

## Install a release (no toolchain needed)

1. Open the **[web installer](https://ellisgl.github.io/ESP32-I2S-RTSP-Server/)** in Chrome or Edge, connect the ESP32 over USB, click **Connect**, then **Install**.
2. When it finishes, enter your Wi-Fi network and password. The installer shows the stream address.

Or download `esp32-i2s-rtsp-server-<version>.bin` from [Releases](https://github.com/ellisgl/ESP32-I2S-RTSP-Server/releases) and flash it yourself:

```bash
esptool.py --chip esp32 write-flash 0x0 esp32-i2s-rtsp-server-<version>.bin
python tools/improv_provision.py /dev/ttyUSB0 --ssid MyNetwork   # prompts for the password
```

Release builds use the default pins below. Other wiring needs your own build.

## Wi-Fi setup

Wi-Fi credentials are set over USB with [Improv Wi-Fi](https://www.improv-wifi.com/serial/) and saved on the device.

Flashing the full image (`esp32-i2s-rtsp-server-<version>.bin` at `0x0`, or the web installer) erases the saved credentials, so set Wi-Fi again afterwards. To update and keep them, flash only the app image:

```bash
esptool.py --chip esp32 write-flash 0x10000 esp32-i2s-rtsp-server-<version>-app.bin
```

`idf.py flash` also keeps them. To change networks, use the web installer's **Change Wi-Fi** option or run `tools/improv_provision.py` again.

`tools/improv_provision.py` also shows device info (`--info`), nearby networks (`--scan`) and, with no options, the stream address.

For your own builds you can instead compile credentials in with `WIFI_SSID` / `WIFI_PASSWORD` in `main/app_config.h`. Credentials saved with Improv take precedence.

## Build from source

```bash
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

`main/app_config.h` is optional. To change pins or audio settings, copy `main/app_config.h.example` to `main/app_config.h` and keep only the lines you want to change. The defaults are in `main/app_settings.h`.

The log shows the stream URL once Wi-Fi is up:

```
RTSP server ready → rtsp://192.168.1.50:554/stream (L16 44100 Hz, 441-sample packets, 500 ms buffer)
```

The server ignores the path, so any `rtsp://<ip>/<path>` works.

## Releases

Pushing a tag like `v1.2.0` runs `.github/workflows/firmware.yml`. It builds with ESP-IDF v6.1.1, creates a GitHub Release with the merged image (flash at `0x0`), the separate images and `SHA256SUMS`, and publishes the web installer to GitHub Pages. Pushes to `main` and pull requests build and upload the images as workflow artifacts only.

One-time setup: in the repository's **Settings → Pages**, set **Source** to **GitHub Actions**.

## Configuration (`main/app_config.h`)

| Option | Default | Notes |
|---|---|---|
| `WIFI_SSID` / `WIFI_PASSWORD` | empty | Optional; see [Wi-Fi setup](#wi-fi-setup). |
| `I2S_SCK_PIN` / `I2S_WS_PIN` / `I2S_SD_PIN` | 14 / 15 / 13 | |
| `SAMPLE_RATE` | 44100 | 8000–48000. The ICS-43434 needs ≥ 23 kHz for its high-performance mode. |
| `FRAME_SAMPLES` | 512 | Samples per I2S read. |
| `MIC_USE_LEFT_SLOT` | 1 | See wiring. |
| `DC_BLOCK_SHIFT` | 10 | DC blocker strength; larger = lower cutoff. |
| `AUDIO_GAIN_SHIFT` | 0 | Gain in 6 dB steps (0–7). Raise it if `peak` stays low; lower it if `clipped` is non-zero. |
| `CLICK_LIMIT_DELTA` | 0 | Slew limiter, 0 = off. It distorts transients and does not fix dropout clicks. |
| `AUDIO_BUFFER_MS` | 500 | Audio buffered for the network. |
| `RTSP_PORT` | 554 | |

## Health log

Every 5 seconds:

```
peak=4120 clipped=0 | i2s_overflows=0 net_dropped=0 queued=441 | clients=1 playing=1 | free_heap=98000
```

- `i2s_overflows`: the capture task fell behind and lost audio (heard as clicks). Should stay at 0.
- `net_dropped`: samples discarded because the network fell more than `AUDIO_BUFFER_MS` behind. Occasional increases mean Wi-Fi trouble.
- `queued`: samples waiting to be sent. Close to the buffer size means the network is struggling.
- `peak` / `clipped`: level over the last 5 seconds, for setting `AUDIO_GAIN_SHIFT`.

## Testing

```bash
ffplay -rtsp_transport tcp rtsp://<ip>/stream
ffmpeg -rtsp_transport tcp -i rtsp://<ip>/stream -t 30 test.wav
```

## Using with Frigate

Frigate only accepts cameras with video, so let go2rtc (built into Frigate) add a black H.264 video track and encode the audio to AAC. Frigate then sees an ordinary camera:

```yaml
go2rtc:
  streams:
    esp32_mic:
      - "exec:ffmpeg -hide_banner -loglevel error -rtsp_transport tcp -i rtsp://<esp32-ip>/stream -f lavfi -i color=c=black:s=640x360:r=5 -map 1:v -map 0:a -c:v libx264 -preset ultrafast -tune zerolatency -g 10 -c:a aac -b:a 128k -f rtsp {output}"

cameras:
  esp32_mic:
    ffmpeg:
      inputs:
        - path: rtsp://127.0.0.1:8554/esp32_mic
          input_args: preset-rtsp-restream
          roles: [record, audio]
      output_args:
        record: preset-record-generic-audio-copy
    detect:
      enabled: false
    audio:
      enabled: true
```

If `ffmpeg` is not on the `PATH` inside the Frigate container, run `which ffmpeg` there and use the full path.

## Troubleshooting

- **Clicks:** check `i2s_overflows` and `net_dropped` in the log. If both stay at 0, the clicks come from later in the chain.
- **Client can't connect:** the server holds at most 4 clients. Sessions with no traffic are dropped after 90 seconds, and TCP clients that disappear are detected within about 25 seconds.
- **No Wi-Fi:** run `python tools/improv_provision.py <port>` to see the state, and provision again if needed. The device reconnects automatically after drops.

## License

BSD 3-Clause. See [LICENSE](LICENSE).
