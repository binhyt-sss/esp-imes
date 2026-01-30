/*
 * Minimal WS2812 (NeoPixel) encoder using the ESP-IDF RMT TX API.
 * Adapted from the official ESP-IDF rmt/led_strip example.
 */
#include "led_strip_encoder.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_log.h"
#include "driver/rmt_tx.h"
#include <string.h>

static const char *TAG = "led_strip_enc";

typedef struct {
    rmt_encoder_t base;
    rmt_encoder_t *bytes_encoder;
    rmt_encoder_t *copy_encoder;
    struct {
        int state;
        rmt_symbol_word_t tail_symbol;
    } reset;
} led_strip_encoder_t;

static inline uint32_t led_strip_t0h_ticks(uint32_t resolution)
{
    return resolution * 0.3 / 1000000; // 0.3us
}

static inline uint32_t led_strip_t0l_ticks(uint32_t resolution)
{
    return resolution * 0.9 / 1000000; // 0.9us
}

static inline uint32_t led_strip_t1h_ticks(uint32_t resolution)
{
    return resolution * 0.9 / 1000000; // 0.9us
}

static inline uint32_t led_strip_t1l_ticks(uint32_t resolution)
{
    return resolution * 0.3 / 1000000; // 0.3us
}

static size_t led_strip_encode(rmt_encoder_t *encoder, rmt_channel_handle_t channel, const void *primary_data, size_t data_size,
                               rmt_encode_state_t *ret_state)
{
    led_strip_encoder_t *led_encoder = __containerof(encoder, led_strip_encoder_t, base);
    rmt_encode_state_t session_state = RMT_ENCODING_RESET;
    rmt_encode_state_t state = RMT_ENCODING_RESET;
    size_t encoded_symbols = 0;
    switch (led_encoder->reset.state) {
    case 0: {
        encoded_symbols += led_encoder->bytes_encoder->encode(led_encoder->bytes_encoder, channel, primary_data, data_size, &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            led_encoder->reset.state = 1; // Switch to next phase: reset code
        } else {
            break; // Byte encoder not done, return for next round
        }
    }
    /* fall-through */
    case 1: { // Send reset (low) code
        encoded_symbols += led_encoder->copy_encoder->encode(led_encoder->copy_encoder, channel,
                                                             &led_encoder->reset.tail_symbol, sizeof(rmt_symbol_word_t),
                                                             &session_state);
        if (session_state & RMT_ENCODING_COMPLETE) {
            led_encoder->reset.state = 0; // Done
            state = RMT_ENCODING_COMPLETE;
        }
        break;
    }
    default:
        break;
    }
    *ret_state = state;
    return encoded_symbols;
}

static esp_err_t led_strip_reset(rmt_encoder_t *encoder)
{
    led_strip_encoder_t *led_encoder = __containerof(encoder, led_strip_encoder_t, base);
    rmt_encoder_reset(led_encoder->bytes_encoder);
    rmt_encoder_reset(led_encoder->copy_encoder);
    led_encoder->reset.state = 0;
    return ESP_OK;
}

static esp_err_t led_strip_del(rmt_encoder_t *encoder)
{
    led_strip_encoder_t *led_encoder = __containerof(encoder, led_strip_encoder_t, base);
    rmt_del_encoder(led_encoder->bytes_encoder);
    rmt_del_encoder(led_encoder->copy_encoder);
    free(led_encoder);
    return ESP_OK;
}

esp_err_t rmt_new_led_strip_encoder(const led_strip_encoder_config_t *config, rmt_encoder_handle_t *ret_encoder)
{
    ESP_RETURN_ON_FALSE(config && ret_encoder, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_err_t ret = ESP_OK;
    led_strip_encoder_t *led_encoder = NULL;
    rmt_bytes_encoder_config_t bytes_encoder_config = {
        .bit0 = {
            .level0 = 1,
            .duration0 = led_strip_t0h_ticks(config->resolution),
            .level1 = 0,
            .duration1 = led_strip_t0l_ticks(config->resolution),
        },
        .bit1 = {
            .level0 = 1,
            .duration0 = led_strip_t1h_ticks(config->resolution),
            .level1 = 0,
            .duration1 = led_strip_t1l_ticks(config->resolution),
        },
        .flags.msb_first = 1,
    };

    rmt_copy_encoder_config_t copy_encoder_config = {};

    led_encoder = calloc(1, sizeof(led_strip_encoder_t));
    ESP_RETURN_ON_FALSE(led_encoder, ESP_ERR_NO_MEM, TAG, "no mem for led encoder");

    ESP_GOTO_ON_ERROR(rmt_new_bytes_encoder(&bytes_encoder_config, &led_encoder->bytes_encoder), err, TAG, "create bytes encoder failed");
    ESP_GOTO_ON_ERROR(rmt_new_copy_encoder(&copy_encoder_config, &led_encoder->copy_encoder), err, TAG, "create copy encoder failed");

    led_encoder->reset.tail_symbol.level0 = 0;
    led_encoder->reset.tail_symbol.duration0 = config->resolution / 1000000 * 50; // 50us
    led_encoder->reset.tail_symbol.level1 = 0;
    led_encoder->reset.tail_symbol.duration1 = 0;

    led_encoder->base.encode = led_strip_encode;
    led_encoder->base.reset = led_strip_reset;
    led_encoder->base.del = led_strip_del;
    led_encoder->reset.state = 0;
    *ret_encoder = &led_encoder->base;
    return ESP_OK;

err:
    if (led_encoder) {
        if (led_encoder->bytes_encoder) {
            rmt_del_encoder(led_encoder->bytes_encoder);
        }
        if (led_encoder->copy_encoder) {
            rmt_del_encoder(led_encoder->copy_encoder);
        }
        free(led_encoder);
    }
    return ret;
}
