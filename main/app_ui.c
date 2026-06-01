#include "app_ui.h"

#include "lvgl.h"

void app_ui_create(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x102030), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(screen, lv_color_hex(0x204860), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(screen, LV_GRAD_DIR_VER, LV_PART_MAIN);

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "ILI9225 LVGL");
    lv_obj_set_style_text_color(title, lv_color_white(), LV_PART_MAIN);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, LV_PART_MAIN);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 18);

    lv_obj_t *bar = lv_bar_create(screen);
    lv_obj_set_size(bar, 130, 16);
    lv_obj_align(bar, LV_ALIGN_CENTER, 0, -8);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, 72, LV_ANIM_OFF);

    lv_obj_t *status = lv_label_create(screen);
    lv_label_set_text(status, "ESP32 SPI2 176x220");
    lv_obj_set_style_text_color(status, lv_color_hex(0xD8F3FF), LV_PART_MAIN);
    lv_obj_align(status, LV_ALIGN_CENTER, 0, 28);

    lv_obj_t *hint = lv_label_create(screen);
    lv_label_set_text(hint, "SCLK14 MOSI13 CS15");
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9BC7D8), LV_PART_MAIN);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -18);
}
