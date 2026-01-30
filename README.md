# BSP for GOOUUU ESP32-S3-CAM

Board Support Package (BSP) for the GOOUUU ESP32-S3-CAM development board with expansion board support.

## Highlights
- Complete pin definitions for ESP32-S3
- Multi-model camera driver with auto-detect (OV2640/OV3660/OV5640)
- SD card support (SDIO 1-bit, FATFS)
- Expansion board drivers: RGB LED, DHT11, potentiometer, I2C, LCD, buttons, LEDs
- LVGL integration for GUI development (optional)
- Kconfig-driven configuration and lazy initialization
- Thread-safe LVGL access via display lock

## Hardware Overview

### Main Board: GOOUUU ESP32-S3-CAM
- SoC: ESP32-S3-WROOM-1-N16R8
  - 16MB Flash (Quad SPI)
  - 8MB PSRAM (Octal SPI)
- Camera: DVP 8-bit interface
  - Default: OV3660 (3MP)
  - Also supports: OV2640 (2MP), OV5640 (5MP)
  - Auto-detection at runtime
- SD Card: SDIO 1-bit mode (on board backside)

### Expansion Board Peripherals
- LCD display: ILI9341 (240x320, SPI)
- Touch controller: XPT2046 (resistive touch, driver not implemented yet)
- Sensors:
  - DHT11 temperature/humidity
  - Potentiometer (ADC)
- Indicators:
  - WS2812 RGB LED
  - TXD LED
- Connectivity:
  - I2C bus for external devices
  - SD card slot

### Board Images
Images are excluded from this repository to keep it lightweight.
Keep a local `images/` folder if you need them.

## Camera-Specific Features

### OV2640 (2MP)
- Auto exposure and white balance
- Lower power consumption
- Common in ESP32-CAM boards

### OV3660 (3MP) - GOOUUU Default
- Auto focus support
- HDR (High Dynamic Range)
- Excellent image quality

### OV5640 (5MP)
- Highest resolution
- Auto focus and lens correction
- Requires more RAM (use PSRAM)

## Auto-Detection

The BSP automatically detects your camera model at runtime:

```c
bsp_camera_init(NULL);  // Auto-detect and configure

// Get detected camera info
bsp_camera_info_t info;
bsp_camera_get_info(&info);
printf("Detected: %s\n", info.name);
```

## Camera Selection in menuconfig

```
idf.py menuconfig
Component config -> GOOUUU ESP32-S3-CAM Board Support Package
  -> Camera (Multi-Model Support)
  -> Camera Model: [Auto-detect (Recommended)]
```

Options:
- Auto-detect (recommended) - Detects at runtime
- OV2640 - Manual selection for optimization
- OV3660 - Manual selection for optimization
- OV5640 - Manual selection for optimization

## Pin Mapping

### Camera (DVP 8-bit Interface - All Models)
| Function | GPIO | Description |
|----------|------|-------------|
| XCLK | 15 | Clock |
| PCLK | 13 | Pixel clock |
| VSYNC | 6 | Vertical sync |
| HREF | 7 | Horizontal reference |
| SIOD | 4 | I2C SDA (camera control) |
| SIOC | 5 | I2C SCL (camera control) |
| Y9 | 16 | Data bit 9 (MSB) |
| Y8 | 17 | Data bit 8 |
| Y7 | 18 | Data bit 7 |
| Y6 | 12 | Data bit 6 |
| Y5 | 10 | Data bit 5 |
| Y4 | 8 | Data bit 4 |
| Y3 | 9 | Data bit 3 |
| Y2 | 11 | Data bit 2 (LSB) |

### Expansion Board
| Peripheral | GPIO | Description |
|------------|------|-------------|
| DHT11 | 2 | Temp/Humidity sensor |
| RGB LED | 48 | WS2812 RGB LED |
| Potentiometer | 1 | ADC1 Channel 0 |
| I2C SCL | 41 | I2C Clock |
| I2C SDA | 42 | I2C Data |

### LCD Display (ILI9341 SPI)
| Function | GPIO | Description |
|----------|------|-------------|
| MOSI | 45 | SPI MOSI |
| MISO | 46 | SPI MISO |
| CLK | 3 | SPI Clock |
| CS | 14 | Chip Select |
| DC | 47 | Data/Command |
| RST | 21 | Reset |

### Touch Controller (XPT2046)
| Function | GPIO | Description |
|----------|------|-------------|
| T_DIN | 2 | Touch MOSI |
| T_DO | 41 | Touch MISO |
| T_CLK | 42 | Touch Clock |
| T_CS | 1 | Touch CS |

### SD Card (SDIO)
| Function | GPIO |
|----------|------|
| CMD | 38 |
| CLK | 39 |
| D0 | 40 |

### Other
| Function | GPIO |
|----------|------|
| Boot Button | 0 |
| TXD LED | 43 |
| USB D- | 19 |
| USB D+ | 20 |

## Pin Conflicts Warning

CRITICAL: The expansion board has pin conflicts. Touch uses GPIO1/2/41/42 which
conflict with Potentiometer, DHT11, and I2C.

### Conflict Table
| Touch pin | Conflicts with |
|-----------|----------------|
| GPIO1 (T_CS) | Potentiometer |
| GPIO2 (T_DIN) | DHT11 |
| GPIO41 (T_DO) | I2C SDA |
| GPIO42 (T_CLK) | I2C SCL |

### Usage Rules
- Option A: Enable Touch and disable I2C, DHT11, Potentiometer
- Option B: Enable I2C/sensors and disable Touch

Note: LCD and Touch use separate SPI buses and do not conflict.

## Installation

### Method 1: Local Component (Development)

```bash
cd your_project
mkdir -p components
cp -r path/to/bsp_goouuu_s3_cam components/
```

### Method 2: ESP Component Registry (Future)

```bash
cd your_project
idf.py add-dependency "binhyt-sss/bsp_goouuu_s3_cam"
```

## Quick Start

### 1. Basic Camera Capture (Auto-Detect)

```c
#include "bsp/goouuu_s3_cam.h"

void app_main(void)
{
    // Initialize board
    ESP_ERROR_CHECK(bsp_board_init());

    // Initialize camera with auto-detection
    ESP_ERROR_CHECK(bsp_camera_init(NULL));

    // Get detected camera info
    bsp_camera_info_t info;
    if (bsp_camera_get_info(&info) == ESP_OK) {
        printf("Camera: %s (PID: 0x%04x)\n", info.name, info.pid);
        printf("Max resolution: %d\n", info.max_framesize);
    }

    // Capture a frame
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) {
        printf("Captured %ux%u, %u bytes\n",
               fb->width, fb->height, fb->len);
        esp_camera_fb_return(fb);
    }
}
```

### 2. Specific Camera Model with Custom Config

```c
#include "bsp/goouuu_s3_cam.h"

void app_main(void)
{
    bsp_board_init();

    // Get default config for OV5640 (5MP camera)
    camera_config_t config;
    bsp_camera_get_default_config_for_model(&config, BSP_CAMERA_OV5640);

    // Customize for high-resolution capture
    config.frame_size = FRAMESIZE_QSXGA;  // 2592x1944
    config.jpeg_quality = 8;             // Higher quality

    // Initialize
    ESP_ERROR_CHECK(bsp_camera_init(&config));

    // Apply tuning for OV5640
    sensor_t *sensor = esp_camera_sensor_get();
    if (sensor) {
        bsp_camera_apply_tuning_for_model(sensor, BSP_CAMERA_OV5640);
    }
}
```

### 3. Display with LVGL

```c
#include "bsp/goouuu_s3_cam.h"
#include "lvgl.h"

void app_main(void)
{
    bsp_board_init();

    // Initialize display with LVGL
    bsp_display_config_t cfg = {
        .lvgl_port_enable = true,
        .use_double_buffer = true,
    };
    ESP_ERROR_CHECK(bsp_display_init_with_config(&cfg));

    // Create UI (thread-safe)
    if (bsp_display_lock(0)) {
        lv_obj_t *label = lv_label_create(lv_scr_act());
        lv_label_set_text(label, "Hello ESP32-S3!");
        lv_obj_center(label);
        bsp_display_unlock();
    }
}
```

### 4. Expansion Board Sensors

```c
#include "bsp/goouuu_s3_cam.h"

void app_main(void)
{
    bsp_board_init();

    // Initialize sensors (requires menuconfig enable)
    ESP_ERROR_CHECK(bsp_dht11_init());
    ESP_ERROR_CHECK(bsp_rgb_led_init());
    ESP_ERROR_CHECK(bsp_potentiometer_init());

    while (1) {
        // Read DHT11
        float temp, humidity;
        if (bsp_dht11_read(&temp, &humidity) == ESP_OK) {
            printf("Temp: %.1f C, Humidity: %.1f%%\n", temp, humidity);
        }

        // Read potentiometer
        float pot;
        bsp_potentiometer_read_percent(&pot);

        // Set RGB LED based on potentiometer
        uint8_t brightness = (uint8_t)(pot * 2.55f);
        bsp_rgb_led_set(brightness, 0, 255 - brightness);

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
```

### 5. SD Card Operations

```c
#include "bsp/goouuu_s3_cam.h"
#include <stdio.h>

void app_main(void)
{
    bsp_board_init();

    // Mount SD card
    ESP_ERROR_CHECK(bsp_sdcard_mount());

    // Write file
    FILE *f = fopen("/sdcard/hello.txt", "w");
    if (f) {
        fprintf(f, "Hello from ESP32-S3!\n");
        fclose(f);
    }

    // Read file
    f = fopen("/sdcard/hello.txt", "r");
    if (f) {
        char line[128];
        fgets(line, sizeof(line), f);
        printf("Read: %s", line);
        fclose(f);
    }

    // Unmount when done
    bsp_sdcard_unmount();
}
```

## Configuration

Run `idf.py menuconfig` and navigate to:

```
Component config -> GOOUUU ESP32-S3-CAM Board Support Package
```

### Key Configuration Options

- Camera (Multi-Model Support)
  - Camera model selection (Auto-detect / OV2640 / OV3660 / OV5640)
  - Enable/disable camera support
  - Auto-apply camera-specific tuning
  - Default JPEG quality

- Expansion Board
  - Enable DHT11 sensor
  - Enable RGB LED (plus LED count)
  - Enable Potentiometer (plus ADC attenuation)
  - Enable LCD Display (plus LVGL options)
  - Enable Touch Controller (conflicts with I2C/sensors, driver not implemented yet)
  - Enable I2C Bus (plus clock speed)

- SD Card
  - Mount point
  - Auto-format on failure
  - Max open files

- Buttons and LEDs
  - Enable button support
  - Enable LED support

## API Reference

### Core Board

```c
esp_err_t bsp_board_init(void);
```

### Camera (Multi-Model Support)

```c
// Initialization and detection
esp_err_t bsp_camera_init(const camera_config_t *config);
esp_err_t bsp_camera_deinit(void);
esp_err_t bsp_camera_get_info(bsp_camera_info_t *info);

// Configuration
void bsp_camera_get_default_config(camera_config_t *config);
void bsp_camera_get_default_config_for_model(camera_config_t *config, bsp_camera_model_t model);

// Tuning
void bsp_camera_apply_tuning(sensor_t *sensor);  // Auto-detect
void bsp_camera_apply_tuning_for_model(sensor_t *sensor, bsp_camera_model_t model);
void bsp_camera_apply_ov3660_tuning(sensor_t *sensor);  // Legacy
```

**Camera Models:**
- `BSP_CAMERA_OV2640` - OV2640 (2MP)
- `BSP_CAMERA_OV3660` - OV3660 (3MP, default)
- `BSP_CAMERA_OV5640` - OV5640 (5MP)
- `BSP_CAMERA_AUTO_DETECT` - Auto-detect at runtime

### SD Card

```c
esp_err_t bsp_sdcard_mount(void);
esp_err_t bsp_sdcard_mount_with_config(const bsp_sdcard_config_t *config);
esp_err_t bsp_sdcard_unmount(void);
sdmmc_card_t *bsp_sdcard_get_handle(void);
```

### RGB LED (WS2812)

```c
esp_err_t bsp_rgb_led_init(void);
esp_err_t bsp_rgb_led_set(uint8_t red, uint8_t green, uint8_t blue);
esp_err_t bsp_rgb_led_off(void);
void *bsp_rgb_led_get_handle(void);
```

### DHT11 Sensor

```c
esp_err_t bsp_dht11_init(void);
esp_err_t bsp_dht11_read(float *temperature, float *humidity);
```

### Potentiometer (ADC)

```c
esp_err_t bsp_potentiometer_init(void);
esp_err_t bsp_potentiometer_read_raw(int *value);
esp_err_t bsp_potentiometer_read_percent(float *percent);
adc_oneshot_unit_handle_t bsp_potentiometer_get_handle(void);
```

### I2C Bus

```c
esp_err_t bsp_i2c_init(void);
esp_err_t bsp_i2c_deinit(void);
i2c_master_bus_handle_t bsp_i2c_get_handle(void);
```

### LCD Display

```c
esp_err_t bsp_display_init(void);
esp_err_t bsp_display_init_with_config(const bsp_display_config_t *config);
void *bsp_display_get_handle(void);
bool bsp_display_lock(uint32_t timeout_ms);
void bsp_display_unlock(void);
esp_err_t bsp_display_rotate(uint16_t rotation);
```

### Touch Controller

```c
esp_err_t bsp_touch_init(void);
void *bsp_touch_get_handle(void);
esp_err_t bsp_touch_read(uint16_t *x, uint16_t *y, bool *pressed);
```

Note: Touch controller support is not implemented yet and returns `ESP_ERR_NOT_SUPPORTED`.

### Buttons and LEDs

```c
void *bsp_button_create(bsp_button_t button, bsp_button_cb_t cb, void *arg);
esp_err_t bsp_leds_init(void);
esp_err_t bsp_led_set(bsp_led_t led, bool state);
esp_err_t bsp_led_toggle(bsp_led_t led);
```

## Memory Usage

### Minimal Configuration (Camera only)
- Flash: about 200KB
- RAM: about 100KB plus camera frame buffers (in PSRAM)

### With Display and LVGL
- Flash: about 500KB
- RAM: display buffers in PSRAM

### Full Features
- Flash: about 600KB
- RAM: manageable with 8MB PSRAM

## Dependencies

### Core Dependencies
- ESP-IDF 5.0+
- `esp_camera` (ESP Component Registry)

### Optional Dependencies (Auto-managed via Kconfig)
- `espressif/led_strip` - RGB LED
- `zorxx/dht` - DHT11 sensor
- `espressif/esp_lcd_ili9341` - LCD display
- `espressif/esp_lcd_touch_xpt2046` - Touch controller
- `espressif/esp_lvgl_port` - LVGL graphics
- `espressif/button` - Button handling

## Troubleshooting

### Camera init fails
- Check camera is properly connected
- Verify PSRAM is enabled in sdkconfig
- Try lower resolution (SVGA instead of UXGA)

### Display shows nothing
- Check SPI pins are correct
- Verify LCD power supply is 3.3V
- Try different SPI clock speed

### DHT11 read timeout
- Check sensor is connected to GPIO2
- Verify DHT11 has 3.3V power
- Add pull-up resistor if needed (4.7k Ohm)

### Pin conflict errors
- Check menuconfig - Touch and I2C/sensors cannot be enabled together
- Disable Touch if you need I2C or other sensors

## Contributing

Contributions are welcome. Please:
1. Fork the repository
2. Create a feature branch
3. Make your changes
4. Submit a pull request

## License

MIT License - See [components/bsp_goouuu_s3_cam/LICENSE](components/bsp_goouuu_s3_cam/LICENSE) for details.

## Support

- Issues: https://github.com/binhyt-sss/bsp_goouuu_s3_cam/issues
- Discussions: https://github.com/binhyt-sss/bsp_goouuu_s3_cam/discussions

## References

- ESP-IDF Programming Guide: https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/
- ESP32-S3 Datasheet: https://www.espressif.com/sites/default/files/documentation/esp32-s3_datasheet_en.pdf
- OV3660 Datasheet: https://www.uctronics.com/download/OV3660.pdf
- ILI9341 Datasheet: https://cdn-shop.adafruit.com/datasheets/ILI9341.pdf
- ESP-BSP Examples: https://github.com/espressif/esp-bsp

---

Made with love for the ESP32-S3 community.
