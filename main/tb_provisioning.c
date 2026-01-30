#include "tb_provisioning.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include <string.h>

static const char *TAG = "tb_prov";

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

bool tb_has_prov_credentials(const app_config_t *cfg)
{
    if (!cfg) return false;
    return (cfg->prov_key[0] != '\0' && cfg->prov_secret[0] != '\0');
}

bool tb_has_token(const app_config_t *cfg)
{
    if (!cfg) return false;
    return (cfg->token[0] != '\0');
}

bool tb_provision_device(app_config_t *cfg)
{
    if (!cfg) {
        ESP_LOGE(TAG, "Config is NULL");
        return false;
    }

    if (!tb_has_prov_credentials(cfg)) {
        ESP_LOGW(TAG, "No provisioning credentials configured");
        return false;
    }

    // Build device name from MAC address
    char dev_name[48];
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        snprintf(dev_name, sizeof(dev_name), "cam-unknown");
    } else {
        snprintf(dev_name, sizeof(dev_name), "cam-%02X%02X%02X%02X%02X%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

    // Build request body
    char body[256];
    int body_len = snprintf(body, sizeof(body),
        "{\"deviceName\":\"%s\",\"provisionDeviceKey\":\"%s\","
        "\"provisionDeviceSecret\":\"%s\",\"credentialsType\":\"ACCESS_TOKEN\"}",
        dev_name, cfg->prov_key, cfg->prov_secret);

    if (body_len <= 0 || body_len >= (int)sizeof(body)) {
        ESP_LOGE(TAG, "Provision body too long");
        return false;
    }

    ESP_LOGI(TAG, "=== TB PROVISIONING ===");
    ESP_LOGI(TAG, "Device: %s", dev_name);

    // HTTP client setup
    esp_http_client_config_t http_cfg = {
        .url = TB_PROVISION_URL,
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (!client) {
        ESP_LOGE(TAG, "HTTP client init failed");
        return false;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, body_len);

    // Open connection
    esp_err_t err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return false;
    }

    // Write request
    int wlen = esp_http_client_write(client, body, body_len);
    if (wlen < 0) {
        ESP_LOGE(TAG, "HTTP write failed");
        esp_http_client_cleanup(client);
        return false;
    }

    // Fetch response
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    bool ok = (status == 200);

    ESP_LOGI(TAG, "HTTP Status: %d", status);

    // Read response body
    char resp[1024] = {0};
    int total_read = 0;
    while (total_read < (int)sizeof(resp) - 1) {
        int r = esp_http_client_read(client, resp + total_read, (sizeof(resp) - 1) - total_read);
        if (r <= 0) break;
        total_read += r;
    }
    resp[total_read] = '\0';

    bool token_ok = false;
    if (ok && total_read > 0) {
        token_ok = parse_token_from_response(resp, cfg->token, sizeof(cfg->token));
        if (token_ok) {
            ESP_LOGI(TAG, "Token obtained successfully");
        } else {
            ESP_LOGW(TAG, "Failed to parse token from response");
        }
    }

    esp_http_client_cleanup(client);

    if (!ok || !token_ok) {
        ESP_LOGE(TAG, "TB provisioning failed (status=%d)", status);
        return false;
    }

    // Save token to NVS
    esp_err_t save_err = app_config_save(cfg);
    if (save_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to save config: %s", esp_err_to_name(save_err));
        // Token is still in memory, so we can continue
    }

    ESP_LOGI(TAG, "TB provisioning succeeded");
    return true;
}
