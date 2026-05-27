#include "speech_task.h"
#include "goouuu_board.h"
#include "task_manager.h"

#include "driver/i2s_std.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "model_path.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

// ── UDP audio streaming (debug) ──────────────────
// Đổi IP thành IP của máy tính trong cùng WiFi
#define STREAM_PC_IP   "192.168.1.24"
#define STREAM_PORT    4444
// ─────────────────────────────────────────────────

static const char *TAG = "speech";

static i2s_chan_handle_t          s_rx_chan   = NULL;
static const esp_afe_sr_iface_t  *s_afe_hdl  = NULL;
static esp_afe_sr_data_t         *s_afe_data = NULL;
static int                        s_udp_sock = -1;
static struct sockaddr_in         s_udp_addr;

// ──────────────────────────────────────────────
// I2S mic (INMP441)
// ──────────────────────────────────────────────
static esp_err_t mic_i2s_init(void)
{
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx_chan);
    if (err != ESP_OK) { ESP_LOGE(TAG, "i2s_new_channel: %s", esp_err_to_name(err)); return err; }

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
                        I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GOOUUU_MIC_SCK,
            .ws   = GOOUUU_MIC_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = GOOUUU_MIC_SD,
            .invert_flags = {0},
        },
    };
    err = i2s_channel_init_std_mode(s_rx_chan, &std_cfg);
    if (err != ESP_OK) { ESP_LOGE(TAG, "i2s_init_std: %s", esp_err_to_name(err)); return err; }

    err = i2s_channel_enable(s_rx_chan);
    if (err != ESP_OK) ESP_LOGE(TAG, "i2s_enable: %s", esp_err_to_name(err));
    return err;
}

// ──────────────────────────────────────────────
// Feed task: I2S → AFE (runs on Core 1)
// ──────────────────────────────────────────────
static void feed_task(void *arg)
{
    int chunk = s_afe_hdl->get_feed_chunksize(s_afe_data);
    // MONO mode on ESP32-S3 still delivers L+R interleaved → read 2×chunk, keep L (even indices)
    int32_t *raw = malloc(chunk * 2 * sizeof(int32_t));
    int16_t *buf = malloc(chunk * sizeof(int16_t));

    if (!raw || !buf) {
        ESP_LOGE(TAG, "feed_task: alloc failed");
        free(raw); free(buf);
        vTaskDelete(NULL);
        return;
    }

    static int s_zero_count = 0;
    static TickType_t s_last_vol_log = 0;
    while (g_system_running) {
        size_t bytes = 0;
        // Read 2×chunk raw samples (L+R interleaved)
        i2s_channel_read(s_rx_chan, raw, chunk * 2 * sizeof(int32_t), &bytes, portMAX_DELAY);
        int total = bytes / sizeof(int32_t);

        // INMP441 L/R=GND → left channel = even indices, 24-bit left-justified in 32-bit
        int n = 0;
        int64_t sum_sq = 0;
        int32_t or_sum = 0;
        for (int i = 0; i < total && n < chunk; i += 2) {
            int16_t s = (int16_t)(raw[i] >> 16);
            buf[n++] = s;
            sum_sq += (int64_t)s * s;
            or_sum |= raw[i];
        }

        // Cảnh báo nếu nhận toàn 0 (mic chưa cắm hoặc sai pin)
        if (or_sum == 0) {
            s_zero_count++;
            if (s_zero_count == 50) {
                ESP_LOGE(TAG, "I2S data all zeros! Check mic wiring: WS=%d SCK=%d SD=%d",
                         GOOUUU_MIC_WS, GOOUUU_MIC_SCK, GOOUUU_MIC_SD);
            }
        } else {
            s_zero_count = 0;
            // Log RMS volume every 2s
            TickType_t now = xTaskGetTickCount();
            if ((now - s_last_vol_log) >= pdMS_TO_TICKS(2000)) {
                s_last_vol_log = now;
                float rms = sqrtf((float)sum_sq / n);
                float db  = (rms > 0) ? 20.0f * log10f(rms / 32768.0f) : -100.0f;
                ESP_LOGI(TAG, "RAW MIC rms=%.0f vol=%.1f dB", rms, db);
            }
        }

        s_afe_hdl->feed(s_afe_data, buf);

        // Stream raw PCM to PC for debug
        if (s_udp_sock >= 0) {
            sendto(s_udp_sock, buf, n * sizeof(int16_t), 0,
                   (struct sockaddr *)&s_udp_addr, sizeof(s_udp_addr));
        }
    }

    free(raw); free(buf);
    vTaskDelete(NULL);
}

// ──────────────────────────────────────────────
// Speech task (fetch + command handling)
// ──────────────────────────────────────────────
void speech_task(void *pvParameter)
{
    ESP_LOGI(TAG, "Speech task started");

    // ── 1. Load models from "model" partition ──
    srmodel_list_t *models = esp_srmodel_init("model");
    if (!models) {
        ESP_LOGE(TAG, "esp_srmodel_init failed – check 'model' partition");
        vTaskDelete(NULL); return;
    }

    char *wn_name = esp_srmodel_filter(models, ESP_WN_PREFIX, NULL);
    char *mn_name = esp_srmodel_filter(models, ESP_MN_PREFIX, ESP_MN_ENGLISH);
    ESP_LOGI(TAG, "WakeNet: %s | MultiNet: %s",
             wn_name ? wn_name : "NONE", mn_name ? mn_name : "NONE");

    // ── 2. AFE config & create ──
    // "M" = 1 mic channel, no reference
    afe_config_t *afe_cfg = afe_config_init("M", models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    if (!afe_cfg) {
        ESP_LOGE(TAG, "afe_config_init failed");
        vTaskDelete(NULL); return;
    }
    afe_cfg->wakenet_init        = (wn_name != NULL);
    afe_cfg->wakenet_model_name  = wn_name;
    afe_cfg->aec_init            = false;
    afe_cfg->se_init             = false;  // 1 mic: SE disabled
    afe_cfg->vad_init            = true;
    afe_cfg->agc_init            = true;
    afe_cfg->agc_mode            = AFE_AGC_MODE_WAKENET;
    afe_cfg->memory_alloc_mode   = AFE_MEMORY_ALLOC_MORE_PSRAM;
    afe_cfg->afe_perferred_core  = 1;
    afe_config_check(afe_cfg);

    s_afe_hdl  = esp_afe_handle_from_config(afe_cfg);
    s_afe_data = s_afe_hdl->create_from_config(afe_cfg);
    afe_config_free(afe_cfg);

    if (!s_afe_data) {
        ESP_LOGE(TAG, "AFE create_from_config failed");
        vTaskDelete(NULL); return;
    }
    ESP_LOGI(TAG, "AFE feed_chunk=%d", s_afe_hdl->get_feed_chunksize(s_afe_data));

    // ── 3. MultiNet ──
    esp_mn_iface_t     *multinet = NULL;
    model_iface_data_t *mn_data  = NULL;

    if (mn_name) {
        multinet = esp_mn_handle_from_name(mn_name);
        mn_data  = multinet->create(mn_name, 6000);  // 6s listen timeout

        esp_mn_commands_alloc(multinet, mn_data);
        esp_mn_commands_add(SPEECH_CMD_CAPTURE, "capture");
        esp_mn_commands_add(SPEECH_CMD_CAPTURE, "take a photo");
        esp_mn_commands_add(SPEECH_CMD_START,   "start");
        esp_mn_commands_add(SPEECH_CMD_STOP,    "stop");
        esp_mn_commands_add(SPEECH_CMD_SING,    "sing a song");
        esp_mn_error_t *err = esp_mn_commands_update();
        if (err) ESP_LOGW(TAG, "%d command(s) failed to parse", err->num);
        esp_mn_commands_print();
    }

    // ── 4. I2S mic ──
    if (mic_i2s_init() != ESP_OK) {
        ESP_LOGE(TAG, "I2S mic init failed"); vTaskDelete(NULL); return;
    }

    // ── 4b. UDP stream socket ──
    s_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_udp_sock >= 0) {
        memset(&s_udp_addr, 0, sizeof(s_udp_addr));
        s_udp_addr.sin_family      = AF_INET;
        s_udp_addr.sin_port        = htons(STREAM_PORT);
        inet_aton(STREAM_PC_IP, &s_udp_addr.sin_addr);
        ESP_LOGI(TAG, "UDP stream → %s:%d", STREAM_PC_IP, STREAM_PORT);
    }

    // ── 5. Feed task (Core 1, prio 6) ──
    xTaskCreatePinnedToCore(feed_task, "sr_feed", 4096, NULL, 6, NULL, 1);

    // ── 6. Fetch loop ──
    bool listening = false;
    vad_state_t last_vad = VAD_SILENCE;
    ESP_LOGI(TAG, "Listening for wake word...");

    while (g_system_running) {
        afe_fetch_result_t *res = s_afe_hdl->fetch(s_afe_data);
        if (!res) continue;

        // Log khi VAD chuyển trạng thái
        if (res->vad_state != last_vad) {
            last_vad = res->vad_state;
            ESP_LOGI(TAG, "VAD: %s", res->vad_state == VAD_SPEECH ? "SPEECH" : "silence");
        }

        // Wake word detected → switch to command mode
        if (res->wakeup_state == WAKENET_DETECTED) {
            ESP_LOGI(TAG, "Wake word detected (idx=%d)! Listening for command...",
                     res->wake_word_index);
            listening = true;
            if (multinet && mn_data) multinet->clean(mn_data);
        }

        if (!listening || !multinet || !mn_data) continue;

        // MultiNet command detection
        esp_mn_state_t mn_state = multinet->detect(mn_data, res->data);

        // Log intermediate: show what model is hearing even before final detection
        if (mn_state == ESP_MN_STATE_DETECTING) {
            esp_mn_results_t *r = multinet->get_results(mn_data);
            if (r && r->num > 0 && r->raw_string[0] != '\0') {
                ESP_LOGD(TAG, "  hearing: \"%s\" (top: id=%d prob=%.2f)",
                         r->raw_string, r->command_id[0], r->prob[0]);
            }
        }

        if (mn_state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t *r = multinet->get_results(mn_data);
            int cmd_id = r->command_id[0];
            // Log tất cả candidates
            ESP_LOGI(TAG, "Detected: raw=\"%s\" str=\"%s\"", r->raw_string, r->string);
            for (int i = 0; i < r->num && i < ESP_MN_RESULT_MAX_NUM; i++) {
                ESP_LOGI(TAG, "  [%d] cmd_id=%d prob=%.2f", i, r->command_id[i], r->prob[i]);
            }

            switch ((speech_cmd_t)cmd_id) {
            case SPEECH_CMD_CAPTURE:
                g_voice_capture_request = true;
                break;
            case SPEECH_CMD_START:
                g_capture_enabled = true;
                ESP_LOGI(TAG, "Capture ENABLED by voice");
                break;
            case SPEECH_CMD_STOP:
                g_capture_enabled = false;
                ESP_LOGI(TAG, "Capture DISABLED by voice");
                break;
            case SPEECH_CMD_SING:
                g_sing_request = true;
                ESP_LOGI(TAG, "Sing a song! Playing animation...");
                break;
            }
            listening = false;

        } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
            ESP_LOGW(TAG, "Command timeout");
            listening = false;
        }
    }

    i2s_channel_disable(s_rx_chan);
    i2s_del_channel(s_rx_chan);
    vTaskDelete(NULL);
}
