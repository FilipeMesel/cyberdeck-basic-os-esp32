idf_component_register(
    SRCS "main.c" "ui.c"
    INCLUDE_DIRS "."
    REQUIRES driver esp_lcd esp_lvgl_port esp_lcd_ili9341 esp_lcd_touch_xpt2046
    PRIV_REQUIRES esp_driver_gpio esp_driver_ledc esp_wifi esp_netif nvs_flash esp_event
)
