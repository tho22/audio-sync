/*
 * Audio sync recorder: an ESP32 with an INMP441 at the listening position.
 *
 * HTTP API (port 80):
 *   GET /status            JSON with device info
 *   GET /record?ms=N       records N ms and streams it as a WAV (16-bit mono, 48 kHz)
 *   GET /level?ms=N        JSON with the microphone peak/RMS level (default 1000 ms)
 *
 * The recording is streamed while it is made (chunked transfer), so no PSRAM
 * is needed. If a sample is lost the stream is cut off without its final
 * chunk, and the client sees an incomplete response instead of a WAV with a gap.
 *
 * The host tool (host/) starts a recording, plays a chirp train on the
 * Music Assistant players and computes their offset from the WAV.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "recorder.h"

static const char *TAG = "audio_sync";

/* ---------- WiFi ---------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, reconnecting");
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "got IP " IPSTR " (http://" IPSTR "/status)", IP2STR(&ev->ip_info.ip),
                 IP2STR(&ev->ip_info.ip));
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(netif, CONFIG_AUDIO_SYNC_HOSTNAME);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, CONFIG_AUDIO_SYNC_WIFI_SSID, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, CONFIG_AUDIO_SYNC_WIFI_PASSWORD, sizeof(wc.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    /* Power save adds latency spikes that could overrun the stream */
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "connecting to \"%s\"", CONFIG_AUDIO_SYNC_WIFI_SSID);
}

/* ---------- HTTP ---------- */

static uint32_t query_ms(httpd_req_t *req, uint32_t fallback)
{
    char query[64], value[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "ms", value, sizeof(value)) == ESP_OK) {
        return strtoul(value, NULL, 10);
    }
    return fallback;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    char body[256];
    snprintf(body, sizeof(body),
             "{\"hostname\":\"%s\",\"sample_rate\":%d,\"bits\":%d,\"max_record_ms\":%d,"
             "\"clip_dbfs\":%.1f,\"free_heap\":%u}",
             CONFIG_AUDIO_SYNC_HOSTNAME, RECORDER_SAMPLE_RATE, RECORDER_BYTES_PER_SAMPLE * 8,
             CONFIG_AUDIO_SYNC_MAX_RECORD_MS, recorder_clip_dbfs(), (unsigned)esp_get_free_heap_size());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t send_chunk(void *ctx, const uint8_t *data, size_t len)
{
    return httpd_resp_send_chunk(ctx, (const char *)data, len);
}

static esp_err_t record_handler(httpd_req_t *req)
{
    uint32_t ms = query_ms(req, 10000);
    if (ms < 100 || ms > CONFIG_AUDIO_SYNC_MAX_RECORD_MS) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ms out of range");
    }
    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_err_t err = recorder_stream_wav(ms, send_chunk, req);
    if (err == ESP_ERR_INVALID_STATE) {   /* busy: nothing has been sent yet */
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "recording in progress");
    }
    if (err == ESP_OK) {
        return httpd_resp_send_chunk(req, NULL, 0);
    }
    ESP_LOGW(TAG, "recording aborted: %s", esp_err_to_name(err));
    /* Headers may already be out: returning an error closes the socket without
     * the final chunk, so the client notices the incomplete stream. */
    return ESP_FAIL;
}

static esp_err_t level_handler(httpd_req_t *req)
{
    uint32_t ms = query_ms(req, 1000);
    if (ms < 50 || ms > 10000) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ms out of range");
    }
    float peak, rms;
    esp_err_t err = recorder_measure_level(ms, &peak, &rms);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "recording in progress");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    char body[128];
    snprintf(body, sizeof(body), "{\"peak_dbfs\":%.1f,\"rms_dbfs\":%.1f,\"clip_dbfs\":%.1f}",
             peak, rms, recorder_clip_dbfs());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static void http_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 6144;
    cfg.send_wait_timeout = 10;
    cfg.recv_wait_timeout = 10;
    cfg.lru_purge_enable = true;

    httpd_handle_t server;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    const httpd_uri_t uris[] = {
        {.uri = "/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/record", .method = HTTP_GET, .handler = record_handler},
        {.uri = "/level", .method = HTTP_GET, .handler = level_handler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(recorder_init());
    wifi_start();
    http_start();
}
