/**
 * @file minio_task.c
 * @brief Independent MinIO/S3 upload task using latest frame snapshot
 *
 * This task runs separately from OCR uploader to avoid blocking the main pipeline.
 * It copies the latest frame and uploads to S3 at a fixed interval.
 */

#include "minio_task.h"
#include "task_manager.h"
#include "mqtt_app.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "minio_task";

// Upload interval (3 seconds)
#ifndef MINIO_UPLOAD_INTERVAL_MS
#define MINIO_UPLOAD_INTERVAL_MS 3000
#endif

// MinIO/S3 configuration
#ifndef MINIO_ENDPOINT
#define MINIO_ENDPOINT ""
#endif
#ifndef MINIO_ACCESS_KEY
#define MINIO_ACCESS_KEY ""
#endif
#ifndef MINIO_SECRET_KEY
#define MINIO_SECRET_KEY ""
#endif
#ifndef MINIO_BUCKET
#define MINIO_BUCKET "cam"
#endif
#ifndef MINIO_REGION
#define MINIO_REGION "us-east-1"
#endif
#ifndef MINIO_USE_TLS
#define MINIO_USE_TLS 1
#endif

// Configuration
static char s_endpoint[128] = MINIO_ENDPOINT;
static char s_access_key[96] = MINIO_ACCESS_KEY;
static char s_secret_key[96] = MINIO_SECRET_KEY;
static char s_bucket[64] = MINIO_BUCKET;
static char s_region[32] = MINIO_REGION;
static bool s_use_tls = MINIO_USE_TLS ? true : false;

// Statistics
static minio_stats_t s_stats = {0};

void minio_task_get_stats(minio_stats_t *stats)
{
    if (stats) {
        *stats = s_stats;
    }
}

// ============ Crypto helpers ============

static void bytes_to_hex(const uint8_t *in, size_t len, char *out, size_t out_len)
{
    static const char hex[] = "0123456789abcdef";
    size_t max_len = (out_len - 1) / 2;
    if (len > max_len) len = max_len;
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = hex[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hex[in[i] & 0xF];
    }
    out[len * 2] = '\0';
}

static bool sha256_hex(const uint8_t *data, size_t len, char *out, size_t out_len)
{
    uint8_t hash[32];
    if (mbedtls_sha256(data, len, hash, 0) != 0) {
        return false;
    }
    bytes_to_hex(hash, sizeof(hash), out, out_len);
    return true;
}

static bool hmac_sha256(const uint8_t *key, size_t key_len,
                        const uint8_t *msg, size_t msg_len,
                        uint8_t out[32])
{
    mbedtls_md_context_t ctx;
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) return false;

    mbedtls_md_init(&ctx);
    if (mbedtls_md_setup(&ctx, info, 1) != 0) {
        mbedtls_md_free(&ctx);
        return false;
    }
    if (mbedtls_md_hmac_starts(&ctx, key, key_len) != 0 ||
        mbedtls_md_hmac_update(&ctx, msg, msg_len) != 0 ||
        mbedtls_md_hmac_finish(&ctx, out) != 0) {
        mbedtls_md_free(&ctx);
        return false;
    }
    mbedtls_md_free(&ctx);
    return true;
}

// ============ Time helpers ============

static bool is_time_valid(void)
{
    time_t now = 0;
    struct tm utc = {0};
    time(&now);
    gmtime_r(&now, &utc);
    return (utc.tm_year + 1900) >= 2020;
}

static bool get_aws_date(char date[9], char amz_date[17])
{
    time_t now = 0;
    time(&now);
    struct tm utc = {0};
    if (!gmtime_r(&now, &utc)) {
        return false;
    }
    if ((utc.tm_year + 1900) < 2020) {
        return false;
    }
    if (strftime(date, 9, "%Y%m%d", &utc) == 0) {
        return false;
    }
    if (strftime(amz_date, 17, "%Y%m%dT%H%M%SZ", &utc) == 0) {
        return false;
    }
    return true;
}

// ============ S3 Upload ============

static bool upload_to_s3(const uint8_t *data, size_t len, const char *object_key)
{
    if (s_endpoint[0] == '\0' || s_access_key[0] == '\0' || s_secret_key[0] == '\0') {
        ESP_LOGW(TAG, "MinIO not configured, skipping upload");
        return false;
    }

    // Check time
    char date[9] = {0};
    char amz_date[17] = {0};
    if (!get_aws_date(date, amz_date)) {
        ESP_LOGW(TAG, "Time not synced, skipping S3 upload");
        s_stats.skip_time_invalid++;
        return false;
    }

    ESP_LOGI(TAG, "=== S3 UPLOAD START ===");
    ESP_LOGI(TAG, "  Key: %s", object_key);
    ESP_LOGI(TAG, "  Size: %u bytes", (unsigned)len);
    ESP_LOGI(TAG, "  Endpoint: %s", s_endpoint);

    int64_t start_time = esp_timer_get_time();

    // Build canonical URI
    char canonical_uri[256];
    snprintf(canonical_uri, sizeof(canonical_uri), "/%s/%s", s_bucket, object_key);

    // Compute payload hash
    char payload_hash[65];
    if (!sha256_hex(data, len, payload_hash, sizeof(payload_hash))) {
        ESP_LOGE(TAG, "Failed to compute payload hash");
        return false;
    }

    // Build canonical headers
    char canonical_headers[256];
    snprintf(canonical_headers, sizeof(canonical_headers),
             "host:%s\nx-amz-content-sha256:%s\nx-amz-date:%s\n",
             s_endpoint, payload_hash, amz_date);
    const char *signed_headers = "host;x-amz-content-sha256;x-amz-date";

    // Build canonical request
    char canonical_request[1024];
    snprintf(canonical_request, sizeof(canonical_request),
             "PUT\n%s\n\n%s\n%s\n%s",
             canonical_uri, canonical_headers, signed_headers, payload_hash);

    // Hash canonical request
    char canonical_request_hash[65];
    if (!sha256_hex((const uint8_t *)canonical_request, strlen(canonical_request),
                    canonical_request_hash, sizeof(canonical_request_hash))) {
        ESP_LOGE(TAG, "Failed to hash canonical request");
        return false;
    }

    // Build string to sign
    char credential_scope[64];
    snprintf(credential_scope, sizeof(credential_scope),
             "%s/%s/s3/aws4_request", date, s_region);

    char string_to_sign[1024];
    snprintf(string_to_sign, sizeof(string_to_sign),
             "AWS4-HMAC-SHA256\n%s\n%s\n%s",
             amz_date, credential_scope, canonical_request_hash);

    // Derive signing key
    uint8_t k_date[32], k_region[32], k_service[32], k_signing[32], signature_raw[32];
    char key_prefix[128];
    snprintf(key_prefix, sizeof(key_prefix), "AWS4%s", s_secret_key);

    if (!hmac_sha256((const uint8_t *)key_prefix, strlen(key_prefix),
                     (const uint8_t *)date, strlen(date), k_date) ||
        !hmac_sha256(k_date, sizeof(k_date),
                     (const uint8_t *)s_region, strlen(s_region), k_region) ||
        !hmac_sha256(k_region, sizeof(k_region),
                     (const uint8_t *)"s3", 2, k_service) ||
        !hmac_sha256(k_service, sizeof(k_service),
                     (const uint8_t *)"aws4_request", 12, k_signing) ||
        !hmac_sha256(k_signing, sizeof(k_signing),
                     (const uint8_t *)string_to_sign, strlen(string_to_sign), signature_raw)) {
        ESP_LOGE(TAG, "Failed to compute signature");
        return false;
    }

    char signature_hex[65];
    bytes_to_hex(signature_raw, sizeof(signature_raw), signature_hex, sizeof(signature_hex));

    // Build authorization header
    char auth_header[512];
    snprintf(auth_header, sizeof(auth_header),
             "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
             s_access_key, credential_scope, signed_headers, signature_hex);

    // Build URL
    char url[512];
    snprintf(url, sizeof(url), "%s://%s%s",
             s_use_tls ? "https" : "http", s_endpoint, canonical_uri);

    ESP_LOGI(TAG, "  URL: %s", url);

    // HTTP request
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_PUT,
        .crt_bundle_attach = s_use_tls ? esp_crt_bundle_attach : NULL,
        .timeout_ms = 5000,           // Reduced from 10s
        .buffer_size = 8192,
        .buffer_size_tx = 8192,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed");
        return false;
    }

    esp_http_client_set_header(client, "x-amz-content-sha256", payload_hash);
    esp_http_client_set_header(client, "x-amz-date", amz_date);
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_header(client, "Content-Type", "image/jpeg");

    esp_http_client_set_post_field(client, (const char *)data, len);
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (err == ESP_OK && status >= 200 && status < 300);

    uint32_t elapsed_ms = (uint32_t)((esp_timer_get_time() - start_time) / 1000);

    if (ok) {
        s_stats.upload_success++;
        ESP_LOGI(TAG, "=== S3 UPLOAD OK ===");
        ESP_LOGI(TAG, "  Status: %d", status);
        ESP_LOGI(TAG, "  Time: %lu ms", (unsigned long)elapsed_ms);
        mqtt_log_upload(true, object_key, len, elapsed_ms, NULL);
    } else {
        s_stats.upload_fail++;
        char err_msg[64];
        snprintf(err_msg, sizeof(err_msg), "status=%d %s", status, esp_err_to_name(err));
        ESP_LOGE(TAG, "=== S3 UPLOAD FAILED ===");
        ESP_LOGE(TAG, "  Error: %s", err_msg);
        ESP_LOGE(TAG, "  Time: %lu ms", (unsigned long)elapsed_ms);
        mqtt_log_upload(false, object_key, 0, elapsed_ms, err_msg);
    }

    esp_http_client_cleanup(client);
    return ok;
}

// ============ Main Task ============

void minio_task(void *pvParameter)
{
    ESP_LOGI(TAG, "===========================================");
    ESP_LOGI(TAG, "MinIO task started");
    ESP_LOGI(TAG, "  Enabled: %s", g_minio_enabled ? "YES" : "NO");
    ESP_LOGI(TAG, "  Frames to upload: %u (0 = idle, waiting for ThingsBoard)", g_frames_per_upload);
    ESP_LOGI(TAG, "  Endpoint: %s", s_endpoint);
    ESP_LOGI(TAG, "  Bucket: %s", s_bucket);
    ESP_LOGI(TAG, "  TLS: %s", s_use_tls ? "enabled" : "disabled");
    ESP_LOGI(TAG, "===========================================");

    // Wait for system to stabilize
    vTaskDelay(pdMS_TO_TICKS(5000));

    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "WDT add failed: %s", esp_err_to_name(wdt_err));
    }

    uint8_t *frame_copy = NULL;
    size_t frame_copy_size = 0;

    // Track uploads per epoch
    uint32_t current_epoch = g_frames_upload_epoch;
    uint32_t batch_uploaded = 0;
    uint32_t last_frame_count = 0;

    while (g_system_running) {
        esp_task_wdt_reset();

        // Short delay to not hog CPU
        vTaskDelay(pdMS_TO_TICKS(100));

        // Check if MinIO is enabled
        if (!g_minio_enabled) {
            continue;
        }

        // Get current limit
        uint16_t frames_limit = g_frames_per_upload;

        // If frames_per_upload = 0, MinIO is idle (waiting for command)
        if (frames_limit == 0) {
            continue;
        }

        // Check if epoch changed (new batch requested from ThingsBoard)
        if (g_frames_upload_epoch != current_epoch) {
            current_epoch = g_frames_upload_epoch;
            batch_uploaded = 0;
            ESP_LOGI(TAG, "=== New batch: will upload %u frames ===", frames_limit);
        }

        // Check if batch completed
        if (batch_uploaded >= frames_limit) {
            // Batch complete, wait for new epoch
            continue;
        }

        // Upload on each new frame
        uint32_t current_frame = g_frame_count;
        if (current_frame == last_frame_count) {
            continue;
        }
        last_frame_count = current_frame;

        s_stats.upload_count++;

        // Check if time is valid
        if (!is_time_valid()) {
            ESP_LOGW(TAG, "[%lu] Skip: time not synced", (unsigned long)s_stats.upload_count);
            s_stats.skip_time_invalid++;
            continue;
        }

        // Try to get mutex
        if (!g_latest_frame_mutex) {
            ESP_LOGW(TAG, "[%lu] Skip: mutex not initialized", (unsigned long)s_stats.upload_count);
            s_stats.skip_mutex_fail++;
            continue;
        }

        if (xSemaphoreTake(g_latest_frame_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
            ESP_LOGW(TAG, "[%lu] Skip: mutex busy", (unsigned long)s_stats.upload_count);
            s_stats.skip_mutex_fail++;
            continue;
        }

        // Check if frame available
        if (!g_latest_buf || g_latest_len == 0) {
            xSemaphoreGive(g_latest_frame_mutex);
            ESP_LOGW(TAG, "[%lu] Skip: no frame available", (unsigned long)s_stats.upload_count);
            s_stats.skip_no_frame++;
            continue;
        }

        // Copy frame
        size_t len = g_latest_len;
        if (frame_copy_size < len) {
            if (frame_copy) {
                heap_caps_free(frame_copy);
            }
            frame_copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!frame_copy) {
                xSemaphoreGive(g_latest_frame_mutex);
                ESP_LOGE(TAG, "[%lu] Failed to allocate frame buffer", (unsigned long)s_stats.upload_count);
                continue;
            }
            frame_copy_size = len;
        }
        memcpy(frame_copy, g_latest_buf, len);
        xSemaphoreGive(g_latest_frame_mutex);

        // Build object key: cam_id/batch_index.jpg (resets every batch)
        char object_key[128];
        snprintf(object_key, sizeof(object_key), "%d/%lu.jpg",
                 g_camera_id, (unsigned long)(batch_uploaded + 1));

        // Upload with retry/backoff
        bool upload_ok = false;
        for (int retry = 0; retry < HTTP_MAX_RETRY_COUNT && !upload_ok; ++retry) {
            upload_ok = upload_to_s3(frame_copy, len, object_key);
            if (!upload_ok && retry < HTTP_MAX_RETRY_COUNT - 1) {
                uint32_t backoff = HTTP_RETRY_DELAY_MS << retry;
                if (backoff > 10000) backoff = 10000;
                vTaskDelay(pdMS_TO_TICKS(backoff));
            }
        }

        // Track batch progress
        batch_uploaded++;
        ESP_LOGI(TAG, "Batch %lu/%u %s (frame#%lu, %u bytes)",
                 (unsigned long)batch_uploaded, frames_limit,
                 upload_ok ? "OK" : "FAIL",
                 (unsigned long)g_frame_count, (unsigned)len);

        // Check if batch complete
        if (batch_uploaded >= frames_limit) {
            ESP_LOGI(TAG, "=== Batch complete: %u/%u frames uploaded ===",
                     (unsigned)s_stats.upload_success, frames_limit);
            mqtt_log_kv("minio_batch_done", (int32_t)s_stats.upload_success, NULL);
        }
    }

    if (frame_copy) {
        heap_caps_free(frame_copy);
    }
    esp_task_wdt_delete(NULL);
    ESP_LOGI(TAG, "MinIO task exiting");
    vTaskDelete(NULL);
}
