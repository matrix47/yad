include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/yad_dashboard.cmake)
# dashboard.json becomes C++ at build time; its pages stay in flash instead of the heap.
yad_dashboard_source(DASHBOARD_SRC "${CMAKE_CURRENT_LIST_DIR}/dashboard.json")

idf_component_register(
    SRCS
        "app_main.cpp"
        "${DASHBOARD_SRC}"
    INCLUDE_DIRS
        "."
    REQUIRES
        yad
        immich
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
