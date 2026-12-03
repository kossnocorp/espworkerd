idf_component_register(
    SRCS
        "main.c++"
        "board_id.c++"
        "wifi_portal.c++"
        "worker_store.c++"
        "admin_server.c++"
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
        spiffs
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>
    -Wno-cpp
)
