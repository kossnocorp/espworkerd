idf_component_register(
    SRCS
        "main.c++"
    REQUIRES
        workerd
        esp_eth
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>
    -Wno-cpp
)
