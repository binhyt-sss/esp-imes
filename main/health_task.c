#include "task_manager.h"
#include "mqtt_app.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_heap_caps.h"
#include "esp_camera.h"

static const char *TAG = "health_task";

static int compute_health_score(void)
{
    int score = 100;

    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (free_psram > 0) {
        if (free_psram < 50 * 1024) {
            score -= 30;
        } else if (free_psram < 100 * 1024) {
            score -= 15;
        }
    }

    if (g_frame_queue) {
        UBaseType_t waiting = uxQueueMessagesWaiting(g_frame_queue);
        score -= (int)(waiting * 20 / FRAME_QUEUE_DEPTH);
    }

    uint32_t total = g_send_success + g_send_fail;
    if (total > 0) {
        int fail_rate = (int)((g_send_fail * 100) / total);
        score -= (fail_rate * 30 / 100);
    }

    if (g_net_error) {
        score -= 20;
    }

    if (score < 0) score = 0;
    return score;
}

static void apply_degradation_level(int level)
{
    g_health_level = level;
}

static void check_auto_reboot(TickType_t now)
{
    if (g_reboot_mode != REBOOT_MODE_ON) {
        return;
    }

    const char *reason = NULL;

    if (g_mqtt_disconnect_count >= REBOOT_MQTT_DISCONNECT_COUNT) {
        reason = "mqtt_disconnect";
    }

    if (g_upload_fail_streak >= REBOOT_UPLOAD_FAIL_STREAK) {
        reason = "upload_fail_streak";
    }

    uint32_t uptime_hours = (now * portTICK_PERIOD_MS) / (1000 * 3600);
    if (uptime_hours >= REBOOT_UPTIME_MAX_HOURS) {
        reason = "uptime_exceeded";
    }

    if (g_wifi_reconnect_count >= REBOOT_WIFI_RECONNECT_COUNT) {
        reason = "wifi_reconnect";
    }

    if (g_camera_fail_count >= REBOOT_CAMERA_FAIL_COUNT) {
        reason = "camera_fail";
    }

    if (reason) {
        ESP_LOGW(TAG, "Auto-reboot triggered: %s", reason);
        mqtt_log_error("reboot", reason);
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
}

void health_task(void *pvParameter)
{
    (void)pvParameter;
    TickType_t last_telemetry = 0;
    TickType_t last_health = 0;
    int last_level = -1;

    ESP_LOGI(TAG, "Health task started");

    // Add this task to the watchdog
    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to add task to watchdog: %s", esp_err_to_name(wdt_err));
    }

    while (g_system_running) {
        TickType_t now = xTaskGetTickCount();

        // Feed watchdog
        esp_task_wdt_reset();

        // Periodic health check (every 5 seconds)
        if ((now - last_health) >= pdMS_TO_TICKS(HEALTH_CHECK_INTERVAL_MS)) {
            last_health = now;

            uint32_t free_heap = esp_get_free_heap_size();
            int8_t wifi_rssi = get_wifi_rssi();

            int score = compute_health_score();
            g_health_score = score;

            int level = 0;
            if (score >= 80) level = 0;
            else if (score >= 60) level = 1;
            else if (score >= 40) level = 2;
            else if (score >= 20) level = 3;
            else level = 4;

            if (level != last_level) {
                last_level = level;
                apply_degradation_level(level);
                ESP_LOGW(TAG, "Health level=%d score=%d", level, score);
            }

            // Log warnings for concerning conditions
            if (free_heap < 50000) {
                ESP_LOGW(TAG, "Low heap: %lu bytes", (unsigned long)free_heap);
            }
            if (wifi_rssi < -80 && wifi_rssi > -127) {
                ESP_LOGW(TAG, "Weak WiFi signal: %d dBm", wifi_rssi);
            }

            // Check task stack watermarks (for debugging)
            if (g_camera_task_handle) {
                UBaseType_t stack_remaining = uxTaskGetStackHighWaterMark(g_camera_task_handle);
                if (stack_remaining < 256) {
                    ESP_LOGW(TAG, "Camera task stack low: %u bytes", (unsigned)stack_remaining);
                }
            }
            if (g_uploader_task_handle) {
                UBaseType_t stack_remaining = uxTaskGetStackHighWaterMark(g_uploader_task_handle);
                if (stack_remaining < 256) {
                    ESP_LOGW(TAG, "Uploader task stack low: %u bytes", (unsigned)stack_remaining);
                }
            }
            for (int i = 0; i < OCR_WORKER_COUNT; ++i) {
                if (g_ocr_worker_handles[i]) {
                    UBaseType_t stack_remaining = uxTaskGetStackHighWaterMark(g_ocr_worker_handles[i]);
                    if (stack_remaining < 256) {
                        ESP_LOGW(TAG, "OCR worker %d stack low: %u bytes",
                                 i, (unsigned)stack_remaining);
                    }
                }
            }

            check_auto_reboot(now);

            // Send telemetry to MQTT at configured interval
            if ((now - last_telemetry) >= pdMS_TO_TICKS(TELEMETRY_INTERVAL_MS)) {
                last_telemetry = now;

                health_telemetry_t health = {
                    .free_heap = free_heap,
                    .wifi_rssi = wifi_rssi,
                    .camera_ok = g_camera_ok,
                    .frame_count = g_frame_count,
                    .send_success = g_send_success,
                    .send_fail = g_send_fail,
                    .uptime_sec = (now * portTICK_PERIOD_MS) / 1000,
                    .health_score = g_health_score,
                };

                telemetry_msg_t msg = {
                    .type = TELEMETRY_HEALTH,
                    .data.health = health,
                };

                // Non-blocking send to telemetry queue
                if (xQueueSend(g_telemetry_queue, &msg, 0) != pdTRUE) {
                    ESP_LOGW(TAG, "Telemetry queue full, dropping health update");
                } else {
                    ESP_LOGI(TAG, "Health: heap=%lu rssi=%d frames=%lu ok=%lu fail=%lu",
                             (unsigned long)free_heap, wifi_rssi,
                             (unsigned long)g_frame_count,
                             (unsigned long)g_send_success,
                             (unsigned long)g_send_fail);
                }
            }
        }

        // Check button every 100ms for responsive feedback
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Remove from watchdog before exit
    esp_task_wdt_delete(NULL);

    ESP_LOGI(TAG, "Health task exiting");
    vTaskDelete(NULL);
}
