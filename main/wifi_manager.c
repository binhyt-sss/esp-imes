#include "wifi_manager.h"

#include "led_status.h"
#include "task_manager.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include <string.h>

static const char *TAG_WIFI = "wifi_mgr";

static bool s_netif_ready = false;
static EventGroupHandle_t s_wifi_event_group;
static const int WIFI_CONNECTED_BIT = BIT0;
static int s_wifi_retry_count = 0;

static void ensure_netif_and_events(void)
{
    if (s_netif_ready) return;
    esp_netif_init();
    esp_event_loop_create_default();
    s_netif_ready = true;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        s_wifi_retry_count++;
        if (g_wifi_reconnect_count < 0xFFFFFFFFu) {
            g_wifi_reconnect_count++;
        }
        ESP_LOGW(TAG_WIFI, "WiFi disconnected reason=%d, retry %d", disc ? disc->reason : -1, s_wifi_retry_count);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_wifi_retry_count = 0;
        g_wifi_reconnect_count = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

void wifi_manager_init(void)
{
    ensure_netif_and_events();
}

bool wifi_connect_with_retry(const char *ssid, const char *password, int max_retry)
{
    if (!ssid || ssid[0] == '\0') {
        ESP_LOGE(TAG_WIFI, "Cannot connect: SSID not set");
        return false;
    }
    ensure_netif_and_events();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, password ? password : "", sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    s_wifi_event_group = xEventGroupCreate();
    s_wifi_retry_count = 0;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    led_status_set_rgb(32, 24, 0); // amber while connecting

    bool connected = false;
    int attempts = 1;
    int backoff_s = 1;

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_event_group,
        WIFI_CONNECTED_BIT,
        pdFALSE,
        pdFALSE,
        pdMS_TO_TICKS(backoff_s * 1000));
    connected = (bits & WIFI_CONNECTED_BIT);

    while (!connected && attempts < max_retry) {
        ESP_LOGW(TAG_WIFI, "WiFi connect attempt %d/%d failed (waited %ds)",
                 attempts, max_retry, backoff_s);

        if (backoff_s < 30) {
            backoff_s++;
        }
        attempts++;

        esp_wifi_connect();
        bits = xEventGroupWaitBits(
            s_wifi_event_group,
            WIFI_CONNECTED_BIT,
            pdFALSE,
            pdFALSE,
            pdMS_TO_TICKS(backoff_s * 1000));
        connected = (bits & WIFI_CONNECTED_BIT);
    }

    if (connected) {
        led_status_set_rgb(0, 48, 0); // green
        ESP_LOGI(TAG_WIFI, "WiFi connected after %d attempt(s)", attempts);
        return true;
    }

    ESP_LOGE(TAG_WIFI, "WiFi connect failed after %d attempts", attempts);
    esp_wifi_stop();
    led_status_set_rgb(48, 0, 0); // red on failure
    return false;
}
