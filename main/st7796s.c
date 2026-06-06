#include "st7796s.h"

#include <stdatomic.h>
#include <stdint.h>

#include "board_pins.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_types.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "sdkconfig.h"

#define LCD_HOST SPI2_HOST

#define LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)
#define LCD_DRAW_LINES 20
#define LCD_SPI_QUEUE_DEPTH 10
#define LVGL_TASK_STACK_SIZE 8192
#define LVGL_TASK_PRIORITY 5
#define LVGL_FLUSH_WAIT_TIMEOUT_MS 500

#if CONFIG_FREERTOS_UNICORE
#define LVGL_TASK_CORE 0
#else
#define LVGL_TASK_CORE 1
#endif

#define PIN_NUM_LCD_SCLK BOARD_LCD_SCLK_GPIO
#define PIN_NUM_LCD_MOSI BOARD_LCD_MOSI_GPIO
#define PIN_NUM_LCD_MISO BOARD_LCD_MISO_GPIO
#define PIN_NUM_LCD_CS BOARD_LCD_CS_GPIO
#define PIN_NUM_LCD_DC BOARD_LCD_DC_GPIO
#define PIN_NUM_LCD_RST -1
#define PIN_NUM_LCD_BL BOARD_LCD_BL_GPIO
#define LCD_BL_ON_LEVEL 1

#define ST7796S_CMD_SWRESET 0x01
#define ST7796S_CMD_SLPOUT 0x11
#define ST7796S_CMD_NORON 0x13
#define ST7796S_CMD_INVOFF 0x20
#define ST7796S_CMD_INVON 0x21
#define ST7796S_CMD_DISPON 0x29
#define ST7796S_CMD_CASET 0x2A
#define ST7796S_CMD_RASET 0x2B
#define ST7796S_CMD_RAMWR 0x2C
#define ST7796S_CMD_MADCTL 0x36
#define ST7796S_CMD_COLMOD 0x3A

#define ST7796S_MADCTL_BGR 0x08
#define ST7796S_MADCTL_MV 0x20
#define ST7796S_MADCTL_MX 0x40
#define ST7796S_MADCTL_MY 0x80
#define ST7796S_MADCTL_LANDSCAPE (ST7796S_MADCTL_MV | ST7796S_MADCTL_MX | ST7796S_MADCTL_MY | ST7796S_MADCTL_BGR)

static const char *TAG = "st7796s";
static esp_lcd_panel_io_handle_t s_io_handle;
static SemaphoreHandle_t s_flush_sem;
static atomic_uint s_flush_count;
static atomic_uint s_frame_count;

typedef struct {
    uint8_t cmd;
    const uint8_t *data;
    size_t data_len;
    uint32_t delay_ms;
} st7796s_init_cmd_t;

static esp_err_t st7796s_write_cmd(uint8_t cmd)
{
    return esp_lcd_panel_io_tx_param(s_io_handle, cmd, NULL, 0);
}

static esp_err_t st7796s_write_param(uint8_t cmd, const uint8_t *data, size_t data_len)
{
    return esp_lcd_panel_io_tx_param(s_io_handle, cmd, data, data_len);
}

static esp_err_t st7796s_reset(void)
{
#if PIN_NUM_LCD_RST >= 0
    gpio_config_t rst_config = {
        .pin_bit_mask = 1ULL << PIN_NUM_LCD_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_config), TAG, "configure reset gpio failed");

    gpio_set_level(PIN_NUM_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_NUM_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    return ESP_OK;
#else
    vTaskDelay(pdMS_TO_TICKS(120));
    return ESP_OK;
#endif
}

static esp_err_t st7796s_init(void)
{
    ESP_RETURN_ON_ERROR(st7796s_reset(), TAG, "reset failed");
    ESP_RETURN_ON_ERROR(st7796s_write_cmd(ST7796S_CMD_SWRESET), TAG, "software reset failed");
    vTaskDelay(pdMS_TO_TICKS(120));

    const uint8_t madctl[] = {ST7796S_MADCTL_LANDSCAPE};
    const uint8_t colmod[] = {0x55};
    const st7796s_init_cmd_t init_cmds[] = {
        {ST7796S_CMD_SLPOUT, NULL, 0, 120},
        {ST7796S_CMD_COLMOD, colmod, sizeof(colmod), 10},
        {ST7796S_CMD_MADCTL, madctl, sizeof(madctl), 10},
        {ST7796S_CMD_INVON, NULL, 0, 10},
        {ST7796S_CMD_NORON, NULL, 0, 10},
        {ST7796S_CMD_DISPON, NULL, 0, 120},
    };

    for (size_t i = 0; i < sizeof(init_cmds) / sizeof(init_cmds[0]); i++) {
        const st7796s_init_cmd_t *init_cmd = &init_cmds[i];
        if (init_cmd->data_len > 0) {
            ESP_RETURN_ON_ERROR(
                st7796s_write_param(init_cmd->cmd, init_cmd->data, init_cmd->data_len),
                TAG,
                "write init param 0x%02x failed",
                init_cmd->cmd);
        } else {
            ESP_RETURN_ON_ERROR(st7796s_write_cmd(init_cmd->cmd), TAG, "write init cmd 0x%02x failed", init_cmd->cmd);
        }

        if (init_cmd->delay_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(init_cmd->delay_ms));
        }
    }

    return ESP_OK;
}

static esp_err_t st7796s_set_window(int x_start, int y_start, int x_end, int y_end)
{
    uint8_t col_data[] = {
        (uint8_t)(x_start >> 8),
        (uint8_t)(x_start & 0xFF),
        (uint8_t)(x_end >> 8),
        (uint8_t)(x_end & 0xFF),
    };
    uint8_t row_data[] = {
        (uint8_t)(y_start >> 8),
        (uint8_t)(y_start & 0xFF),
        (uint8_t)(y_end >> 8),
        (uint8_t)(y_end & 0xFF),
    };

    ESP_RETURN_ON_ERROR(st7796s_write_param(ST7796S_CMD_CASET, col_data, sizeof(col_data)), TAG, "set column failed");
    ESP_RETURN_ON_ERROR(st7796s_write_param(ST7796S_CMD_RASET, row_data, sizeof(row_data)), TAG, "set row failed");

    return ESP_OK;
}

static bool lvgl_flush_ready_cb(esp_lcd_panel_io_handle_t panel_io,
                                esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;

    BaseType_t need_yield = pdFALSE;
    atomic_fetch_add(&s_flush_count, 1);
    if (s_flush_sem != NULL) {
        xSemaphoreGiveFromISR(s_flush_sem, &need_yield);
    }
    return need_yield == pdTRUE;
}

uint32_t st7796s_lvgl_port_get_and_reset_flush_count(void)
{
    return atomic_exchange(&s_flush_count, 0);
}

uint32_t st7796s_lvgl_port_get_and_reset_frame_count(void)
{
    return atomic_exchange(&s_frame_count, 0);
}

static void lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map)
{
    const int x_start = area->x1;
    const int y_start = area->y1;
    const int x_end = area->x2;
    const int y_end = area->y2;
    const size_t color_size = (size_t)(x_end - x_start + 1) * (y_end - y_start + 1) * sizeof(uint16_t);

    if (lv_display_flush_is_last(display)) {
        atomic_fetch_add(&s_frame_count, 1);
    }

    if (st7796s_set_window(x_start, y_start, x_end, y_end) != ESP_OK ||
        esp_lcd_panel_io_tx_color(s_io_handle, ST7796S_CMD_RAMWR, px_map, color_size) != ESP_OK) {
        lv_display_flush_ready(display);
        if (s_flush_sem != NULL) {
            xSemaphoreGive(s_flush_sem);
        }
    }
}

static void lvgl_flush_wait_cb(lv_display_t *display)
{
    (void)display;

    if (s_flush_sem != NULL) {
        if (xSemaphoreTake(s_flush_sem, pdMS_TO_TICKS(LVGL_FLUSH_WAIT_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGW(TAG, "LVGL flush wait timeout");
        }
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

    ESP_LOGI(TAG, "LVGL task started on CPU%d", xPortGetCoreID());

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
#if PIN_NUM_LCD_BL >= 0
    gpio_config_t bl_config = {
        .pin_bit_mask = 1ULL << PIN_NUM_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&bl_config), TAG, "configure backlight gpio failed");
    gpio_set_level(PIN_NUM_LCD_BL, LCD_BL_ON_LEVEL);

    return ESP_OK;
#else
    return ESP_OK;
#endif
}

esp_err_t st7796s_lvgl_port_init(void)
{
    ESP_LOGI(TAG, "Initialize SPI bus");
    spi_bus_config_t bus_config = {
        .sclk_io_num = PIN_NUM_LCD_SCLK,
        .mosi_io_num = PIN_NUM_LCD_MOSI,
        .miso_io_num = PIN_NUM_LCD_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = ST7796S_H_RES * LCD_DRAW_LINES * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus_config, SPI_DMA_CH_AUTO), TAG, "spi bus init failed");

    ESP_LOGI(TAG, "Create LCD panel IO");
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = PIN_NUM_LCD_CS,
        .dc_gpio_num = PIN_NUM_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = LCD_SPI_QUEUE_DEPTH,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(
        esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &s_io_handle),
        TAG,
        "new panel io failed");

    ESP_LOGI(TAG, "Initialize ST7796S");
    ESP_RETURN_ON_ERROR(st7796s_init(), TAG, "st7796s init failed");
    ESP_RETURN_ON_ERROR(init_backlight(), TAG, "backlight init failed");

    ESP_LOGI(TAG, "Initialize LVGL");
    lv_init();
    s_flush_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_flush_sem != NULL, ESP_ERR_NO_MEM, TAG, "flush semaphore allocation failed");

    const size_t draw_buf_size = ST7796S_H_RES * LCD_DRAW_LINES * sizeof(lv_color16_t);
    void *buf1 = heap_caps_malloc(draw_buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    void *buf2 = heap_caps_malloc(draw_buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(buf1 && buf2, ESP_ERR_NO_MEM, TAG, "draw buffer allocation failed");

    lv_display_t *display = lv_display_create(ST7796S_H_RES, ST7796S_V_RES);
    ESP_RETURN_ON_FALSE(display, ESP_ERR_NO_MEM, TAG, "display allocation failed");

    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565_SWAPPED);
    lv_display_set_flush_cb(display, lvgl_flush_cb);
    lv_display_set_flush_wait_cb(display, lvgl_flush_wait_cb);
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

esp_err_t st7796s_lvgl_port_start(void)
{
    BaseType_t created = xTaskCreatePinnedToCore(lvgl_task,
                                                 "lvgl",
                                                 LVGL_TASK_STACK_SIZE,
                                                 NULL,
                                                 LVGL_TASK_PRIORITY,
                                                 NULL,
                                                 LVGL_TASK_CORE);
    return created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
