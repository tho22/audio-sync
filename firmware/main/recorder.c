#include "recorder.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "driver/i2s_std.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"

static const char *TAG = "recorder";

/* The INMP441 needs ~2^18 SCK cycles (~85 ms at 3.07 MHz) before its output is valid. */
#define STARTUP_DISCARD_MS 150
#define READ_FRAMES 256
#define SEND_CHUNK_BYTES 4096

static i2s_chan_handle_t s_rx;
static SemaphoreHandle_t s_lock;
static volatile bool s_dma_overrun;
static uint8_t s_send_buf[SEND_CHUNK_BYTES];

typedef struct {
    StreamBufferHandle_t sb;
    SemaphoreHandle_t done;
    size_t samples;
    volatile bool stop;
    esp_err_t result;
} capture_t;

static IRAM_ATTR bool on_recv_overflow(i2s_chan_handle_t handle, i2s_event_data_t *event, void *ctx)
{
    s_dma_overrun = true;
    return false;
}

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        p[i] = (v >> (8 * i)) & 0xff;
    }
}

static void write_wav_header(uint8_t *h, uint32_t data_len)
{
    memcpy(h, "RIFF", 4);
    put_u32(h + 4, 36 + data_len);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_u32(h + 16, 16);                                   /* fmt chunk size */
    put_u16(h + 20, 1);                                    /* PCM */
    put_u16(h + 22, 1);                                    /* mono */
    put_u32(h + 24, RECORDER_SAMPLE_RATE);
    put_u32(h + 28, RECORDER_SAMPLE_RATE * RECORDER_BYTES_PER_SAMPLE);
    put_u16(h + 32, RECORDER_BYTES_PER_SAMPLE);            /* block align */
    put_u16(h + 34, RECORDER_BYTES_PER_SAMPLE * 8);        /* bits per sample */
    memcpy(h + 36, "data", 4);
    put_u32(h + 40, data_len);
}

esp_err_t recorder_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock, ESP_ERR_NO_MEM, TAG, "mutex");

    /* 8 x 1023 frames of 32 bit = 32 KB DMA, ~170 ms of reserve */
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 1023;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_rx), TAG, "i2s_new_channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(RECORDER_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = CONFIG_AUDIO_SYNC_I2S_SCK_GPIO,
            .ws = CONFIG_AUDIO_SYNC_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = CONFIG_AUDIO_SYNC_I2S_SD_GPIO,
        },
    };
#ifdef CONFIG_AUDIO_SYNC_I2S_SLOT_RIGHT
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_RIGHT;   /* INMP441 L/R tied to VDD */
    const char *slot = "right";
#else
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;    /* INMP441 L/R tied to GND */
    const char *slot = "left";
#endif
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &std_cfg), TAG, "i2s init");

    i2s_event_callbacks_t cbs = {.on_recv_q_ovf = on_recv_overflow};
    ESP_RETURN_ON_ERROR(i2s_channel_register_event_callback(s_rx, &cbs, NULL), TAG, "i2s callbacks");

    ESP_LOGI(TAG, "I2S ready: SCK=%d WS=%d SD=%d, %d Hz, %s slot, stream clips at %.1f dBFS",
             CONFIG_AUDIO_SYNC_I2S_SCK_GPIO, CONFIG_AUDIO_SYNC_I2S_WS_GPIO,
             CONFIG_AUDIO_SYNC_I2S_SD_GPIO, RECORDER_SAMPLE_RATE,
             slot, recorder_clip_dbfs());
    return ESP_OK;
}

float recorder_clip_dbfs(void)
{
    /* The 24-bit sample sits in the upper bits of the 32-bit frame; shifting by
     * N and saturating to 16 bit clips at 2^(15+N) of 2^31. */
    return 20.0f * log10f(powf(2.0f, 15 + CONFIG_AUDIO_SYNC_PCM_SHIFT - 31));
}

/* Reads and drops the microphone's start-up phase, then clears the overrun flag. */
static esp_err_t start_capture(int32_t *scratch)
{
    esp_err_t err = i2s_channel_enable(s_rx);
    size_t discard = (size_t)RECORDER_SAMPLE_RATE * STARTUP_DISCARD_MS / 1000;
    while (err == ESP_OK && discard > 0) {
        size_t n = discard < READ_FRAMES ? discard : READ_FRAMES;
        size_t got = 0;
        err = i2s_channel_read(s_rx, scratch, n * sizeof(int32_t), &got, pdMS_TO_TICKS(1000));
        discard -= got / sizeof(int32_t);
    }
    s_dma_overrun = false;
    return err;
}

static void capture_task(void *arg)
{
    capture_t *c = arg;
    int32_t raw[READ_FRAMES];
    int16_t pcm[READ_FRAMES];
    size_t done = 0;

    esp_err_t err = start_capture(raw);
    while (err == ESP_OK && !c->stop && done < c->samples) {
        size_t want = c->samples - done < READ_FRAMES ? c->samples - done : READ_FRAMES;
        size_t got = 0;
        err = i2s_channel_read(s_rx, raw, want * sizeof(int32_t), &got, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) {
            break;
        }
        if (s_dma_overrun) {
            ESP_LOGE(TAG, "I2S DMA overrun after %u samples", (unsigned)done);
            err = ESP_FAIL;
            break;
        }
        size_t n = got / sizeof(int32_t);
        for (size_t i = 0; i < n; i++) {
            int32_t v = raw[i] >> CONFIG_AUDIO_SYNC_PCM_SHIFT;
            pcm[i] = v > INT16_MAX ? INT16_MAX : (v < INT16_MIN ? INT16_MIN : (int16_t)v);
        }
        size_t bytes = n * sizeof(int16_t);
        if (xStreamBufferSend(c->sb, pcm, bytes, 0) != bytes) {
            ESP_LOGE(TAG, "ring buffer overrun after %u samples: network too slow", (unsigned)done);
            err = ESP_ERR_NO_MEM;
            break;
        }
        done += n;
    }
    i2s_channel_disable(s_rx);
    /* INVALID_STATE is reserved for "busy", which the caller answers with 409 */
    c->result = err == ESP_ERR_INVALID_STATE ? ESP_FAIL : err;
    xSemaphoreGive(c->done);
    vTaskDelete(NULL);
}

esp_err_t recorder_stream_wav(uint32_t ms, recorder_sink_t sink, void *ctx)
{
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    capture_t c = {
        .samples = (size_t)((uint64_t)RECORDER_SAMPLE_RATE * ms / 1000),
        .result = ESP_OK,
    };
    const size_t total = c.samples * RECORDER_BYTES_PER_SAMPLE;
    c.sb = xStreamBufferCreate(CONFIG_AUDIO_SYNC_RING_KB * 1024, 1);
    c.done = xSemaphoreCreateBinary();
    esp_err_t err = (c.sb && c.done) ? ESP_OK : ESP_ERR_NO_MEM;

    uint8_t header[RECORDER_WAV_HEADER_LEN];
    write_wav_header(header, total);
    if (err == ESP_OK) {
        err = sink(ctx, header, sizeof(header));
    }
    if (err == ESP_OK) {
        /* Higher priority than the HTTP server: reading the mic must never wait for the network */
        if (xTaskCreate(capture_task, "capture", 4096, &c, 10, NULL) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        } else {
            size_t sent = 0;
            while (sent < total) {
                size_t n = xStreamBufferReceive(c.sb, s_send_buf, sizeof(s_send_buf), pdMS_TO_TICKS(2000));
                if (n == 0) {
                    err = ESP_ERR_TIMEOUT;   /* capture stopped; its result says why */
                    break;
                }
                err = sink(ctx, s_send_buf, n);
                if (err != ESP_OK) {
                    break;
                }
                sent += n;
            }
            c.stop = true;
            xSemaphoreTake(c.done, portMAX_DELAY);
            if (c.result != ESP_OK) {
                err = c.result;
            }
            ESP_LOGI(TAG, "streamed %u of %u bytes (%u ms): %s", (unsigned)sent, (unsigned)total,
                     (unsigned)ms, esp_err_to_name(err));
        }
    }

    if (c.sb) {
        vStreamBufferDelete(c.sb);
    }
    if (c.done) {
        vSemaphoreDelete(c.done);
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t recorder_measure_level(uint32_t ms, float *peak_dbfs, float *rms_dbfs)
{
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    static int32_t raw[READ_FRAMES];
    size_t left = (size_t)RECORDER_SAMPLE_RATE * ms / 1000;
    const size_t count = left;
    int32_t peak = 0;
    double sum_sq = 0;

    esp_err_t err = start_capture(raw);
    while (err == ESP_OK && left > 0) {
        size_t n = left < READ_FRAMES ? left : READ_FRAMES;
        size_t got = 0;
        err = i2s_channel_read(s_rx, raw, n * sizeof(int32_t), &got, pdMS_TO_TICKS(1000));
        for (size_t i = 0; i < got / sizeof(int32_t); i++) {
            int32_t v = raw[i] >> 8;     /* 24-bit sample */
            int32_t a = v < 0 ? -v : v;
            if (a > peak) {
                peak = a;
            }
            sum_sq += (double)v * v;
        }
        left -= got / sizeof(int32_t);
    }
    i2s_channel_disable(s_rx);
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        const double fs = 8388608.0;   /* 2^23 */
        *peak_dbfs = peak ? 20.0 * log10(peak / fs) : -150.0f;
        double rms = sqrt(sum_sq / count);
        *rms_dbfs = rms > 0 ? 20.0 * log10(rms / fs) : -150.0f;
    }
    return err;
}
