#pragma once

#include "esp_err.h"
#include "lvgl.h"

typedef struct {
    bool pressed;
    bool irq_low;
    uint16_t raw_x;
    uint16_t raw_y;
    uint16_t z1;
    uint16_t z2;
    int16_t x;
    int16_t y;
    uint32_t sample_count;
} xpt2046_debug_t;

esp_err_t xpt2046_init(void);
lv_indev_t *xpt2046_register_lvgl_indev(void);
void xpt2046_get_debug(xpt2046_debug_t *debug);
