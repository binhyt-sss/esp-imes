#include "display.h"
#include "esp_lcd_panel_io.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "display";

#define LCD_SCK   3
#define LCD_MOSI  45
#define LCD_RST   21
#define LCD_DC    47
#define LCD_CS    14

#define LCD_SPI_HZ   (40 * 1000 * 1000)
#define STRIP_LINES  8

// ILI9341 commands
#define ILI9341_SWRESET  0x01
#define ILI9341_SLPOUT   0x11
#define ILI9341_GAMMASET 0x26
#define ILI9341_DISPON   0x29
#define ILI9341_CASET    0x2A
#define ILI9341_PASET    0x2B
#define ILI9341_RAMWR    0x2C
#define ILI9341_MADCTL   0x36
#define ILI9341_PIXFMT   0x3A

static esp_lcd_panel_io_handle_t s_io;

static inline void cmd(uint8_t c)
{
    esp_lcd_panel_io_tx_param(s_io, c, NULL, 0);
}
static inline void cmd_data(uint8_t c, const uint8_t *d, int len)
{
    esp_lcd_panel_io_tx_param(s_io, c, d, len);
}

static void ili9341_reset(void)
{
    gpio_reset_pin(LCD_RST);
    gpio_set_direction(LCD_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(LCD_RST, 1); vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(LCD_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(LCD_RST, 1); vTaskDelay(pdMS_TO_TICKS(150));
}

static void ili9341_init(void)
{
    uint8_t d[16];

    cmd(ILI9341_SWRESET);
    vTaskDelay(pdMS_TO_TICKS(150));

    // Power control
    d[0] = 0x23; cmd_data(0xC0, d, 1);
    d[0] = 0x10; cmd_data(0xC1, d, 1);
    d[0] = 0x3E; d[1] = 0x28; cmd_data(0xC5, d, 2);
    d[0] = 0x86; cmd_data(0xC7, d, 1);

    // MADCTL: landscape 320×240, BGR
    // MV=1 MX=1 BGR=1 → 0x68
    d[0] = 0x68; cmd_data(ILI9341_MADCTL, d, 1);

    // Pixel format 16-bit
    d[0] = 0x55; cmd_data(ILI9341_PIXFMT, d, 1);

    // Frame rate ~70Hz
    d[0] = 0x00; d[1] = 0x18; cmd_data(0xB1, d, 2);

    // Display function
    d[0] = 0x08; d[1] = 0x82; d[2] = 0x27; cmd_data(0xB6, d, 3);

    // Gamma
    d[0] = 0x01; cmd_data(ILI9341_GAMMASET, d, 1);
    static const uint8_t pgamma[] = {
        0x0F,0x31,0x2B,0x0C,0x0E,0x08,0x4E,0xF1,0x37,0x07,0x10,0x03,0x0E,0x09,0x00};
    cmd_data(0xE0, pgamma, 15);
    static const uint8_t ngamma[] = {
        0x00,0x0E,0x14,0x03,0x11,0x07,0x31,0xC1,0x48,0x08,0x0F,0x0C,0x31,0x36,0x0F};
    cmd_data(0xE1, ngamma, 15);

    cmd(ILI9341_SLPOUT);
    vTaskDelay(pdMS_TO_TICKS(120));
    cmd(ILI9341_DISPON);
    vTaskDelay(pdMS_TO_TICKS(20));

    ESP_LOGI(TAG, "ILI9341 init done (%dx%d landscape)", DISPLAY_W, DISPLAY_H);
}

// x1/y1 inclusive, x2/y2 exclusive
static void ili9341_draw(int x1, int y1, int x2, int y2, const uint16_t *data)
{
    int xe = x2 - 1, ye = y2 - 1;
    uint8_t caset[4] = { x1 >> 8, x1 & 0xFF, xe >> 8, xe & 0xFF };
    uint8_t paset[4] = { y1 >> 8, y1 & 0xFF, ye >> 8, ye & 0xFF };
    cmd_data(ILI9341_CASET, caset, 4);
    cmd_data(ILI9341_PASET, paset, 4);
    esp_lcd_panel_io_tx_color(s_io, ILI9341_RAMWR, data,
                              (size_t)(x2 - x1) * (y2 - y1) * 2);
}

static inline uint16_t swap16(uint16_t c) { return (c >> 8) | (c << 8); }

// ── Public API ────────────────────────────────────────────────────────

display_t display_init(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num     = LCD_MOSI,
        .miso_io_num     = -1,
        .sclk_io_num     = LCD_SCK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = DISPLAY_W * STRIP_LINES * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num       = LCD_DC,
        .cs_gpio_num       = LCD_CS,
        .pclk_hz           = LCD_SPI_HZ,
        .lcd_cmd_bits      = 8,
        .lcd_param_bits    = 8,
        .spi_mode          = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &s_io));

    ili9341_reset();
    ili9341_init();

    ESP_LOGI(TAG, "ILI9341 ready — SCK=%d MOSI=%d RST=%d DC=%d CS=%d",
             LCD_SCK, LCD_MOSI, LCD_RST, LCD_DC, LCD_CS);
    return (display_t){ .io = s_io };
}

void display_fill_rect(display_t *d, int x, int y, int w, int h, uint16_t color)
{
    uint16_t c = swap16(color);
    uint16_t *buf = heap_caps_malloc(w * STRIP_LINES * 2, MALLOC_CAP_DMA);
    if (!buf) { ESP_LOGE(TAG, "alloc failed"); return; }
    for (int i = 0; i < w * STRIP_LINES; i++) buf[i] = c;

    for (int row = y; row < y + h; row += STRIP_LINES) {
        int end = row + STRIP_LINES;
        if (end > y + h) end = y + h;
        ili9341_draw(x, row, x + w, end, buf);
    }
    heap_caps_free(buf);
}

void display_fill(display_t *d, uint16_t color)
{
    display_fill_rect(d, 0, 0, DISPLAY_W, DISPLAY_H, color);
}

void display_play_animation(display_t *d,
                            const RLE_Sparse_Frame * const *frames,
                            uint8_t frame_count,
                            uint16_t fg_color, uint16_t bg_color,
                            int frame_delay_ms)
{
    uint16_t fg = swap16(fg_color);
    uint16_t bg = swap16(bg_color);

    // Double buffer: write to buf_a while buf_b is being DMA'd
    uint16_t *buf[2];
    buf[0] = heap_caps_malloc(DISPLAY_W * STRIP_LINES * 2, MALLOC_CAP_DMA);
    buf[1] = heap_caps_malloc(DISPLAY_W * STRIP_LINES * 2, MALLOC_CAP_DMA);
    if (!buf[0] || !buf[1]) {
        ESP_LOGE(TAG, "anim alloc failed");
        heap_caps_free(buf[0]); heap_caps_free(buf[1]);
        return;
    }

    for (int f = 0; f < frame_count; f++) {
        const RLE_Sparse_Frame *frame = frames[f];
        const uint8_t *rle = frame->data;
        uint32_t rle_pos = 0;
        uint8_t  run_rem = 0;
        uint16_t run_col = bg;
        int      bi = 0;

        for (int sy = 0; sy < DISPLAY_H; sy += STRIP_LINES) {
            int sy_end = sy + STRIP_LINES;
            if (sy_end > DISPLAY_H) sy_end = DISPLAY_H;
            int pixels = DISPLAY_W * (sy_end - sy);

            // Fill into the buffer NOT currently being DMA'd
            uint16_t *cur = buf[bi];
            for (int i = 0; i < pixels; i++) {
                while (run_rem == 0 && rle_pos < frame->num_runs * 2) {
                    run_rem = rle[rle_pos++];
                    run_col = rle[rle_pos++] ? fg : bg;
                }
                cur[i] = run_col;
                if (run_rem) run_rem--;
            }

            ili9341_draw(0, sy, DISPLAY_W, sy_end, cur);
            bi ^= 1;
        }

        vTaskDelay(pdMS_TO_TICKS(frame_delay_ms));
    }

    heap_caps_free(buf[0]);
    heap_caps_free(buf[1]);
}
