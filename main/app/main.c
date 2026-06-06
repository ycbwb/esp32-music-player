#include "app_ui.h"
#include "audio_player.h"
#include "esp_err.h"
#include "esp_log.h"
#include "st7796s.h"

static const char *TAG = "app";

void app_main(void)
{
    ESP_LOGI(TAG, "Start music player demo");
    ESP_ERROR_CHECK(st7796s_lvgl_port_init());
    ESP_ERROR_CHECK(audio_player_init());
    app_ui_create();
    ESP_ERROR_CHECK(st7796s_lvgl_port_start());
}
