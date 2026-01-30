#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define APP_CONFIG_MAGIC   0xA5
#define APP_CONFIG_VERSION 2  // Keep v2 for OTA compatibility (cam_id uses reserved bytes)
#define APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD 0
#define APP_CONFIG_MAX_FRAMES_PER_UPLOAD 10000

typedef struct __attribute__((packed)) {
    uint8_t magic;       // APP_CONFIG_MAGIC when populated
    uint8_t version;     // schema version
    char ssid[33];       // Wi-Fi SSID (null-terminated)
    char password[65];   // Wi-Fi password (null-terminated)
    char token[97];      // Application token (e.g., ThingsBoard access token)
    char prov_key[65];   // Provisioning key (ThingsBoard)
    char prov_secret[65];// Provisioning secret (ThingsBoard)
    uint16_t frames_per_upload; // MinIO: number of frames to upload then stop (0 = disabled)
    uint16_t cam_id;            // Camera ID for MinIO path (default: 1)
    uint8_t reserved[4];
} app_config_t;

typedef enum {
    APP_CONFIG_STATE_EMPTY = 0,
    APP_CONFIG_STATE_VALID,
    APP_CONFIG_STATE_MIGRATE,
} app_config_state_t;

/**
 * Initialize config struct with safe defaults (cleared, version set, magic cleared).
 */
void app_config_set_defaults(app_config_t *cfg);

/**
 * Load configuration from NVS.
 * - state=APP_CONFIG_STATE_EMPTY if key missing or magic mismatched.
 * - state=APP_CONFIG_STATE_VALID if magic/version match.
 * - state=APP_CONFIG_STATE_MIGRATE if version is older/newer than APP_CONFIG_VERSION.
 */
esp_err_t app_config_load(app_config_t *out, app_config_state_t *state);

/**
 * Validate and save configuration to NVS (writes magic/version).
 */
esp_err_t app_config_save(const app_config_t *cfg);

/**
 * Remove stored configuration.
 */
esp_err_t app_config_clear(void);

/**
 * Load OCR server URL from NVS.
 * - found=true if key exists and was loaded.
 */
esp_err_t app_config_load_ocr_server(char *out, size_t out_len, bool *found);

/**
 * Save OCR server URL to NVS (empty string clears the key).
 */
esp_err_t app_config_save_ocr_server(const char *url);

/**
 * Remove stored OCR server URL.
 */
esp_err_t app_config_clear_ocr_server(void);
