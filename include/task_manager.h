#pragma once

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "task_common.h"


// Task handles (read-only after init)
extern TaskHandle_t g_camera_task_handle;
extern TaskHandle_t g_uploader_task_handle;
extern TaskHandle_t g_ocr_worker_handles[OCR_WORKER_COUNT];
extern TaskHandle_t g_mqtt_task_handle;
extern TaskHandle_t g_health_task_handle;
extern TaskHandle_t g_button_task_handle;
extern TaskHandle_t g_speech_task_handle;

// Queue handles (read-only after init)
extern QueueHandle_t g_frame_queue;     // legacy camera -> uploader (unused)
extern QueueHandle_t g_mqtt_cmd_queue;  // mqtt -> tasks
extern QueueHandle_t g_telemetry_queue; // health -> mqtt

// Mutex for shared latest frame buffer (HTTP server access)
extern SemaphoreHandle_t g_latest_frame_mutex;

// Voice command flags (set by speech_task, consumed by uploader_task)
extern volatile bool g_voice_capture_request;
extern volatile bool g_sing_request;

// Shared state
extern volatile uint32_t g_capture_interval_ms;
extern volatile uint32_t g_capture_interval_base_ms;
extern volatile bool g_capture_enabled;
extern volatile int g_camera_framesize_base;
extern volatile int g_camera_quality_base;
extern volatile int g_camera_framesize_target;
extern volatile int g_camera_quality_target;
extern volatile bool g_save_img;
extern volatile int g_camera_id;
extern volatile bool g_system_running;

// Statistics (updated by tasks)
extern volatile uint32_t g_frame_count;
extern volatile uint32_t g_send_success;
extern volatile uint32_t g_send_fail;
extern volatile bool g_camera_ok;
extern volatile bool g_net_error;
extern volatile int g_health_score;
extern volatile int g_health_level;

// Auto-reboot counters/state
extern volatile uint32_t g_mqtt_disconnect_count;
extern volatile uint32_t g_wifi_reconnect_count;
extern volatile uint32_t g_camera_fail_count;
extern volatile uint32_t g_upload_fail_streak;
extern volatile reboot_mode_t g_reboot_mode;  // Default: REBOOT_MODE_ON

// Drop statistics for diagnostics
extern drop_stats_t g_drop_stats;

// Latest frame buffer for HTTP server
extern uint8_t *g_latest_buf;
extern size_t g_latest_len;
extern volatile uint32_t g_latest_frame_seq;
extern volatile int64_t
    g_latest_frame_timestamp_us; // Timestamp khi capture (microseconds)

// Initialize task manager: create queues and start all tasks
// token: ThingsBoard access token for MQTT
// Returns ESP_OK on success
esp_err_t task_manager_init(const char *token);

// Stop all tasks gracefully
void task_manager_stop(void);

// Update latest frame buffer (called by camera task, protected by mutex)
void update_latest_frame_shared(const uint8_t *data, size_t len,
                                uint32_t sequence);

// Get WiFi RSSI (for health monitoring)
int8_t get_wifi_rssi(void);

// Report an event/error to MQTT telemetry via the shared queue
void task_manager_report_event(const char *event, const char *details);

// Record a frame drop with reason (for diagnostics)
void record_frame_drop(drop_reason_t reason, uint32_t sequence);

// Record successful upload sequence (for gap tracking)
void record_upload_success(uint32_t sequence);
