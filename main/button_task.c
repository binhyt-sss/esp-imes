#include "task_manager.h"
#include "goouuu_board.h"
#include "led_status.h"
#include "app_config.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_err.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "button_task";

// Button hold duration for reboot (ms)
#define REBOOT_HOLD_MS        3000
// Button hold duration for factory reset (ms)
#define FACTORY_RESET_HOLD_MS 6000
#define BUTTON_SAMPLE_MS      50

static TaskHandle_t s_button_task_handle = NULL;
static bool s_button_initialized = false;

static bool is_boot_button_pressed(void)
{
    return gpio_get_level(GOOUUU_GPIO_BOOT) == 0;
}

static void IRAM_ATTR boot_button_isr(void *arg)
{
    (void)arg;
    BaseType_t higher_woken = pdFALSE;
    if (s_button_task_handle) {
        vTaskNotifyGiveFromISR(s_button_task_handle, &higher_woken);
        if (higher_woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

static void init_boot_button(void)
{
    if (s_button_initialized) return;

    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << GOOUUU_GPIO_BOOT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    gpio_config(&io_conf);

    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "ISR service init failed: %s", esp_err_to_name(err));
    }

    err = gpio_isr_handler_add(GOOUUU_GPIO_BOOT, boot_button_isr, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ISR handler add failed: %s", esp_err_to_name(err));
    }

    s_button_initialized = true;
}

void button_task(void *pvParameter)
{
    (void)pvParameter;
    s_button_task_handle = xTaskGetCurrentTaskHandle();
    init_boot_button();

    ESP_LOGI(TAG, "Button task started");

    while (g_system_running) {
        // Wait for press/release edge
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!g_system_running) break;

        if (!is_boot_button_pressed()) {
            continue;
        }

        ESP_LOGI(TAG, "BOOT button pressed, hold 3s=reboot, 6s=factory reset");
        int hold_time_ms = 0;
        bool led_toggle = false;

        while (is_boot_button_pressed()) {
            hold_time_ms += BUTTON_SAMPLE_MS;

            if (hold_time_ms < REBOOT_HOLD_MS) {
                // Blink yellow - approaching reboot
                led_toggle = !led_toggle;
                led_status_set_rgb(led_toggle ? 48 : 0, led_toggle ? 32 : 0, 0);
            } else if (hold_time_ms < FACTORY_RESET_HOLD_MS) {
                // Solid red - reboot threshold reached
                led_status_set_rgb(48, 0, 0);
            } else {
                // Blink red fast - factory reset threshold reached
                led_toggle = !led_toggle;
                led_status_set_rgb(led_toggle ? 64 : 32, 0, 0);
            }

            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(BUTTON_SAMPLE_MS));
        }

        led_status_white();

        if (hold_time_ms >= FACTORY_RESET_HOLD_MS) {
            ESP_LOGW(TAG, "Factory reset triggered (held %d ms)", hold_time_ms);
            app_config_clear();
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        } else if (hold_time_ms >= REBOOT_HOLD_MS) {
            ESP_LOGW(TAG, "Reboot triggered (held %d ms)", hold_time_ms);
            vTaskDelay(pdMS_TO_TICKS(100));
            esp_restart();
        } else {
            ESP_LOGI(TAG, "Button released too early (%d ms)", hold_time_ms);
        }
    }

    ESP_LOGI(TAG, "Button task exiting");
    vTaskDelete(NULL);
}
