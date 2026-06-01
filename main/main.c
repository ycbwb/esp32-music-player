#include "app_ui.h"
#include "esp_err.h"
#include "esp_log.h"
#include "ili9225.h"

static const char *TAG = "app";

void app_main(void)
{
    ESP_LOGI(TAG, "Start display demo");
    ESP_ERROR_CHECK(ili9225_lvgl_port_init());
    app_ui_create();
    ESP_ERROR_CHECK(ili9225_lvgl_port_start());
}
