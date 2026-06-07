#include "audio_player.h"

#include <stdatomic.h>
#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
#include "driver/dac_continuous.h"
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
#include "driver/i2s_std.h"
#endif
#include "audio_decoder.h"
#include "board_pins.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "sd_card.h"

#define AUDIO_PLAYER_MAX_TRACKS 32
#define AUDIO_PLAYER_MAX_PATH_LEN 256
#define AUDIO_PLAYER_TASK_STACK_SIZE 20480
#define AUDIO_PLAYER_TASK_PRIORITY 4
#if CONFIG_FREERTOS_UNICORE
#define AUDIO_PLAYER_TASK_CORE 0
#else
#define AUDIO_PLAYER_TASK_CORE 0
#endif
#define AUDIO_PLAYER_RAW_BUF_SIZE 8192
#define AUDIO_PLAYER_OUT_BUF_SIZE 8192
#define AUDIO_PLAYER_PERF_LOG_MS 5000
#define AUDIO_PLAYER_PERF_SLOW_PCT 80
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
#define AUDIO_PLAYER_DAC_DESC_NUM 8
#define AUDIO_PLAYER_DAC_BUF_SIZE 4092
#define AUDIO_PLAYER_DAC_EVENT_QUEUE_LEN 10
#define AUDIO_PLAYER_OVERSAMPLE 8
#else
#define AUDIO_PLAYER_I2S_DMA_DESC_NUM 12
#define AUDIO_PLAYER_I2S_DMA_FRAME_NUM 504
#define AUDIO_PLAYER_OVERSAMPLE 1
#endif
#define AUDIO_PLAYER_PROGRESS_UPDATE_MS 200
#define AUDIO_PLAYER_DEFAULT_VOLUME_PERCENT 50

typedef enum {
    AUDIO_PLAYER_CMD_PLAY_PAUSE,
    AUDIO_PLAYER_CMD_NEXT,
    AUDIO_PLAYER_CMD_PREVIOUS,
} audio_player_cmd_t;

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
static uint8_t *s_raw_buf;
static uint8_t *s_out_buf;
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

    int16_t silence[512 * 2] = {0};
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
    chan_cfg.dma_desc_num = AUDIO_PLAYER_I2S_DMA_DESC_NUM;
    chan_cfg.dma_frame_num = AUDIO_PLAYER_I2S_DMA_FRAME_NUM;
    chan_cfg.auto_clear = true;

    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_i2s_tx_handle, NULL), TAG, "create I2S TX channel failed");

    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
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

static void set_decoder_info(const audio_decoder_info_t *info)
{
    state_lock();
    s_state.sample_rate = info->sample_rate;
    s_state.duration_ms = info->duration_ms;
    s_state.position_ms = 0;
    s_state.bits_per_sample = info->bits_per_sample;
    s_state.channels = info->channels;
    state_unlock();
}

static void set_position_from_bytes(uint32_t played_bytes, const audio_decoder_info_t *info)
{
    if (info->frame_size == 0 || info->sample_rate == 0) {
        return;
    }

    uint32_t played_frames = played_bytes / info->frame_size;
    uint32_t position_ms = (uint32_t)(((uint64_t)played_frames * 1000ULL) / info->sample_rate);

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

static uint32_t get_resume_offset(int track_index, const audio_decoder_info_t *info)
{
    if (s_resume_track_index != track_index || s_resume_byte_offset >= info->data_size) {
        return 0;
    }

    if (info->frame_size == 0) {
        return 0;
    }

    return s_resume_byte_offset - (s_resume_byte_offset % info->frame_size);
}

static bool is_ignored_track_entry(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return true;
    }

    return name[0] == '.' ||
           strcasecmp(name, "__MACOSX") == 0;
}

static void add_track(const char *dir, const char *name)
{
    if (is_ignored_track_entry(name)) {
        return;
    }
    if (!audio_decoder_has_supported_extension(name)) {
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

static void scan_dir_for_audio(const char *dir_path)
{
    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        return;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (is_ignored_track_entry(entry->d_name)) {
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

    scan_dir_for_audio(SD_CARD_MOUNT_POINT);
    scan_dir_for_audio(SD_CARD_MOUNT_POINT "/music");

    state_lock();
    if (s_state.track_count > 0) {
        strlcpy(s_state.track_name, file_name_from_path(s_tracks[0]), sizeof(s_state.track_name));
        snprintf(s_state.message, sizeof(s_state.message), "Found %d audio file(s)", s_state.track_count);
        s_state.status = AUDIO_PLAYER_STATUS_PAUSED;
        s_play_requested = false;
    } else {
        strlcpy(s_state.message, "No WAV/FLAC files in /sdcard or /sdcard/music", sizeof(s_state.message));
        s_state.status = AUDIO_PLAYER_STATUS_NO_TRACKS;
        s_play_requested = false;
    }
    state_unlock();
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
static int32_t decode_frame_to_s16(const uint8_t *frame,
                                   const audio_decoder_info_t *info,
                                   uint8_t volume_percent)
{
    int32_t sample;
    if (info->bits_per_sample == 8) {
        if (info->channels == 1) {
            sample = ((int32_t)frame[0] - 128) << 8;
        } else {
            sample = ((((int32_t)frame[0] + (int32_t)frame[1]) / 2) - 128) << 8;
        }
    } else {
        int16_t left = (int16_t)read_le16(frame);
        sample = left;
        if (info->channels == 2) {
            int16_t right = (int16_t)read_le16(frame + 2);
            sample = ((int32_t)left + (int32_t)right) / 2;
        }
    }

    return (sample * volume_percent) / 100;
}
#endif

#if CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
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

static size_t convert_pcm_to_i2s_stereo(const uint8_t *raw,
                                        size_t raw_len,
                                        const audio_decoder_info_t *info,
                                        uint8_t volume_percent,
                                        int16_t *out,
                                        size_t frame_cap)
{
    const size_t frame_size = info->frame_size;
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

        if (info->bits_per_sample == 8) {
            left = ((int32_t)frame[0] - 128) << 8;
            right = info->channels == 2 ? (((int32_t)frame[1] - 128) << 8) : left;
        } else {
            left = (int16_t)read_le16(frame);
            right = info->channels == 2 ? (int16_t)read_le16(frame + 2) : left;
        }

        left = (left * volume_percent) / 100;
        right = (right * volume_percent) / 100;
        out[i * 2] = clamp_s16(left);
        out[i * 2 + 1] = clamp_s16(right);
    }

    return frames * 2 * sizeof(int16_t);
}
#endif

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
static size_t convert_pcm_to_dac_oversampled(const uint8_t *raw,
                                             size_t raw_len,
                                             const audio_decoder_info_t *info,
                                             uint8_t volume_percent,
                                             uint8_t *out,
                                             size_t out_cap,
                                             int32_t *last_sample,
                                             bool *has_last_sample)
{
    const size_t frame_size = info->frame_size;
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
        int32_t sample = decode_frame_to_s16(frame, info, volume_percent);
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

typedef struct {
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
    dac_event_data_t dac_event;
    size_t dac_sample_capacity;
    int32_t last_sample;
    bool has_last_sample;
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
    size_t i2s_frame_capacity;
#endif
} audio_output_stream_t;

static void audio_output_stream_reset(audio_output_stream_t *stream)
{
    memset(stream, 0, sizeof(*stream));
#if CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
    stream->i2s_frame_capacity = AUDIO_PLAYER_OUT_BUF_SIZE / (2 * sizeof(int16_t));
#endif
}

static esp_err_t audio_output_get_read_size(audio_output_stream_t *stream,
                                            size_t frame_size,
                                            uint32_t remaining,
                                            size_t *out_read_size)
{
    if (frame_size == 0 || remaining == 0) {
        *out_read_size = 0;
        return ESP_OK;
    }

#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
    if (xQueueReceive(s_dac_event_queue, &stream->dac_event, pdMS_TO_TICKS(10)) != pdTRUE) {
        *out_read_size = 0;
        return ESP_ERR_TIMEOUT;
    }

    stream->dac_sample_capacity = dac_dma_to_sample_capacity(stream->dac_event.buf_size);
    if (stream->dac_sample_capacity > AUDIO_PLAYER_OUT_BUF_SIZE) {
        stream->dac_sample_capacity = AUDIO_PLAYER_OUT_BUF_SIZE;
    }
    size_t to_read = (stream->dac_sample_capacity / AUDIO_PLAYER_OVERSAMPLE) * frame_size;
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
    size_t to_read = stream->i2s_frame_capacity * frame_size;
#else
    size_t to_read = 0;
#endif

    if (to_read > AUDIO_PLAYER_RAW_BUF_SIZE) {
        to_read = AUDIO_PLAYER_RAW_BUF_SIZE;
    }
    if (to_read > remaining) {
        to_read = remaining;
    }
    to_read -= to_read % frame_size;
    *out_read_size = to_read;
    return ESP_OK;
}

static esp_err_t audio_output_write_pcm(audio_output_stream_t *stream,
                                        const uint8_t *raw,
                                        size_t raw_len,
                                        const audio_decoder_info_t *info)
{
#if CONFIG_AUDIO_OUTPUT_INTERNAL_DAC
    memset(s_out_buf, 128, stream->dac_sample_capacity);
    uint8_t volume_percent = get_volume_percent();
    size_t out_len = convert_pcm_to_dac_oversampled(raw,
                                                    raw_len,
                                                    info,
                                                    volume_percent,
                                                    s_out_buf,
                                                    stream->dac_sample_capacity,
                                                    &stream->last_sample,
                                                    &stream->has_last_sample);
    if (out_len == 0) {
        return ESP_OK;
    }

    size_t loaded = 0;
    esp_err_t ret = dac_continuous_write_asynchronously(s_dac_handle,
                                                        stream->dac_event.buf,
                                                        stream->dac_event.buf_size,
                                                        s_out_buf,
                                                        out_len,
                                                        &loaded);
    if (ret != ESP_OK || loaded == 0) {
        ESP_LOGE(TAG, "DAC async write failed: %s loaded=%u",
                 esp_err_to_name(ret),
                 (unsigned)loaded);
        return ret != ESP_OK ? ret : ESP_FAIL;
    }
    return ESP_OK;
#elif CONFIG_AUDIO_OUTPUT_I2S_PCM5102A
    uint8_t volume_percent = get_volume_percent();
    size_t out_len = convert_pcm_to_i2s_stereo(raw,
                                               raw_len,
                                               info,
                                               volume_percent,
                                               (int16_t *)s_out_buf,
                                               stream->i2s_frame_capacity);
    size_t total_written = 0;
    while (total_written < out_len) {
        size_t written = 0;
        esp_err_t ret = i2s_channel_write(s_i2s_tx_handle,
                                          s_out_buf + total_written,
                                          out_len - total_written,
                                          &written,
                                          portMAX_DELAY);
        if (ret != ESP_OK || written == 0) {
            ESP_LOGE(TAG, "I2S write failed: %s written=%u",
                     esp_err_to_name(ret),
                     (unsigned)written);
            return ret != ESP_OK ? ret : ESP_FAIL;
        }
        total_written += written;
    }
    return ESP_OK;
#else
    (void)stream;
    (void)raw;
    (void)raw_len;
    (void)info;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void log_resource_usage(const char *label)
{
    ESP_LOGI(TAG,
             "%s: heap free=%u min=%u audio stack hwm=%u",
             label,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

typedef struct {
    int64_t start_us;
    uint64_t read_us_total;
    uint64_t write_us_total;
    uint32_t max_read_us;
    uint32_t max_write_us;
    uint32_t chunks;
    uint32_t slow_chunks;
} audio_perf_stats_t;

static void audio_perf_stats_reset(audio_perf_stats_t *stats)
{
    memset(stats, 0, sizeof(*stats));
    stats->start_us = esp_timer_get_time();
}

static void audio_perf_stats_update(audio_perf_stats_t *stats,
                                    uint32_t audio_us,
                                    uint32_t read_us,
                                    uint32_t write_us)
{
    stats->read_us_total += read_us;
    stats->write_us_total += write_us;
    stats->chunks++;
    if (read_us > stats->max_read_us) {
        stats->max_read_us = read_us;
    }
    if (write_us > stats->max_write_us) {
        stats->max_write_us = write_us;
    }
    if (audio_us > 0 && read_us >= (audio_us * AUDIO_PLAYER_PERF_SLOW_PCT) / 100) {
        stats->slow_chunks++;
    }

    int64_t now_us = esp_timer_get_time();
    if (now_us - stats->start_us < AUDIO_PLAYER_PERF_LOG_MS * 1000LL || stats->chunks == 0) {
        return;
    }

    ESP_LOGI(TAG,
             "audio perf: chunks=%lu avg_read=%luus max_read=%luus avg_write=%luus max_write=%luus slow=%lu",
             (unsigned long)stats->chunks,
             (unsigned long)(stats->read_us_total / stats->chunks),
             (unsigned long)stats->max_read_us,
             (unsigned long)(stats->write_us_total / stats->chunks),
             (unsigned long)stats->max_write_us,
             (unsigned long)stats->slow_chunks);
    audio_perf_stats_reset(stats);
}

static esp_err_t audio_player_alloc_buffers(void)
{
    if (s_raw_buf != NULL && s_out_buf != NULL) {
        return ESP_OK;
    }

    s_raw_buf = heap_caps_malloc(AUDIO_PLAYER_RAW_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    s_out_buf = heap_caps_malloc(AUDIO_PLAYER_OUT_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_raw_buf == NULL || s_out_buf == NULL) {
        free(s_raw_buf);
        free(s_out_buf);
        s_raw_buf = NULL;
        s_out_buf = NULL;
        ESP_LOGE(TAG, "audio buffer allocation failed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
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

static void send_command(audio_player_cmd_t cmd, const char *name)
{
    if (s_cmd_queue == NULL) {
        ESP_LOGW(TAG, "drop %s command before init", name);
        return;
    }

    if (xQueueSend(s_cmd_queue, &cmd, 0) != pdTRUE) {
        ESP_LOGW(TAG, "drop %s command: queue full", name);
    }
}

static void play_current_track(void)
{
    char path[AUDIO_PLAYER_MAX_PATH_LEN];
    int track_index;
    state_lock();
    track_index = s_state.track_index;
    strlcpy(path, s_tracks[s_state.track_index], sizeof(path));
    state_unlock();

    audio_decoder_t *decoder = NULL;
    esp_err_t ret = audio_decoder_open(path, &decoder);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Open decoder failed for %s: %s", path, esp_err_to_name(ret));
        set_state(AUDIO_PLAYER_STATUS_ERROR, "Unsupported audio: WAV PCM or FLAC");
        s_play_requested = false;
        return;
    }

    const audio_decoder_info_t *info = audio_decoder_get_info(decoder);
    ret = audio_output_prepare(info->sample_rate);
    if (ret != ESP_OK) {
        audio_decoder_close(decoder);
        set_state(AUDIO_PLAYER_STATUS_ERROR, "Audio output init failed");
        s_play_requested = false;
        return;
    }

    set_decoder_info(info);
    set_state(AUDIO_PLAYER_STATUS_PLAYING, "Playing");
    log_resource_usage("play start");

    uint32_t played_bytes = get_resume_offset(track_index, info);
    uint32_t remaining = info->data_size - played_bytes;
    uint32_t last_progress_ms = 0;
    bool playback_error = false;
    audio_output_stream_t output_stream;
    audio_perf_stats_t perf_stats;
    audio_output_stream_reset(&output_stream);
    audio_perf_stats_reset(&perf_stats);

    if (played_bytes > 0) {
        if (audio_decoder_seek(decoder, played_bytes) != ESP_OK) {
            audio_output_idle_level();
            audio_decoder_close(decoder);
            clear_resume_offset();
            set_state(AUDIO_PLAYER_STATUS_ERROR, "Resume seek failed");
            s_play_requested = false;
            return;
        }
        set_position_from_bytes(played_bytes, info);
    }

    while (s_play_requested && remaining > 0) {
        if (poll_command()) {
            break;
        }

        size_t to_read = 0;
        ret = audio_output_get_read_size(&output_stream, info->frame_size, remaining, &to_read);
        if (ret == ESP_ERR_TIMEOUT) {
            continue;
        }
        if (ret != ESP_OK) {
            set_state(AUDIO_PLAYER_STATUS_ERROR, "Audio output wait failed");
            s_play_requested = false;
            playback_error = true;
            break;
        }
        if (to_read == 0) {
            break;
        }

        int64_t read_start_us = esp_timer_get_time();
        size_t read_len = audio_decoder_read(decoder, s_raw_buf, to_read);
        uint32_t read_us = (uint32_t)(esp_timer_get_time() - read_start_us);
        if (read_len == 0) {
            if (remaining > 0) {
                set_state(AUDIO_PLAYER_STATUS_ERROR, "Read audio failed");
                s_play_requested = false;
                playback_error = true;
            }
            break;
        }
        remaining -= read_len;
        played_bytes += read_len;

        int64_t write_start_us = esp_timer_get_time();
        ret = audio_output_write_pcm(&output_stream, s_raw_buf, read_len, info);
        uint32_t write_us = (uint32_t)(esp_timer_get_time() - write_start_us);
        if (ret != ESP_OK) {
            set_state(AUDIO_PLAYER_STATUS_ERROR, "Audio write failed");
            s_play_requested = false;
            playback_error = true;
            break;
        }

        uint32_t audio_us = (uint32_t)((((uint64_t)(read_len / info->frame_size)) * 1000000ULL) / info->sample_rate);
        audio_perf_stats_update(&perf_stats, audio_us, read_us, write_us);

        uint32_t position_ms = (uint32_t)(((uint64_t)(played_bytes / info->frame_size) * 1000ULL) / info->sample_rate);
        if (position_ms == 0 || position_ms - last_progress_ms >= AUDIO_PLAYER_PROGRESS_UPDATE_MS || remaining == 0) {
            set_position_from_bytes(played_bytes, info);
            last_progress_ms = position_ms;
        }
        taskYIELD();
    }

    audio_output_idle_level();

    if (s_play_requested && remaining == 0) {
        set_position_from_bytes(info->data_size, info);
        clear_resume_offset();
        select_track_delta(1);
        set_state(AUDIO_PLAYER_STATUS_PLAYING, "Next track");
    } else if (playback_error) {
        clear_resume_offset();
    } else if (!s_play_requested) {
        s_resume_track_index = track_index;
        s_resume_byte_offset = audio_decoder_get_position_bytes(decoder);
        set_position_from_bytes(s_resume_byte_offset, info);
        set_state(AUDIO_PLAYER_STATUS_PAUSED, "Paused");
    }

    audio_decoder_close(decoder);
    log_resource_usage("play end");
}

static void audio_player_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "Audio player task started on CPU%d", xPortGetCoreID());
    log_resource_usage("task start");

    if (sd_card_mount() != ESP_OK) {
        set_state(AUDIO_PLAYER_STATUS_NO_CARD, "TF card mount failed");
    } else {
        scan_tracks();
    }
    log_resource_usage("after scan");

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
            set_state(AUDIO_PLAYER_STATUS_NO_TRACKS, "No WAV/FLAC files");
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

    ESP_RETURN_ON_ERROR(audio_player_alloc_buffers(), TAG, "allocate audio buffers failed");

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
    send_command(AUDIO_PLAYER_CMD_PLAY_PAUSE, "play/pause");
}

void audio_player_next(void)
{
    send_command(AUDIO_PLAYER_CMD_NEXT, "next");
}

void audio_player_previous(void)
{
    send_command(AUDIO_PLAYER_CMD_PREVIOUS, "previous");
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
