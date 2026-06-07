#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define AUDIO_PLAYER_MAX_NAME_LEN 256
#define AUDIO_PLAYER_MAX_MESSAGE_LEN 96

typedef enum {
    AUDIO_PLAYER_STATUS_NO_CARD,
    AUDIO_PLAYER_STATUS_NO_TRACKS,
    AUDIO_PLAYER_STATUS_STOPPED,
    AUDIO_PLAYER_STATUS_PLAYING,
    AUDIO_PLAYER_STATUS_PAUSED,
    AUDIO_PLAYER_STATUS_ERROR,
} audio_player_status_t;

typedef struct {
    audio_player_status_t status;
    int track_index;
    int track_count;
    char track_name[AUDIO_PLAYER_MAX_NAME_LEN];
    char message[AUDIO_PLAYER_MAX_MESSAGE_LEN];
    uint32_t sample_rate;
    uint32_t duration_ms;
    uint32_t position_ms;
    uint8_t volume_percent;
    uint16_t bits_per_sample;
    uint16_t channels;
} audio_player_state_t;

esp_err_t audio_player_init(void);
void audio_player_play_pause(void);
void audio_player_next(void);
void audio_player_previous(void);
void audio_player_set_volume(uint8_t volume_percent);
void audio_player_get_state(audio_player_state_t *state);
