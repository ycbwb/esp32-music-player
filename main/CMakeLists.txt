idf_component_register(
    SRCS "main.c" "ili9225.c" "app_ui.c"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_gpio esp_driver_spi esp_lcd esp_timer lvgl
)
