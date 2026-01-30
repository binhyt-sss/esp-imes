#include "goouuu_board.h"
#include "goouuu_camera.h"
#include "app_config.h"
#include "led_status.h"
#include "wifi_manager.h"
#include "provisioning.h"
#include "mqtt_app.h"
#include "task_manager.h"
#include "uploader_task.h"

#include "esp_camera.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_psram.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_crt_bundle.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>
#include "nvs_flash.h"

static const char *TAG = "app";

// Build flags validation (no defaults - must be set in platformio.ini)
#ifndef DEFAULT_PROV_KEY
#error "DEFAULT_PROV_KEY must be defined in build flags"
#endif

#ifndef DEFAULT_PROV_SECRET
#error "DEFAULT_PROV_SECRET must be defined in build flags"
#endif

#ifndef THINGSBOARD_BASE_URL
#error "THINGSBOARD_BASE_URL must be defined in build flags"
#endif

static bool s_config_valid = false;
static bool s_has_token = false;
static bool s_has_prov_creds = false;
static app_config_t s_app_cfg;
static char s_ocr_server[128] = OCR_SERVER;

static bool parse_token_from_response(const char *resp, char *out_token, size_t out_len)
{
    if (!resp || !out_token || out_len == 0) return false;
    const char *keys[] = { "credentialsValue", "accessToken" };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        const char *p = strstr(resp, keys[i]);
        if (!p) continue;
        p = strchr(p, ':');
        if (!p) continue;
        p++;
        while (*p && (*p == ' ' || *p == '\"')) p++;
        const char *end = p;
        while (*end && *end != '\"' && *end != '\n' && *end != '\r') end++;
        size_t len = end - p;
        if (len > 0 && len < out_len) {
            memcpy(out_token, p, len);
            out_token[len] = '\0';
            return true;
        }
    }
    return false;
}

static bool tb_provision_and_store(void)
{
    if (!s_has_prov_creds) {
        ESP_LOGW(TAG, "No provisioning credentials configured");
        return false;
    }
    char dev_name[48];
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        snprintf(dev_name, sizeof(dev_name), "cam-unknown");
    } else {
        snprintf(dev_name, sizeof(dev_name), "cam-%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    const char *url = THINGSBOARD_BASE_URL "/api/v1/provision";
    char body[256];
    int body_len = snprintf(body, sizeof(body),
                            "{\"deviceName\":\"%s\",\"provisionDeviceKey\":\"%s\",\"provisionDeviceSecret\":\"%s\",\"credentialsType\":\"ACCESS_TOKEN\"}",
                            dev_name, s_app_cfg.prov_key, s_app_cfg.prov_secret);
    if (body_len <= 0 || body_len >= (int)sizeof(body)) {
        ESP_LOGE(TAG, "Provision body too long");
        return false;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed for TB provision");
        return false;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, body_len);

    ESP_LOGI(TAG, "=== TB PROVISIONING ===");
    ESP_LOGI(TAG, "URL: %s", url);
    ESP_LOGI(TAG, "Device: %s", dev_name);

    esp_err_t err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP client open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    int wlen = esp_http_client_write(client, body, body_len);
    if (wlen < 0) {
        ESP_LOGE(TAG, "HTTP client write failed");
        esp_http_client_cleanup(client);
        return false;
    }

    int64_t clen = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (status == 200);
    bool token_ok = false;

    ESP_LOGI(TAG, "HTTP Status: %d, Content-Length: %lld", status, (long long)clen);

    char resp[1024] = {0};
    int total_read = 0;
    while (total_read < (int)sizeof(resp) - 1) {
        int r = esp_http_client_read(client, resp + total_read, (sizeof(resp) - 1) - total_read);
        if (r <= 0) break;
        total_read += r;
    }
    resp[total_read] = '\0';

    if (ok && total_read > 0) {
        token_ok = parse_token_from_response(resp, s_app_cfg.token, sizeof(s_app_cfg.token));
        if (token_ok) {
            ESP_LOGI(TAG, "Token obtained successfully");
        }
    }
    esp_http_client_cleanup(client);

    if (!ok || !token_ok) {
        ESP_LOGE(TAG, "TB provisioning failed status=%d", status);
        return false;
    }
    ESP_LOGI(TAG, "TB provisioning succeeded");
    s_has_token = true;
    app_config_save(&s_app_cfg);
    return true;
}

static void init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static size_t safe_strlen_limit(const char *str, size_t max_len)
{
    if (!str) return 0;
    size_t len = 0;
    while (len < max_len && str[len] != '\0') {
        len++;
    }
    return len;
}

static bool factory_reset_button_pressed(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << GOOUUU_GPIO_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    vTaskDelay(pdMS_TO_TICKS(10));
    return gpio_get_level(GOOUUU_GPIO_BOOT) == 0;
}

static void handle_factory_reset(void)
{
    ESP_LOGI(TAG, "Checking factory reset button...");
    bool pressed = factory_reset_button_pressed();
    ESP_LOGI(TAG, "BOOT button state: %s", pressed ? "PRESSED" : "NOT PRESSED");
    if (!pressed) return;

    ESP_LOGW(TAG, "BOOT button detected! Hold for 1.5 seconds to factory reset...");
    const int confirm_ms = 1500;
    int elapsed = 0;
    while (factory_reset_button_pressed() && elapsed < confirm_ms) {
        led_status_set_rgb(48, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
        elapsed += 100;
        if (elapsed % 500 == 0) {
            ESP_LOGI(TAG, "Holding... %d/%d ms", elapsed, confirm_ms);
        }
    }
    if (elapsed >= confirm_ms) {
        ESP_LOGW(TAG, "Factory reset confirmed, clearing stored config and rebooting");
        esp_err_t err = app_config_clear();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to clear config: %s", esp_err_to_name(err));
        }
        led_status_set_rgb(64, 0, 0);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    } else {
        ESP_LOGW(TAG, "Button released too early (%d ms), factory reset cancelled", elapsed);
        led_status_off();
    }
}

static void load_config_or_defaults(void)
{
    app_config_state_t state = APP_CONFIG_STATE_EMPTY;
    esp_err_t err = app_config_load(&s_app_cfg, &state);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Config load error: %s", esp_err_to_name(err));
        app_config_set_defaults(&s_app_cfg);
    }
    size_t ssid_len = safe_strlen_limit(s_app_cfg.ssid, sizeof(s_app_cfg.ssid));
    s_has_token = safe_strlen_limit(s_app_cfg.token, sizeof(s_app_cfg.token)) > 0;
    s_has_prov_creds = safe_strlen_limit(s_app_cfg.prov_key, sizeof(s_app_cfg.prov_key)) > 0 &&
                       safe_strlen_limit(s_app_cfg.prov_secret, sizeof(s_app_cfg.prov_secret)) > 0;

    if (!s_has_prov_creds) {
        strncpy(s_app_cfg.prov_key, DEFAULT_PROV_KEY, sizeof(s_app_cfg.prov_key) - 1);
        strncpy(s_app_cfg.prov_secret, DEFAULT_PROV_SECRET, sizeof(s_app_cfg.prov_secret) - 1);
        s_has_prov_creds = true;
    }

    if (state == APP_CONFIG_STATE_VALID && ssid_len > 0) {
        s_config_valid = true;
    } else {
        s_config_valid = false;
        app_config_set_defaults(&s_app_cfg);
        s_has_token = false;
        if (state == APP_CONFIG_STATE_MIGRATE) {
            ESP_LOGW(TAG, "Stored config schema mismatch; no usable WiFi config found");
        } else {
            ESP_LOGW(TAG, "No stored WiFi config; provisioning required");
        }
    }

    if (s_app_cfg.frames_per_upload > APP_CONFIG_MAX_FRAMES_PER_UPLOAD) {
        s_app_cfg.frames_per_upload = APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD;
    }
    g_frames_per_upload = s_app_cfg.frames_per_upload;

    // Load cam_id from NVS (default: 1)
    if (s_app_cfg.cam_id > 0) {
        g_camera_id = s_app_cfg.cam_id;
    }

    bool ocr_found = false;
    char ocr_buf[128] = {0};
    if (app_config_load_ocr_server(ocr_buf, sizeof(ocr_buf), &ocr_found) == ESP_OK && ocr_found) {
        strncpy(s_ocr_server, ocr_buf, sizeof(s_ocr_server) - 1);
        s_ocr_server[sizeof(s_ocr_server) - 1] = '\0';
        ESP_LOGI(TAG, "Loaded OCR server from NVS: %s", s_ocr_server);
    }
}

static void print_wifi_mac(void)
{
    uint8_t mac[6] = { 0 };
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Read WiFi MAC failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "WiFi STA MAC: %02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static const char *camera_sensor_name(uint16_t pid)
{
    switch (pid) {
    case 0x2642:
        return "OV2640";
    case 0x3660:
        return "OV3660";
    case 0x5640:
        return "OV5640";
    default:
        return "Unknown";
    }
}

static void init_and_print_camera(void)
{
    camera_config_t config = goouuu_camera_config_default();
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera init failed: %s", esp_err_to_name(err));
        return;
    }

    sensor_t *s = esp_camera_sensor_get();
    if (s == NULL) {
        ESP_LOGE(TAG, "Camera sensor not available");
        return;
    }

    s->set_hmirror(s, 1);
    s->set_vflip(s, 0);
    s->set_quality(s, 10);
    s->set_framesize(s, FRAMESIZE_HVGA);
    g_camera_quality_base = 10;
    g_camera_framesize_base = FRAMESIZE_HVGA;
    g_camera_quality_target = g_camera_quality_base;
    g_camera_framesize_target = g_camera_framesize_base;

    ESP_LOGI(TAG, "Camera PID=0x%04X VER=0x%02X (%s)",
             s->id.PID, s->id.VER, camera_sensor_name(s->id.PID));
}

static int month_from_str(const char *mon)
{
    static const char *months[] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    for (int i = 0; i < 12; ++i) {
        if (strncmp(mon, months[i], 3) == 0) {
            return i;
        }
    }
    return -1;
}

typedef struct {
    char date_hdr[64];
    bool has_date;
} time_sync_ctx_t;

static esp_err_t time_sync_evt_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER &&
        evt->header_key && evt->header_value &&
        strcasecmp(evt->header_key, "Date") == 0) {
        time_sync_ctx_t *ctx = (time_sync_ctx_t *)evt->user_data;
        if (ctx) {
            strncpy(ctx->date_hdr, evt->header_value, sizeof(ctx->date_hdr) - 1);
            ctx->has_date = true;
        }
    }
    return ESP_OK;
}

static bool sync_time_from_http_date(const char *url)
{
    if (!url || url[0] == '\0') {
        return false;
    }

    const char *candidates[2] = { url, NULL };
    char url_slash[256];
    size_t url_len = strlen(url);
    if (url_len > 0 && url[url_len - 1] != '/') {
        if (snprintf(url_slash, sizeof(url_slash), "%s/", url) < (int)sizeof(url_slash)) {
            candidates[1] = url_slash;
        }
    }

    static const esp_http_client_method_t methods[] = {
        HTTP_METHOD_HEAD,
        HTTP_METHOD_GET
    };

    for (int u = 0; candidates[u] != NULL; ++u) {
        for (int i = 0; i < (int)(sizeof(methods) / sizeof(methods[0])); ++i) {
            time_sync_ctx_t ctx = {0};
            esp_http_client_config_t cfg = {
                .url = candidates[u],
                .method = methods[i],
                .crt_bundle_attach = esp_crt_bundle_attach,
                .timeout_ms = 5000,
                .event_handler = time_sync_evt_handler,
                .user_data = &ctx,
                .buffer_size = 512,
                .buffer_size_tx = 512,
            };
            esp_http_client_handle_t client = esp_http_client_init(&cfg);
            if (!client) {
                continue;
            }

            esp_err_t err = esp_http_client_perform(client);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "HTTP time sync %s failed: %s",
                         (methods[i] == HTTP_METHOD_HEAD) ? "HEAD" : "GET",
                         esp_err_to_name(err));
                esp_http_client_cleanup(client);
                continue;
            }

            if (!ctx.has_date) {
                ESP_LOGW(TAG, "HTTP time sync %s: Date header missing",
                         (methods[i] == HTTP_METHOD_HEAD) ? "HEAD" : "GET");
                esp_http_client_cleanup(client);
                continue;
            }

            char wkday[4] = {0};
            char mon[4] = {0};
            char tz[4] = {0};
            int day = 0, year = 0, hour = 0, min = 0, sec = 0;
            int n = sscanf(ctx.date_hdr, "%3s, %d %3s %d %d:%d:%d %3s",
                           wkday, &day, mon, &year, &hour, &min, &sec, tz);
            if (n != 8) {
                ESP_LOGW(TAG, "HTTP time sync %s: Date parse failed (%s)",
                         (methods[i] == HTTP_METHOD_HEAD) ? "HEAD" : "GET",
                         ctx.date_hdr);
                esp_http_client_cleanup(client);
                continue;
            }

            int month = month_from_str(mon);
            if (month < 0) {
                esp_http_client_cleanup(client);
                continue;
            }

            struct tm tm_time = {0};
            tm_time.tm_year = year - 1900;
            tm_time.tm_mon = month;
            tm_time.tm_mday = day;
            tm_time.tm_hour = hour;
            tm_time.tm_min = min;
            tm_time.tm_sec = sec;
            tm_time.tm_isdst = 0;

            setenv("TZ", "UTC0", 1);
            tzset();

            time_t t = mktime(&tm_time);
            if (t <= 0) {
                esp_http_client_cleanup(client);
                continue;
            }

            struct timeval tv = { .tv_sec = t, .tv_usec = 0 };
            settimeofday(&tv, NULL);
            esp_http_client_cleanup(client);
            return true;
        }
    }

    return false;
}

// Track time sync status
static volatile bool s_time_synced = false;

static void start_time_sync(void)
{
    // HTTP Date sync only - try multiple URLs
    ESP_LOGI(TAG, "Starting HTTP Date sync...");
    const char *time_urls[] = {
        s_ocr_server,            // OCR server is reachable (HTTP uploads work)
        THINGSBOARD_BASE_URL,    // ThingsBoard
        "http://www.google.com", // Fallback
        NULL
    };

    bool time_ok = false;
    for (int i = 0; time_urls[i] != NULL && !time_ok; i++) {
        ESP_LOGI(TAG, "Time sync attempt from: %s", time_urls[i]);
        if (sync_time_from_http_date(time_urls[i])) {
            s_time_synced = true;
            time_ok = true;
            time_t now = 0;
            struct tm timeinfo = {0};
            time(&now);
            gmtime_r(&now, &timeinfo);
            ESP_LOGI(TAG, "Time synced: %04d-%02d-%02d %02d:%02d:%02dZ (from %s)",
                     timeinfo.tm_year + 1900,
                     timeinfo.tm_mon + 1,
                     timeinfo.tm_mday,
                     timeinfo.tm_hour,
                     timeinfo.tm_min,
                     timeinfo.tm_sec,
                     time_urls[i]);
            mqtt_log_kv("time_synced", 1, NULL);
            mqtt_log_kv("time_source", -1, "http");
        } else {
            ESP_LOGW(TAG, "Time sync failed from: %s", time_urls[i]);
        }
    }

    if (!time_ok) {
        ESP_LOGE(TAG, "All HTTP Date sync failed!");
        mqtt_log_kv("time_synced", 0, NULL);
    }
    // Uploader will retry if time not ready
}

static void init_task_watchdog(void)
{
    esp_task_wdt_config_t cfg = {
        .timeout_ms = WATCHDOG_TIMEOUT_SEC * 1000,
        .idle_core_mask = 0,
        .trigger_panic = true,
    };
    esp_err_t err = esp_task_wdt_init(&cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Task watchdog initialized (%u ms)", (unsigned)cfg.timeout_ms);
    } else if (err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Task watchdog init failed: %s", esp_err_to_name(err));
    }
}

static httpd_handle_t start_http_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        ESP_LOGI(TAG, "HTTP server started on port %d", config.server_port);
    } else {
        ESP_LOGE(TAG, "Failed to start HTTP server");
    }
    return server;
}

void app_main(void)
{
    ESP_LOGW(TAG, "========== APP_MAIN STARTED (Multi-Task) ==========");

    // Phase 1: Essential initialization
    init_nvs();
    ESP_LOGI(TAG, "NVS initialized, checking factory reset...");
    handle_factory_reset();
    load_config_or_defaults();

    // Phase 2: LED feedback
    led_status_set_rgb(32, 32, 0);  // Yellow: starting

    // Phase 3: Network connection or provisioning
    if (!s_config_valid) {
        provisioning_run();
        return;
    }

    if (!wifi_connect_with_retry(s_app_cfg.ssid, s_app_cfg.password, 30)) {
        led_status_set_rgb(48, 0, 0);
        ESP_LOGE(TAG, "WiFi failed after max attempts; rebooting");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
        return;
    }
    start_time_sync();  // HTTP Date sync

    // Phase 4: ThingsBoard provisioning (if needed)
    if (!s_has_token && s_has_prov_creds) {
        tb_provision_and_store();
    }

    // Phase 5: Hardware initialization
    print_wifi_mac();
    init_and_print_camera();

    // Phase 6: Configure uploader with token and server
    uploader_set_token(s_app_cfg.token);
    uploader_set_server(s_ocr_server, g_camera_id);

    // Phase 7: Start HTTP server (before tasks so it's ready)
    start_http_server();

    // Phase 7.1: Initialize task watchdog (soft recovery on hang)
    init_task_watchdog();

    // Phase 8: Initialize and start all tasks
    esp_err_t err = task_manager_init(s_app_cfg.token);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize task manager: %s", esp_err_to_name(err));
        led_status_set_rgb(48, 0, 0);
        return;
    }

    // Ready - show white LED
    led_status_white();
    ESP_LOGI(TAG, "========== SYSTEM READY ==========");
    ESP_LOGI(TAG, "Tasks: camera, uploader, mqtt, health");
    ESP_LOGI(TAG, "HTTP server: port 8080");
    ESP_LOGI(TAG, "MQTT: %s", s_has_token ? "enabled" : "disabled (no token)");
}
