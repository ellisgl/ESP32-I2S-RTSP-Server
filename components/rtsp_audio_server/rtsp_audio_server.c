/*
 * rtsp_audio_server.c
 *
 * Minimal RTSP/RTP audio-only server for ESP-IDF 5.x / 6.x.
 *
 * Protocol:  RTSP 1.0 (RFC 2326) over TCP; RTP over UDP or interleaved in the
 *            RTSP TCP connection (RFC 2326 §10.12)
 * Payload:   RTP payload type 96 — L16 PCM mono, big-endian, 10 ms packets
 * Clients:   up to MAX_CLIENTS simultaneous unicast sessions
 *
 * Thread model
 * ─────────────
 *  capture task  — calls rtsp_audio_server_send_audio(), which only copies the
 *                  samples into a stream buffer. It never touches the network,
 *                  so a slow client cannot make it miss I2S data.
 *  rtp_sender    — drains the stream buffer one packet at a time and sends it
 *                  to every playing client.
 *  rtsp_server   — accepts connections and handles RTSP requests.
 *
 * Locking
 * ────────
 *  Each client slot has its own mutex. It guards every field of the slot and
 *  is held for every write to the client's socket, so RTSP responses and
 *  interleaved RTP packets can never interleave on the wire, and a socket is
 *  never closed while another task is writing to it.
 */

#include "rtsp_audio_server.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

// ── Constants ──────────────────────────────────────────────────────────────

#define MAX_CLIENTS             4
#define RTSP_RX_BUF_SIZE        2048
#define RESP_BUF_SIZE           1024
#define URL_MAX                 128
#define SERVER_RTP_PORT         5004
#define SERVER_RTCP_PORT        5005

#define RTSP_TASK_STACK         (6 * 1024)
#define RTSP_TASK_PRIORITY      6
#define SENDER_TASK_STACK       (4 * 1024)
#define SENDER_TASK_PRIORITY    7

/* Advertised in the Session header; clients send a keepalive well within it. */
#define SESSION_TIMEOUT_S       60
/* UDP and not-yet-playing clients are dropped after this long without any
 * RTSP traffic. TCP clients that are playing are covered by TCP keepalive. */
#define IDLE_TIMEOUT_US         ((int64_t)(SESSION_TIMEOUT_S + 30) * 1000000)
#define TCP_SEND_TIMEOUT_S      2

#define DEFAULT_BUFFER_MS       500
#define PACKET_MS               10
/* 720 samples × 2 bytes = 1440 bytes, under the 1500-byte MTU with headers. */
#define MAX_RTP_PAYLOAD_SAMPLES 720
#define RTP_HEADER_SIZE         12
#define RTP_PT_L16              96

static const char *TAG = "rtsp_server";

// ── Per-client session ─────────────────────────────────────────────────────

typedef struct {
    SemaphoreHandle_t  lock;
    int                sock;       /* RTSP TCP socket; -1 = free slot          */
    char               peer_ip[16];
    struct sockaddr_in rtp_dst;    /* UDP destination (UDP transport only)     */
    uint32_t           session_id;
    bool               setup;
    bool               playing;
    bool               started;    /* rtp_seq / rtp_ts have been initialised  */
    bool               use_tcp;
    uint8_t            tcp_channel;
    uint16_t           rtp_seq;
    uint32_t           rtp_ts;
    int64_t            last_activity_us;
    size_t             rx_len;
    char               rx[RTSP_RX_BUF_SIZE + 1];
} rtsp_client_t;

// ── Module state ───────────────────────────────────────────────────────────

static rtsp_client_t        s_clients[MAX_CLIENTS];
static int                  s_listen_sock = -1;
static int                  s_rtp_sock    = -1;
static uint32_t             s_sample_rate;
static uint16_t             s_rtsp_port;
static uint32_t             s_ssrc;
static size_t               s_packet_samples;
static char                 s_local_ip[16];
static StreamBufferHandle_t s_audio_buf;
static volatile uint32_t    s_dropped_samples;

// ── Small helpers ──────────────────────────────────────────────────────────

/* TCP is a byte stream; make sure the whole buffer is written. */
static int send_all(int sock, const void *buf, size_t len)
{
    const uint8_t *p    = buf;
    size_t         sent = 0;
    while (sent < len) {
        int n = send(sock, p + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        return -1;
    }
    return 0;
}

/* Caller holds c->lock. */
static void close_client_locked(rtsp_client_t *c, const char *why)
{
    if (c->sock < 0)
        return;
    ESP_LOGI(TAG, "Client %s closed: %s", c->peer_ip, why);
    close(c->sock);
    c->sock       = -1;
    c->setup      = false;
    c->playing    = false;
    c->started    = false;
    c->session_id = 0;
    c->rx_len     = 0;
}

/*
 * Find a header in a NUL-terminated request and return a pointer to its value
 * (leading whitespace skipped), or NULL. Header names are case-insensitive.
 */
static const char *find_header(const char *req, const char *name)
{
    const size_t name_len = strlen(name);
    const char  *line     = strstr(req, "\r\n");
    while (line) {
        line += 2;
        if (line[0] == '\r' || line[0] == '\0')
            return NULL;
        if (strncasecmp(line, name, name_len) == 0 && line[name_len] == ':') {
            const char *v = line + name_len + 1;
            while (*v == ' ' || *v == '\t')
                ++v;
            return v;
        }
        line = strstr(line, "\r\n");
    }
    return NULL;
}

/* Search for `key` inside a single header value (up to the end of its line). */
static const char *find_in_header(const char *value, const char *key)
{
    if (!value)
        return NULL;
    const char *eol = strstr(value, "\r\n");
    const char *p   = strstr(value, key);
    return (p && (!eol || p < eol)) ? p + strlen(key) : NULL;
}

/* Copy the request URL ("METHOD <url> RTSP/1.0") into out. */
static void request_url(const char *req, char *out, size_t maxlen)
{
    out[0]          = '\0';
    const char *sp1 = strchr(req, ' ');
    if (!sp1)
        return;
    const char *sp2 = strchr(sp1 + 1, ' ');
    if (!sp2)
        return;
    size_t len = (size_t)(sp2 - sp1 - 1);
    if (len >= maxlen)
        len = maxlen - 1;
    memcpy(out, sp1 + 1, len);
    out[len] = '\0';
}

/* URL of the single track, derived from the URL the client used. */
static void track_url(const char *req, char *out, size_t maxlen)
{
    char url[URL_MAX];
    request_url(req, url, sizeof(url));
    if (strstr(url, "trackID=0")) {
        strlcpy(out, url, maxlen);
        return;
    }
    size_t len = strlen(url);
    snprintf(out, maxlen, "%s%strackID=0", url, (len > 0 && url[len - 1] == '/') ? "" : "/");
}

// ── RTSP request handling ──────────────────────────────────────────────────

static size_t build_sdp(char *out, size_t maxlen)
{
    int n = snprintf(out, maxlen,
                     "v=0\r\n"
                     "o=- %" PRIu32 " 1 IN IP4 %s\r\n"
                     "s=ESP32 I2S Audio\r\n"
                     "c=IN IP4 0.0.0.0\r\n"
                     "t=0 0\r\n"
                     "a=control:*\r\n"
                     "m=audio 0 RTP/AVP %d\r\n"
                     "a=rtpmap:%d L16/%" PRIu32 "/1\r\n"
                     "a=ptime:%d\r\n"
                     "a=control:trackID=0\r\n",
                     s_ssrc, s_local_ip, RTP_PT_L16, RTP_PT_L16, s_sample_rate, PACKET_MS);
    return n > 0 ? (size_t)n : 0;
}

/*
 * Handle one complete request (headers NUL-terminated). Caller holds c->lock.
 * Sends the response and may close the client.
 */
static void handle_request_locked(rtsp_client_t *c, const char *req)
{
    char        resp[RESP_BUF_SIZE];
    const char *cseq_v = find_header(req, "CSeq");
    const int   cseq   = cseq_v ? atoi(cseq_v) : 0;
    int         n      = 0;
    bool        close_after = false;

#define RESP(...) n = snprintf(resp, sizeof(resp), __VA_ARGS__)
#define IS(m) (strncmp(req, m " ", sizeof(m)) == 0)

    if (IS("OPTIONS")) {
        RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
             "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n"
             "\r\n",
             cseq);

    } else if (IS("DESCRIBE")) {
        char   sdp[512];
        char   url[URL_MAX];
        size_t sdp_len = build_sdp(sdp, sizeof(sdp));
        request_url(req, url, sizeof(url));
        size_t url_len = strlen(url);
        RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
             "Content-Base: %s%s\r\n"
             "Content-Type: application/sdp\r\n"
             "Content-Length: %zu\r\n"
             "\r\n%s",
             cseq, url, (url_len > 0 && url[url_len - 1] == '/') ? "" : "/", sdp_len, sdp);

    } else if (IS("SETUP")) {
        const char *transport = find_header(req, "Transport");
        if (!transport) {
            RESP("RTSP/1.0 461 Unsupported Transport\r\nCSeq: %d\r\n\r\n", cseq);
        } else if (find_in_header(transport, "RTP/AVP/TCP")) {
            const char *ch     = find_in_header(transport, "interleaved=");
            c->use_tcp         = true;
            c->tcp_channel     = ch ? (uint8_t)atoi(ch) : 0;
            c->setup           = true;
            if (c->session_id == 0)
                c->session_id = esp_random() | 1;
            int one = 1;
            setsockopt(c->sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                 "Session: %08" PRIX32 ";timeout=%d\r\n"
                 "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d;ssrc=%08" PRIX32 "\r\n"
                 "\r\n",
                 cseq, c->session_id, SESSION_TIMEOUT_S, c->tcp_channel, c->tcp_channel + 1, s_ssrc);
        } else {
            const char *cp   = find_in_header(transport, "client_port=");
            const int   port = cp ? atoi(cp) : 0;
            if (port <= 0 || port > 65535) {
                RESP("RTSP/1.0 461 Unsupported Transport\r\nCSeq: %d\r\n\r\n", cseq);
            } else {
                c->use_tcp                   = false;
                c->rtp_dst.sin_family        = AF_INET;
                c->rtp_dst.sin_port          = htons((uint16_t)port);
                c->rtp_dst.sin_addr.s_addr   = inet_addr(c->peer_ip);
                c->setup                     = true;
                if (c->session_id == 0)
                    c->session_id = esp_random() | 1;
                RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                     "Session: %08" PRIX32 ";timeout=%d\r\n"
                     "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08" PRIX32 "\r\n"
                     "\r\n",
                     cseq, c->session_id, SESSION_TIMEOUT_S, port, port + 1, SERVER_RTP_PORT,
                     SERVER_RTCP_PORT, s_ssrc);
            }
        }

    } else if (IS("PLAY")) {
        if (!c->setup) {
            RESP("RTSP/1.0 455 Method Not Valid in This State\r\nCSeq: %d\r\n\r\n", cseq);
        } else {
            if (!c->started) {
                c->rtp_seq = (uint16_t)esp_random();
                c->rtp_ts  = esp_random();
                c->started = true;
            }
            c->playing = true;
            char turl[URL_MAX + 16];
            track_url(req, turl, sizeof(turl));
            ESP_LOGI(TAG, "PLAY: client %s (%s)", c->peer_ip, c->use_tcp ? "TCP" : "UDP");
            RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\n"
                 "Session: %08" PRIX32 ";timeout=%d\r\n"
                 "Range: npt=0.000-\r\n"
                 "RTP-Info: url=%s;seq=%u;rtptime=%" PRIu32 "\r\n"
                 "\r\n",
                 cseq, c->session_id, SESSION_TIMEOUT_S, turl, c->rtp_seq, c->rtp_ts);
        }

    } else if (IS("PAUSE")) {
        c->playing = false;
        RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %08" PRIX32 "\r\n\r\n", cseq, c->session_id);

    } else if (IS("GET_PARAMETER") || IS("SET_PARAMETER")) {
        /* Used by clients as a keepalive; activity time is already updated. */
        RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %08" PRIX32 "\r\n\r\n", cseq, c->session_id);

    } else if (IS("TEARDOWN")) {
        c->playing  = false;
        close_after = true;
        RESP("RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: %08" PRIX32 "\r\n\r\n", cseq, c->session_id);

    } else {
        RESP("RTSP/1.0 501 Not Implemented\r\nCSeq: %d\r\n\r\n", cseq);
    }

#undef RESP
#undef IS

    if (n <= 0 || (size_t)n >= sizeof(resp)) {
        close_client_locked(c, "response too large");
        return;
    }
    if (send_all(c->sock, resp, (size_t)n) != 0) {
        close_client_locked(c, "send failed");
        return;
    }
    if (close_after)
        close_client_locked(c, "TEARDOWN");
}

/* Size of the body announced by Content-Length, or 0. */
static size_t content_length(const char *headers)
{
    const char *v = find_header(headers, "Content-Length");
    long        n = v ? strtol(v, NULL, 10) : 0;
    return n > 0 ? (size_t)n : 0;
}

/*
 * Consume every complete message in c->rx. Partial messages stay buffered
 * until more data arrives. Interleaved binary frames ('$'), which clients use
 * to send RTCP receiver reports over TCP, are skipped. Caller holds c->lock.
 */
static void process_rx_locked(rtsp_client_t *c)
{
    while (c->sock >= 0 && c->rx_len > 0) {
        size_t msg_len;

        if (c->rx[0] == '$') {
            if (c->rx_len < 4)
                return;
            msg_len = 4 + (((size_t)(uint8_t)c->rx[2] << 8) | (uint8_t)c->rx[3]);
            if (msg_len > RTSP_RX_BUF_SIZE) {
                close_client_locked(c, "interleaved frame too large");
                return;
            }
            if (c->rx_len < msg_len)
                return;
        } else {
            c->rx[c->rx_len] = '\0';
            char *end        = strstr(c->rx, "\r\n\r\n");
            if (!end) {
                if (c->rx_len >= RTSP_RX_BUF_SIZE)
                    close_client_locked(c, "request too large");
                return;
            }
            const size_t hdr_len = (size_t)(end - c->rx) + 4;
            const char   saved   = c->rx[hdr_len];
            c->rx[hdr_len]       = '\0';
            msg_len              = hdr_len + content_length(c->rx);
            if (msg_len > RTSP_RX_BUF_SIZE) {
                close_client_locked(c, "request too large");
                return;
            }
            if (c->rx_len < msg_len) {
                c->rx[hdr_len] = saved;
                return;
            }
            handle_request_locked(c, c->rx);
            if (c->sock < 0)
                return;
            c->rx[hdr_len] = saved;
        }

        memmove(c->rx, c->rx + msg_len, c->rx_len - msg_len);
        c->rx_len -= msg_len;
    }
}

// ── RTSP server task ───────────────────────────────────────────────────────

static void accept_client(void)
{
    struct sockaddr_in caddr;
    socklen_t          caddrlen = sizeof(caddr);
    int                nsock    = accept(s_listen_sock, (struct sockaddr *)&caddr, &caddrlen);
    if (nsock < 0)
        return;

    /* Bound how long a stalled client can block a send. */
    struct timeval sndtv = {.tv_sec = TCP_SEND_TIMEOUT_S, .tv_usec = 0};
    setsockopt(nsock, SOL_SOCKET, SO_SNDTIMEO, &sndtv, sizeof(sndtv));

    /* Detect clients that vanish without closing (power loss, Wi-Fi drop). */
    int on = 1, idle = 10, intvl = 5, cnt = 3;
    setsockopt(nsock, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
    setsockopt(nsock, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    setsockopt(nsock, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
    setsockopt(nsock, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));

    for (int i = 0; i < MAX_CLIENTS; ++i) {
        rtsp_client_t *c = &s_clients[i];
        xSemaphoreTake(c->lock, portMAX_DELAY);
        if (c->sock < 0) {
            c->sock             = nsock;
            c->setup            = false;
            c->playing          = false;
            c->started          = false;
            c->use_tcp          = false;
            c->session_id       = 0;
            c->rx_len           = 0;
            c->last_activity_us = esp_timer_get_time();
            inet_ntoa_r(caddr.sin_addr, c->peer_ip, sizeof(c->peer_ip));
            xSemaphoreGive(c->lock);
            ESP_LOGI(TAG, "New client: %s (slot %d)", c->peer_ip, i);
            return;
        }
        xSemaphoreGive(c->lock);
    }

    ESP_LOGW(TAG, "Client limit reached — rejecting");
    close(nsock);
}

static void service_client(rtsp_client_t *c, int sock)
{
    /* Skip a client whose lock is busy (e.g. a slow send); select() will
     * report it again next time round. */
    if (xSemaphoreTake(c->lock, 0) != pdTRUE)
        return;

    if (c->sock == sock) {
        int n = recv(sock, c->rx + c->rx_len, RTSP_RX_BUF_SIZE - c->rx_len, MSG_DONTWAIT);
        if (n == 0) {
            close_client_locked(c, "disconnected");
        } else if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                close_client_locked(c, "recv error");
        } else {
            c->rx_len += (size_t)n;
            c->last_activity_us = esp_timer_get_time();
            process_rx_locked(c);
        }
    }
    xSemaphoreGive(c->lock);
}

static void expire_idle_clients(void)
{
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        rtsp_client_t *c = &s_clients[i];
        if (xSemaphoreTake(c->lock, 0) != pdTRUE)
            continue;
        if (c->sock >= 0 && !(c->use_tcp && c->playing) && now - c->last_activity_us > IDLE_TIMEOUT_US)
            close_client_locked(c, "session timed out");
        xSemaphoreGive(c->lock);
    }
}

static void rtsp_server_task(void *pvParam)
{
    while (true) {
        fd_set rfds;
        int    fds[MAX_CLIENTS];
        int    maxfd = s_listen_sock;

        FD_ZERO(&rfds);
        FD_SET(s_listen_sock, &rfds);
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            fds[i] = -1;
            if (xSemaphoreTake(s_clients[i].lock, 0) == pdTRUE) {
                fds[i] = s_clients[i].sock;
                xSemaphoreGive(s_clients[i].lock);
            }
            if (fds[i] >= 0) {
                FD_SET(fds[i], &rfds);
                if (fds[i] > maxfd)
                    maxfd = fds[i];
            }
        }

        struct timeval tv    = {.tv_sec = 0, .tv_usec = 500000};
        int            ready = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0 && errno != EINTR) {
            ESP_LOGW(TAG, "select: errno %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
        } else if (ready > 0) {
            for (int i = 0; i < MAX_CLIENTS; ++i) {
                if (fds[i] >= 0 && FD_ISSET(fds[i], &rfds))
                    service_client(&s_clients[i], fds[i]);
            }
            if (FD_ISSET(s_listen_sock, &rfds))
                accept_client();
        }

        expire_idle_clients();
    }
}

// ── RTP sender task ────────────────────────────────────────────────────────

static void rtp_sender_task(void *pvParam)
{
    static int16_t samples[MAX_RTP_PAYLOAD_SAMPLES];
    static uint8_t frame[4 + RTP_HEADER_SIZE + MAX_RTP_PAYLOAD_SAMPLES * 2];

    uint8_t *const rtp         = frame + 4;
    uint8_t *const payload     = rtp + RTP_HEADER_SIZE;
    const size_t   want        = s_packet_samples * sizeof(int16_t);
    const size_t   rtp_len     = RTP_HEADER_SIZE + want;

    rtp[0] = 0x80;       /* V=2, P=0, X=0, CC=0 */
    rtp[1] = RTP_PT_L16; /* M=0                 */
    rtp[8]  = (s_ssrc >> 24) & 0xFF;
    rtp[9]  = (s_ssrc >> 16) & 0xFF;
    rtp[10] = (s_ssrc >> 8) & 0xFF;
    rtp[11] = s_ssrc & 0xFF;

    while (true) {
        size_t got = 0;
        while (got < want)
            got += xStreamBufferReceive(s_audio_buf, (uint8_t *)samples + got, want - got, portMAX_DELAY);

        for (size_t j = 0; j < s_packet_samples; ++j) {
            payload[j * 2]     = (uint8_t)((samples[j] >> 8) & 0xFF);
            payload[j * 2 + 1] = (uint8_t)(samples[j] & 0xFF);
        }

        for (int i = 0; i < MAX_CLIENTS; ++i) {
            rtsp_client_t *c = &s_clients[i];
            xSemaphoreTake(c->lock, portMAX_DELAY);
            if (c->sock >= 0 && c->playing) {
                rtp[2] = (c->rtp_seq >> 8) & 0xFF;
                rtp[3] = c->rtp_seq & 0xFF;
                rtp[4] = (c->rtp_ts >> 24) & 0xFF;
                rtp[5] = (c->rtp_ts >> 16) & 0xFF;
                rtp[6] = (c->rtp_ts >> 8) & 0xFF;
                rtp[7] = c->rtp_ts & 0xFF;

                if (c->use_tcp) {
                    frame[0] = '$';
                    frame[1] = c->tcp_channel;
                    frame[2] = (rtp_len >> 8) & 0xFF;
                    frame[3] = rtp_len & 0xFF;
                    if (send_all(c->sock, frame, 4 + rtp_len) != 0)
                        close_client_locked(c, "RTP send failed");
                } else {
                    sendto(s_rtp_sock, rtp, rtp_len, 0, (struct sockaddr *)&c->rtp_dst, sizeof(c->rtp_dst));
                }
                ++c->rtp_seq;
                c->rtp_ts += (uint32_t)s_packet_samples;
            }
            xSemaphoreGive(c->lock);
        }
    }
}

// ── Public API ─────────────────────────────────────────────────────────────

esp_err_t rtsp_audio_server_start(const rtsp_audio_server_config_t *cfg)
{
    s_sample_rate    = cfg->sample_rate ? cfg->sample_rate : 16000;
    s_rtsp_port      = cfg->port ? cfg->port : 554;
    s_ssrc           = esp_random();
    s_packet_samples = s_sample_rate * PACKET_MS / 1000;
    if (s_packet_samples > MAX_RTP_PAYLOAD_SAMPLES)
        s_packet_samples = MAX_RTP_PAYLOAD_SAMPLES;

    const uint32_t buffer_ms   = cfg->buffer_ms ? cfg->buffer_ms : DEFAULT_BUFFER_MS;
    size_t         buf_samples = (size_t)s_sample_rate * buffer_ms / 1000;
    if (buf_samples < 4 * s_packet_samples)
        buf_samples = 4 * s_packet_samples;
    s_audio_buf = xStreamBufferCreate(buf_samples * sizeof(int16_t), s_packet_samples * sizeof(int16_t));
    if (!s_audio_buf)
        return ESP_ERR_NO_MEM;

    for (int i = 0; i < MAX_CLIENTS; ++i) {
        memset(&s_clients[i], 0, sizeof(s_clients[i]));
        s_clients[i].sock = -1;
        s_clients[i].lock = xSemaphoreCreateMutex();
        if (!s_clients[i].lock)
            return ESP_ERR_NO_MEM;
    }

    strlcpy(s_local_ip, "0.0.0.0", sizeof(s_local_ip));
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK)
        esp_ip4addr_ntoa(&ip_info.ip, s_local_ip, sizeof(s_local_ip));

    /* UDP socket for outbound RTP, bound to the port we advertise. */
    s_rtp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_rtp_sock < 0) {
        ESP_LOGE(TAG, "UDP socket failed: errno %d", errno);
        return ESP_FAIL;
    }
    struct sockaddr_in raddr = {
        .sin_family      = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port        = htons(SERVER_RTP_PORT),
    };
    if (bind(s_rtp_sock, (struct sockaddr *)&raddr, sizeof(raddr)) != 0)
        ESP_LOGW(TAG, "Could not bind RTP port %d: errno %d", SERVER_RTP_PORT, errno);

    /* TCP socket for RTSP. */
    s_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_listen_sock < 0) {
        ESP_LOGE(TAG, "TCP socket failed: errno %d", errno);
        close(s_rtp_sock);
        return ESP_FAIL;
    }
    int opt = 1;
    setsockopt(s_listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in saddr = {
        .sin_family      = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port        = htons(s_rtsp_port),
    };
    if (bind(s_listen_sock, (struct sockaddr *)&saddr, sizeof(saddr)) != 0 ||
        listen(s_listen_sock, MAX_CLIENTS) != 0) {
        ESP_LOGE(TAG, "bind/listen failed: errno %d", errno);
        close(s_rtp_sock);
        close(s_listen_sock);
        return ESP_FAIL;
    }
    fcntl(s_listen_sock, F_SETFL, O_NONBLOCK);

    if (xTaskCreatePinnedToCore(rtp_sender_task, "rtp_sender", SENDER_TASK_STACK, NULL, SENDER_TASK_PRIORITY,
                                NULL, 0) != pdPASS ||
        xTaskCreatePinnedToCore(rtsp_server_task, "rtsp_server", RTSP_TASK_STACK, NULL, RTSP_TASK_PRIORITY, NULL,
                                0) != pdPASS)
        return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "RTSP server ready → rtsp://%s:%d/stream (L16 %" PRIu32 " Hz, %u-sample packets, %" PRIu32
             " ms buffer)",
             s_local_ip, s_rtsp_port, s_sample_rate, (unsigned)s_packet_samples, buffer_ms);
    return ESP_OK;
}

void rtsp_audio_server_send_audio(const int16_t *samples, size_t n_samples)
{
    if (!s_audio_buf || !samples || n_samples == 0)
        return;

    const size_t bytes = n_samples * sizeof(int16_t);
    if (xStreamBufferSpacesAvailable(s_audio_buf) < bytes) {
        s_dropped_samples += (uint32_t)n_samples;
        return;
    }
    xStreamBufferSend(s_audio_buf, samples, bytes, 0);
}

void rtsp_audio_server_get_stats(rtsp_audio_server_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->dropped_samples = s_dropped_samples;
    if (s_audio_buf)
        out->buffered_samples = (uint32_t)(xStreamBufferBytesAvailable(s_audio_buf) / sizeof(int16_t));
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        /* Unlocked reads: these are only counters for the log. */
        if (s_clients[i].sock >= 0) {
            ++out->clients;
            if (s_clients[i].playing)
                ++out->playing_clients;
        }
    }
}
