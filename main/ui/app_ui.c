#include "app_ui.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "audio_player.h"
#include "lvgl.h"
#include "st7796s.h"
#include "xpt2046.h"

#define UI_REFRESH_PERIOD_MS 500
#define FPS_REFRESH_PERIOD_MS 1000
#define UI_DEFAULT_VOLUME_PERCENT 70

#ifndef LV_FONT_SOURCE_HAN_SANS_SC_14_FULL
#define LV_FONT_SOURCE_HAN_SANS_SC_14_FULL 1
#endif

#if LV_FONT_SOURCE_HAN_SANS_SC_14_FULL
LV_FONT_DECLARE(lv_font_source_han_sans_sc_14_full);
#define UI_CJK_FONT (&lv_font_source_han_sans_sc_14_full)
#else
#define UI_CJK_FONT (&lv_font_montserrat_14)
#endif

#define UI_TEXT_FONT (&lv_font_montserrat_14)

static lv_obj_t *s_screen;
static lv_obj_t *s_title_label;
static lv_obj_t *s_track_index_label;
static lv_obj_t *s_track_label;
static lv_obj_t *s_status_label;
static lv_obj_t *s_info_label;
static lv_obj_t *s_volume_label;
static lv_obj_t *s_fps_label;
static lv_obj_t *s_flush_label;
static lv_obj_t *s_play_label;
static lv_obj_t *s_progress_bar;
static uint8_t s_ui_volume_percent = UI_DEFAULT_VOLUME_PERCENT;
static uint32_t s_last_volume_click_tick;
static int32_t s_progress_value = -1;

static void label_set_text_if_changed(lv_obj_t *label, const char *text)
{
    const char *current = lv_label_get_text(label);
    if (current == NULL || strcmp(current, text) != 0) {
        lv_label_set_text(label, text);
    }
}

static void format_time(uint32_t ms, char *buf, size_t buf_size)
{
    uint32_t total_seconds = ms / 1000U;
    snprintf(buf, buf_size, "%lu:%02lu", (unsigned long)(total_seconds / 60U), (unsigned long)(total_seconds % 60U));
}

static const char *status_text(audio_player_status_t status)
{
    switch (status) {
    case AUDIO_PLAYER_STATUS_NO_CARD:
        return "TF card not ready";
    case AUDIO_PLAYER_STATUS_NO_TRACKS:
        return "No tracks";
    case AUDIO_PLAYER_STATUS_STOPPED:
        return "Stopped";
    case AUDIO_PLAYER_STATUS_PLAYING:
        return "Playing";
    case AUDIO_PLAYER_STATUS_PAUSED:
        return "Paused";
    case AUDIO_PLAYER_STATUS_ERROR:
        return "Error";
    default:
        return "Unknown";
    }
}

static lv_obj_t *create_label(lv_obj_t *parent, const char *text, lv_color_t color, const lv_font_t *font)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(label, color, LV_PART_MAIN);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    return label;
}

static lv_obj_t *create_button(lv_obj_t *parent, const char *text, lv_event_cb_t event_cb)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, 108, 56);
    lv_obj_set_style_radius(button, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x243241), LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x2F7DD1), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(button, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(button, lv_color_hex(0x456078), LV_PART_MAIN);
    lv_obj_add_event_cb(button, event_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_text_font(label, UI_TEXT_FONT, LV_PART_MAIN);
    lv_obj_center(label);

    return button;
}

static void previous_btn_cb(lv_event_t *event)
{
    (void)event;
    audio_player_previous();
}

static void play_btn_cb(lv_event_t *event)
{
    (void)event;
    audio_player_play_pause();
}

static void next_btn_cb(lv_event_t *event)
{
    (void)event;
    audio_player_next();
}

static void volume_step(int delta)
{
    uint32_t now = lv_tick_get();
    if (now - s_last_volume_click_tick < 120U) {
        return;
    }
    s_last_volume_click_tick = now;

    int volume = (int)s_ui_volume_percent + delta;
    if (volume < 0) {
        volume = 0;
    } else if (volume > 100) {
        volume = 100;
    }

    s_ui_volume_percent = (uint8_t)volume;
    audio_player_set_volume((uint8_t)volume);
}

static void volume_down_btn_cb(lv_event_t *event)
{
    (void)event;
    volume_step(-5);
}

static void volume_up_btn_cb(lv_event_t *event)
{
    (void)event;
    volume_step(5);
}

static void ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    audio_player_state_t state;
    audio_player_get_state(&state);

    if (state.track_count > 0) {
        char track_index[32];
        snprintf(track_index, sizeof(track_index), "%02d/%02d", state.track_index + 1, state.track_count);
        label_set_text_if_changed(s_track_index_label, track_index);
        label_set_text_if_changed(s_track_label, state.track_name);
    } else {
        label_set_text_if_changed(s_track_index_label, "--/--");
        label_set_text_if_changed(s_track_label, "No audio track");
    }

    char status[128];
    snprintf(status, sizeof(status), "%s - %s", status_text(state.status), state.message);
    label_set_text_if_changed(s_status_label, status);

    if (state.sample_rate > 0) {
        char position[8];
        char duration[8];
        char info[96];
        format_time(state.position_ms, position, sizeof(position));
        format_time(state.duration_ms, duration, sizeof(duration));
        snprintf(info,
                 sizeof(info),
                 "%s/%s  %lu Hz  %u-bit  %s",
                 position,
                 duration,
                 (unsigned long)state.sample_rate,
                 state.bits_per_sample,
                 state.channels == 2 ? "stereo" : "mono");
        label_set_text_if_changed(s_info_label, info);
    } else {
        label_set_text_if_changed(s_info_label, "WAV/FLAC: PCM output, mono/stereo");
    }

    label_set_text_if_changed(s_play_label, state.status == AUDIO_PLAYER_STATUS_PLAYING ? "Pause" : "Play");
    s_ui_volume_percent = state.volume_percent;
    char volume[24];
    snprintf(volume, sizeof(volume), "Volume %u%%", state.volume_percent);
    label_set_text_if_changed(s_volume_label, volume);

    int32_t progress = 0;
    if (state.duration_ms > 0) {
        progress = (int32_t)((state.position_ms * 100U) / state.duration_ms);
        if (progress > 100U) {
            progress = 100U;
        }
    }
    if (progress != s_progress_value) {
        lv_bar_set_value(s_progress_bar, progress, LV_ANIM_OFF);
        s_progress_value = progress;
    }
}

static void fps_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    uint32_t frames = st7796s_lvgl_port_get_and_reset_frame_count();
    uint32_t flushes = st7796s_lvgl_port_get_and_reset_flush_count();
    lv_label_set_text_fmt(s_fps_label, "FPS %lu", (unsigned long)frames);
    lv_label_set_text_fmt(s_flush_label, "Flush %lu/s", (unsigned long)flushes);
}

void app_ui_create(void)
{
    xpt2046_register_lvgl_indev();

    s_screen = lv_screen_active();
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(0x101820), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(s_screen, lv_color_hex(0x1D2A34), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(s_screen, LV_GRAD_DIR_VER, LV_PART_MAIN);

    s_title_label = create_label(s_screen, "TF AUDIO PLAYER", lv_color_hex(0xF7FAFC), UI_TEXT_FONT);
    lv_obj_set_width(s_title_label, 260);
    lv_obj_align(s_title_label, LV_ALIGN_TOP_LEFT, 18, 14);

    s_fps_label = create_label(s_screen, "FPS --", lv_color_hex(0x70D6FF), UI_TEXT_FONT);
    lv_obj_align(s_fps_label, LV_ALIGN_TOP_RIGHT, -18, 14);

    s_flush_label = create_label(s_screen, "Flush --/s", lv_color_hex(0xB8E7F5), UI_TEXT_FONT);
    lv_obj_align(s_flush_label, LV_ALIGN_TOP_RIGHT, -18, 36);

    s_track_index_label = create_label(s_screen, "--/--", lv_color_hex(0xB7C6D0), UI_TEXT_FONT);
    lv_obj_set_width(s_track_index_label, 64);
    lv_obj_align(s_track_index_label, LV_ALIGN_TOP_LEFT, 24, 76);

    s_track_label = create_label(s_screen, "Scanning TF card...", lv_color_white(), UI_CJK_FONT);
    lv_label_set_long_mode(s_track_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(s_track_label, 452);
    lv_obj_align(s_track_label, LV_ALIGN_TOP_LEFT, 24, 96);

    s_status_label = create_label(s_screen, "Mounting TF card...", lv_color_hex(0xB7C6D0), UI_TEXT_FONT);
    lv_obj_set_width(s_status_label, 430);
    lv_obj_align(s_status_label, LV_ALIGN_TOP_LEFT, 24, 126);

    s_info_label = create_label(s_screen, "WAV/FLAC: PCM output, mono/stereo", lv_color_hex(0x85D5C8), UI_TEXT_FONT);
    lv_obj_set_width(s_info_label, 430);
    lv_obj_align(s_info_label, LV_ALIGN_TOP_LEFT, 24, 152);

    s_volume_label = create_label(s_screen, "Volume 70%", lv_color_hex(0xD9E4EA), UI_TEXT_FONT);
    lv_obj_set_width(s_volume_label, 116);
    lv_obj_align(s_volume_label, LV_ALIGN_TOP_LEFT, 24, 176);

    lv_obj_t *volume_down = create_button(s_screen, "Vol-", volume_down_btn_cb);
    lv_obj_set_size(volume_down, 72, 30);
    lv_obj_align(volume_down, LV_ALIGN_TOP_LEFT, 170, 168);

    lv_obj_t *volume_up = create_button(s_screen, "Vol+", volume_up_btn_cb);
    lv_obj_set_size(volume_up, 72, 30);
    lv_obj_align(volume_up, LV_ALIGN_TOP_LEFT, 258, 168);

    s_progress_bar = lv_bar_create(s_screen);
    lv_obj_set_size(s_progress_bar, 432, 16);
    lv_obj_align(s_progress_bar, LV_ALIGN_TOP_LEFT, 24, 212);
    lv_bar_set_range(s_progress_bar, 0, 100);
    lv_bar_set_value(s_progress_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_progress_bar, 8, LV_PART_MAIN);
    lv_obj_set_style_radius(s_progress_bar, 8, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_progress_bar, lv_color_hex(0x243241), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_progress_bar, lv_color_hex(0x25C2A0), LV_PART_INDICATOR);

    lv_obj_t *controls = lv_obj_create(s_screen);
    lv_obj_set_size(controls, 376, 70);
    lv_obj_align(controls, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_clear_flag(controls, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(controls, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(controls, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(controls, 0, LV_PART_MAIN);

    lv_obj_t *prev = create_button(controls, "Prev", previous_btn_cb);
    lv_obj_align(prev, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *play = create_button(controls, "Play", play_btn_cb);
    lv_obj_align(play, LV_ALIGN_CENTER, 0, 0);
    s_play_label = lv_obj_get_child(play, 0);

    lv_obj_t *next = create_button(controls, "Next", next_btn_cb);
    lv_obj_align(next, LV_ALIGN_RIGHT_MID, 0, 0);

    lv_timer_create(ui_timer_cb, UI_REFRESH_PERIOD_MS, NULL);
    lv_timer_create(fps_timer_cb, FPS_REFRESH_PERIOD_MS, NULL);
    ui_timer_cb(NULL);
}
