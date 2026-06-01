#include "ili9225.h"

#include <stdint.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#define LCD_HOST SPI2_HOST

#define LCD_PIXEL_CLOCK_HZ (10 * 1000 * 1000)
#define LCD_DRAW_LINES 40

#define PIN_NUM_LCD_SCLK 14
#define PIN_NUM_LCD_MOSI 13
#define PIN_NUM_LCD_MISO -1
#define PIN_NUM_LCD_CS 15
#define PIN_NUM_LCD_DC 2
#define PIN_NUM_LCD_RST 4
#define PIN_NUM_LCD_BL 21

#define ILI9225_DRIVER_OUTPUT_CTRL 0x01
#define ILI9225_LCD_AC_DRIVING_CTRL 0x02
#define ILI9225_ENTRY_MODE 0x03
#define ILI9225_DISP_CTRL1 0x07
#define ILI9225_BLANK_PERIOD_CTRL1 0x08
#define ILI9225_FRAME_CYCLE_CTRL 0x0B
#define ILI9225_INTERFACE_CTRL 0x0C
#define ILI9225_OSC_CTRL 0x0F
#define ILI9225_POWER_CTRL1 0x10
#define ILI9225_POWER_CTRL2 0x11
#define ILI9225_POWER_CTRL3 0x12
#define ILI9225_POWER_CTRL4 0x13
#define ILI9225_POWER_CTRL5 0x14
#define ILI9225_RAM_ADDR_SET1 0x20
#define ILI9225_RAM_ADDR_SET2 0x21
#define ILI9225_GRAM_DATA_REG 0x22
#define ILI9225_GATE_SCAN_CTRL 0x30
#define ILI9225_VERTICAL_SCROLL_CTRL1 0x31
#define ILI9225_VERTICAL_SCROLL_CTRL2 0x32
#define ILI9225_VERTICAL_SCROLL_CTRL3 0x33
#define ILI9225_PARTIAL_DRIVING_POS1 0x34
#define ILI9225_PARTIAL_DRIVING_POS2 0x35
#define ILI9225_HORIZONTAL_WINDOW_ADDR1 0x36
#define ILI9225_HORIZONTAL_WINDOW_ADDR2 0x37
#define ILI9225_VERTICAL_WINDOW_ADDR1 0x38
#define ILI9225_VERTICAL_WINDOW_ADDR2 0x39
#define ILI9225_GAMMA_CTRL1 0x50
#define ILI9225_GAMMA_CTRL2 0x51
#define ILI9225_GAMMA_CTRL3 0x52
#define ILI9225_GAMMA_CTRL4 0x53
#define ILI9225_GAMMA_CTRL5 0x54
#define ILI9225_GAMMA_CTRL6 0x55
#define ILI9225_GAMMA_CTRL7 0x56
#define ILI9225_GAMMA_CTRL8 0x57
#define ILI9225_GAMMA_CTRL9 0x58
#define ILI9225_GAMMA_CTRL10 0x59

static const char *TAG = "ili9225";
static esp_lcd_panel_io_handle_t s_io_handle;

static esp_err_t ili9225_write_reg(uint16_t reg, uint16_t data)
{
    uint16_t param = data;
    return esp_lcd_panel_io_tx_param(s_io_handle, reg, &param, sizeof(param));
}

static esp_err_t ili9225_reset(void)
{
    if (PIN_NUM_LCD_RST < 0) {
        return ESP_OK;
    }

    gpio_config_t rst_config = {
        .pin_bit_mask = 1ULL << PIN_NUM_LCD_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_config), TAG, "configure reset gpio failed");

    gpio_set_level(PIN_NUM_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_NUM_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    return ESP_OK;
}

static esp_err_t ili9225_init(void)
{
    ESP_RETURN_ON_ERROR(ili9225_reset(), TAG, "reset failed");

    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL1, 0x0000), TAG, "power ctrl1 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL2, 0x0000), TAG, "power ctrl2 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL3, 0x0000), TAG, "power ctrl3 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL4, 0x0000), TAG, "power ctrl4 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL5, 0x0000), TAG, "power ctrl5 failed");
    vTaskDelay(pdMS_TO_TICKS(40));

    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL2, 0x0018), TAG, "power ctrl2 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL3, 0x6121), TAG, "power ctrl3 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL4, 0x006F), TAG, "power ctrl4 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL5, 0x495F), TAG, "power ctrl5 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL1, 0x0800), TAG, "power ctrl1 failed");
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_POWER_CTRL2, 0x103B), TAG, "power ctrl2 failed");
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_DRIVER_OUTPUT_CTRL, 0x011C), TAG, "driver output failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_LCD_AC_DRIVING_CTRL, 0x0100), TAG, "ac driving failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_ENTRY_MODE, 0x1030), TAG, "entry mode failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_DISP_CTRL1, 0x0000), TAG, "display off failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_BLANK_PERIOD_CTRL1, 0x0808), TAG, "blank period failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_FRAME_CYCLE_CTRL, 0x1100), TAG, "frame cycle failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_INTERFACE_CTRL, 0x0000), TAG, "interface failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_OSC_CTRL, 0x0D01), TAG, "osc ctrl failed");

    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL1, 0x0000), TAG, "gamma1 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL2, 0x0808), TAG, "gamma2 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL3, 0x080A), TAG, "gamma3 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL4, 0x000A), TAG, "gamma4 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL5, 0x0A08), TAG, "gamma5 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL6, 0x0808), TAG, "gamma6 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL7, 0x0000), TAG, "gamma7 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL8, 0x0A00), TAG, "gamma8 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL9, 0x0710), TAG, "gamma9 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GAMMA_CTRL10, 0x0710), TAG, "gamma10 failed");

    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_GATE_SCAN_CTRL, 0x0000), TAG, "gate scan failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_SCROLL_CTRL1, 0x00DB), TAG, "scroll1 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_SCROLL_CTRL2, 0x0000), TAG, "scroll2 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_SCROLL_CTRL3, 0x0000), TAG, "scroll3 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_PARTIAL_DRIVING_POS1, 0x00DB), TAG, "partial1 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_PARTIAL_DRIVING_POS2, 0x0000), TAG, "partial2 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR1, ILI9225_H_RES - 1), TAG, "hwin1 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR2, 0x0000), TAG, "hwin2 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR1, ILI9225_V_RES - 1), TAG, "vwin1 failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR2, 0x0000), TAG, "vwin2 failed");

    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_DISP_CTRL1, 0x1017), TAG, "display on failed");
    vTaskDelay(pdMS_TO_TICKS(50));

    return ESP_OK;
}

static esp_err_t ili9225_set_window(int x_start, int y_start, int x_end, int y_end)
{
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR1, x_end), TAG, "set h end failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_HORIZONTAL_WINDOW_ADDR2, x_start), TAG, "set h start failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR1, y_end), TAG, "set v end failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_VERTICAL_WINDOW_ADDR2, y_start), TAG, "set v start failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_RAM_ADDR_SET1, x_start), TAG, "set ram x failed");
    ESP_RETURN_ON_ERROR(ili9225_write_reg(ILI9225_RAM_ADDR_SET2, y_start), TAG, "set ram y failed");

    return ESP_OK;
}

static bool lvgl_flush_ready_cb(esp_lcd_panel_io_handle_t panel_io,
                                esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    lv_display_flush_ready((lv_display_t *)user_ctx);
    return false;
}

static void lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map)
{
    const int x_start = area->x1;
    const int y_start = area->y1;
    const int x_end = area->x2;
    const int y_end = area->y2;
    const size_t color_size = (size_t)(x_end - x_start + 1) * (y_end - y_start + 1) * sizeof(uint16_t);

    if (ili9225_set_window(x_start, y_start, x_end, y_end) != ESP_OK ||
        esp_lcd_panel_io_tx_color(s_io_handle, ILI9225_GRAM_DATA_REG, px_map, color_size) != ESP_OK) {
        lv_display_flush_ready(display);
    }
}

static void lvgl_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(2);
}

static void lvgl_task(void *arg)
{
    (void)arg;

    while (true) {
        uint32_t delay_ms = lv_timer_handler();
        if (delay_ms > 20) {
            delay_ms = 20;
        } else if (delay_ms < 1) {
            delay_ms = 1;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

static esp_err_t init_backlight(void)
{
    if (PIN_NUM_LCD_BL < 0) {
        return ESP_OK;
    }

    gpio_config_t bl_config = {
        .pin_bit_mask = 1ULL << PIN_NUM_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&bl_config), TAG, "configure backlight gpio failed");
    gpio_set_level(PIN_NUM_LCD_BL, 1);

    return ESP_OK;
}

esp_err_t ili9225_lvgl_port_init(void)
{
    ESP_LOGI(TAG, "Initialize SPI bus");
    spi_bus_config_t bus_config = {
        .sclk_io_num = PIN_NUM_LCD_SCLK,
        .mosi_io_num = PIN_NUM_LCD_MOSI,
        .miso_io_num = PIN_NUM_LCD_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = ILI9225_H_RES * LCD_DRAW_LINES * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_config, SPI_DMA_CH_AUTO), TAG, "spi bus init failed");

    ESP_LOGI(TAG, "Create LCD panel IO");
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = PIN_NUM_LCD_CS,
        .dc_gpio_num = PIN_NUM_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 16,
        .lcd_param_bits = 16,
    };
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &s_io_handle),
        TAG,
        "new panel io failed");

    ESP_LOGI(TAG, "Initialize ILI9225");
    ESP_RETURN_ON_ERROR(ili9225_init(), TAG, "ili9225 init failed");
    ESP_RETURN_ON_ERROR(init_backlight(), TAG, "backlight init failed");

    ESP_LOGI(TAG, "Initialize LVGL");
    lv_init();

    const size_t draw_buf_size = ILI9225_H_RES * LCD_DRAW_LINES * sizeof(lv_color16_t);
    void *buf1 = heap_caps_malloc(draw_buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    void *buf2 = heap_caps_malloc(draw_buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(buf1 && buf2, ESP_ERR_NO_MEM, TAG, "draw buffer allocation failed");

    lv_display_t *display = lv_display_create(ILI9225_H_RES, ILI9225_V_RES);
    ESP_RETURN_ON_FALSE(display, ESP_ERR_NO_MEM, TAG, "display allocation failed");

    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565_SWAPPED);
    lv_display_set_flush_cb(display, lvgl_flush_cb);
    lv_display_set_buffers(display, buf1, buf2, draw_buf_size, LV_DISPLAY_RENDER_MODE_PARTIAL);

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = lvgl_flush_ready_cb,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_register_event_callbacks(s_io_handle, &cbs, display), TAG, "register callback failed");

    const esp_timer_create_args_t lvgl_tick_timer_args = {
        .callback = lvgl_tick_cb,
        .name = "lvgl_tick",
    };
    esp_timer_handle_t lvgl_tick_timer = NULL;
    ESP_RETURN_ON_ERROR(esp_timer_create(&lvgl_tick_timer_args, &lvgl_tick_timer), TAG, "create tick timer failed");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(lvgl_tick_timer, 2 * 1000), TAG, "start tick timer failed");

    return ESP_OK;
}

esp_err_t ili9225_lvgl_port_start(void)
{
    BaseType_t created = xTaskCreate(lvgl_task, "lvgl", 4096, NULL, 5, NULL);
    return created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
