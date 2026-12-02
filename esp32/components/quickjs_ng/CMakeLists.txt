set(QJS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../third_party/quickjs-ng")

idf_component_register(
    SRCS
        "${QJS_DIR}/dtoa.c"
        "${QJS_DIR}/libregexp.c"
        "${QJS_DIR}/libunicode.c"
        "${QJS_DIR}/quickjs.c"
    INCLUDE_DIRS
        "${QJS_DIR}"
)

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    _GNU_SOURCE
    QUICKJS_NG_BUILD
    CONFIG_VERSION="0.18.0"
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -std=gnu11
    -funsigned-char
    -Wno-sign-compare
    -Wno-missing-field-initializers
    -Wno-unused-parameter
    -Wno-unused-but-set-variable
    -Wno-unused-variable
    -Wno-implicit-fallthrough
    -Wno-maybe-uninitialized
    -Wno-format
    -Wno-format-nonliteral
)
