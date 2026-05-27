#pragma once
#include <stdint.h>
#include "esp_lcd_panel_io.h"
#include "rle_decoder.h"

// ILI9341 2.4" landscape 320×240
#define DISPLAY_W   320
#define DISPLAY_H   240

#define COLOR_BLACK   0x0000
#define COLOR_WHITE   0xFFFF
#define COLOR_RED     0xF800
#define COLOR_GREEN   0x07E0
#define COLOR_BLUE    0x001F
#define COLOR_YELLOW  0xFFE0
#define COLOR_CYAN    0x07FF
#define COLOR_MAGENTA 0xF81F

typedef struct {
    esp_lcd_panel_io_handle_t io;
} display_t;

display_t display_init(void);
void display_fill(display_t *d, uint16_t color);
void display_fill_rect(display_t *d, int x, int y, int w, int h, uint16_t color);
void display_play_animation(display_t *d,
                            const RLE_Sparse_Frame * const *frames,
                            uint8_t frame_count,
                            uint16_t fg_color, uint16_t bg_color,
                            int frame_delay_ms);
