#include "uploader_task.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "led_status.h"
#include "mqtt_app.h"
#include "task_manager.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/time.h>
#include <time.h>

static const char *TAG = "uploader_task";
static bool s_time_hdr_warned = false;

typedef enum {
  OCR_CIRCUIT_CLOSED = 0,
  OCR_CIRCUIT_OPEN,
  OCR_CIRCUIT_HALF_OPEN
} ocr_circuit_state_t;

typedef struct {
  char date_hdr[64];
  bool date_hdr_valid;
} http_date_ctx_t;

typedef enum {
  OCR_CLAIM_OK = 0,
  OCR_CLAIM_NO_NEW,
  OCR_CLAIM_MUTEX_BUSY,
  OCR_CLAIM_NO_FRAME,
  OCR_CLAIM_ALREADY,
  OCR_CLAIM_NO_MEM
} ocr_claim_result_t;

static ocr_circuit_state_t s_ocr_state = OCR_CIRCUIT_CLOSED;
static TickType_t s_ocr_open_until = 0;
static uint32_t s_ocr_cooldown_ms = OCR_CIRCUIT_COOLDOWN_MS;
static int s_ocr_circuit_trips = 0;
static int s_fail_streak = 0;
static bool s_led_error_toggle = false;
static bool s_half_open_in_flight = false;
static SemaphoreHandle_t s_ocr_mutex = NULL;

static volatile TickType_t g_ocr_last_upload_time = 0;
static volatile uint32_t g_ocr_claimed_frame = 0;

static int month_from_str(const char *mon) {
  static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  for (int i = 0; i < 12; ++i) {
    if (strncmp(mon, months[i], 3) == 0) {
      return i;
    }
  }
  return -1;
}

static bool is_time_valid(void) {
  time_t now = 0;
  struct tm utc = {0};
  time(&now);
  gmtime_r(&now, &utc);
  return (utc.tm_year + 1900) >= 2020;
}

static bool parse_http_date(const char *date_hdr, time_t *out_time) {
  if (!date_hdr || !out_time) {
    return false;
  }

  char wkday[4] = {0};
  char mon[4] = {0};
  char tz[4] = {0};
  int day = 0, year = 0, hour = 0, min = 0, sec = 0;
  int n = sscanf(date_hdr, "%3s, %d %3s %d %d:%d:%d %3s", wkday, &day, mon,
                 &year, &hour, &min, &sec, tz);
  if (n != 8) {
    return false;
  }

  int month = month_from_str(mon);
  if (month < 0) {
    return false;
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
    return false;
  }

  *out_time = t;
  return true;
}

static void try_sync_time_from_date_header(const char *date_hdr) {
  if (is_time_valid()) {
    return;
  }

  time_t t = 0;
  if (!parse_http_date(date_hdr, &t)) {
    return;
  }

  struct timeval tv = {.tv_sec = t, .tv_usec = 0};
  settimeofday(&tv, NULL);
  ESP_LOGI(TAG, "Time synced from HTTP Date: %s", date_hdr);
  mqtt_log_kv("time_synced", 1, NULL);
  mqtt_log_kv("time_source", -1, "http");
}

// Build flag validation
#ifndef OCR_SERVER
#error "OCR_SERVER must be defined in build flags"
#endif

// Server configuration (can be updated via MQTT commands)
static char s_server_host[128] = OCR_SERVER;
static char s_auth_token[128] = {0};
static bool s_has_token = false;
static portMUX_TYPE s_server_lock = portMUX_INITIALIZER_UNLOCKED;

// Set authentication token
void uploader_set_token(const char *token) {
  if (token && strlen(token) > 0) {
    strncpy(s_auth_token, token, sizeof(s_auth_token) - 1);
    s_has_token = true;
  }
}

// Set server configuration
void uploader_set_server(const char *host, int camera_id) {
  if (host && host[0] != '\0') {
    char normalized[sizeof(s_server_host)];
    const char *p = host;
    while (*p && isspace((unsigned char)*p)) {
      p++;
    }
    size_t len = strnlen(p, sizeof(normalized));
    if (len >= sizeof(normalized)) {
      len = sizeof(normalized) - 1;
    }
    memcpy(normalized, p, len);
    normalized[len] = '\0';
    while (len > 0 && isspace((unsigned char)normalized[len - 1])) {
      normalized[--len] = '\0';
    }
    while (len > 0 && normalized[len - 1] == '/') {
      normalized[--len] = '\0';
    }
    if (len > 0) {
      portENTER_CRITICAL(&s_server_lock);
      strncpy(s_server_host, normalized, sizeof(s_server_host) - 1);
      s_server_host[sizeof(s_server_host) - 1] = '\0';
      portEXIT_CRITICAL(&s_server_lock);
    }
  }
  g_camera_id = camera_id;
}

static esp_err_t http_evt_handler(esp_http_client_event_t *evt) {
  // Feed watchdog during HTTP operations to prevent timeout during long
  // transfers
  esp_task_wdt_reset();

  if (!evt) {
    return ESP_OK;
  }

  http_date_ctx_t *ctx = (http_date_ctx_t *)evt->user_data;
  if (ctx && evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key &&
      evt->header_value && strcasecmp(evt->header_key, "Date") == 0) {
    strncpy(ctx->date_hdr, evt->header_value, sizeof(ctx->date_hdr) - 1);
    ctx->date_hdr_valid = true;
  }
  return ESP_OK;
}

static bool send_frame_http(const uint8_t *data, size_t len, uint32_t sequence,
                            uint8_t *body_buffer, size_t buffer_size) {
  static const char *boundary = "----EspCamBoundary";
  char server_host[sizeof(s_server_host)];
  portENTER_CRITICAL(&s_server_lock);
  strncpy(server_host, s_server_host, sizeof(server_host) - 1);
  server_host[sizeof(server_host) - 1] = '\0';
  portEXIT_CRITICAL(&s_server_lock);
  if (server_host[0] == '\0') {
    ESP_LOGE(TAG, "OCR server not set");
    return false;
  }
  char url[256];
  snprintf(url, sizeof(url), "%s/ocr/kafka?camera_id=%d&save_img=%s",
           server_host, g_camera_id, g_save_img ? "true" : "false");

  const char *prefix_fmt = "--%s\r\n"
                           "Content-Disposition: form-data; name=\"file\"; "
                           "filename=\"capture.jpg\"\r\n"
                           "Content-Type: image/jpeg\r\n"
                           "\r\n";
  const char *suffix_fmt = "\r\n--%s--\r\n";

  int prefix_len = snprintf(NULL, 0, prefix_fmt, boundary);
  int suffix_len = snprintf(NULL, 0, suffix_fmt, boundary);

  if (prefix_len < 0 || suffix_len < 0) {
    ESP_LOGE(TAG, "snprintf failed to calculate sizes");
    return false;
  }

  size_t body_len = prefix_len + len + suffix_len;

  // Validate buffer size
  if (body_len > buffer_size) {
    ESP_LOGE(TAG, "Frame too large: %u > %u", (unsigned)body_len,
             (unsigned)buffer_size);
    return false;
  }

  // Use provided buffer (no malloc/free)
  char *body = (char *)body_buffer;

  int n = sprintf(body, prefix_fmt, boundary);
  if (n != prefix_len) {
    ESP_LOGE(TAG, "Prefix sprintf mismatch");
    return false;
  }

  memcpy(body + n, data, len);

  int m = sprintf(body + n + len, suffix_fmt, boundary);
  if (m != suffix_len) {
    ESP_LOGE(TAG, "Suffix sprintf mismatch");
    return false;
  }

  ESP_LOGI(TAG, "HTTP upload to: %s", url);

  http_date_ctx_t date_ctx = {0};
  esp_http_client_config_t cfg = {
      .url = url,
      .method = HTTP_METHOD_POST,
      .event_handler = http_evt_handler,
      .user_data = &date_ctx,
      .timeout_ms =
          4000, // HTTP timeout: 4s (was 8s) - fail-fast để tránh watchdog
      .buffer_size = 4096,
      .buffer_size_tx = 8192,
      .keep_alive_enable = true, // Reuse TCP connection
      .keep_alive_idle = 5,
      .keep_alive_interval = 1,
      .keep_alive_count = 3,
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (!client) {
    ESP_LOGE(TAG, "HTTP client init failed");
    return false;
  }

  char content_type[64];
  snprintf(content_type, sizeof(content_type),
           "multipart/form-data; boundary=%s", boundary);
  esp_http_client_set_header(client, "Content-Type", content_type);
  esp_http_client_set_header(client, "Accept", "application/json");

  if (s_has_token) {
    char auth[160];
    snprintf(auth, sizeof(auth), "Bearer %s", s_auth_token);
    esp_http_client_set_header(client, "Authorization", auth);
  }

  esp_http_client_set_post_field(client, body, body_len);

  esp_err_t err = esp_http_client_perform(client);
  int status = esp_http_client_get_status_code(client);
  bool ok = (err == ESP_OK && status >= 200 && status < 300);
  if (date_ctx.date_hdr_valid) {
    try_sync_time_from_date_header(date_ctx.date_hdr);
  } else if (!is_time_valid() && !s_time_hdr_warned) {
    s_time_hdr_warned = true;
    ESP_LOGW(TAG, "HTTP upload response missing Date header");
    mqtt_log_kv("time_synced", 0, NULL);
  }

  if (ok) {
    ESP_LOGI(TAG, "Sent frame seq=%lu len=%u status=%d",
             (unsigned long)sequence, (unsigned)len, status);
  }

  esp_http_client_cleanup(client);
  return ok;
}

static void update_led_status_ok(void) {
  if (g_net_error) {
    g_net_error = false;
    led_status_white();
    ESP_LOGI(TAG, "Network send recovered");
  }
}

static void update_led_status_error(int fail_streak) {
  if (fail_streak >= HTTP_MAX_RETRY_COUNT && !g_net_error) {
    g_net_error = true;
    ESP_LOGE(TAG, "Network send failing (streak=%d)", fail_streak);
  }
  // Blink amber/red when in error state
  s_led_error_toggle = !s_led_error_toggle;
  led_status_set_rgb(s_led_error_toggle ? 48 : 0, 8, 0);
}

static bool claim_frame_for_ocr(uint32_t frame_num) {
  uint32_t expected = __atomic_load_n(&g_ocr_claimed_frame, __ATOMIC_RELAXED);
  if (frame_num > expected) {
    return __atomic_compare_exchange_n(&g_ocr_claimed_frame, &expected,
                                       frame_num, false, __ATOMIC_SEQ_CST,
                                       __ATOMIC_SEQ_CST);
  }
  return false;
}

static ocr_claim_result_t copy_and_claim_latest(uint8_t **buf, size_t *buf_size,
                                                size_t *out_len,
                                                uint32_t *out_seq,
                                                int64_t *out_timestamp_us,
                                                uint32_t last_seq) {
  if (!g_latest_frame_mutex) {
    return OCR_CLAIM_MUTEX_BUSY;
  }

  if (xSemaphoreTake(g_latest_frame_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
    return OCR_CLAIM_MUTEX_BUSY;
  }

  if (!g_latest_buf || g_latest_len == 0) {
    xSemaphoreGive(g_latest_frame_mutex);
    return OCR_CLAIM_NO_FRAME;
  }

  uint32_t seq = g_latest_frame_seq;
  if (seq <= last_seq) {
    xSemaphoreGive(g_latest_frame_mutex);
    return OCR_CLAIM_NO_NEW;
  }

  if (!claim_frame_for_ocr(seq)) {
    if (out_seq) {
      *out_seq = seq;
    }
    xSemaphoreGive(g_latest_frame_mutex);
    return OCR_CLAIM_ALREADY;
  }

  size_t len = g_latest_len;
  int64_t ts = g_latest_frame_timestamp_us; // Lấy timestamp khi capture
  if (*buf_size < len) {
    if (*buf) {
      heap_caps_free(*buf);
      *buf = NULL;
      *buf_size = 0;
    }
    *buf = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!*buf) {
      *buf = heap_caps_malloc(len, MALLOC_CAP_8BIT);
    }
    if (!*buf) {
      if (out_seq) {
        *out_seq = seq;
      }
      xSemaphoreGive(g_latest_frame_mutex);
      return OCR_CLAIM_NO_MEM;
    }
    *buf_size = len;
  }

  memcpy(*buf, g_latest_buf, len);
  xSemaphoreGive(g_latest_frame_mutex);

  if (out_len) {
    *out_len = len;
  }
  if (out_seq) {
    *out_seq = seq;
  }
  if (out_timestamp_us) {
    *out_timestamp_us = ts;
  }
  return OCR_CLAIM_OK;
}

static bool ocr_circuit_try_reserve(TickType_t now, TickType_t *last_log,
                                    bool *reserved) {
  if (reserved) {
    *reserved = false;
  }

  if (!s_ocr_mutex) {
    return true;
  }

  if (xSemaphoreTake(s_ocr_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
    return false;
  }

  bool allow = true;

  if (s_ocr_state == OCR_CIRCUIT_OPEN) {
    if (now >= s_ocr_open_until) {
      s_ocr_state = OCR_CIRCUIT_HALF_OPEN;
      s_half_open_in_flight = true;
      if (reserved) {
        *reserved = true;
      }
      ESP_LOGW(TAG, "OCR circuit half-open: testing single request");
    } else {
      allow = false;
      if (last_log && (now - *last_log) >= pdMS_TO_TICKS(1000)) {
        *last_log = now;
        ESP_LOGW(
            TAG, "OCR circuit open, skipping uploads for %lu ms",
            (unsigned long)((s_ocr_open_until - now) * portTICK_PERIOD_MS));
      }
    }
  } else if (s_ocr_state == OCR_CIRCUIT_HALF_OPEN) {
    if (s_half_open_in_flight) {
      allow = false;
    } else {
      s_half_open_in_flight = true;
      if (reserved) {
        *reserved = true;
      }
    }
  }

  xSemaphoreGive(s_ocr_mutex);
  return allow;
}

static void ocr_circuit_release_probe(void) {
  if (!s_ocr_mutex) {
    return;
  }
  if (xSemaphoreTake(s_ocr_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
    return;
  }
  s_half_open_in_flight = false;
  xSemaphoreGive(s_ocr_mutex);
}

static void ocr_circuit_on_result(bool success, TickType_t now,
                                  bool reserved_probe) {
  int fail_streak_for_led = 0;
  bool should_restart = false;

  if (s_ocr_mutex && xSemaphoreTake(s_ocr_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (success) {
      s_fail_streak = 0;
      if (s_ocr_state == OCR_CIRCUIT_HALF_OPEN) {
        ESP_LOGW(TAG, "OCR circuit closed after success");
      }
      s_ocr_state = OCR_CIRCUIT_CLOSED;
      s_ocr_cooldown_ms = OCR_CIRCUIT_COOLDOWN_MS;
    } else {
      s_fail_streak++;
      fail_streak_for_led = s_fail_streak;
      if (s_fail_streak == HTTP_MAX_RETRY_COUNT) {
        mqtt_log_error("ocr", "Upload failed after retries");
      }
      if (s_ocr_state == OCR_CIRCUIT_HALF_OPEN) {
        s_ocr_circuit_trips++;
        s_ocr_state = OCR_CIRCUIT_OPEN;
        s_ocr_cooldown_ms = s_ocr_cooldown_ms * 2;
        if (s_ocr_cooldown_ms > OCR_CIRCUIT_MAX_COOLDOWN_MS) {
          s_ocr_cooldown_ms = OCR_CIRCUIT_MAX_COOLDOWN_MS;
        }
        s_ocr_open_until = now + pdMS_TO_TICKS(s_ocr_cooldown_ms);
        ESP_LOGW(TAG, "OCR half-open failed, reopening for %lu ms",
                 (unsigned long)s_ocr_cooldown_ms);
        task_manager_report_event("ocr_circuit_open", "half_open_fail");
        s_fail_streak = 0;
      } else if (s_fail_streak >= OCR_CIRCUIT_OPEN_FAILS) {
        s_ocr_circuit_trips++;
        s_ocr_state = OCR_CIRCUIT_OPEN;
        s_ocr_open_until = now + pdMS_TO_TICKS(s_ocr_cooldown_ms);
        ESP_LOGW(TAG, "OCR circuit opened (%d/%d), cooling down %lu ms",
                 s_ocr_circuit_trips, OCR_CIRCUIT_RESTARTS,
                 (unsigned long)s_ocr_cooldown_ms);
        task_manager_report_event("ocr_circuit_open", "cooldown");
        s_fail_streak = 0;
      }
      if (s_ocr_circuit_trips >= OCR_CIRCUIT_RESTARTS) {
        should_restart = true;
      }
    }

    if (reserved_probe) {
      s_half_open_in_flight = false;
    }

    xSemaphoreGive(s_ocr_mutex);
  }

  if (success) {
    update_led_status_ok();
  } else {
    update_led_status_error(fail_streak_for_led);
  }

  if (should_restart) {
    ESP_LOGE(TAG, "OCR circuit trip limit reached, restarting device");
    task_manager_report_event("ocr_recover", "restart");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
  }
}

static void ocr_worker_task(void *pvParameter) {
  int worker_id = (int)(intptr_t)pvParameter;
  uint8_t *http_body = NULL;
  size_t http_body_size = 0;
  uint32_t last_seq = 0;

  esp_err_t wdt_err = esp_task_wdt_add(NULL);
  if (wdt_err != ESP_OK) {
    ESP_LOGW(TAG, "WDT add failed (worker %d): %s", worker_id,
             esp_err_to_name(wdt_err));
  }

  // Allocate HTTP body buffer once (reuse for all uploads)
  http_body =
      heap_caps_malloc(HTTP_BODY_MAX_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!http_body) {
    http_body = heap_caps_malloc(HTTP_BODY_MAX_SIZE, MALLOC_CAP_8BIT);
  }
  if (!http_body) {
    ESP_LOGE(TAG, "Worker %d: failed to allocate HTTP body buffer", worker_id);
    esp_task_wdt_delete(NULL);
    vTaskDelete(NULL);
    return;
  }
  http_body_size = HTTP_BODY_MAX_SIZE;
  ESP_LOGI(TAG, "OCR worker %d started (body buffer: %u KB)", worker_id,
           (unsigned)(http_body_size / 1024));

  while (g_system_running) {
    esp_task_wdt_reset();

    // Nếu capture bị tắt (ví dụ lệnh voice "stop"), chờ đến khi bật lại
    // Trừ khi có lệnh voice "capture" yêu cầu ngay lập tức
    bool voice_req = __atomic_exchange_n(&g_voice_capture_request, false, __ATOMIC_SEQ_CST);
    if (!g_capture_enabled && !voice_req) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    TickType_t now = xTaskGetTickCount();

    // Rate limit: chỉ cho phép 1 upload mỗi 3s (global)
    // Bỏ qua rate limit nếu là lệnh voice capture
    TickType_t last_upload =
        __atomic_load_n(&g_ocr_last_upload_time, __ATOMIC_RELAXED);
    if (!voice_req && (now - last_upload) < pdMS_TO_TICKS(OCR_RATE_LIMIT_MS)) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    // Claim rate limit slot (atomic)
    bool got_slot =
        __atomic_compare_exchange_n(&g_ocr_last_upload_time, &last_upload, now,
                                    false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
    if (!got_slot) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    // [ON-DEMAND CAPTURE] Capture frame TRỰC TIẾPfrom camera, không dùng shared
    // buffer
    int64_t capture_start_us = esp_timer_get_time();
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      ESP_LOGE(TAG, "W%d: Camera capture failed", worker_id);
      g_camera_ok = false;
      if (g_camera_fail_count < 0xFFFFFFFFu) {
        g_camera_fail_count++;
      }
      record_frame_drop(DROP_REASON_CAPTURE_FAIL, last_seq + 1);
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    g_camera_ok = true;
    g_camera_fail_count = 0;

    uint32_t seq = ++last_seq;
    int64_t frame_capture_ts = capture_start_us;
    size_t len = fb->len;

    // Cập nhật g_frame_count cho health monitoring
    __atomic_store_n(&g_frame_count, seq, __ATOMIC_RELAXED);

    bool success = false;
    int64_t http_start_us = esp_timer_get_time();

    // [ON-DEMAND] Gửi trực tiếp từ fb->buf, không cần copy
    success = send_frame_http(fb->buf, len, seq, http_body, http_body_size);

    // Return frame buffer ngay sau khi gửi (hoặc fail)
    esp_camera_fb_return(fb);
    fb = NULL;

    uint32_t http_total_ms =
        (uint32_t)((esp_timer_get_time() - http_start_us) / 1000);

    if (success) {
      __atomic_fetch_add(&g_send_success, 1, __ATOMIC_RELAXED);
      g_upload_fail_streak = 0;
      record_upload_success(seq);
    } else {
      __atomic_fetch_add(&g_send_fail, 1, __ATOMIC_RELAXED);
      if (g_upload_fail_streak < 0xFFFFFFFFu) {
        g_upload_fail_streak++;
      }
      record_frame_drop(DROP_REASON_NETWORK_ERROR, seq);
    }

    // Tính frame age = thời gian từ lúc capture đến lúc upload xong
    int64_t upload_done_ts = esp_timer_get_time();
    int32_t frame_age_ms =
        (frame_capture_ts > 0)
            ? (int32_t)((upload_done_ts - frame_capture_ts) / 1000)
            : -1;

    ESP_LOGI(TAG, "OCR W%d seq=%lu http=%lums age=%ldms %s", worker_id,
             (unsigned long)seq, (unsigned long)http_total_ms,
             (long)frame_age_ms, success ? "OK" : "FAIL");
  }

  if (http_body) {
    heap_caps_free(http_body);
  }

  esp_task_wdt_delete(NULL);
  ESP_LOGI(TAG, "OCR worker %d exiting", worker_id);
  vTaskDelete(NULL);
}

void uploader_task(void *pvParameter) {
  (void)pvParameter;

  esp_err_t wdt_err = esp_task_wdt_add(NULL);
  if (wdt_err != ESP_OK) {
    ESP_LOGW(TAG, "WDT add failed: %s", esp_err_to_name(wdt_err));
  }

  if (!s_ocr_mutex) {
    s_ocr_mutex = xSemaphoreCreateMutex();
    if (!s_ocr_mutex) {
      ESP_LOGE(TAG, "Failed to create OCR circuit mutex");
    }
  }

  __atomic_store_n(&g_ocr_last_upload_time, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&g_ocr_claimed_frame, 0, __ATOMIC_RELAXED);
  if (s_ocr_mutex && xSemaphoreTake(s_ocr_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    s_ocr_state = OCR_CIRCUIT_CLOSED;
    s_ocr_open_until = 0;
    s_ocr_cooldown_ms = OCR_CIRCUIT_COOLDOWN_MS;
    s_ocr_circuit_trips = 0;
    s_fail_streak = 0;
    s_half_open_in_flight = false;
    xSemaphoreGive(s_ocr_mutex);
  }

  ESP_LOGI(TAG, "Uploader supervisor started (OCR workers=%d)",
           OCR_WORKER_COUNT);

  for (int i = 0; i < OCR_WORKER_COUNT; ++i) {
    g_ocr_worker_handles[i] = NULL;
  }

  for (int i = 0; i < OCR_WORKER_COUNT; ++i) {
    BaseType_t ret = xTaskCreatePinnedToCore(
        ocr_worker_task, "ocr_worker", OCR_WORKER_STACK_SIZE,
        (void *)(intptr_t)i, OCR_WORKER_PRIORITY, &g_ocr_worker_handles[i],
        tskNO_AFFINITY);
    if (ret != pdPASS) {
      g_ocr_worker_handles[i] = NULL;
      ESP_LOGE(TAG, "Failed to create OCR worker %d", i);
    }
  }

  while (g_system_running) {
    esp_task_wdt_reset();

    // Check for configuration commands from MQTT
    mqtt_cmd_msg_t cmd;
    if (xQueuePeek(g_mqtt_cmd_queue, &cmd, 0) == pdTRUE) {
      if (cmd.cmd == MQTT_CMD_CAPTURE_INTERVAL) {
        // Remove from queue and apply
        if (xQueueReceive(g_mqtt_cmd_queue, &cmd, 0) == pdTRUE) {
          uint32_t requested = cmd.payload.interval.interval_ms;
          if (requested < CAPTURE_INTERVAL_MIN_MS) {
            requested = CAPTURE_INTERVAL_MIN_MS;
          } else if (requested > CAPTURE_INTERVAL_MAX_MS) {
            requested = CAPTURE_INTERVAL_MAX_MS;
          }
          g_capture_interval_base_ms = requested;
          g_capture_interval_ms = g_capture_interval_base_ms;
          ESP_LOGI(TAG, "Capture interval changed to %lu ms",
                   (unsigned long)g_capture_interval_ms);
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }

  esp_task_wdt_delete(NULL);
  ESP_LOGI(TAG, "Uploader supervisor exiting");
  vTaskDelete(NULL);
}
