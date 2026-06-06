idf_component_register(
    SRCS "app_ui.c" "xpt2046.c" "audio_player.c" "sd_card.c" "st7796s.c" "main.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_gpio esp_driver_spi esp_lcd esp_timer lvgl fatfs sdmmc esp_driver_sdspi esp_driver_dac
)
