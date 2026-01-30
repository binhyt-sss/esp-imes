#include "mqtt_app.h"
#include "task_manager.h"
#include "tb_provisioning.h"
#include "app_config.h"
#include "uploader_task.h"
#include "led_status.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"
#include "esp_crt_bundle.h"
#include "mqtt_client.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

static const char *TAG = "mqtt_app";

// Build flags validation (no defaults - must be set in platformio.ini)
#ifndef MQTT_BROKER_URI
#error "MQTT_BROKER_URI must be defined in build flags"
#endif

#ifndef THINGSBOARD_BASE_URL
#error "THINGSBOARD_BASE_URL must be defined in build flags"
#endif

// ThingsBoard topics
static const char *TOPIC_TELEMETRY = "v1/devices/me/telemetry";
static const char *TOPIC_ATTRIBUTES = "v1/devices/me/attributes";
static const char *TOPIC_RPC_REQUEST = "v1/devices/me/rpc/request/+";
static const char *TOPIC_RPC_RESPONSE_PREFIX = "v1/devices/me/rpc/response/";

// MQTT client state
static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static bool s_mqtt_connected = false;
static bool s_mqtt_initialized = false;

// Auto-provisioning settings
#define REPROVISION_DISCONNECT_TIME_MS  0       // Re-provision immediately on disconnect
#define REPROVISION_RETRY_INTERVAL_MS   2000    // Retry provisioning every 2s

static TickType_t s_disconnect_start = 0;
static int s_provision_retry_count = 0;
static TickType_t s_last_provision_attempt = 0;
static app_config_t s_app_cfg;  // Local copy for re-provisioning
static char s_current_token[128] = {0};
static char s_last_ota_url[256] = {0};
static bool s_ota_in_progress = false;
static bool s_reboot_requested = false;
static bool s_factory_reset_requested = false;
static char s_last_fw_title[64] = {0};
static char s_last_fw_version[32] = {0};

// Forward declarations
static void handle_rpc_request(const char *topic, const char *data, int data_len);
static void handle_attributes(const char *data, int data_len);
static void perform_ota_update(const char *url, int request_id);
static bool mqtt_restart_with_token(const char *token);

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch (event_id) {
    case MQTT_EVENT_CONNECTED:
        s_mqtt_connected = true;
        s_disconnect_start = 0;  // Reset disconnect timer
        s_provision_retry_count = 0;  // Reset retry count on successful connect
        ESP_LOGI(TAG, "MQTT connected");

        // Subscribe to RPC requests
        esp_mqtt_client_subscribe(event->client, TOPIC_RPC_REQUEST, 1);
        ESP_LOGI(TAG, "Subscribed to %s", TOPIC_RPC_REQUEST);

        // Subscribe to shared attributes
        esp_mqtt_client_subscribe(event->client, TOPIC_ATTRIBUTES, 1);
        ESP_LOGI(TAG, "Subscribed to %s", TOPIC_ATTRIBUTES);

        // Publish online status and device attributes
        esp_mqtt_client_publish(event->client, TOPIC_TELEMETRY,
                                "{\"status\":\"online\"}", 0, 1, 0);

        // Publish device attributes
        {
            uint8_t mac[6] = {0};
            esp_read_mac(mac, ESP_MAC_WIFI_STA);
            const esp_app_desc_t *app_desc = esp_app_get_description();

            char attrs[256];
            snprintf(attrs, sizeof(attrs),
                     "{\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
                     "\"firmware_version\":\"%s\","
                     "\"idf_version\":\"%s\"}",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                     app_desc->version,
                     app_desc->idf_ver);
            esp_mqtt_client_publish(event->client, TOPIC_ATTRIBUTES, attrs, 0, 1, 0);
        }
        break;

    case MQTT_EVENT_DISCONNECTED:
        s_mqtt_connected = false;
        if (s_disconnect_start == 0) {
            s_disconnect_start = xTaskGetTickCount();
        }
        ESP_LOGW(TAG, "MQTT disconnected");
        break;

    case MQTT_EVENT_DATA:
        ESP_LOGI(TAG, "MQTT data received: topic=%.*s",
                 event->topic_len, event->topic);
        ESP_LOGI(TAG, "MQTT payload: %.*s", event->data_len, event->data);

        // Check if it's an RPC request or attributes update
        if (event->topic_len > 0 && event->data_len > 0) {
            char *topic = strndup(event->topic, event->topic_len);
            if (topic) {
                if (strstr(topic, "rpc/request/") != NULL) {
                    handle_rpc_request(topic, event->data, event->data_len);
                } else if (strstr(topic, "attributes") != NULL) {
                    handle_attributes(event->data, event->data_len);
                }
                free(topic);
            }
        }
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error");
        break;

    default:
        break;
    }
}

static int extract_request_id(const char *topic)
{
    // Topic format: v1/devices/me/rpc/request/<request_id>
    const char *id_str = strrchr(topic, '/');
    if (id_str && *(id_str + 1) != '\0') {
        return atoi(id_str + 1);
    }
    return -1;
}

static bool parse_bool_item(const cJSON *item, bool *out_value)
{
    if (!item || !out_value) return false;
    if (cJSON_IsBool(item)) {
        *out_value = cJSON_IsTrue(item);
        return true;
    }
    if (cJSON_IsNumber(item)) {
        *out_value = (item->valuedouble != 0);
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        if (strcmp(item->valuestring, "true") == 0 || strcmp(item->valuestring, "1") == 0) {
            *out_value = true;
            return true;
        }
        if (strcmp(item->valuestring, "false") == 0 || strcmp(item->valuestring, "0") == 0) {
            *out_value = false;
            return true;
        }
    }
    return false;
}

static bool parse_int_item(const cJSON *item, int *out_value)
{
    if (!item || !out_value) return false;
    if (cJSON_IsNumber(item)) {
        *out_value = item->valueint;
        return true;
    }
    if (cJSON_IsString(item) && item->valuestring) {
        char *end = NULL;
        long v = strtol(item->valuestring, &end, 10);
        if (end && *end == '\0') {
            *out_value = (int)v;
            return true;
        }
    }
    return false;
}

static void publish_attribute_flag(const char *key, bool value)
{
    if (!s_mqtt_client || !s_mqtt_connected || !key || key[0] == '\0') return;
    char payload[64];
    snprintf(payload, sizeof(payload), "{\"%s\":%s}", key, value ? "true" : "false");
    esp_mqtt_client_publish(s_mqtt_client, TOPIC_ATTRIBUTES, payload, 0, 1, 0);
}

static void publish_fw_state(const char *state, const char *error)
{
    if (!s_mqtt_client || !s_mqtt_connected || !state || state[0] == '\0') return;
    char payload[160];
    if (error && error[0] != '\0') {
        snprintf(payload, sizeof(payload), "{\"fw_state\":\"%s\",\"fw_error\":\"%s\"}", state, error);
    } else {
        snprintf(payload, sizeof(payload), "{\"fw_state\":\"%s\"}", state);
    }
    esp_mqtt_client_publish(s_mqtt_client, TOPIC_ATTRIBUTES, payload, 0, 1, 0);
}

static bool url_encode_into(const char *in, char *out, size_t out_len)
{
    if (!in || !out || out_len == 0) return false;
    size_t oi = 0;
    for (size_t i = 0; in[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)in[i];
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (safe) {
            if (oi + 1 >= out_len) return false;
            out[oi++] = (char)c;
        } else {
            if (oi + 3 >= out_len) return false;
            static const char hex[] = "0123456789ABCDEF";
            out[oi++] = '%';
            out[oi++] = hex[(c >> 4) & 0xF];
            out[oi++] = hex[c & 0xF];
        }
    }
    out[oi] = '\0';
    return true;
}

static bool sanitize_server_url(const char *in, char *out, size_t out_len)
{
    if (!in || !out || out_len == 0) return false;
    const char *p = in;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    size_t len = strnlen(p, out_len);
    if (len >= out_len) {
        len = out_len - 1;
    }
    memcpy(out, p, len);
    out[len] = '\0';
    while (len > 0 && isspace((unsigned char)out[len - 1])) {
        out[--len] = '\0';
    }
    while (len > 0 && out[len - 1] == '/') {
        out[--len] = '\0';
    }
    return len > 0;
}

static bool build_tb_ota_url(const char *title, const char *version, char *out, size_t out_len)
{
    if (!title || !version || !out || out_len == 0) return false;
    if (THINGSBOARD_BASE_URL[0] == '\0' || s_current_token[0] == '\0') return false;

    char enc_title[96];
    char enc_version[64];
    if (!url_encode_into(title, enc_title, sizeof(enc_title)) ||
        !url_encode_into(version, enc_version, sizeof(enc_version))) {
        return false;
    }

    int n = snprintf(out, out_len, "%s/api/v1/%s/firmware?title=%s&version=%s",
                     THINGSBOARD_BASE_URL, s_current_token, enc_title, enc_version);
    return (n > 0 && n < (int)out_len);
}

static void handle_rpc_request(const char *topic, const char *data, int data_len)
{
    int request_id = extract_request_id(topic);
    if (request_id < 0) {
        ESP_LOGW(TAG, "Invalid RPC request ID");
        return;
    }

    ESP_LOGI(TAG, "RPC request %d: %.*s", request_id, data_len, data);

    cJSON *json = cJSON_ParseWithLength(data, data_len);
    if (!json) {
        ESP_LOGE(TAG, "Failed to parse RPC JSON");
        mqtt_app_send_rpc_response(request_id, false, "Invalid JSON");
        return;
    }

    cJSON *method = cJSON_GetObjectItem(json, "method");
    cJSON *params = cJSON_GetObjectItem(json, "params");

    if (!method || !cJSON_IsString(method)) {
        ESP_LOGW(TAG, "RPC missing method");
        mqtt_app_send_rpc_response(request_id, false, "Missing method");
        cJSON_Delete(json);
        return;
    }

    const char *method_str = method->valuestring;
    ESP_LOGI(TAG, "RPC method: %s", method_str);

    mqtt_cmd_msg_t cmd = {0};
    cmd.request_id = request_id;
    bool send_cmd = false;

    if (strcmp(method_str, "setResolution") == 0) {
        cJSON *framesize = params ? cJSON_GetObjectItem(params, "framesize") : NULL;
        if (framesize && cJSON_IsNumber(framesize)) {
            cmd.cmd = MQTT_CMD_CAMERA_RESOLUTION;
            cmd.payload.resolution.framesize = framesize->valueint;
            send_cmd = true;
            g_camera_framesize_base = framesize->valueint;
            g_camera_framesize_target = g_camera_framesize_base;
            mqtt_app_send_rpc_response(request_id, true, "Resolution updated");
        } else {
            mqtt_app_send_rpc_response(request_id, false, "Missing framesize param");
        }
    }
    else if (strcmp(method_str, "setQuality") == 0) {
        cJSON *quality = params ? cJSON_GetObjectItem(params, "quality") : NULL;
        if (quality && cJSON_IsNumber(quality)) {
            cmd.cmd = MQTT_CMD_CAMERA_QUALITY;
            cmd.payload.quality.quality = quality->valueint;
            send_cmd = true;
            g_camera_quality_base = quality->valueint;
            g_camera_quality_target = g_camera_quality_base;
            mqtt_app_send_rpc_response(request_id, true, "Quality updated");
        } else {
            mqtt_app_send_rpc_response(request_id, false, "Missing quality param");
        }
    }
    else if (strcmp(method_str, "setInterval") == 0) {
        cJSON *interval = params ? cJSON_GetObjectItem(params, "interval_ms") : NULL;
        if (interval && cJSON_IsNumber(interval)) {
            cmd.cmd = MQTT_CMD_CAPTURE_INTERVAL;
            cmd.payload.interval.interval_ms = interval->valueint;
            send_cmd = true;
            mqtt_app_send_rpc_response(request_id, true, "Interval updated");
        } else {
            mqtt_app_send_rpc_response(request_id, false, "Missing interval_ms param");
        }
    }
    else if (strcmp(method_str, "reboot") == 0) {
        mqtt_app_send_rpc_response(request_id, true, "Rebooting...");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    else if (strcmp(method_str, "startOTA") == 0) {
        cJSON *url = params ? cJSON_GetObjectItem(params, "url") : NULL;
        if (url && cJSON_IsString(url)) {
            mqtt_app_send_rpc_response(request_id, true, "Starting OTA update...");
            perform_ota_update(url->valuestring, request_id);
        } else {
            mqtt_app_send_rpc_response(request_id, false, "Missing url param");
        }
    }
    else if (strcmp(method_str, "getStatus") == 0) {
        char status[256];
        snprintf(status, sizeof(status),
                 "{\"frames\":%lu,\"success\":%lu,\"fail\":%lu,"
                 "\"heap\":%lu,\"interval\":%lu,\"camera_ok\":%s}",
                 (unsigned long)g_frame_count,
                 (unsigned long)g_send_success,
                 (unsigned long)g_send_fail,
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)g_capture_interval_ms,
                 g_camera_ok ? "true" : "false");
        mqtt_app_send_rpc_response(request_id, true, status);
    }
    else if (strcmp(method_str, "reprovision") == 0) {
        // Force re-provisioning
        mqtt_app_send_rpc_response(request_id, true, "Re-provisioning...");
        s_provision_retry_count = 0;
        s_disconnect_start = 1;  // Trigger re-provision check
    }
    else {
        ESP_LOGW(TAG, "Unknown RPC method: %s", method_str);
        mqtt_app_send_rpc_response(request_id, false, "Unknown method");
    }

    // Send command to queue if needed
    if (send_cmd && g_mqtt_cmd_queue) {
        if (xQueueSend(g_mqtt_cmd_queue, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "Command queue full");
        }
    }

    cJSON_Delete(json);
}

static void handle_attributes(const char *data, int data_len)
{
    cJSON *json = cJSON_ParseWithLength(data, data_len);
    if (!json) {
        ESP_LOGW(TAG, "Failed to parse attributes JSON");
        return;
    }

    cJSON *deleted = cJSON_GetObjectItem(json, "deleted");
    if (deleted && cJSON_IsArray(deleted)) {
        ESP_LOGI(TAG, "Attributes delete event");
        cJSON_Delete(json);
        return;
    }

    cJSON *root = json;
    cJSON *shared = cJSON_GetObjectItem(json, "shared");
    if (shared && cJSON_IsObject(shared)) {
        root = shared;
    }

    const cJSON *ota_url = cJSON_GetObjectItem(root, "ota_url");
    if (!ota_url || !cJSON_IsString(ota_url)) {
        ota_url = cJSON_GetObjectItem(root, "fw_url");
    }

    const cJSON *save_img = cJSON_GetObjectItem(root, "save_img");
    if (save_img) {
        bool new_value = g_save_img;
        if (parse_bool_item(save_img, &new_value) && new_value != g_save_img) {
            g_save_img = new_value;
            ESP_LOGI(TAG, "save_img set to %s", g_save_img ? "true" : "false");
        }
    }

    const cJSON *cam_id = cJSON_GetObjectItem(root, "cam_id");
    if (!cam_id) {
        cam_id = cJSON_GetObjectItem(root, "camera_id");
    }
    if (cam_id) {
        int new_id = g_camera_id;
        if (parse_int_item(cam_id, &new_id) && new_id > 0 && new_id != g_camera_id) {
            g_camera_id = new_id;
            s_app_cfg.cam_id = (uint16_t)new_id;
            ESP_LOGI(TAG, "cam_id set to %d", g_camera_id);
            esp_err_t save_err = app_config_save(&s_app_cfg);
            if (save_err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to save cam_id: %s", esp_err_to_name(save_err));
            }
        }
    }

    const cJSON *ocr_server = cJSON_GetObjectItem(root, "ocr_server");
    if (!ocr_server || !cJSON_IsString(ocr_server)) {
        ocr_server = cJSON_GetObjectItem(root, "ocr_url");
    }
    if (ocr_server && cJSON_IsString(ocr_server)) {
        char normalized[128];
        if (sanitize_server_url(ocr_server->valuestring, normalized, sizeof(normalized))) {
            uploader_set_server(normalized, g_camera_id);
            ESP_LOGI(TAG, "ocr_server set to %s", normalized);
            esp_err_t save_err = app_config_save_ocr_server(normalized);
            if (save_err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to save ocr_server: %s", esp_err_to_name(save_err));
            }
        } else {
            ESP_LOGW(TAG, "Ignoring invalid ocr_server attribute");
        }
    }

    const cJSON *frames_per_upload = cJSON_GetObjectItem(root, "frames_per_upload");
    if (frames_per_upload) {
        int new_frames = (int)g_frames_per_upload;
        if (parse_int_item(frames_per_upload, &new_frames) &&
            new_frames >= 0 && new_frames <= APP_CONFIG_MAX_FRAMES_PER_UPLOAD) {
            if (g_frames_per_upload != (uint16_t)new_frames) {
                g_frames_per_upload = (uint16_t)new_frames;
                s_app_cfg.frames_per_upload = (uint16_t)new_frames;
                ESP_LOGI(TAG, "frames_per_upload set to %u", (unsigned)g_frames_per_upload);
                esp_err_t save_err = app_config_save(&s_app_cfg);
                if (save_err != ESP_OK) {
                    ESP_LOGW(TAG, "Failed to save frames_per_upload: %s", esp_err_to_name(save_err));
                }
            } else {
                ESP_LOGI(TAG, "frames_per_upload refresh: %u", (unsigned)g_frames_per_upload);
            }
            g_frames_upload_epoch++;
        }
    }

    const cJSON *reboot = cJSON_GetObjectItem(root, "reboot");
    bool reboot_value = false;
    if (parse_bool_item(reboot, &reboot_value) && reboot_value && !s_reboot_requested) {
        s_reboot_requested = true;
        ESP_LOGW(TAG, "Reboot requested via attributes");
        publish_attribute_flag("reboot", false);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }

    const char *factory_key = "factory_reset";
    const cJSON *factory_reset = cJSON_GetObjectItem(root, "factory_reset");
    if (!factory_reset) {
        factory_reset = cJSON_GetObjectItem(root, "reset");
        factory_key = "reset";
    }
    bool factory_value = false;
    if (parse_bool_item(factory_reset, &factory_value) && factory_value && !s_factory_reset_requested) {
        s_factory_reset_requested = true;
        ESP_LOGW(TAG, "Factory reset requested via attributes");
        publish_attribute_flag(factory_key, false);
        vTaskDelay(pdMS_TO_TICKS(200));
        app_config_clear();
        esp_restart();
    }

    const cJSON *fw_title = cJSON_GetObjectItem(root, "fw_title");
    const cJSON *fw_version = cJSON_GetObjectItem(root, "fw_version");
    const cJSON *fw_checksum = cJSON_GetObjectItem(root, "fw_checksum");
    const cJSON *fw_checksum_algo = cJSON_GetObjectItem(root, "fw_checksum_algorithm");

    if (fw_title && cJSON_IsString(fw_title) && fw_version && cJSON_IsString(fw_version)) {
        const char *title = fw_title->valuestring;
        const char *version = fw_version->valuestring;

        const esp_app_desc_t *app_desc = esp_app_get_description();
        if (app_desc && strcmp(app_desc->version, version) == 0) {
            ESP_LOGI(TAG, "Firmware already at version %s, skipping OTA", version);
        } else if (s_ota_in_progress) {
            ESP_LOGW(TAG, "OTA already in progress, skipping TB metadata");
        } else if (strcmp(s_last_fw_title, title) != 0 || strcmp(s_last_fw_version, version) != 0) {
            strncpy(s_last_fw_title, title, sizeof(s_last_fw_title) - 1);
            strncpy(s_last_fw_version, version, sizeof(s_last_fw_version) - 1);
            s_last_fw_title[sizeof(s_last_fw_title) - 1] = '\0';
            s_last_fw_version[sizeof(s_last_fw_version) - 1] = '\0';

            char ota_url[256];
            if (build_tb_ota_url(title, version, ota_url, sizeof(ota_url))) {
                ESP_LOGI(TAG, "TB OTA metadata: title=%s version=%s", title, version);
                if (fw_checksum && cJSON_IsString(fw_checksum)) {
                    const char *algo = (fw_checksum_algo && cJSON_IsString(fw_checksum_algo))
                        ? fw_checksum_algo->valuestring : "SHA256";
                    ESP_LOGI(TAG, "TB OTA checksum (%s): %s", algo, fw_checksum->valuestring);
                }
                perform_ota_update(ota_url, -1);
            } else {
                ESP_LOGE(TAG, "Failed to build TB OTA URL");
                publish_fw_state("FAILED", "build_url");
            }
        } else {
            ESP_LOGI(TAG, "TB OTA metadata unchanged, skipping");
        }
    }

    if (ota_url && cJSON_IsString(ota_url) && ota_url->valuestring[0] != '\0') {
        if (s_ota_in_progress) {
            ESP_LOGW(TAG, "OTA already in progress, skipping attribute OTA");
        } else if (strcmp(s_last_ota_url, ota_url->valuestring) != 0) {
            strncpy(s_last_ota_url, ota_url->valuestring, sizeof(s_last_ota_url) - 1);
            s_last_ota_url[sizeof(s_last_ota_url) - 1] = '\0';
            ESP_LOGI(TAG, "OTA URL from attributes: %s", s_last_ota_url);
            perform_ota_update(s_last_ota_url, -1);
        } else {
            ESP_LOGI(TAG, "OTA URL unchanged, skipping");
        }
    }

    cJSON_Delete(json);
}

static void ota_task(void *pvParameter)
{
    char *url = (char *)pvParameter;
    if (!url) {
        s_ota_in_progress = false;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Starting OTA from: %s", url);

    // Blue LED during OTA
    led_status_set_rgb(0, 0, 48);

    publish_fw_state("DOWNLOADING", NULL);

    esp_http_client_config_t http_config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
    };

    esp_https_ota_config_t ota_config = {
        .http_config = &http_config,
    };

    esp_err_t ret = esp_https_ota(&ota_config);
    free(url);
    s_ota_in_progress = false;

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "OTA update successful, preparing to reboot...");
        led_status_set_rgb(0, 48, 0);  // Green on success
        publish_fw_state("UPDATED", NULL);
        vTaskDelay(pdMS_TO_TICKS(1000));
        ESP_LOGW(TAG, "Rebooting NOW!");
        esp_restart();
        // Should never reach here
        while (1) { vTaskDelay(pdMS_TO_TICKS(100)); }
    } else {
        ESP_LOGE(TAG, "OTA update failed: %s", esp_err_to_name(ret));
        led_status_set_rgb(48, 0, 0);  // Red on failure
        publish_fw_state("FAILED", esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(2000));
        led_status_white();  // Return to normal
    }

    vTaskDelete(NULL);
}

static void perform_ota_update(const char *url, int request_id)
{
    (void)request_id;
    if (!url || url[0] == '\0') {
        ESP_LOGW(TAG, "OTA url is empty");
        return;
    }
    if (s_ota_in_progress) {
        ESP_LOGW(TAG, "OTA already in progress");
        return;
    }

    strncpy(s_last_ota_url, url, sizeof(s_last_ota_url) - 1);
    s_last_ota_url[sizeof(s_last_ota_url) - 1] = '\0';

    s_ota_in_progress = true;

    char *url_copy = strdup(url);
    if (!url_copy) {
        ESP_LOGE(TAG, "Failed to allocate URL for OTA");
        s_ota_in_progress = false;
        return;
    }

    // Create OTA task with high stack for TLS
    BaseType_t ret = xTaskCreate(ota_task, "ota", 8192, url_copy, 3, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create OTA task");
        free(url_copy);
        s_ota_in_progress = false;
    }
}

// Stop and cleanup MQTT client
static void mqtt_stop(void)
{
    if (s_mqtt_client) {
        esp_mqtt_client_stop(s_mqtt_client);
        esp_mqtt_client_destroy(s_mqtt_client);
        s_mqtt_client = NULL;
    }
    s_mqtt_initialized = false;
    s_mqtt_connected = false;
}

// Restart MQTT with a new token
static bool mqtt_restart_with_token(const char *token)
{
    if (!token || token[0] == '\0') {
        ESP_LOGW(TAG, "Cannot restart MQTT: no token");
        return false;
    }

    ESP_LOGI(TAG, "Restarting MQTT with new token");

    // Stop existing client
    mqtt_stop();

    // Store new token
    strncpy(s_current_token, token, sizeof(s_current_token) - 1);

    // Create new client
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        .credentials = {
            .username = s_current_token,
        },
        .session.keepalive = 30,
    };

    s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_mqtt_client) {
        ESP_LOGE(TAG, "MQTT client init failed");
        return false;
    }

    esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t err = esp_mqtt_client_start(s_mqtt_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT start failed: %s", esp_err_to_name(err));
        mqtt_stop();
        return false;
    }

    s_mqtt_initialized = true;
    s_disconnect_start = 0;
    ESP_LOGI(TAG, "MQTT restarted successfully");
    return true;
}

// Try to provision and get a new token
static bool try_provision(void)
{
    s_provision_retry_count++;

    ESP_LOGI(TAG, "Attempting to provision (attempt %d)...",
             s_provision_retry_count);

    // LED indication - cyan during provisioning
    led_status_set_rgb(0, 32, 32);

    bool success = tb_provision_device(&s_app_cfg);

    if (success) {
        ESP_LOGI(TAG, "Provisioning successful, restarting MQTT");
        led_status_white();
        return mqtt_restart_with_token(s_app_cfg.token);
    } else {
        ESP_LOGW(TAG, "Provisioning failed (attempt %d)",
                 s_provision_retry_count);
        {
            char details[96];
            snprintf(details, sizeof(details), "Provisioning failed (attempt %d)", s_provision_retry_count);
            task_manager_report_event("provision_failed", details);
        }
        led_status_set_rgb(48, 24, 0);  // Orange for warning
        vTaskDelay(pdMS_TO_TICKS(500));
        led_status_white();
        return false;
    }
}

void mqtt_app_init(const char *token)
{
    if (s_mqtt_initialized) {
        ESP_LOGW(TAG, "MQTT already initialized");
        return;
    }

    if (!token || token[0] == '\0') {
        ESP_LOGW(TAG, "MQTT skipped: no token configured");
        return;
    }

    // Store token
    strncpy(s_current_token, token, sizeof(s_current_token) - 1);

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        .credentials = {
            .username = s_current_token,
        },
        .session.keepalive = 30,
    };

    s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_mqtt_client) {
        ESP_LOGE(TAG, "MQTT client init failed");
        return;
    }

    esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_err_t err = esp_mqtt_client_start(s_mqtt_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT start failed: %s", esp_err_to_name(err));
        return;
    }

    s_mqtt_initialized = true;
    ESP_LOGI(TAG, "MQTT initialized");
}

// Legacy function for backward compatibility
void mqtt_app_start(const char *token)
{
    mqtt_app_init(token);
}

bool mqtt_app_is_connected(void)
{
    return s_mqtt_connected;
}

void mqtt_app_send_rpc_response(int request_id, bool success, const char *message)
{
    if (!s_mqtt_client || !s_mqtt_connected) return;

    char topic[64];
    snprintf(topic, sizeof(topic), "%s%d", TOPIC_RPC_RESPONSE_PREFIX, request_id);

    char payload[768];
    if (message && message[0] == '{') {
        // Message is already JSON
        snprintf(payload, sizeof(payload), "%s", message);
    } else {
        snprintf(payload, sizeof(payload), "{\"success\":%s,\"message\":\"%s\"}",
                 success ? "true" : "false", message ? message : "");
    }

    esp_mqtt_client_publish(s_mqtt_client, topic, payload, 0, 1, 0);
    ESP_LOGI(TAG, "RPC response %d: %s", request_id, payload);
}

void mqtt_app_publish_telemetry(const telemetry_msg_t *telem)
{
    if (!s_mqtt_client || !s_mqtt_connected || !telem) return;

    char payload[512];

    switch (telem->type) {
    case TELEMETRY_HEALTH: {
        const health_telemetry_t *h = &telem->data.health;
        snprintf(payload, sizeof(payload),
                 "{\"wifi_rssi\":%d,\"free_heap\":%lu,\"camera_ok\":%s,"
                 "\"frame_count\":%lu,\"send_success\":%lu,\"send_fail\":%lu,"
                 "\"uptime_sec\":%lu,\"health_score\":%d}",
                 h->wifi_rssi,
                 (unsigned long)h->free_heap,
                 h->camera_ok ? "true" : "false",
                 (unsigned long)h->frame_count,
                 (unsigned long)h->send_success,
                 (unsigned long)h->send_fail,
                 (unsigned long)h->uptime_sec,
                 h->health_score);
        break;
    }
    case TELEMETRY_STATUS:
        snprintf(payload, sizeof(payload), "{\"status\":\"%s\"}",
                 telem->data.status.status);
        break;
    case TELEMETRY_EVENT:
        snprintf(payload, sizeof(payload), "{\"event\":\"%s\",\"details\":\"%s\"}",
                 telem->data.event.event, telem->data.event.details);
        break;
    default:
        return;
    }

    esp_mqtt_client_publish(s_mqtt_client, TOPIC_TELEMETRY, payload, 0, 1, 0);
    ESP_LOGD(TAG, "Published telemetry: %s", payload);
}

// ============ OPTIMIZED LOGGING FUNCTIONS ============

void mqtt_log_upload(bool success, const char *object_key, uint32_t size_bytes,
                     uint32_t elapsed_ms, const char *error_msg)
{
    if (!s_mqtt_client || !s_mqtt_connected) return;

    char payload[256];
    if (success) {
        snprintf(payload, sizeof(payload),
                 "{\"minio\":\"ok\",\"key\":\"%s\",\"size\":%lu,\"ms\":%lu}",
                 object_key ? object_key : "",
                 (unsigned long)size_bytes,
                 (unsigned long)elapsed_ms);
    } else {
        snprintf(payload, sizeof(payload),
                 "{\"minio\":\"fail\",\"key\":\"%s\",\"err\":\"%s\"}",
                 object_key ? object_key : "",
                 error_msg ? error_msg : "unknown");
    }

    esp_mqtt_client_publish(s_mqtt_client, TOPIC_TELEMETRY, payload, 0, 0, 0);
}

void mqtt_log_error(const char *source, const char *message)
{
    if (!s_mqtt_client || !s_mqtt_connected) return;
    if (!source || !message) return;

    char payload[256];
    snprintf(payload, sizeof(payload),
             "{\"error\":\"%s: %s\"}",
             source, message);

    esp_mqtt_client_publish(s_mqtt_client, TOPIC_TELEMETRY, payload, 0, 0, 0);
    ESP_LOGW(TAG, "Error log: %s", payload);
}

void mqtt_log_kv(const char *key, int32_t value, const char *str_value)
{
    if (!s_mqtt_client || !s_mqtt_connected) return;
    if (!key) return;

    char payload[128];
    if (str_value) {
        snprintf(payload, sizeof(payload), "{\"%s\":\"%s\"}", key, str_value);
    } else {
        snprintf(payload, sizeof(payload), "{\"%s\":%ld}", key, (long)value);
    }

    esp_mqtt_client_publish(s_mqtt_client, TOPIC_TELEMETRY, payload, 0, 0, 0);
}

void mqtt_task(void *pvParameter)
{
    const char *initial_token = (const char *)pvParameter;
    telemetry_msg_t telem;
    bool needs_provision = false;

    ESP_LOGI(TAG, "MQTT task started");

    // Load config for potential re-provisioning
    app_config_state_t state;
    if (app_config_load(&s_app_cfg, &state) != ESP_OK) {
        app_config_set_defaults(&s_app_cfg);
    }

    // Check if we have a token
    if (!initial_token || initial_token[0] == '\0') {
        ESP_LOGW(TAG, "No initial token, will try to provision");
        needs_provision = true;
    } else {
        // Initialize MQTT client with provided token
        mqtt_app_init(initial_token);
    }

    while (g_system_running) {
        TickType_t now = xTaskGetTickCount();

        // Check if we need to provision (no token or disconnected too long)
        if (needs_provision ||
            (!s_mqtt_connected && s_disconnect_start > 0)) {

            if (tb_has_prov_credentials(&s_app_cfg)) {
                if (s_last_provision_attempt == 0 ||
                    (now - s_last_provision_attempt) >= pdMS_TO_TICKS(REPROVISION_RETRY_INTERVAL_MS)) {
                    s_last_provision_attempt = now;
                    ESP_LOGI(TAG, "Attempting auto-provisioning...");
                    if (try_provision()) {
                        needs_provision = false;
                        s_disconnect_start = 0;
                        s_last_provision_attempt = 0;
                    }
                }
            } else {
                // Rate limit this warning (log once every 30s)
                static TickType_t last_no_creds_warn = 0;
                if (last_no_creds_warn == 0 || (now - last_no_creds_warn) >= pdMS_TO_TICKS(30000)) {
                    last_no_creds_warn = now;
                    ESP_LOGW(TAG, "No provisioning credentials available");
                }
            }
        }

        // Process telemetry queue
        while (xQueueReceive(g_telemetry_queue, &telem, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_mqtt_connected) {
                mqtt_app_publish_telemetry(&telem);
            }
        }

        // Handle camera control commands that came via MQTT
        mqtt_cmd_msg_t cmd;
        if (xQueuePeek(g_mqtt_cmd_queue, &cmd, 0) == pdTRUE) {
            // Camera resolution/quality commands need to be handled here
            // since we have access to esp_camera
            if (cmd.cmd == MQTT_CMD_CAMERA_RESOLUTION ||
                cmd.cmd == MQTT_CMD_CAMERA_QUALITY) {
                if (xQueueReceive(g_mqtt_cmd_queue, &cmd, 0) == pdTRUE) {
                    // These will be handled in the camera configuration
                    // For now, just acknowledge - actual implementation
                    // would call esp_camera functions
                    ESP_LOGI(TAG, "Camera command received: %d", cmd.cmd);
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Cleanup
    mqtt_stop();

    ESP_LOGI(TAG, "MQTT task exiting");
    vTaskDelete(NULL);
}
