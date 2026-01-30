#include "goouuu_camera.h"

#include "goouuu_board.h"

#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "sdkconfig.h"

static const char *TAG = "goouuu_cam";

camera_config_t goouuu_camera_config_default(void)
{
    camera_config_t config = { 0 };

    config.ledc_timer = LEDC_TIMER_0;
    config.ledc_channel = LEDC_CHANNEL_0;
    config.pin_pwdn = GOOUUU_CAM_PWDN;
    config.pin_reset = GOOUUU_CAM_RESET;
    config.pin_xclk = GOOUUU_CAM_XCLK;
#if GOOUUU_CAMERA_USE_SCCB_FIELDS
    config.pin_sccb_sda = GOOUUU_CAM_SIOD;
    config.pin_sccb_scl = GOOUUU_CAM_SIOC;
#else
    config.pin_sscb_sda = GOOUUU_CAM_SIOD;
    config.pin_sscb_scl = GOOUUU_CAM_SIOC;
#endif
    config.pin_d0 = GOOUUU_CAM_D0;
    config.pin_d1 = GOOUUU_CAM_D1;
    config.pin_d2 = GOOUUU_CAM_D2;
    config.pin_d3 = GOOUUU_CAM_D3;
    config.pin_d4 = GOOUUU_CAM_D4;
    config.pin_d5 = GOOUUU_CAM_D5;
    config.pin_d6 = GOOUUU_CAM_D6;
    config.pin_d7 = GOOUUU_CAM_D7;
    config.pin_vsync = GOOUUU_CAM_VSYNC;
    config.pin_href = GOOUUU_CAM_HREF;
    config.pin_pclk = GOOUUU_CAM_PCLK;
    config.xclk_freq_hz = GOOUUU_CAM_XCLK_FREQ_HZ;
    config.pixel_format = PIXFORMAT_JPEG;

    bool psram_ok = false;
    size_t psram_size = 0;
#if CONFIG_SPIRAM
    if (esp_psram_is_initialized()) {
        psram_size = esp_psram_get_size();
        psram_ok = psram_size >= GOOUUU_CAM_MIN_PSRAM_BYTES;
        ESP_LOGI(TAG, "PSRAM size: %u bytes (min required: %u), use_psram=%s",
                 (unsigned)psram_size,
                 (unsigned)GOOUUU_CAM_MIN_PSRAM_BYTES,
                 psram_ok ? "yes" : "no");
    } else {
        ESP_LOGI(TAG, "PSRAM not initialized");
    }
#endif
    if (psram_ok) {
        config.frame_size = GOOUUU_CAM_FRAME_SIZE_PSRAM;
        config.jpeg_quality = GOOUUU_CAM_JPEG_QUALITY_PSRAM;
        config.fb_count = GOOUUU_CAM_FB_COUNT_PSRAM;
        config.fb_location = CAMERA_FB_IN_PSRAM;
#ifdef CAMERA_GRAB_LATEST
        config.grab_mode = CAMERA_GRAB_LATEST;
#endif
        ESP_LOGI(TAG, "Using PSRAM path: frame=%d, fb_count=%d, quality=%d",
                 config.frame_size, (int)config.fb_count, config.jpeg_quality);
    } else {
        config.frame_size = GOOUUU_CAM_FRAME_SIZE_NO_PSRAM;
        config.jpeg_quality = GOOUUU_CAM_JPEG_QUALITY_NO_PSRAM;
        config.fb_count = GOOUUU_CAM_FB_COUNT_NO_PSRAM;
        config.fb_location = CAMERA_FB_IN_DRAM;
#ifdef CAMERA_GRAB_WHEN_EMPTY
        config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
#endif
        ESP_LOGI(TAG, "Using NO-PSRAM path: frame=%d, fb_count=%d, quality=%d",
                 config.frame_size, (int)config.fb_count, config.jpeg_quality);
    }

    return config;
}
