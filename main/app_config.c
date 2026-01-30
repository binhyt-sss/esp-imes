#include "app_config.h"

#include <string.h>
#include "nvs.h"
#include "nvs_flash.h"

#define APP_CONFIG_NAMESPACE "my_app_config"
#define APP_CONFIG_KEY       "cfg"
#define APP_CONFIG_OCR_SERVER_KEY "ocr_server"

static size_t bounded_strlen(const char *s, size_t max_len)
{
    if (!s) return 0;
    size_t len = 0;
    while (len < max_len && s[len] != '\0') {
        len++;
    }
    return len;
}

static esp_err_t validate_config(const app_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    size_t ssid_len = bounded_strlen(cfg->ssid, sizeof(cfg->ssid));
    size_t pass_len = bounded_strlen(cfg->password, sizeof(cfg->password));
    size_t token_len = bounded_strlen(cfg->token, sizeof(cfg->token));
    size_t key_len = bounded_strlen(cfg->prov_key, sizeof(cfg->prov_key));
    size_t secret_len = bounded_strlen(cfg->prov_secret, sizeof(cfg->prov_secret));
    uint16_t frames_per_upload = cfg->frames_per_upload;

    if (ssid_len == 0 || ssid_len >= sizeof(cfg->ssid)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (pass_len > 0 && pass_len < 8) {
        return ESP_ERR_INVALID_ARG;
    }
    if (token_len >= sizeof(cfg->token)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (key_len >= sizeof(cfg->prov_key) || secret_len >= sizeof(cfg->prov_secret)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (frames_per_upload > APP_CONFIG_MAX_FRAMES_PER_UPLOAD) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

void app_config_set_defaults(app_config_t *cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->version = APP_CONFIG_VERSION;
    cfg->magic = 0;
    cfg->frames_per_upload = APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD;
    cfg->cam_id = 1;  // Default camera ID

    // Load provisioning credentials from build flags if available
#ifdef DEFAULT_PROV_KEY
    strncpy(cfg->prov_key, DEFAULT_PROV_KEY, sizeof(cfg->prov_key) - 1);
#endif
#ifdef DEFAULT_PROV_SECRET
    strncpy(cfg->prov_secret, DEFAULT_PROV_SECRET, sizeof(cfg->prov_secret) - 1);
#endif
}

esp_err_t app_config_load(app_config_t *out, app_config_state_t *state)
{
    if (!out || !state) return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_CONFIG_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        app_config_set_defaults(out);
        *state = APP_CONFIG_STATE_EMPTY;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t len = sizeof(app_config_t);
    err = nvs_get_blob(nvs, APP_CONFIG_KEY, out, &len);
    nvs_close(nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        app_config_set_defaults(out);
        *state = APP_CONFIG_STATE_EMPTY;
        return ESP_OK;
    }
    if (err == ESP_ERR_NVS_INVALID_LENGTH || len != sizeof(app_config_t)) {
        app_config_set_defaults(out);
        *state = APP_CONFIG_STATE_MIGRATE;
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    if (out->magic != APP_CONFIG_MAGIC) {
        app_config_set_defaults(out);
        *state = APP_CONFIG_STATE_EMPTY;
        return ESP_OK;
    }
    if (out->version == APP_CONFIG_VERSION) {
        if (out->frames_per_upload > APP_CONFIG_MAX_FRAMES_PER_UPLOAD) {
            out->frames_per_upload = APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD;
        }
        *state = APP_CONFIG_STATE_VALID;
        return ESP_OK;
    }
    *state = APP_CONFIG_STATE_MIGRATE;
    return ESP_OK;
}

esp_err_t app_config_save(const app_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    app_config_t copy = *cfg;
    copy.magic = APP_CONFIG_MAGIC;
    copy.version = APP_CONFIG_VERSION;
    if (copy.frames_per_upload > APP_CONFIG_MAX_FRAMES_PER_UPLOAD) {
        copy.frames_per_upload = APP_CONFIG_DEFAULT_FRAMES_PER_UPLOAD;
    }
    // Ensure strings are terminated
    copy.ssid[sizeof(copy.ssid) - 1] = '\0';
    copy.password[sizeof(copy.password) - 1] = '\0';
    copy.token[sizeof(copy.token) - 1] = '\0';
    copy.prov_key[sizeof(copy.prov_key) - 1] = '\0';
    copy.prov_secret[sizeof(copy.prov_secret) - 1] = '\0';

    esp_err_t err = validate_config(&copy);
    if (err != ESP_OK) {
        return err;
    }

    nvs_handle_t nvs;
    err = nvs_open(APP_CONFIG_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(nvs, APP_CONFIG_KEY, &copy, sizeof(copy));
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

esp_err_t app_config_clear(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_CONFIG_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(nvs, APP_CONFIG_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    esp_err_t err2 = nvs_erase_key(nvs, APP_CONFIG_OCR_SERVER_KEY);
    if (err2 == ESP_ERR_NVS_NOT_FOUND) {
        err2 = ESP_OK;
    }
    esp_err_t err_commit = ESP_OK;
    if (err == ESP_OK || err2 == ESP_OK) {
        err_commit = nvs_commit(nvs);
    }
    nvs_close(nvs);
    if (err != ESP_OK) return err;
    if (err2 != ESP_OK) return err2;
    return err_commit;
}

esp_err_t app_config_load_ocr_server(char *out, size_t out_len, bool *found)
{
    if (!out || out_len == 0) return ESP_ERR_INVALID_ARG;
    if (found) *found = false;

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_CONFIG_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t len = out_len;
    err = nvs_get_str(nvs, APP_CONFIG_OCR_SERVER_KEY, out, &len);
    nvs_close(nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err == ESP_OK) {
        if (found) *found = true;
        return ESP_OK;
    }
    return err;
}

esp_err_t app_config_save_ocr_server(const char *url)
{
    if (!url) return ESP_ERR_INVALID_ARG;
    if (url[0] == '\0') {
        return app_config_clear_ocr_server();
    }

    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_CONFIG_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, APP_CONFIG_OCR_SERVER_KEY, url);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

esp_err_t app_config_clear_ocr_server(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(APP_CONFIG_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_key(nvs, APP_CONFIG_OCR_SERVER_KEY);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}
