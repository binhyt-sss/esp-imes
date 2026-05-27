#pragma once
#include <stdint.h>

// PROGMEM: AVR-specific, not needed on ESP32 (const data already in flash)
#ifndef PROGMEM
#define PROGMEM
#endif

// RLE-compressed 1-bit sparse frame
// Data layout: repeated pairs of [count: uint8_t, value: uint8_t]
// value 0 = background pixel, value 1 = foreground pixel
typedef struct {
    uint16_t width;
    uint16_t height;
    uint32_t num_runs;   // number of (count,value) pairs
    const uint8_t *data;
} RLE_Sparse_Frame;
