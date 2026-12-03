cmake_minimum_required(VERSION 3.16)
project(espworkerd_host LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(WORKERD_SRC "${REPO_ROOT}/src")
set(CAPNP_DIR "${CMAKE_CURRENT_LIST_DIR}/../third_party/capnp-cpp/src")
set(QJS_DIR "${CMAKE_CURRENT_LIST_DIR}/../third_party/quickjs-ng")
set(ADA_DIR "${CMAKE_CURRENT_LIST_DIR}/../third_party/ada-url")

# ada-url WHATWG URL parser (single-header release)
add_library(ada_url STATIC
    "${ADA_DIR}/ada.cpp"
)
target_include_directories(ada_url PUBLIC "${ADA_DIR}")

# QuickJS-NG static library (identical 4 C files as ESP32 component)
add_library(quickjs_ng STATIC
    "${QJS_DIR}/dtoa.c"
    "${QJS_DIR}/libregexp.c"
    "${QJS_DIR}/libunicode.c"
    "${QJS_DIR}/quickjs.c"
)
target_include_directories(quickjs_ng PUBLIC "${QJS_DIR}")
target_compile_definitions(quickjs_ng PRIVATE _GNU_SOURCE QUICKJS_NG_BUILD CONFIG_VERSION="0.18.0")
target_compile_options(quickjs_ng PRIVATE -funsigned-char -Wno-sign-compare -Wno-unused-parameter)

# Minimal KJ + Cap'n Proto core (identical file list as ESP32 component)
add_library(capnp_kj STATIC
    "${CAPNP_DIR}/kj/arena.c++"
    "${CAPNP_DIR}/kj/array.c++"
    "${CAPNP_DIR}/kj/common.c++"
    "${CAPNP_DIR}/kj/debug.c++"
    "${CAPNP_DIR}/kj/encoding.c++"
    "${CAPNP_DIR}/kj/exception.c++"
    "${CAPNP_DIR}/kj/filesystem.c++"
    "${CAPNP_DIR}/kj/glob-filter.c++"
    "${CAPNP_DIR}/kj/hash.c++"
    "${CAPNP_DIR}/kj/io.c++"
    "${CAPNP_DIR}/kj/list.c++"
    "${CAPNP_DIR}/kj/memory.c++"
    "${CAPNP_DIR}/kj/mutex.c++"
    "${CAPNP_DIR}/kj/parse/char.c++"
    "${CAPNP_DIR}/kj/refcount.c++"
    "${CAPNP_DIR}/kj/source-location.c++"
    "${CAPNP_DIR}/kj/string.c++"
    "${CAPNP_DIR}/kj/string-tree.c++"
    "${CAPNP_DIR}/kj/table.c++"
    "${CAPNP_DIR}/kj/thread.c++"
    "${CAPNP_DIR}/kj/time.c++"
    "${CAPNP_DIR}/kj/units.c++"
    "${CAPNP_DIR}/kj/async.c++"
    "${CAPNP_DIR}/kj/sticky-flag.c++"
    "${CAPNP_DIR}/kj/timer.c++"
    "${CAPNP_DIR}/kj/async-io.c++"
    "${CAPNP_DIR}/kj/cidr.c++"
    "${CAPNP_DIR}/kj/compat/http.c++"
    "${CAPNP_DIR}/kj/compat/url.c++"
    "${CAPNP_DIR}/capnp/any.c++"
    "${CAPNP_DIR}/capnp/arena.c++"
    "${CAPNP_DIR}/capnp/blob.c++"
    "${CAPNP_DIR}/capnp/c++.capnp.c++"
    "${CAPNP_DIR}/capnp/dynamic.c++"
    "${CAPNP_DIR}/capnp/layout.c++"
    "${CAPNP_DIR}/capnp/list.c++"
    "${CAPNP_DIR}/capnp/message.c++"
    "${CAPNP_DIR}/capnp/schema.c++"
    "${CAPNP_DIR}/capnp/schema.capnp.c++"
    "${CAPNP_DIR}/capnp/schema-loader.c++"
    "${CAPNP_DIR}/capnp/serialize.c++"
    "${CAPNP_DIR}/capnp/serialize-packed.c++"
    "${CAPNP_DIR}/capnp/stream.capnp.c++"
    "${CAPNP_DIR}/capnp/stringify.c++"
)
target_include_directories(capnp_kj PUBLIC "${CAPNP_DIR}")
target_compile_definitions(capnp_kj PUBLIC
    KJ_HAS_ZLIB=0
    KJ_HAS_OPENSSL=0
    KJ_USE_FIBERS=0
    KJ_USE_FUTEX=0
)

add_executable(checkpoint0
    checkpoint0.c++
    "${WORKERD_SRC}/workerd/esp32/esp-event-port.c++"
)
target_include_directories(checkpoint0 PRIVATE "${WORKERD_SRC}")
target_compile_definitions(checkpoint0 PRIVATE WORKERD_ESP32=1 WORKERD_JS_QUICKJS=1)
target_link_libraries(checkpoint0 PRIVATE capnp_kj quickjs_ng pthread m)

add_library(workerd_jsg_quickjs STATIC
    "${WORKERD_SRC}/workerd/jsg/exception.c++"
    "${WORKERD_SRC}/workerd/jsg/quickjs/jsg-quickjs.c++"
)
target_include_directories(workerd_jsg_quickjs PUBLIC "${WORKERD_SRC}")
target_compile_definitions(workerd_jsg_quickjs PUBLIC WORKERD_ESP32=1 WORKERD_JS_QUICKJS=1)
target_link_libraries(workerd_jsg_quickjs PUBLIC capnp_kj quickjs_ng)

add_executable(checkpoint1
    checkpoint1.c++
)
target_link_libraries(checkpoint1 PRIVATE workerd_jsg_quickjs pthread m)

set(GEN_DIR "${CMAKE_CURRENT_LIST_DIR}/../generated")

add_library(workerd_core STATIC
    "${GEN_DIR}/workerd/io/compatibility-date.capnp.c++"
    "${GEN_DIR}/workerd/io/outcome.capnp.c++"
    "${GEN_DIR}/per_isolate/webstreams-bundle.c++"
    "${WORKERD_SRC}/workerd/util/canceler.c++"
    "${WORKERD_SRC}/workerd/util/strings.c++"
    "${WORKERD_SRC}/workerd/jsg/url.c++"
    "${WORKERD_SRC}/workerd/api/basics.c++"
    "${WORKERD_SRC}/workerd/api/blob.c++"
    "${WORKERD_SRC}/workerd/api/encoding.c++"
    "${WORKERD_SRC}/workerd/api/headers.c++"
    "${WORKERD_SRC}/workerd/api/url-standard.c++"
    "${WORKERD_SRC}/workerd/io/features.c++"
    "${WORKERD_SRC}/workerd/io/io-timers.c++"
    "${WORKERD_SRC}/workerd/io/io-util.c++"
    "${WORKERD_SRC}/workerd/esp32/esp-event-port.c++"
    "${WORKERD_SRC}/workerd/esp32/esp-io-context.c++"
    "${WORKERD_SRC}/workerd/esp32/esp-streams.c++"
    "${WORKERD_SRC}/workerd/esp32/esp-http.c++"
    "${WORKERD_SRC}/workerd/esp32/esp-fetch.c++"
    "${WORKERD_SRC}/workerd/esp32/esp-worker.c++"
)
target_include_directories(workerd_core PUBLIC "${WORKERD_SRC}" "${GEN_DIR}")
target_compile_definitions(workerd_core PUBLIC WORKERD_ESP32=1 WORKERD_JS_QUICKJS=1 CAPNP_LITE=1)
target_link_libraries(workerd_core PUBLIC workerd_jsg_quickjs ada_url)

add_executable(checkpoint2
    checkpoint2.c++
)
target_link_libraries(checkpoint2 PRIVATE workerd_core pthread m)

add_executable(checkpoint_m2_1
    checkpoint_m2_1.c++
)
target_link_libraries(checkpoint_m2_1 PRIVATE workerd_core pthread m)

add_executable(checkpoint_m2_2
    checkpoint_m2_2.c++
)
target_link_libraries(checkpoint_m2_2 PRIVATE workerd_core pthread m)

add_executable(checkpoint_m2_3
    checkpoint_m2_3.c++
)
target_link_libraries(checkpoint_m2_3 PRIVATE workerd_core pthread m)

add_executable(checkpoint_m3_1
    checkpoint_m3_1.c++
)
target_link_libraries(checkpoint_m3_1 PRIVATE workerd_core pthread m)

add_executable(checkpoint_m4
    checkpoint_m4.c++
)
target_link_libraries(checkpoint_m4 PRIVATE workerd_core pthread m)
