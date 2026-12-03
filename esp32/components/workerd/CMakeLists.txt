set(WORKERD_SRC "${CMAKE_CURRENT_LIST_DIR}/../../../src")
set(GEN_DIR "${CMAKE_CURRENT_LIST_DIR}/../../generated")

idf_component_register(
    SRCS
        # Generated Cap'n Proto schemas from real workerd .capnp files
        "${GEN_DIR}/workerd/io/compatibility-date.capnp.c++"
        "${GEN_DIR}/workerd/io/outcome.capnp.c++"
        # Precompiled QuickJS-NG bytecode from real upstream src/per_isolate/ webstreams
        "${GEN_DIR}/per_isolate/webstreams-bundle.c++"
        # Real workerd JSG + QuickJS-NG backend
        "${WORKERD_SRC}/workerd/jsg/exception.c++"
        "${WORKERD_SRC}/workerd/jsg/url.c++"
        "${WORKERD_SRC}/workerd/jsg/quickjs/jsg-quickjs.c++"
        # Real workerd util, api, io
        "${WORKERD_SRC}/workerd/util/canceler.c++"
        "${WORKERD_SRC}/workerd/util/strings.c++"
        "${WORKERD_SRC}/workerd/api/basics.c++"
        "${WORKERD_SRC}/workerd/api/blob.c++"
        "${WORKERD_SRC}/workerd/api/encoding.c++"
        "${WORKERD_SRC}/workerd/api/headers.c++"
        "${WORKERD_SRC}/workerd/api/url-standard.c++"
        "${WORKERD_SRC}/workerd/io/features.c++"
        "${WORKERD_SRC}/workerd/io/io-timers.c++"
        "${WORKERD_SRC}/workerd/io/io-util.c++"
        # ESP32 platform & slim runtime adapters
        "${WORKERD_SRC}/workerd/esp32/esp-event-port.c++"
        "${WORKERD_SRC}/workerd/esp32/esp-io-context.c++"
        "${WORKERD_SRC}/workerd/esp32/esp-streams.c++"
        "${WORKERD_SRC}/workerd/esp32/esp-http.c++"
        "${WORKERD_SRC}/workerd/esp32/esp-fetch.c++"
        "${WORKERD_SRC}/workerd/esp32/esp-worker.c++"
        "${WORKERD_SRC}/workerd/esp32/esp-http-server.c++"
    INCLUDE_DIRS
        "${WORKERD_SRC}"
        "${GEN_DIR}"
    REQUIRES
        capnp_kj
        quickjs_ng
        ada_url
        esp_timer
        esp_http_client
        esp_http_server
        mbedtls
        freertos
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    WORKERD_ESP32=1
    WORKERD_JS_QUICKJS=1
    CAPNP_LITE=1
)

target_compile_options(${COMPONENT_LIB} PUBLIC
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-cpp
    -Wno-sign-compare
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-missing-field-initializers
    -Wno-maybe-uninitialized
)
