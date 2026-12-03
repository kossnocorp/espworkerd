set(ADA_DIR "${CMAKE_CURRENT_LIST_DIR}/../../third_party/ada-url")

idf_component_register(
    SRCS
        "${ADA_DIR}/ada.cpp"
    INCLUDE_DIRS
        "${ADA_DIR}"
)

target_compile_options(${COMPONENT_LIB} PUBLIC
    $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++23>
)

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-sign-compare
    -Wno-unused-parameter
    -Wno-unused-variable
    -Wno-maybe-uninitialized
)
