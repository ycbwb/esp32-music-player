#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    uint32_t sample_rate;
    uint32_t data_size;
    uint32_t duration_ms;
    uint16_t bits_per_sample;
    uint16_t channels;
    size_t frame_size;
} audio_decoder_info_t;

typedef struct audio_decoder audio_decoder_t;

bool audio_decoder_has_supported_extension(const char *name);
esp_err_t audio_decoder_open(const char *path, audio_decoder_t **out_decoder);
const audio_decoder_info_t *audio_decoder_get_info(const audio_decoder_t *decoder);
uint32_t audio_decoder_get_position_bytes(const audio_decoder_t *decoder);
esp_err_t audio_decoder_seek(audio_decoder_t *decoder, uint32_t pcm_byte_offset);
size_t audio_decoder_read(audio_decoder_t *decoder, void *buffer, size_t buffer_size);
void audio_decoder_close(audio_decoder_t *decoder);
