#include "task_manager.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "task_mgr";
static portMUX_TYPE s_drop_stats_mux = portMUX_INITIALIZER_UNLOCKED;

// Task handles
TaskHandle_t g_camera_task_handle = NULL;
TaskHandle_t g_uploader_task_handle = NULL;
TaskHandle_t g_ocr_worker_handles[OCR_WORKER_COUNT] = {0};
TaskHandle_t g_mqtt_task_handle = NULL;
TaskHandle_t g_health_task_handle = NULL;
TaskHandle_t g_button_task_handle = NULL;
TaskHandle_t g_speech_task_handle = NULL;

// Queue handles
QueueHandle_t g_frame_queue = NULL;
QueueHandle_t g_mqtt_cmd_queue = NULL;
QueueHandle_t g_telemetry_queue = NULL;

// Mutex
SemaphoreHandle_t g_latest_frame_mutex = NULL;

// Shared state
volatile uint32_t g_capture_interval_ms = CAPTURE_INTERVAL_DEFAULT_MS;
volatile uint32_t g_capture_interval_base_ms = CAPTURE_INTERVAL_DEFAULT_MS;
volatile bool g_capture_enabled = true;
volatile int g_camera_framesize_base = FRAMESIZE_HVGA;
volatile int g_camera_quality_base = 10;
volatile int g_camera_framesize_target = FRAMESIZE_HVGA;
volatile int g_camera_quality_target = 10;
volatile bool g_save_img = false; // Default false - set via MQTT if needed
volatile bool g_voice_capture_request = false;
volatile bool g_sing_request = false;
volatile int g_camera_id = 1;
volatile bool g_system_running = false;

// Statistics
volatile uint32_t g_frame_count = 0;
volatile uint32_t g_send_success = 0;
volatile uint32_t g_send_fail = 0;
volatile bool g_camera_ok = true;
volatile bool g_net_error = false;
volatile int g_health_score = 100;
volatile int g_health_level = 0;

// Auto-reboot counters/state
volatile uint32_t g_mqtt_disconnect_count = 0;
volatile uint32_t g_wifi_reconnect_count = 0;
volatile uint32_t g_camera_fail_count = 0;
volatile uint32_t g_upload_fail_streak = 0;
volatile reboot_mode_t g_reboot_mode = REBOOT_MODE_ON;

// Drop statistics for diagnostics
drop_stats_t g_drop_stats = {0};

// Latest frame buffer
uint8_t *g_latest_buf = NULL;
size_t g_latest_len = 0;
volatile uint32_t g_latest_frame_seq = 0;
volatile int64_t g_latest_frame_timestamp_us = 0; // Timestamp khi capture

// Forward declarations for task functions (defined in their own files)
extern void uploader_task(void *pvParameter);
extern void mqtt_task(void *pvParameter);
extern void health_task(void *pvParameter);
extern void button_task(void *pvParameter);
extern void speech_task(void *pvParameter);

// Token storage for MQTT
static char s_mqtt_token[128] = {0};

esp_err_t task_manager_init(const char *token) {
  ESP_LOGI(TAG, "Initializing task manager...");

  // Store token for MQTT task
  if (token && strlen(token) > 0) {
    strncpy(s_mqtt_token, token, sizeof(s_mqtt_token) - 1);
  }

  // Create mutex for latest frame buffer
  g_latest_frame_mutex = xSemaphoreCreateMutex();
  if (!g_latest_frame_mutex) {
    ESP_LOGE(TAG, "Failed to create latest frame mutex");
    return ESP_FAIL;
  }

  // Create queues
  g_frame_queue = xQueueCreate(FRAME_QUEUE_DEPTH, sizeof(frame_msg_t));
  if (!g_frame_queue) {
    ESP_LOGE(TAG, "Failed to create frame queue");
    return ESP_FAIL;
  }

  g_mqtt_cmd_queue = xQueueCreate(MQTT_CMD_QUEUE_DEPTH, sizeof(mqtt_cmd_msg_t));
  if (!g_mqtt_cmd_queue) {
    ESP_LOGE(TAG, "Failed to create MQTT command queue");
    return ESP_FAIL;
  }

  g_telemetry_queue =
      xQueueCreate(TELEMETRY_QUEUE_DEPTH, sizeof(telemetry_msg_t));
  if (!g_telemetry_queue) {
    ESP_LOGE(TAG, "Failed to create telemetry queue");
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "Queues created: frame=%d, cmd=%d, telemetry=%d",
           FRAME_QUEUE_DEPTH, MQTT_CMD_QUEUE_DEPTH, TELEMETRY_QUEUE_DEPTH);

  // Set running flag before starting tasks
  g_system_running = true;

  // Start tasks in dependency order
  // MQTT first (so it can receive telemetry from start)
  BaseType_t ret = xTaskCreatePinnedToCore(
      mqtt_task, "mqtt", MQTT_TASK_STACK_SIZE, s_mqtt_token, MQTT_TASK_PRIORITY,
      &g_mqtt_task_handle,
      0 // Core 0
  );
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create MQTT task");
    return ESP_FAIL;
  }

  // Health task (monitoring starts immediately)
  ret = xTaskCreatePinnedToCore(health_task, "health", HEALTH_TASK_STACK_SIZE,
                                NULL, HEALTH_TASK_PRIORITY,
                                &g_health_task_handle, tskNO_AFFINITY);
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create health task");
    return ESP_FAIL;
  }

  // Button task (independent input handling)
  ret = xTaskCreatePinnedToCore(button_task, "button", BUTTON_TASK_STACK_SIZE,
                                NULL, BUTTON_TASK_PRIORITY,
                                &g_button_task_handle, tskNO_AFFINITY);
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create button task");
    return ESP_FAIL;
  }

  // Uploader task (OCR HTTP upload only)
  ret = xTaskCreatePinnedToCore(uploader_task, "uploader",
                                UPLOADER_TASK_STACK_SIZE, NULL,
                                UPLOADER_TASK_PRIORITY, &g_uploader_task_handle,
                                0 // Core 0
  );
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create uploader task");
    return ESP_FAIL;
  }

  // Camera task disabled - OCR worker does on-demand capture directly
  g_camera_task_handle = NULL;

  // Speech task (wake word + command recognition) – Core 1
  ret = xTaskCreatePinnedToCore(speech_task, "speech", SPEECH_TASK_STACK_SIZE,
                                NULL, SPEECH_TASK_PRIORITY,
                                &g_speech_task_handle,
                                1 // Core 1 (heavy DSP, separate from Core 0 network tasks)
  );
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create speech task");
    return ESP_FAIL;
  }

  ESP_LOGI(TAG, "All tasks started successfully");
  return ESP_OK;
}

void task_manager_stop(void) {
  ESP_LOGI(TAG, "Stopping task manager...");
  g_system_running = false;

  // Give tasks time to notice and exit
  vTaskDelay(pdMS_TO_TICKS(500));

  // Delete tasks if still running
  if (g_uploader_task_handle) {
    vTaskDelete(g_uploader_task_handle);
    g_uploader_task_handle = NULL;
  }
  for (int i = 0; i < OCR_WORKER_COUNT; ++i) {
    if (g_ocr_worker_handles[i]) {
      vTaskDelete(g_ocr_worker_handles[i]);
      g_ocr_worker_handles[i] = NULL;
    }
  }
  if (g_mqtt_task_handle) {
    vTaskDelete(g_mqtt_task_handle);
    g_mqtt_task_handle = NULL;
  }
  if (g_health_task_handle) {
    vTaskDelete(g_health_task_handle);
    g_health_task_handle = NULL;
  }
  if (g_button_task_handle) {
    vTaskDelete(g_button_task_handle);
    g_button_task_handle = NULL;
  }
  if (g_speech_task_handle) {
    vTaskDelete(g_speech_task_handle);
    g_speech_task_handle = NULL;
  }

  // Clean up queues
  if (g_frame_queue) {
    vQueueDelete(g_frame_queue);
    g_frame_queue = NULL;
  }
  if (g_mqtt_cmd_queue) {
    vQueueDelete(g_mqtt_cmd_queue);
    g_mqtt_cmd_queue = NULL;
  }
  if (g_telemetry_queue) {
    vQueueDelete(g_telemetry_queue);
    g_telemetry_queue = NULL;
  }

  // Clean up mutex
  if (g_latest_frame_mutex) {
    vSemaphoreDelete(g_latest_frame_mutex);
    g_latest_frame_mutex = NULL;
  }

  // Free latest buffer (use heap_caps_free for PSRAM compatibility)
  if (g_latest_buf) {
    heap_caps_free(g_latest_buf);
    g_latest_buf = NULL;
  }
  g_latest_len = 0;
  g_latest_frame_seq = 0;

  ESP_LOGI(TAG, "Task manager stopped");
}

void update_latest_frame_shared(const uint8_t *data, size_t len,
                                uint32_t sequence) {
  if (!g_latest_frame_mutex || !data || len == 0)
    return;

  if (xSemaphoreTake(g_latest_frame_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    // Free old buffer (use heap_caps_free for PSRAM compatibility)
    if (g_latest_buf) {
      heap_caps_free(g_latest_buf);
      g_latest_buf = NULL;
    }
    g_latest_len = 0;

    // Allocate in PSRAM (frame buffers are large), fallback to internal
    g_latest_buf = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g_latest_buf) {
      g_latest_buf = heap_caps_malloc(len, MALLOC_CAP_8BIT);
    }
    if (g_latest_buf) {
      memcpy(g_latest_buf, data, len);
      g_latest_len = len;
      g_latest_frame_seq = sequence;
      g_latest_frame_timestamp_us =
          esp_timer_get_time(); // Lưu timestamp khi capture
    }
    xSemaphoreGive(g_latest_frame_mutex);
  }
}

int8_t get_wifi_rssi(void) {
  wifi_ap_record_t ap_info;
  if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
    return ap_info.rssi;
  }
  return -127; // Error value
}

void task_manager_report_event(const char *event, const char *details) {
  if (!g_telemetry_queue || !event || event[0] == '\0')
    return;

  telemetry_msg_t msg = {0};
  msg.type = TELEMETRY_EVENT;
  strncpy(msg.data.event.event, event, sizeof(msg.data.event.event) - 1);
  if (details && details[0] != '\0') {
    strncpy(msg.data.event.details, details,
            sizeof(msg.data.event.details) - 1);
  }

  if (xQueueSend(g_telemetry_queue, &msg, 0) != pdTRUE) {
    ESP_LOGW(TAG, "Telemetry queue full, dropping event: %s", event);
  }
}

void record_frame_drop(drop_reason_t reason, uint32_t sequence) {
  portENTER_CRITICAL(&s_drop_stats_mux);
  g_drop_stats.total_drops++;
  g_drop_stats.last_drop_seq = sequence;
  g_drop_stats.last_drop_timestamp = xTaskGetTickCount() * portTICK_PERIOD_MS;
  g_drop_stats.last_drop_reason = reason;

  switch (reason) {
  case DROP_REASON_QUEUE_FULL:
    g_drop_stats.drops_queue_full++;
    break;
  case DROP_REASON_MEMORY_LOW:
    g_drop_stats.drops_memory++;
    break;
  case DROP_REASON_NETWORK_ERROR:
    g_drop_stats.drops_network++;
    break;
  case DROP_REASON_CIRCUIT_OPEN:
    g_drop_stats.drops_circuit++;
    break;
  case DROP_REASON_CAPTURE_FAIL:
  case DROP_REASON_NONE:
  default:
    break;
  }
  portEXIT_CRITICAL(&s_drop_stats_mux);
}

void record_upload_success(uint32_t sequence) {
  portENTER_CRITICAL(&s_drop_stats_mux);
  g_drop_stats.last_success_seq = sequence;
  portEXIT_CRITICAL(&s_drop_stats_mux);
}
