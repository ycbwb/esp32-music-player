#pragma once

#include "esp_err.h"

#define ILI9225_H_RES 176
#define ILI9225_V_RES 220

esp_err_t ili9225_lvgl_port_init(void);
esp_err_t ili9225_lvgl_port_start(void);
