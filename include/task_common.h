#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include <stdbool.h>
#include <stdint.h>

// Frame message passed from camera task to uploader task
typedef struct {
  uint8_t *data;         // Pointer to JPEG data (allocated in PSRAM)
  size_t len;            // Frame size in bytes
  uint32_t timestamp_ms; // Capture timestamp
  uint32_t sequence;     // Monotonic frame counter
} frame_msg_t;

// MQTT command types from ThingsBoard
typedef enum {
  MQTT_CMD_NONE = 0,
  MQTT_CMD_OTA_START,         // Start OTA firmware update
  MQTT_CMD_CAMERA_RESOLUTION, // Change camera resolution (framesize)
  MQTT_CMD_CAMERA_QUALITY,    // Change JPEG quality
  MQTT_CMD_CAPTURE_INTERVAL,  // Change capture interval
  MQTT_CMD_REBOOT,            // Reboot device
} mqtt_cmd_type_t;

// MQTT command message (sent from MQTT task to other tasks)
typedef struct {
  mqtt_cmd_type_t cmd;
  int request_id; // ThingsBoard RPC request ID for response
  union {
    struct {
      char url[256]; // OTA firmware URL
    } ota;
    struct {
      int framesize; // FRAMESIZE_* enum value
    } resolution;
    struct {
      int quality; // 0-63 (lower = better quality)
    } quality;
    struct {
      int interval_ms;
    } interval;
  } payload;
} mqtt_cmd_msg_t;

// Frame drop reasons for diagnostics
typedef enum {
  DROP_REASON_NONE = 0,
  DROP_REASON_QUEUE_FULL,    // Frame queue was full
  DROP_REASON_MEMORY_LOW,    // PSRAM below watermark
  DROP_REASON_NETWORK_ERROR, // HTTP/network failure
  DROP_REASON_CIRCUIT_OPEN,  // OCR circuit breaker open
  DROP_REASON_CAPTURE_FAIL,  // Camera capture failed
  DROP_REASON_STALE_FRAME,   // Frame too old (realtime mode)
} drop_reason_t;

// Frame drop statistics for monitoring
typedef struct {
  uint32_t total_drops;           // Total frames dropped
  uint32_t drops_queue_full;      // Drops due to queue full
  uint32_t drops_memory;          // Drops due to low memory
  uint32_t drops_network;         // Drops due to network error
  uint32_t drops_circuit;         // Drops due to circuit breaker
  uint32_t last_drop_seq;         // Last dropped frame sequence
  uint32_t last_success_seq;      // Last successfully uploaded sequence
  uint32_t last_drop_timestamp;   // Timestamp of last drop (ms)
  drop_reason_t last_drop_reason; // Reason for last drop
} drop_stats_t;

// Health telemetry data collected by health task (simplified)
typedef struct {
  uint32_t free_heap;
  int8_t wifi_rssi;
  bool camera_ok;
  uint32_t frame_count;
  uint32_t send_success;
  uint32_t send_fail;
  uint32_t uptime_sec;
  int health_score;
} health_telemetry_t;

// Telemetry message type
typedef enum {
  TELEMETRY_HEALTH = 0,
  TELEMETRY_STATUS,
  TELEMETRY_EVENT,
} telemetry_type_t;

// Telemetry message sent from health task to MQTT task
typedef struct {
  telemetry_type_t type;
  union {
    health_telemetry_t health;
    struct {
      char status[32];
    } status;
    struct {
      char event[64];
      char details[128];
    } event;
  } data;
} telemetry_msg_t;

// Queue depths
#define FRAME_QUEUE_DEPTH 3
#define MQTT_CMD_QUEUE_DEPTH 4
#define TELEMETRY_QUEUE_DEPTH 8

// Task stack sizes (in bytes)
#define CAMERA_TASK_STACK_SIZE   4096
#define UPLOADER_TASK_STACK_SIZE 8192
#define MQTT_TASK_STACK_SIZE     6144
#define HEALTH_TASK_STACK_SIZE   3072
#define BUTTON_TASK_STACK_SIZE   2048
#define SPEECH_TASK_STACK_SIZE   10240

// OCR worker configuration
#ifndef OCR_WORKER_COUNT
#define OCR_WORKER_COUNT 1 // Realtime mode: 1 worker, no race (was 2)
#endif
#ifndef OCR_WORKER_STACK_SIZE
#define OCR_WORKER_STACK_SIZE 6144
#endif
#ifndef OCR_WORKER_PRIORITY
#define OCR_WORKER_PRIORITY 6
#endif
#ifndef HTTP_BODY_MAX_SIZE
#define HTTP_BODY_MAX_SIZE (300 * 1024) // 300KB per worker
#endif

// OCR upload rate limiting
#ifndef OCR_RATE_LIMIT_MS
#define OCR_RATE_LIMIT_MS 3000
#endif

// Task priorities (higher = more important)
#define CAMERA_TASK_PRIORITY   6
#define UPLOADER_TASK_PRIORITY 8
#define MQTT_TASK_PRIORITY     5
#define HEALTH_TASK_PRIORITY   4
#define BUTTON_TASK_PRIORITY   7
#define SPEECH_TASK_PRIORITY   5

// Health check intervals (ms)
#define HEALTH_CHECK_INTERVAL_MS 5000
#ifndef TELEMETRY_INTERVAL_MS
#define TELEMETRY_INTERVAL_MS 30000
#endif
#ifndef WATCHDOG_TIMEOUT_SEC
#define WATCHDOG_TIMEOUT_SEC 15
#endif

// Auto-reboot thresholds (ngưỡng thấp để phản ứng nhanh)
#define REBOOT_MQTT_DISCONNECT_COUNT   5     // MQTT disconnect attempts
#define REBOOT_UPLOAD_FAIL_STREAK      20    // Upload fail liên tục
#define REBOOT_UPTIME_MAX_HOURS        12    // Uptime tối đa (hours)
#define REBOOT_WIFI_RECONNECT_COUNT    10    // WiFi reconnect attempts
#define REBOOT_CAMERA_FAIL_COUNT       15    // Camera capture fail liên tục

// Auto-reboot mode
typedef enum {
  REBOOT_MODE_ON = 0,      // Bình thường - reboot khi gặp lỗi
  REBOOT_MODE_MAINTENANCE, // Tạm dừng reboot để debug
  REBOOT_MODE_OFF          // Tắt hoàn toàn auto-reboot
} reboot_mode_t;

// Capture interval adaptive control (ms)
#ifndef CAPTURE_INTERVAL_DEFAULT_MS
#define CAPTURE_INTERVAL_DEFAULT_MS 1000
#endif
#ifndef CAPTURE_INTERVAL_MIN_MS
#define CAPTURE_INTERVAL_MIN_MS 500
#endif
#ifndef CAPTURE_INTERVAL_MAX_MS
#define CAPTURE_INTERVAL_MAX_MS 1500
#endif
#ifndef CAPTURE_INTERVAL_STEP_UP_MS
#define CAPTURE_INTERVAL_STEP_UP_MS 250
#endif
#ifndef CAPTURE_INTERVAL_STEP_DOWN_MS
#define CAPTURE_INTERVAL_STEP_DOWN_MS 100
#endif
#ifndef CAPTURE_RECOVERY_STABLE_MS
#define CAPTURE_RECOVERY_STABLE_MS 5000
#endif

// Memory pressure threshold (PSRAM)
#ifndef PSRAM_LOW_WATERMARK_BYTES
#define PSRAM_LOW_WATERMARK_BYTES (100 * 1024)
#endif

// OCR circuit breaker
#ifndef OCR_CIRCUIT_OPEN_FAILS
#define OCR_CIRCUIT_OPEN_FAILS 10
#endif
#ifndef OCR_CIRCUIT_COOLDOWN_MS
#define OCR_CIRCUIT_COOLDOWN_MS 5000
#endif
#ifndef OCR_CIRCUIT_RESTARTS
#define OCR_CIRCUIT_RESTARTS 10
#endif
#ifndef OCR_CIRCUIT_MAX_COOLDOWN_MS
#define OCR_CIRCUIT_MAX_COOLDOWN_MS 30000
#endif

// Network retry settings
#define HTTP_MAX_RETRY_COUNT 1 // No retry, fail = drop (was 2)
#define HTTP_RETRY_DELAY_MS 1000
