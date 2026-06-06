#include "audio_player.h"

#include <stdatomic.h>
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
#include "driver/dac_continuous.h"
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
#include "driver/i2s_std.h"
#endif
#include "board_pins.h"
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
#define AUDIO_PLAYER_RAW_BUF_SIZE 8192
#define AUDIO_PLAYER_OUT_BUF_SIZE 4096
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
#define AUDIO_PLAYER_DAC_DESC_NUM 8
#define AUDIO_PLAYER_DAC_BUF_SIZE 4092
#define AUDIO_PLAYER_DAC_EVENT_QUEUE_LEN 10
#define AUDIO_PLAYER_OVERSAMPLE 8
#else
#define AUDIO_PLAYER_OVERSAMPLE 1
#endif
#define AUDIO_PLAYER_PROGRESS_UPDATE_MS 200
#define AUDIO_PLAYER_DEFAULT_VOLUME_PERCENT 50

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
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static dac_continuous_handle_t s_dac_handle;
static uint32_t s_dac_sample_rate;
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
static i2s_chan_handle_t s_i2s_tx_handle;
static uint32_t s_i2s_sample_rate;
#endif
static bool s_play_requested;
static atomic_uint s_volume_percent = AUDIO_PLAYER_DEFAULT_VOLUME_PERCENT;
static int s_resume_track_index = -1;
static uint32_t s_resume_byte_offset;
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static QueueHandle_t s_dac_event_queue;
static bool s_dac_async_started;
#endif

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

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static uint8_t sample_to_dac_u8(int32_t sample)
{
    if (sample < -128) {
        sample = -128;
    } else if (sample > 127) {
        sample = 127;
    }
    return (uint8_t)(sample + 128);
}

static size_t dac_dma_to_sample_capacity(size_t dma_buf_size)
{
#if CONFIG_DAC_DMA_AUTO_16BIT_ALIGN
    return dma_buf_size / 2;
#else
    return dma_buf_size;
#endif
}

static bool IRAM_ATTR dac_on_convert_done(dac_continuous_handle_t handle,
                                          const dac_event_data_t *event,
                                          void *user_data)
{
    (void)handle;

    QueueHandle_t queue = (QueueHandle_t)user_data;
    BaseType_t task_woken = pdFALSE;
    if (xQueueIsQueueFullFromISR(queue)) {
        dac_event_data_t dropped;
        xQueueReceiveFromISR(queue, &dropped, &task_woken);
    }
    xQueueSendFromISR(queue, event, &task_woken);
    return task_woken == pdTRUE;
}

static esp_err_t dac_start_async(void)
{
    if (s_dac_event_queue != NULL) {
        xQueueReset(s_dac_event_queue);
    }

    if (s_dac_async_started) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(dac_continuous_start_async_writing(s_dac_handle), TAG, "start DAC async writing failed");
    s_dac_async_started = true;
    return ESP_OK;
}

static void dac_output_idle_level(void)
{
    if (s_dac_handle == NULL) {
        return;
    }

    if (s_dac_async_started) {
        esp_err_t ret = dac_continuous_stop_async_writing(s_dac_handle);
        if (ret == ESP_OK) {
            s_dac_async_started = false;
        } else {
            ESP_LOGW(TAG, "stop DAC async failed: %s", esp_err_to_name(ret));
        }
    }

    if (s_dac_event_queue != NULL) {
        xQueueReset(s_dac_event_queue);
    }

    uint8_t idle_buf[256];
    memset(idle_buf, 128, sizeof(idle_buf));
    size_t loaded = 0;
    esp_err_t ret = dac_continuous_write_cyclically(s_dac_handle, idle_buf, sizeof(idle_buf), &loaded);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "write DAC idle level failed: %s", esp_err_to_name(ret));
    }
}
#endif

#if CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
static esp_err_t i2s_output_enable(void)
{
    if (s_i2s_tx_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    return i2s_channel_enable(s_i2s_tx_handle);
}

static void i2s_output_idle_level(void)
{
    if (s_i2s_tx_handle == NULL) {
        return;
    }

    int32_t silence[256 * 2] = {0};
    size_t written = 0;
    esp_err_t ret = i2s_channel_write(s_i2s_tx_handle, silence, sizeof(silence), &written, 100);
    if (ret != ESP_OK) {
        ESP_LOGD(TAG, "write I2S silence failed: %s", esp_err_to_name(ret));
    }

    ret = i2s_channel_disable(s_i2s_tx_handle);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "disable I2S failed: %s", esp_err_to_name(ret));
    }
}

static esp_err_t i2s_prepare(uint32_t sample_rate)
{
    if (s_i2s_tx_handle != NULL && s_i2s_sample_rate == sample_rate) {
        esp_err_t ret = i2s_output_enable();
        if (ret == ESP_ERR_INVALID_STATE) {
            return ESP_OK;
        }
        return ret;
    }

    if (s_i2s_tx_handle != NULL) {
        i2s_channel_disable(s_i2s_tx_handle);
        i2s_del_channel(s_i2s_tx_handle);
        s_i2s_tx_handle = NULL;
        s_i2s_sample_rate = 0;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 256;
    chan_cfg.auto_clear = true;

    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_i2s_tx_handle, NULL), TAG, "create I2S TX channel failed");

    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = BOARD_AUDIO_I2S_BCK_GPIO,
            .ws = BOARD_AUDIO_I2S_LRCK_GPIO,
            .dout = BOARD_AUDIO_I2S_DIN_GPIO,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s_tx_handle, &std_cfg), TAG, "init I2S std mode failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s_tx_handle), TAG, "enable I2S failed");
    s_i2s_sample_rate = sample_rate;

    ESP_LOGI(TAG, "I2S PCM5102A output: DIN=%d BCK=%d LRCK=%d sample_rate=%lu",
             BOARD_AUDIO_I2S_DIN_GPIO,
             BOARD_AUDIO_I2S_BCK_GPIO,
             BOARD_AUDIO_I2S_LRCK_GPIO,
             (unsigned long)sample_rate);
    return ESP_OK;
}
#endif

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

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static esp_err_t dac_prepare(uint32_t sample_rate)
{
    if (s_dac_handle != NULL && s_dac_sample_rate == sample_rate) {
        return dac_start_async();
    }

    if (s_dac_handle != NULL) {
        if (s_dac_async_started) {
            dac_continuous_stop_async_writing(s_dac_handle);
            s_dac_async_started = false;
        }
        dac_continuous_disable(s_dac_handle);
        dac_continuous_del_channels(s_dac_handle);
        s_dac_handle = NULL;
        s_dac_sample_rate = 0;
    }

    if (s_dac_event_queue == NULL) {
        s_dac_event_queue = xQueueCreate(AUDIO_PLAYER_DAC_EVENT_QUEUE_LEN, sizeof(dac_event_data_t));
        ESP_RETURN_ON_FALSE(s_dac_event_queue != NULL, ESP_ERR_NO_MEM, TAG, "DAC event queue allocation failed");
    } else {
        xQueueReset(s_dac_event_queue);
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
    const dac_event_callbacks_t callbacks = {
        .on_convert_done = dac_on_convert_done,
        .on_stop = NULL,
    };
    ESP_RETURN_ON_ERROR(dac_continuous_register_event_callback(s_dac_handle, &callbacks, s_dac_event_queue),
                        TAG,
                        "register DAC callback failed");
    ESP_RETURN_ON_ERROR(dac_continuous_enable(s_dac_handle), TAG, "enable DAC failed");
    s_dac_sample_rate = sample_rate;
    return dac_start_async();
}
#endif

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static int32_t decode_frame_to_s16(const uint8_t *frame, const wav_info_t *wav, uint8_t volume_percent)
{
    int32_t sample;
    if (wav->bits_per_sample == 8) {
        if (wav->channels == 1) {
            sample = ((int32_t)frame[0] - 128) << 8;
        } else {
            sample = ((((int32_t)frame[0] + (int32_t)frame[1]) / 2) - 128) << 8;
        }
    } else {
        int16_t left = (int16_t)read_le16(frame);
        sample = left;
        if (wav->channels == 2) {
            int16_t right = (int16_t)read_le16(frame + 2);
            sample = ((int32_t)left + (int32_t)right) / 2;
        }
    }

    return (sample * volume_percent) / 100;
}
#endif

static int16_t clamp_s16(int32_t sample)
{
    if (sample < INT16_MIN) {
        return INT16_MIN;
    }
    if (sample > INT16_MAX) {
        return INT16_MAX;
    }
    return (int16_t)sample;
}

#if CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
static size_t convert_pcm_to_i2s_stereo(const uint8_t *raw,
                                        size_t raw_len,
                                        const wav_info_t *wav,
                                        uint8_t volume_percent,
                                        int32_t *out,
                                        size_t frame_cap)
{
    const size_t bytes_per_sample = wav->bits_per_sample / 8;
    const size_t frame_size = bytes_per_sample * wav->channels;
    if (frame_size == 0) {
        return 0;
    }

    size_t frames = raw_len / frame_size;
    if (frames > frame_cap) {
        frames = frame_cap;
    }

    for (size_t i = 0; i < frames; i++) {
        const uint8_t *frame = raw + i * frame_size;
        int32_t left;
        int32_t right;

        if (wav->bits_per_sample == 8) {
            left = ((int32_t)frame[0] - 128) << 8;
            right = wav->channels == 2 ? (((int32_t)frame[1] - 128) << 8) : left;
        } else {
            left = (int16_t)read_le16(frame);
            right = wav->channels == 2 ? (int16_t)read_le16(frame + 2) : left;
        }

        left = (left * volume_percent) / 100;
        right = (right * volume_percent) / 100;
        out[i * 2] = ((int32_t)clamp_s16(left)) << 16;
        out[i * 2 + 1] = ((int32_t)clamp_s16(right)) << 16;
    }

    return frames * 2 * sizeof(int32_t);
}
#endif

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static size_t convert_pcm_to_dac_oversampled(const uint8_t *raw,
                                             size_t raw_len,
                                             const wav_info_t *wav,
                                             uint8_t volume_percent,
                                             uint8_t *out,
                                             size_t out_cap,
                                             int32_t *last_sample,
                                             bool *has_last_sample)
{
    const size_t bytes_per_sample = wav->bits_per_sample / 8;
    const size_t frame_size = bytes_per_sample * wav->channels;
    if (frame_size == 0) {
        return 0;
    }

    size_t frames = raw_len / frame_size;
    if (frames > out_cap / AUDIO_PLAYER_OVERSAMPLE) {
        frames = out_cap / AUDIO_PLAYER_OVERSAMPLE;
    }

    size_t out_len = 0;
    for (size_t i = 0; i < frames; i++) {
        const uint8_t *frame = raw + i * frame_size;
        int32_t sample = decode_frame_to_s16(frame, wav, volume_percent);
        int32_t previous = *has_last_sample ? *last_sample : sample;

        for (uint32_t step = 1; step <= AUDIO_PLAYER_OVERSAMPLE && out_len < out_cap; step++) {
            int32_t interpolated = previous +
                                   ((sample - previous) * (int32_t)step) / AUDIO_PLAYER_OVERSAMPLE;
            out[out_len++] = sample_to_dac_u8(interpolated >> 8);
        }

        *last_sample = sample;
        *has_last_sample = true;
    }

    return out_len;
}
#endif

static esp_err_t audio_output_prepare(uint32_t sample_rate)
{
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
    return dac_prepare(sample_rate * AUDIO_PLAYER_OVERSAMPLE);
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
    return i2s_prepare(sample_rate);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void audio_output_idle_level(void)
{
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
    dac_output_idle_level();
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
    i2s_output_idle_level();
#endif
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

    ret = audio_output_prepare(wav.sample_rate);
    if (ret != ESP_OK) {
        fclose(file);
        set_state(AUDIO_PLAYER_STATUS_ERROR, "Audio output init failed");
        s_play_requested = false;
        return;
    }

    set_wav_info(&wav);
    set_state(AUDIO_PLAYER_STATUS_PLAYING, "Playing");

    uint8_t *raw_buf = malloc(AUDIO_PLAYER_RAW_BUF_SIZE);
    uint8_t *out_buf = malloc(AUDIO_PLAYER_OUT_BUF_SIZE);
    if (raw_buf == NULL || out_buf == NULL) {
        free(raw_buf);
        free(out_buf);
        audio_output_idle_level();
        fclose(file);
        set_state(AUDIO_PLAYER_STATUS_ERROR, "Audio buffer allocation failed");
        s_play_requested = false;
        return;
    }

    uint32_t played_bytes = get_resume_offset(track_index, &wav);
    uint32_t remaining = wav.data_size - played_bytes;
    uint32_t last_progress_ms = 0;
    const size_t frame_size = (wav.bits_per_sample / 8) * wav.channels;
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
    int32_t last_sample = 0;
    bool has_last_sample = false;
#endif

    if (played_bytes > 0) {
        if (fseek(file, wav.data_offset + played_bytes, SEEK_SET) != 0) {
            free(raw_buf);
            free(out_buf);
            audio_output_idle_level();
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

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
        dac_event_data_t evt_data;
        if (xQueueReceive(s_dac_event_queue, &evt_data, pdMS_TO_TICKS(10)) != pdTRUE) {
            continue;
        }

        size_t sample_capacity = dac_dma_to_sample_capacity(evt_data.buf_size);
        if (sample_capacity > AUDIO_PLAYER_OUT_BUF_SIZE) {
            sample_capacity = AUDIO_PLAYER_OUT_BUF_SIZE;
        }

        size_t to_read = (sample_capacity / AUDIO_PLAYER_OVERSAMPLE) * frame_size;
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
        const size_t i2s_frame_capacity = AUDIO_PLAYER_OUT_BUF_SIZE / (2 * sizeof(int32_t));
        size_t to_read = i2s_frame_capacity * frame_size;
#endif
        if (to_read > AUDIO_PLAYER_RAW_BUF_SIZE) {
            to_read = AUDIO_PLAYER_RAW_BUF_SIZE;
        }
        if (to_read > remaining) {
            to_read = remaining;
        }
        to_read -= to_read % frame_size;
        if (to_read == 0) {
            break;
        }

        size_t read_len = fread(raw_buf, 1, to_read, file);
        if (read_len == 0) {
            break;
        }
        read_len -= read_len % frame_size;
        if (read_len == 0) {
            break;
        }
        remaining -= read_len;
        played_bytes += read_len;

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
        memset(out_buf, 128, sample_capacity);
        uint8_t volume_percent = get_volume_percent();
        size_t out_len = convert_pcm_to_dac_oversampled(raw_buf,
                                                        read_len,
                                                        &wav,
                                                        volume_percent,
                                                        out_buf,
                                                        sample_capacity,
                                                        &last_sample,
                                                        &has_last_sample);
        if (out_len > 0 || remaining == 0) {
            size_t loaded = 0;
            ret = dac_continuous_write_asynchronously(s_dac_handle,
                                                      evt_data.buf,
                                                      evt_data.buf_size,
                                                      out_buf,
                                                      out_len,
                                                      &loaded);
            if (ret != ESP_OK || loaded == 0) {
                ESP_LOGE(TAG, "DAC async write failed: %s loaded=%u",
                         esp_err_to_name(ret),
                         (unsigned)loaded);
                set_state(AUDIO_PLAYER_STATUS_ERROR, "DAC write failed");
                s_play_requested = false;
                break;
            }
        }
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
        uint8_t volume_percent = get_volume_percent();
        size_t out_len = convert_pcm_to_i2s_stereo(raw_buf,
                                                   read_len,
                                                   &wav,
                                                   volume_percent,
                                                   (int32_t *)out_buf,
                                                   i2s_frame_capacity);
        size_t total_written = 0;
        while (total_written < out_len) {
            size_t written = 0;
            ret = i2s_channel_write(s_i2s_tx_handle,
                                    out_buf + total_written,
                                    out_len - total_written,
                                    &written,
                                    portMAX_DELAY);
            if (ret != ESP_OK || written == 0) {
                ESP_LOGE(TAG, "I2S write failed: %s written=%u",
                         esp_err_to_name(ret),
                         (unsigned)written);
                set_state(AUDIO_PLAYER_STATUS_ERROR, "I2S write failed");
                s_play_requested = false;
                break;
            }
            total_written += written;
        }
#endif

        uint32_t position_ms = (uint32_t)(((uint64_t)(played_bytes / frame_size) * 1000ULL) / wav.sample_rate);
        if (position_ms == 0 || position_ms - last_progress_ms >= AUDIO_PLAYER_PROGRESS_UPDATE_MS || remaining == 0) {
            set_position_from_bytes(played_bytes, &wav);
            last_progress_ms = position_ms;
        }
        taskYIELD();
    }

    audio_output_idle_level();
    free(raw_buf);
    free(out_buf);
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
