/*
 * Audio sync recorder: an ESP32-S3 with an INMP441 at the listening position.
 *
 * HTTP API (port 80):
 *   GET /status            JSON with device info
 *   GET /record?ms=N       records N ms, answers with a WAV (32-bit mono, 48 kHz)
 *   GET /last.wav          the last button-triggered recording
 *
 * The host tool (host/) starts a recording, plays a chirp train on the
 * Music Assistant players and computes their offset from the WAV.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "recorder.h"

static const char *TAG = "audio_sync";

/* Last button-triggered recording, guarded by s_last_lock */
static SemaphoreHandle_t s_last_lock;
static uint8_t *s_last_wav;
static size_t s_last_len;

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
    /* Power save adds latency and throttles the WAV download */
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "connecting to \"%s\"", CONFIG_AUDIO_SYNC_WIFI_SSID);
}

/* ---------- HTTP ---------- */

static esp_err_t send_wav(httpd_req_t *req, const uint8_t *wav, size_t len)
{
    httpd_resp_set_type(req, "audio/wav");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, (const char *)wav, len);
}

static esp_err_t status_handler(httpd_req_t *req)
{
    size_t last_len = 0;
    xSemaphoreTake(s_last_lock, portMAX_DELAY);
    if (s_last_wav) {
        last_len = s_last_len;
    }
    xSemaphoreGive(s_last_lock);

    char body[256];
    snprintf(body, sizeof(body),
             "{\"hostname\":\"%s\",\"sample_rate\":%d,\"bits\":%d,\"max_record_ms\":%d,"
             "\"last_recording_bytes\":%u}",
             CONFIG_AUDIO_SYNC_HOSTNAME, RECORDER_SAMPLE_RATE, RECORDER_BYTES_PER_SAMPLE * 8,
             CONFIG_AUDIO_SYNC_MAX_RECORD_MS, (unsigned)last_len);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t record_handler(httpd_req_t *req)
{
    uint32_t ms = 10000;
    char query[64], value[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "ms", value, sizeof(value)) == ESP_OK) {
        ms = strtoul(value, NULL, 10);
    }
    if (ms < 100 || ms > CONFIG_AUDIO_SYNC_MAX_RECORD_MS) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ms out of range");
    }

    uint8_t *wav;
    size_t len;
    esp_err_t err = recorder_record_wav(ms, &wav, &len);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "recording in progress");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    err = send_wav(req, wav, len);
    free(wav);
    return err;
}

static esp_err_t last_handler(httpd_req_t *req)
{
    xSemaphoreTake(s_last_lock, portMAX_DELAY);
    esp_err_t err;
    if (s_last_wav) {
        err = send_wav(req, s_last_wav, s_last_len);
    } else {
        err = httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no button recording yet");
    }
    xSemaphoreGive(s_last_lock);
    return err;
}

static void http_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.send_wait_timeout = 30;
    cfg.recv_wait_timeout = 30;
    cfg.lru_purge_enable = true;

    httpd_handle_t server;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    const httpd_uri_t uris[] = {
        {.uri = "/status", .method = HTTP_GET, .handler = status_handler},
        {.uri = "/record", .method = HTTP_GET, .handler = record_handler},
        {.uri = "/last.wav", .method = HTTP_GET, .handler = last_handler},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
}

/* ---------- Button ---------- */

static void button_task(void *arg)
{
    const gpio_num_t pin = CONFIG_AUDIO_SYNC_BUTTON_GPIO;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    int prev = 1;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        int level = gpio_get_level(pin);
        if (prev == 1 && level == 0) {
            ESP_LOGI(TAG, "button: recording %d ms", CONFIG_AUDIO_SYNC_BUTTON_RECORD_MS);
            /* Drop the old recording first so both never need PSRAM at once */
            xSemaphoreTake(s_last_lock, portMAX_DELAY);
            free(s_last_wav);
            s_last_wav = NULL;
            xSemaphoreGive(s_last_lock);

            uint8_t *wav;
            size_t len;
            esp_err_t err = recorder_record_wav(CONFIG_AUDIO_SYNC_BUTTON_RECORD_MS, &wav, &len);
            if (err == ESP_OK) {
                xSemaphoreTake(s_last_lock, portMAX_DELAY);
                s_last_wav = wav;
                s_last_len = len;
                xSemaphoreGive(s_last_lock);
                ESP_LOGI(TAG, "button recording ready at /last.wav");
            } else {
                ESP_LOGW(TAG, "button recording failed: %s", esp_err_to_name(err));
            }
        }
        prev = level;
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

    s_last_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(recorder_init());
    wifi_start();
    http_start();
    xTaskCreate(button_task, "button", 4096, NULL, 5, NULL);
}
