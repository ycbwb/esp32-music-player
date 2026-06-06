idf_component_register(
    SRCS
        "app/main.c"
        "audio/audio_player.c"
        "audio/audio_decoder.c"
        "display/st7796s.c"
        "storage/sd_card.c"
        "touch/xpt2046.c"
        "ui/app_ui.c"
    INCLUDE_DIRS
        "audio"
        "board"
        "display"
        "storage"
        "touch"
        "ui"
    REQUIRES esp_driver_gpio esp_driver_spi esp_lcd esp_timer lvgl fatfs sdmmc esp_driver_sdspi esp_driver_dac esp_driver_i2s
)
