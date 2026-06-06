#include "xpt2046.h"

#include <stdbool.h>
#include <stdint.h>

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "st7796s.h"

#define XPT2046_SPI_HOST SPI2_HOST
#define XPT2046_SPI_CLOCK_HZ (1 * 1000 * 1000)
#define XPT2046_READ_PERIOD_MS 50
#define XPT2046_CMD_READ_X 0xD0
#define XPT2046_CMD_READ_Y 0x90
#define XPT2046_RAW_X_MIN 300
#define XPT2046_RAW_X_MAX 3800
#define XPT2046_RAW_Y_MIN 300
#define XPT2046_RAW_Y_MAX 3800

static const char *TAG = "xpt2046";
static bool s_initialized;
static lv_indev_t *s_indev;
static spi_device_handle_t s_spi;
static lv_point_t s_last_point;
static xpt2046_debug_t s_debug;

static int clamp_i32(int value, int min, int max)
{
    if (value < min) {
        return min;
    }
    if (value > max) {
        return max;
    }
    return value;
}

static int map_i32(int value, int in_min, int in_max, int out_min, int out_max)
{
    value = clamp_i32(value, in_min < in_max ? in_min : in_max, in_min < in_max ? in_max : in_min);
    return out_min + (value - in_min) * (out_max - out_min) / (in_max - in_min);
}

static uint16_t xpt2046_transfer(uint8_t command)
{
    spi_transaction_t transaction = {
        .flags = SPI_TRANS_USE_TXDATA | SPI_TRANS_USE_RXDATA,
        .length = 24,
        .tx_data = {command, 0x00, 0x00},
    };

    esp_err_t ret = spi_device_polling_transmit(s_spi, &transaction);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "touch SPI transfer failed: %s", esp_err_to_name(ret));
        return 0;
    }

    uint16_t value = ((uint16_t)transaction.rx_data[1] << 8) | transaction.rx_data[2];
    return (value >> 3) & 0x0FFF;
}

static bool raw_value_is_valid(uint16_t raw_x, uint16_t raw_y)
{
    return raw_x >= 100 && raw_x <= 4000 &&
           raw_y >= 100 && raw_y <= 4000;
}

static void xpt2046_read_raw(uint16_t *raw_x, uint16_t *raw_y, uint16_t *z1, uint16_t *z2)
{
    *raw_x = xpt2046_transfer(XPT2046_CMD_READ_X);
    *raw_y = xpt2046_transfer(XPT2046_CMD_READ_Y);
    *z1 = 0;
    *z2 = 0;
}

static void xpt2046_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    bool irq_low = gpio_get_level(BOARD_TOUCH_IRQ_GPIO) == 0;
    if (!irq_low) {
        s_debug.pressed = false;
        s_debug.irq_low = false;
        s_debug.sample_count++;
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = s_last_point;
        return;
    }

    uint16_t raw_x = 0;
    uint16_t raw_y = 0;
    uint16_t z1 = 0;
    uint16_t z2 = 0;
    xpt2046_read_raw(&raw_x, &raw_y, &z1, &z2);

    bool pressed = raw_value_is_valid(raw_x, raw_y);
    if (!pressed) {
        s_debug.pressed = false;
        s_debug.irq_low = irq_low;
        s_debug.raw_x = raw_x;
        s_debug.raw_y = raw_y;
        s_debug.z1 = z1;
        s_debug.z2 = z2;
        s_debug.sample_count++;
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = s_last_point;
        return;
    }

    int x = map_i32(raw_y, XPT2046_RAW_Y_MIN, XPT2046_RAW_Y_MAX, 0, ST7796S_H_RES - 1);
    int y = map_i32(raw_x, XPT2046_RAW_X_MAX, XPT2046_RAW_X_MIN, 0, ST7796S_V_RES - 1);

    s_last_point.x = x;
    s_last_point.y = y;
    s_debug.pressed = true;
    s_debug.irq_low = irq_low;
    s_debug.raw_x = raw_x;
    s_debug.raw_y = raw_y;
    s_debug.z1 = z1;
    s_debug.z2 = z2;
    s_debug.x = x;
    s_debug.y = y;
    s_debug.sample_count++;
    data->point = s_last_point;
    data->state = LV_INDEV_STATE_PRESSED;
}

esp_err_t xpt2046_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    const gpio_config_t input_cfg = {
        .pin_bit_mask = 1ULL << BOARD_TOUCH_IRQ_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&input_cfg), TAG, "configure touch input GPIO failed");

    const spi_device_interface_config_t device_cfg = {
        .clock_speed_hz = XPT2046_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = BOARD_TOUCH_CS_GPIO,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(XPT2046_SPI_HOST, &device_cfg, &s_spi), TAG, "add touch SPI device failed");

    s_initialized = true;
    ESP_LOGI(TAG,
             "XPT2046 touch initialized on shared SPI: CLK=%d MOSI=%d MISO=%d CS=%d IRQ=%d",
             BOARD_TOUCH_CLK_GPIO,
             BOARD_TOUCH_MOSI_GPIO,
             BOARD_TOUCH_MISO_GPIO,
             BOARD_TOUCH_CS_GPIO,
             BOARD_TOUCH_IRQ_GPIO);
    return ESP_OK;
}

lv_indev_t *xpt2046_register_lvgl_indev(void)
{
    if (xpt2046_init() != ESP_OK) {
        return NULL;
    }
    if (s_indev != NULL) {
        return s_indev;
    }

    s_indev = lv_indev_create();
    if (s_indev == NULL) {
        return NULL;
    }
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, xpt2046_read_cb);
    lv_timer_t *read_timer = lv_indev_get_read_timer(s_indev);
    if (read_timer != NULL) {
        lv_timer_set_period(read_timer, XPT2046_READ_PERIOD_MS);
    }
    return s_indev;
}

void xpt2046_get_debug(xpt2046_debug_t *debug)
{
    if (debug == NULL) {
        return;
    }
    *debug = s_debug;
}
