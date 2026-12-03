idf_component_register(
    SRCS
        "main.c++"
        "wifi_portal.c++"
    REQUIRES
        workerd
        esp_eth
        esp_wifi
        esp_event
        esp_netif
        esp_http_server
        esp_driver_gpio
        json
        nvs_flash
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>
    -Wno-cpp
)
