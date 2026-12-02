set(CAPNP_DIR "${CMAKE_CURRENT_LIST_DIR}/../../third_party/capnp-cpp/src")

idf_component_register(
    SRCS
        # kj core (without filesystem-disk-unix.c++)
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
        # kj-async-core (no async-unix.c++ — we supply EspEventPort)
        "${CAPNP_DIR}/kj/async.c++"
        "${CAPNP_DIR}/kj/sticky-flag.c++"
        "${CAPNP_DIR}/kj/timer.c++"
        # kj-async-io interfaces
        "${CAPNP_DIR}/kj/async-io.c++"
        "${CAPNP_DIR}/kj/cidr.c++"
        # kj-http (KJ_HAS_ZLIB=0)
        "${CAPNP_DIR}/kj/compat/http.c++"
        "${CAPNP_DIR}/kj/compat/url.c++"
        # capnp core (serialization + generated structs, no RPC/compiler)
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
    INCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/compat_include"
        "${CAPNP_DIR}"
    REQUIRES
        pthread
        lwip
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC
    KJ_HAS_ZLIB=0
    KJ_HAS_OPENSSL=0
    KJ_USE_FIBERS=0
    KJ_USE_FUTEX=0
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
    -Wno-nonnull
    -Wno-array-bounds
    -Wno-stringop-overflow
    -Wno-strict-aliasing
    -Wno-maybe-uninitialized
)
