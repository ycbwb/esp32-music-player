#pragma once

#include <stdint.h>

#include "esp_err.h"

#define ST7796S_H_RES 480
#define ST7796S_V_RES 320

esp_err_t st7796s_lvgl_port_init(void);
esp_err_t st7796s_lvgl_port_start(void);
uint32_t st7796s_lvgl_port_get_and_reset_flush_count(void);
uint32_t st7796s_lvgl_port_get_and_reset_frame_count(void);
