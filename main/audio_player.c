#include "audio_player.h"

#include <stdatomic.h>
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "driver/dac_continuous.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "sd_card.h"

#define AUDIO_PLAYER_MAX_TRACKS 32
#define AUDIO_PLAYER_MAX_PATH_LEN 160
#define AUDIO_PLAYER_TASK_STACK_SIZE 8192
#define AUDIO_PLAYER_TASK_PRIORITY 4
#if CONFIG_FREERTOS_UNICORE
#define AUDIO_PLAYER_TASK_CORE 0
#else
#define AUDIO_PLAYER_TASK_CORE 0
#endif
#define AUDIO_PLAYER_DAC_DESC_NUM 6
#define AUDIO_PLAYER_DAC_BUF_SIZE 2048
#define AUDIO_PLAYER_RAW_BUF_SIZE 2048
#define AUDIO_PLAYER_OUT_BUF_SIZE 2048
#define AUDIO_PLAYER_PROGRESS_UPDATE_MS 200
#define AUDIO_PLAYER_DEFAULT_VOLUME_PERCENT 70

typedef enum {
    AUDIO_PLAYER_CMD_PLAY_PAUSE,
    AUDIO_PLAYER_CMD_NEXT,
    AUDIO_PLAYER_CMD_PREVIOUS,
} audio_player_cmd_t;

typedef struct {
    uint32_t sample_rate;
    uint32_t data_size;
    uint16_t audio_format;
    uint16_t channels;
    uint16_t bits_per_sample;
    long data_offset;
} wav_info_t;

static const char *TAG = "audio_player";
static QueueHandle_t s_cmd_queue;
static SemaphoreHandle_t s_state_mutex;
static TaskHandle_t s_task_handle;
static audio_player_state_t s_state = {
    .status = AUDIO_PLAYER_STATUS_NO_CARD,
    .track_index = 0,
    .track_count = 0,
    .volume_percent = AUDIO_PLAYER_DEFAULT_VOLUME_PERCENT,
    .message = "Mounting TF card...",
};
static char s_tracks[AUDIO_PLAYER_MAX_TRACKS][AUDIO_PLAYER_MAX_PATH_LEN];
static dac_continuous_handle_t s_dac_handle;
static uint32_t s_dac_sample_rate;
static bool s_play_requested;
static atomic_uint s_volume_percent = AUDIO_PLAYER_DEFAULT_VOLUME_PERCENT;
static int s_resume_track_index = -1;
static uint32_t s_resume_byte_offset;

static void state_lock(void);
static void state_unlock(void);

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

static uint8_t clamp_volume(uint8_t volume_percent)
{
    return volume_percent > 100 ? 100 : volume_percent;
}

static uint8_t get_volume_percent(void)
{
    return (uint8_t)atomic_load(&s_volume_percent);
}

static uint8_t sample_to_dac_u8(int32_t sample)
{
    if (sample < -128) {
        sample = -128;
    } else if (sample > 127) {
        sample = 127;
    }
    return (uint8_t)(sample + 128);
}

static void state_lock(void)
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
}

static void state_unlock(void)
{
    xSemaphoreGive(s_state_mutex);
}

static const char *file_name_from_path(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void set_state(audio_player_status_t status, const char *message)
{
    state_lock();
    s_state.status = status;
    if (message != NULL) {
        strlcpy(s_state.message, message, sizeof(s_state.message));
    }
    if (s_state.track_count > 0) {
        strlcpy(s_state.track_name, file_name_from_path(s_tracks[s_state.track_index]), sizeof(s_state.track_name));
    } else {
        s_state.track_name[0] = '\0';
    }
    state_unlock();
}

static void set_wav_info(const wav_info_t *wav)
{
    uint32_t duration_ms = 0;
    const uint32_t frame_size = (wav->bits_per_sample / 8U) * wav->channels;
    if (frame_size > 0 && wav->sample_rate > 0) {
        uint32_t total_frames = wav->data_size / frame_size;
        duration_ms = (uint32_t)(((uint64_t)total_frames * 1000ULL) / wav->sample_rate);
    }

    state_lock();
    s_state.sample_rate = wav->sample_rate;
    s_state.duration_ms = duration_ms;
    s_state.position_ms = 0;
    s_state.bits_per_sample = wav->bits_per_sample;
    s_state.channels = wav->channels;
    state_unlock();
}

static void set_position_from_bytes(uint32_t played_bytes, const wav_info_t *wav)
{
    const uint32_t frame_size = (wav->bits_per_sample / 8U) * wav->channels;
    if (frame_size == 0 || wav->sample_rate == 0) {
        return;
    }

    uint32_t played_frames = played_bytes / frame_size;
    uint32_t position_ms = (uint32_t)(((uint64_t)played_frames * 1000ULL) / wav->sample_rate);

    state_lock();
    s_state.position_ms = position_ms > s_state.duration_ms ? s_state.duration_ms : position_ms;
    state_unlock();
}

static void reset_track_metadata(void)
{
    state_lock();
    s_state.sample_rate = 0;
    s_state.duration_ms = 0;
    s_state.position_ms = 0;
    s_state.bits_per_sample = 0;
    s_state.channels = 0;
    state_unlock();
}

static void clear_resume_offset(void)
{
    s_resume_track_index = -1;
    s_resume_byte_offset = 0;
}

static uint32_t get_resume_offset(int track_index, const wav_info_t *wav)
{
    if (s_resume_track_index != track_index || s_resume_byte_offset >= wav->data_size) {
        return 0;
    }

    const uint32_t frame_size = (wav->bits_per_sample / 8U) * wav->channels;
    if (frame_size == 0) {
        return 0;
    }

    return s_resume_byte_offset - (s_resume_byte_offset % frame_size);
}

static bool has_wav_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && strcasecmp(dot, ".wav") == 0;
}

static void add_track(const char *dir, const char *name)
{
    if (!has_wav_extension(name)) {
        return;
    }

    state_lock();
    if (s_state.track_count >= AUDIO_PLAYER_MAX_TRACKS) {
        state_unlock();
        return;
    }

    char *slot = s_tracks[s_state.track_count];
    snprintf(slot, AUDIO_PLAYER_MAX_PATH_LEN, "%s/%s", dir, name);
    s_state.track_count++;
    state_unlock();
}

static void scan_dir_for_wav(const char *dir_path)
{
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        return;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        add_track(dir_path, entry->d_name);
    }
    closedir(dir);
}

static void scan_tracks(void)
{
    state_lock();
    s_state.track_count = 0;
    s_state.track_index = 0;
    state_unlock();

    scan_dir_for_wav(SD_CARD_MOUNT_POINT);
    scan_dir_for_wav(SD_CARD_MOUNT_POINT "/music");

    state_lock();
    if (s_state.track_count > 0) {
        strlcpy(s_state.track_name, file_name_from_path(s_tracks[0]), sizeof(s_state.track_name));
        snprintf(s_state.message, sizeof(s_state.message), "Found %d WAV file(s)", s_state.track_count);
        s_state.status = AUDIO_PLAYER_STATUS_PAUSED;
        s_play_requested = false;
    } else {
        strlcpy(s_state.message, "No WAV files in /sdcard or /sdcard/music", sizeof(s_state.message));
        s_state.status = AUDIO_PLAYER_STATUS_NO_TRACKS;
        s_play_requested = false;
    }
    state_unlock();
}

static esp_err_t parse_wav(FILE *file, wav_info_t *wav)
{
    uint8_t riff[12];
    ESP_RETURN_ON_FALSE(fread(riff, 1, sizeof(riff), file) == sizeof(riff), ESP_FAIL, TAG, "read RIFF header failed");
    ESP_RETURN_ON_FALSE(memcmp(riff, "RIFF", 4) == 0 && memcmp(riff + 8, "WAVE", 4) == 0,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "not a RIFF/WAVE file");

    memset(wav, 0, sizeof(*wav));
    bool got_fmt = false;
    bool got_data = false;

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
            wav->audio_format = read_le16(fmt);
            wav->channels = read_le16(fmt + 2);
            wav->sample_rate = read_le32(fmt + 4);
            wav->bits_per_sample = read_le16(fmt + 14);
            got_fmt = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            wav->data_offset = ftell(file);
            wav->data_size = chunk_size;
            got_data = true;
        }

        if (!got_data) {
            long next_pos = payload_pos + chunk_size + (chunk_size & 1U);
            ESP_RETURN_ON_FALSE(fseek(file, next_pos, SEEK_SET) == 0, ESP_FAIL, TAG, "seek WAV chunk failed");
        }
    }

    ESP_RETURN_ON_FALSE(got_fmt && got_data, ESP_ERR_NOT_FOUND, TAG, "WAV fmt/data chunk missing");
    ESP_RETURN_ON_FALSE(wav->audio_format == 1, ESP_ERR_NOT_SUPPORTED, TAG, "only PCM WAV is supported");
    ESP_RETURN_ON_FALSE(wav->channels == 1 || wav->channels == 2, ESP_ERR_NOT_SUPPORTED, TAG, "only mono/stereo supported");
    ESP_RETURN_ON_FALSE(wav->bits_per_sample == 8 || wav->bits_per_sample == 16,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "only 8/16-bit PCM supported");
    ESP_RETURN_ON_FALSE(wav->sample_rate >= 8000 && wav->sample_rate <= 48000,
                        ESP_ERR_NOT_SUPPORTED,
                        TAG,
                        "unsupported sample rate");
    ESP_RETURN_ON_FALSE(fseek(file, wav->data_offset, SEEK_SET) == 0, ESP_FAIL, TAG, "seek WAV data failed");

    return ESP_OK;
}

static esp_err_t dac_prepare(uint32_t sample_rate)
{
    if (s_dac_handle != NULL && s_dac_sample_rate == sample_rate) {
        return ESP_OK;
    }

    if (s_dac_handle != NULL) {
        dac_continuous_disable(s_dac_handle);
        dac_continuous_del_channels(s_dac_handle);
        s_dac_handle = NULL;
        s_dac_sample_rate = 0;
    }

    const dac_continuous_config_t cfg = {
        .chan_mask = DAC_CHANNEL_MASK_CH1,
        .desc_num = AUDIO_PLAYER_DAC_DESC_NUM,
        .buf_size = AUDIO_PLAYER_DAC_BUF_SIZE,
        .freq_hz = sample_rate,
        .offset = 0,
        .clk_src = DAC_DIGI_CLK_SRC_APLL,
        .chan_mode = DAC_CHANNEL_MODE_SIMUL,
    };

    ESP_RETURN_ON_ERROR(dac_continuous_new_channels(&cfg, &s_dac_handle), TAG, "create DAC channel failed");
    ESP_RETURN_ON_ERROR(dac_continuous_enable(s_dac_handle), TAG, "enable DAC failed");
    s_dac_sample_rate = sample_rate;
    return ESP_OK;
}

static size_t convert_pcm_to_dac(const uint8_t *raw,
                                 size_t raw_len,
                                 const wav_info_t *wav,
                                 uint8_t volume_percent,
                                 uint8_t *out,
                                 size_t out_cap)
{
    const size_t bytes_per_sample = wav->bits_per_sample / 8;
    const size_t frame_size = bytes_per_sample * wav->channels;
    if (frame_size == 0) {
        return 0;
    }

    size_t frames = raw_len / frame_size;
    if (frames > out_cap) {
        frames = out_cap;
    }

    for (size_t i = 0; i < frames; i++) {
        const uint8_t *frame = raw + i * frame_size;
        if (wav->bits_per_sample == 8) {
            int32_t sample;
            if (wav->channels == 1) {
                sample = (int32_t)frame[0] - 128;
            } else {
                sample = ((int32_t)frame[0] + (int32_t)frame[1]) / 2 - 128;
            }
            sample = (sample * volume_percent) / 100;
            out[i] = sample_to_dac_u8(sample);
        } else {
            int16_t left = (int16_t)read_le16(frame);
            int32_t sample = left;
            if (wav->channels == 2) {
                int16_t right = (int16_t)read_le16(frame + 2);
                sample = ((int32_t)left + (int32_t)right) / 2;
            }
            sample = (sample * volume_percent) / 100;
            out[i] = sample_to_dac_u8(sample >> 8);
        }
    }

    return frames;
}

static void select_track_delta(int delta)
{
    state_lock();
    if (s_state.track_count > 0) {
        s_state.track_index = (s_state.track_index + delta + s_state.track_count) % s_state.track_count;
        strlcpy(s_state.track_name, file_name_from_path(s_tracks[s_state.track_index]), sizeof(s_state.track_name));
        s_state.sample_rate = 0;
        s_state.duration_ms = 0;
        s_state.position_ms = 0;
        s_state.bits_per_sample = 0;
        s_state.channels = 0;
        clear_resume_offset();
    }
    state_unlock();
}

static void handle_command(audio_player_cmd_t cmd)
{
    switch (cmd) {
    case AUDIO_PLAYER_CMD_PLAY_PAUSE:
        s_play_requested = !s_play_requested;
        if (s_play_requested && s_resume_byte_offset == 0) {
            reset_track_metadata();
        }
        set_state(s_play_requested ? AUDIO_PLAYER_STATUS_PLAYING : AUDIO_PLAYER_STATUS_PAUSED,
                  s_play_requested ? "Playing" : "Paused");
        break;
    case AUDIO_PLAYER_CMD_NEXT:
        select_track_delta(1);
        clear_resume_offset();
        s_play_requested = true;
        set_state(AUDIO_PLAYER_STATUS_PLAYING, "Next track");
        break;
    case AUDIO_PLAYER_CMD_PREVIOUS:
        select_track_delta(-1);
        clear_resume_offset();
        s_play_requested = true;
        set_state(AUDIO_PLAYER_STATUS_PLAYING, "Previous track");
        break;
    }
}

static bool poll_command(void)
{
    audio_player_cmd_t cmd;
    if (xQueueReceive(s_cmd_queue, &cmd, 0) == pdTRUE) {
        handle_command(cmd);
        return true;
    }
    return false;
}

static void play_current_track(void)
{
    char path[AUDIO_PLAYER_MAX_PATH_LEN];
    int track_index;
    state_lock();
    track_index = s_state.track_index;
    strlcpy(path, s_tracks[s_state.track_index], sizeof(path));
    state_unlock();

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        set_state(AUDIO_PLAYER_STATUS_ERROR, "Open WAV failed");
        s_play_requested = false;
        return;
    }

    wav_info_t wav;
    esp_err_t ret = parse_wav(file, &wav);
    if (ret != ESP_OK) {
        fclose(file);
        ESP_LOGE(TAG, "Unsupported WAV %s: %s", path, esp_err_to_name(ret));
        set_state(AUDIO_PLAYER_STATUS_ERROR, "Unsupported WAV: use PCM 8/16-bit");
        s_play_requested = false;
        return;
    }

    ret = dac_prepare(wav.sample_rate);
    if (ret != ESP_OK) {
        fclose(file);
        set_state(AUDIO_PLAYER_STATUS_ERROR, "DAC init failed");
        s_play_requested = false;
        return;
    }

    set_wav_info(&wav);
    set_state(AUDIO_PLAYER_STATUS_PLAYING, "Playing");

    uint8_t raw_buf[AUDIO_PLAYER_RAW_BUF_SIZE];
    uint8_t out_buf[AUDIO_PLAYER_OUT_BUF_SIZE];
    uint32_t played_bytes = get_resume_offset(track_index, &wav);
    uint32_t remaining = wav.data_size - played_bytes;
    uint32_t last_progress_ms = 0;
    const size_t frame_size = (wav.bits_per_sample / 8) * wav.channels;

    if (played_bytes > 0) {
        if (fseek(file, wav.data_offset + played_bytes, SEEK_SET) != 0) {
            fclose(file);
            clear_resume_offset();
            set_state(AUDIO_PLAYER_STATUS_ERROR, "Resume seek failed");
            s_play_requested = false;
            return;
        }
        set_position_from_bytes(played_bytes, &wav);
    }

    while (s_play_requested && remaining > 0) {
        if (poll_command()) {
            break;
        }

        size_t to_read = remaining > sizeof(raw_buf) ? sizeof(raw_buf) : remaining;
        to_read -= to_read % frame_size;
        if (to_read == 0) {
            break;
        }

        size_t read_len = fread(raw_buf, 1, to_read, file);
        if (read_len == 0) {
            break;
        }
        remaining -= read_len;
        played_bytes += read_len;

        uint8_t volume_percent = get_volume_percent();
        size_t out_len = convert_pcm_to_dac(raw_buf, read_len, &wav, volume_percent, out_buf, sizeof(out_buf));
        if (out_len > 0) {
            size_t loaded = 0;
            ret = dac_continuous_write(s_dac_handle, out_buf, out_len, &loaded, 1000);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "DAC write failed: %s", esp_err_to_name(ret));
                set_state(AUDIO_PLAYER_STATUS_ERROR, "DAC write failed");
                s_play_requested = false;
                break;
            }
        }

        uint32_t position_ms = (uint32_t)(((uint64_t)(played_bytes / frame_size) * 1000ULL) / wav.sample_rate);
        if (position_ms == 0 || position_ms - last_progress_ms >= AUDIO_PLAYER_PROGRESS_UPDATE_MS || remaining == 0) {
            set_position_from_bytes(played_bytes, &wav);
            last_progress_ms = position_ms;
        }

        vTaskDelay(pdMS_TO_TICKS(1));
    }

    fclose(file);

    if (s_play_requested && remaining == 0) {
        set_position_from_bytes(wav.data_size, &wav);
        clear_resume_offset();
        select_track_delta(1);
        set_state(AUDIO_PLAYER_STATUS_PLAYING, "Next track");
    } else if (!s_play_requested) {
        s_resume_track_index = track_index;
        s_resume_byte_offset = played_bytes;
        set_position_from_bytes(played_bytes, &wav);
        set_state(AUDIO_PLAYER_STATUS_PAUSED, "Paused");
    }
}

static void audio_player_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Audio player task started on CPU%d", xPortGetCoreID());

    if (sd_card_mount() != ESP_OK) {
        set_state(AUDIO_PLAYER_STATUS_NO_CARD, "TF card mount failed");
    } else {
        scan_tracks();
    }

    while (true) {
        if (!s_play_requested) {
            audio_player_cmd_t cmd;
            if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) == pdTRUE) {
                handle_command(cmd);
            }
            continue;
        }

        state_lock();
        int track_count = s_state.track_count;
        state_unlock();

        if (track_count <= 0) {
            s_play_requested = false;
            set_state(AUDIO_PLAYER_STATUS_NO_TRACKS, "No WAV files");
            continue;
        }

        play_current_track();
    }
}

esp_err_t audio_player_init(void)
{
    if (s_task_handle != NULL) {
        return ESP_OK;
    }

    s_state_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_state_mutex != NULL, ESP_ERR_NO_MEM, TAG, "state mutex allocation failed");

    s_cmd_queue = xQueueCreate(8, sizeof(audio_player_cmd_t));
    ESP_RETURN_ON_FALSE(s_cmd_queue != NULL, ESP_ERR_NO_MEM, TAG, "command queue allocation failed");

    BaseType_t created = xTaskCreatePinnedToCore(audio_player_task,
                                                 "audio_player",
                                                 AUDIO_PLAYER_TASK_STACK_SIZE,
                                                 NULL,
                                                 AUDIO_PLAYER_TASK_PRIORITY,
                                                 &s_task_handle,
                                                 AUDIO_PLAYER_TASK_CORE);
    return created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void audio_player_play_pause(void)
{
    const audio_player_cmd_t cmd = AUDIO_PLAYER_CMD_PLAY_PAUSE;
    xQueueSend(s_cmd_queue, &cmd, 0);
}

void audio_player_next(void)
{
    const audio_player_cmd_t cmd = AUDIO_PLAYER_CMD_NEXT;
    xQueueSend(s_cmd_queue, &cmd, 0);
}

void audio_player_previous(void)
{
    const audio_player_cmd_t cmd = AUDIO_PLAYER_CMD_PREVIOUS;
    xQueueSend(s_cmd_queue, &cmd, 0);
}

void audio_player_set_volume(uint8_t volume_percent)
{
    atomic_store(&s_volume_percent, clamp_volume(volume_percent));
}

void audio_player_get_state(audio_player_state_t *state)
{
    if (state == NULL || s_state_mutex == NULL) {
        return;
    }

    state_lock();
    *state = s_state;
    state_unlock();
    state->volume_percent = get_volume_percent();
}
