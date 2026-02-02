#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "task_common.h"

// Initialize MQTT client (call before mqtt_task starts)
void mqtt_app_init(const char *token);

// Check if MQTT is connected
bool mqtt_app_is_connected(void);

// Publish telemetry message
void mqtt_app_publish_telemetry(const telemetry_msg_t *telem);

// Send RPC response to ThingsBoard
void mqtt_app_send_rpc_response(int request_id, bool success, const char *message);

// MQTT task function (run as FreeRTOS task)
void mqtt_task(void *pvParameter);

// Legacy start function (for backward compatibility during transition)
void mqtt_app_start(const char *token);

// ============ OPTIMIZED LOGGING API ============

/**
 * @brief Log error immediately to ThingsBoard
 * All errors go to single "error" key for easy filtering
 * Format: {"error":"<source>: <message>"}
 *
 * @param source Error source (e.g., "camera", "wifi")
 * @param message Error message
 */
void mqtt_log_error(const char *source, const char *message);

/**
 * @brief Log generic key-value immediately
 * Format: {"<key>":<value>} or {"<key>":"<str_value>"}
 *
 * @param key Telemetry key
 * @param value Integer value (-1 to use str_value instead)
 * @param str_value String value (NULL to use integer value)
 */
void mqtt_log_kv(const char *key, int32_t value, const char *str_value);
