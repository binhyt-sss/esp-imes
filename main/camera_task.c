#include "task_manager.h"
#include "esp_camera.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_task_wdt.h"
#include "esp_system.h"

static const char *TAG = "camera_task";

void camera_task(void *pvParameter)
{
    (void)pvParameter;
    static uint32_t frame_seq = 0;
    TickType_t last_wake = xTaskGetTickCount();
    TickType_t last_mem_warn = 0;
    sensor_t *sensor = esp_camera_sensor_get();
    int current_framesize = g_camera_framesize_base;
    int current_quality = g_camera_quality_base;

    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "WDT add failed: %s", esp_err_to_name(wdt_err));
    }

    ESP_LOGI(TAG, "Camera task started");

    while (g_system_running) {
        esp_task_wdt_reset();

        if (!g_capture_enabled) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }

        if (sensor) {
            if (g_camera_framesize_target > 0 && g_camera_framesize_target != current_framesize) {
                sensor->set_framesize(sensor, (framesize_t)g_camera_framesize_target);
                current_framesize = g_camera_framesize_target;
                ESP_LOGI(TAG, "Camera framesize set to %d", current_framesize);
            }
            if (g_camera_quality_target > 0 && g_camera_quality_target != current_quality) {
                sensor->set_quality(sensor, g_camera_quality_target);
                current_quality = g_camera_quality_target;
                ESP_LOGI(TAG, "Camera quality set to %d", current_quality);
            }
        }

        // Memory pressure check (PSRAM)
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        if (free_psram > 0 && free_psram < PSRAM_LOW_WATERMARK_BYTES) {
            TickType_t now = xTaskGetTickCount();
            record_frame_drop(DROP_REASON_MEMORY_LOW, frame_seq + 1);
            if ((now - last_mem_warn) >= pdMS_TO_TICKS(1000)) {
                last_mem_warn = now;
                ESP_LOGW(TAG, "Memory pressure: %u KB PSRAM free, skipping capture",
                         (unsigned)(free_psram / 1024));
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        camera_fb_t *fb = esp_camera_fb_get();
        if (!fb) {
            ESP_LOGE(TAG, "Camera capture failed");
            g_camera_ok = false;
            if (g_camera_fail_count < 0xFFFFFFFFu) {
                g_camera_fail_count++;
            }
            record_frame_drop(DROP_REASON_CAPTURE_FAIL, frame_seq + 1);
            vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(100));
            continue;
        }

        g_camera_ok = true;
        g_camera_fail_count = 0;

        // Update latest frame for OCR consumers (with mutex)
        uint32_t seq = ++frame_seq;
        update_latest_frame_shared(fb->buf, fb->len, seq);

        // Increment frame count AFTER buffer is updated
        g_frame_count = seq;

        esp_camera_fb_return(fb);

        // Precise timing using vTaskDelayUntil for consistent intervals
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(g_capture_interval_ms));
    }

    esp_task_wdt_delete(NULL);
    ESP_LOGI(TAG, "Camera task exiting");
    vTaskDelete(NULL);
}
