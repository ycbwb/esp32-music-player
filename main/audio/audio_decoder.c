#include "audio_decoder.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_check.h"
#include "esp_log.h"

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_BUFFER_SIZE 8192
#define DR_FLAC_NO_CRC
#define DR_FLAC_NO_SIMD
#define DR_FLAC_NO_WCHAR
#define DR_FLAC_NO_OGG
#include "dr_flac.h"

typedef enum {
    AUDIO_DECODER_KIND_WAV,
    AUDIO_DECODER_KIND_FLAC,
} audio_decoder_kind_t;

struct audio_decoder {
    audio_decoder_kind_t kind;
    audio_decoder_info_t info;
    uint32_t position_bytes;

    FILE *wav_file;
    long wav_data_offset;

    drflac *flac;
};

static const char *TAG = "audio_decoder";

static uint16_t read_le16(const uint8_t *data)
{
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read_le32(const uint8_t *data)
{
    return (uint32_t)data[0] |
           ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static bool has_extension(const char *name, const char *extension)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && strcasecmp(dot, extension) == 0;
}

bool audio_decoder_has_supported_extension(const char *name)
{
    return name != NULL && (has_extension(name, ".wav") || has_extension(name, ".flac"));
}

static esp_err_t validate_pcm_info(const audio_decoder_info_t *info)
{
    ESP_RETURN_ON_FALSE(info->channels == 1 || info->channels == 2,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "only mono/stereo supported");
    ESP_RETURN_ON_FALSE(info->bits_per_sample == 8 || info->bits_per_sample == 16,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "only 8/16-bit PCM output supported");
    ESP_RETURN_ON_FALSE(info->sample_rate >= 8000 && info->sample_rate <= 48000,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "unsupported sample rate");
    ESP_RETURN_ON_FALSE(info->frame_size > 0, ESP_ERR_INVALID_SIZE, TAG, "invalid frame size");
    return ESP_OK;
}

static esp_err_t wav_seek(audio_decoder_t *decoder, uint32_t pcm_byte_offset);

static esp_err_t wav_parse(FILE *file, audio_decoder_t *decoder)
{
    uint8_t riff[12];
    ESP_RETURN_ON_FALSE(fread(riff, 1, sizeof(riff), file) == sizeof(riff), ESP_FAIL, TAG, "read RIFF header failed");
    ESP_RETURN_ON_FALSE(memcmp(riff, "RIFF", 4) == 0 && memcmp(riff + 8, "WAVE", 4) == 0,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "not a RIFF/WAVE file");

    bool got_fmt = false;
    bool got_data = false;
    uint16_t audio_format = 0;

    while (!got_data) {
        uint8_t chunk[8];
        if (fread(chunk, 1, sizeof(chunk), file) != sizeof(chunk)) {
            break;
        }

        uint32_t chunk_size = read_le32(chunk + 4);
        long payload_pos = ftell(file);
        if (memcmp(chunk, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            ESP_RETURN_ON_FALSE(chunk_size >= sizeof(fmt), ESP_ERR_INVALID_SIZE, TAG, "WAV fmt chunk too small");
            ESP_RETURN_ON_FALSE(fread(fmt, 1, sizeof(fmt), file) == sizeof(fmt), ESP_FAIL, TAG, "read fmt failed");
            audio_format = read_le16(fmt);
            decoder->info.channels = read_le16(fmt + 2);
            decoder->info.sample_rate = read_le32(fmt + 4);
            decoder->info.bits_per_sample = read_le16(fmt + 14);
            got_fmt = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            decoder->wav_data_offset = ftell(file);
            decoder->info.data_size = chunk_size;
            got_data = true;
        }

        if (!got_data) {
            long next_pos = payload_pos + chunk_size + (chunk_size & 1U);
            ESP_RETURN_ON_FALSE(fseek(file, next_pos, SEEK_SET) == 0, ESP_FAIL, TAG, "seek WAV chunk failed");
        }
    }

    ESP_RETURN_ON_FALSE(got_fmt && got_data, ESP_ERR_NOT_FOUND, TAG, "WAV fmt/data chunk missing");
    ESP_RETURN_ON_FALSE(audio_format == 1, ESP_ERR_NOT_SUPPORTED, TAG, "only PCM WAV is supported");

    decoder->info.frame_size = (decoder->info.bits_per_sample / 8U) * decoder->info.channels;
    ESP_RETURN_ON_ERROR(validate_pcm_info(&decoder->info), TAG, "invalid WAV format");

    uint32_t total_frames = decoder->info.data_size / decoder->info.frame_size;
    decoder->info.duration_ms = (uint32_t)(((uint64_t)total_frames * 1000ULL) / decoder->info.sample_rate);
    decoder->position_bytes = 0;

    return wav_seek(decoder, 0);
}

static esp_err_t wav_open(const char *path, audio_decoder_t **out_decoder)
{
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return ESP_FAIL;
    }

    audio_decoder_t *decoder = calloc(1, sizeof(*decoder));
    if (decoder == NULL) {
        fclose(file);
        return ESP_ERR_NO_MEM;
    }

    decoder->kind = AUDIO_DECODER_KIND_WAV;
    decoder->wav_file = file;

    esp_err_t ret = wav_parse(file, decoder);
    if (ret != ESP_OK) {
        audio_decoder_close(decoder);
        return ret;
    }

    *out_decoder = decoder;
    return ESP_OK;
}

static esp_err_t flac_open(const char *path, audio_decoder_t **out_decoder)
{
    drflac *flac = drflac_open_file(path, NULL);
    if (flac == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    audio_decoder_t *decoder = calloc(1, sizeof(*decoder));
    if (decoder == NULL) {
        drflac_close(flac);
        return ESP_ERR_NO_MEM;
    }

    uint64_t total_bytes = (uint64_t)flac->totalPCMFrameCount * flac->channels * sizeof(int16_t);
    if (flac->totalPCMFrameCount == 0 || total_bytes > UINT32_MAX) {
        ESP_LOGE(TAG, "unsupported FLAC length: frames=%llu bytes=%llu",
                 (unsigned long long)flac->totalPCMFrameCount,
                 (unsigned long long)total_bytes);
        drflac_close(flac);
        free(decoder);
        return ESP_ERR_NOT_SUPPORTED;
    }

    decoder->kind = AUDIO_DECODER_KIND_FLAC;
    decoder->flac = flac;
    decoder->info.sample_rate = flac->sampleRate;
    decoder->info.channels = flac->channels;
    decoder->info.bits_per_sample = 16;
    decoder->info.frame_size = flac->channels * sizeof(int16_t);
    decoder->info.data_size = (uint32_t)total_bytes;
    decoder->info.duration_ms = (uint32_t)((flac->totalPCMFrameCount * 1000ULL) / flac->sampleRate);
    decoder->position_bytes = 0;

    esp_err_t ret = validate_pcm_info(&decoder->info);
    if (ret != ESP_OK) {
        audio_decoder_close(decoder);
        return ret;
    }

    *out_decoder = decoder;
    return ESP_OK;
}

esp_err_t audio_decoder_open(const char *path, audio_decoder_t **out_decoder)
{
    ESP_RETURN_ON_FALSE(path != NULL && out_decoder != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid open argument");
    *out_decoder = NULL;

    if (has_extension(path, ".wav")) {
        return wav_open(path, out_decoder);
    }
    if (has_extension(path, ".flac")) {
        return flac_open(path, out_decoder);
    }

    return ESP_ERR_NOT_SUPPORTED;
}

const audio_decoder_info_t *audio_decoder_get_info(const audio_decoder_t *decoder)
{
    return decoder == NULL ? NULL : &decoder->info;
}

uint32_t audio_decoder_get_position_bytes(const audio_decoder_t *decoder)
{
    return decoder == NULL ? 0 : decoder->position_bytes;
}

static esp_err_t wav_seek(audio_decoder_t *decoder, uint32_t pcm_byte_offset)
{
    ESP_RETURN_ON_FALSE(decoder != NULL && decoder->wav_file != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid WAV seek argument");

    if (pcm_byte_offset > decoder->info.data_size) {
        pcm_byte_offset = decoder->info.data_size;
    }
    pcm_byte_offset -= pcm_byte_offset % decoder->info.frame_size;

    ESP_RETURN_ON_FALSE(fseek(decoder->wav_file, decoder->wav_data_offset + pcm_byte_offset, SEEK_SET) == 0,
                        ESP_FAIL,
                        TAG,
                        "seek WAV data failed");
    decoder->position_bytes = pcm_byte_offset;
    return ESP_OK;
}

static esp_err_t flac_seek(audio_decoder_t *decoder, uint32_t pcm_byte_offset)
{
    ESP_RETURN_ON_FALSE(decoder != NULL && decoder->flac != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid FLAC seek argument");

    if (pcm_byte_offset > decoder->info.data_size) {
        pcm_byte_offset = decoder->info.data_size;
    }
    pcm_byte_offset -= pcm_byte_offset % decoder->info.frame_size;

    uint64_t pcm_frame = pcm_byte_offset / decoder->info.frame_size;
    ESP_RETURN_ON_FALSE(drflac_seek_to_pcm_frame(decoder->flac, pcm_frame) == DRFLAC_TRUE,
                        ESP_FAIL,
                        TAG,
                        "seek FLAC data failed");
    decoder->position_bytes = pcm_byte_offset;
    return ESP_OK;
}

esp_err_t audio_decoder_seek(audio_decoder_t *decoder, uint32_t pcm_byte_offset)
{
    ESP_RETURN_ON_FALSE(decoder != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid seek argument");

    switch (decoder->kind) {
    case AUDIO_DECODER_KIND_WAV:
        return wav_seek(decoder, pcm_byte_offset);
    case AUDIO_DECODER_KIND_FLAC:
        return flac_seek(decoder, pcm_byte_offset);
    default:
        return ESP_ERR_INVALID_STATE;
    }
}

static size_t wav_read(audio_decoder_t *decoder, void *buffer, size_t buffer_size)
{
    if (decoder->wav_file == NULL) {
        return 0;
    }

    uint32_t remaining = decoder->info.data_size - decoder->position_bytes;
    if (buffer_size > remaining) {
        buffer_size = remaining;
    }
    buffer_size -= buffer_size % decoder->info.frame_size;
    if (buffer_size == 0) {
        return 0;
    }

    size_t read_len = fread(buffer, 1, buffer_size, decoder->wav_file);
    read_len -= read_len % decoder->info.frame_size;
    decoder->position_bytes += read_len;
    return read_len;
}

static size_t flac_read(audio_decoder_t *decoder, void *buffer, size_t buffer_size)
{
    if (decoder->flac == NULL) {
        return 0;
    }

    buffer_size -= buffer_size % decoder->info.frame_size;
    if (buffer_size == 0) {
        return 0;
    }

    uint32_t remaining = decoder->info.data_size - decoder->position_bytes;
    if (buffer_size > remaining) {
        buffer_size = remaining;
    }

    uint64_t frames_to_read = buffer_size / decoder->info.frame_size;
    uint64_t frames_read = drflac_read_pcm_frames_s16(decoder->flac, frames_to_read, (int16_t *)buffer);
    size_t read_len = (size_t)(frames_read * decoder->info.frame_size);
    decoder->position_bytes += read_len;
    return read_len;
}

size_t audio_decoder_read(audio_decoder_t *decoder, void *buffer, size_t buffer_size)
{
    if (decoder == NULL || buffer == NULL || decoder->info.frame_size == 0) {
        return 0;
    }

    switch (decoder->kind) {
    case AUDIO_DECODER_KIND_WAV:
        return wav_read(decoder, buffer, buffer_size);
    case AUDIO_DECODER_KIND_FLAC:
        return flac_read(decoder, buffer, buffer_size);
    default:
        return 0;
    }
}

void audio_decoder_close(audio_decoder_t *decoder)
{
    if (decoder == NULL) {
        return;
    }
    if (decoder->wav_file != NULL) {
        fclose(decoder->wav_file);
    }
    if (decoder->flac != NULL) {
        drflac_close(decoder->flac);
    }
    free(decoder);
}
