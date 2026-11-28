idf_component_register(
    SRCS
        "app_main.cpp"
    INCLUDE_DIRS
        "."
    EMBED_TXTFILES
        "dashboard.json"
    REQUIRES
        yad
        nvs_flash
        esp_wifi
        esp_netif
        esp_event
        esp_driver_spi
        esp_driver_i2c
        esp_driver_gpio
        esp_driver_ledc
        esp_lcd
        esp_timer
)

target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_17)
