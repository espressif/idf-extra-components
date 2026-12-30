idf_component_register(
    SRCS "port/esp_yogalayout.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES log
)

set(YOGA_DIR "${COMPONENT_DIR}/yoga")

add_subdirectory("${YOGA_DIR}/yoga" "${CMAKE_CURRENT_BINARY_DIR}/yogacore")

target_link_libraries(${COMPONENT_LIB} PUBLIC yogacore)

# Upstream unconditionally enables C++ exceptions. ESP-IDF exposes that as a
# project-wide setting, so make Yoga's compile mode follow the IDF setting.
# Target options are added after the directory options from upstream, so the
# last -fexceptions/-fno-exceptions flag wins. The SHELL: form keeps CMake from
# de-duplicating -fno-exceptions against IDF's project-wide flag; this copy must
# remain after upstream's -fexceptions to take effect.
if(CONFIG_COMPILER_CXX_EXCEPTIONS)
    target_compile_options(yogacore PRIVATE "SHELL:-fexceptions")
else()
    target_compile_options(yogacore PRIVATE "SHELL:-fno-exceptions")
endif()

# Upstream also turns PIC on for every target. No ESP-IDF chip target wants it
# The linux host target builds a PIE executable and does need it
idf_build_get_property(target IDF_TARGET)
if(NOT target STREQUAL "linux")
    set_target_properties(yogacore PROPERTIES POSITION_INDEPENDENT_CODE FALSE)
endif()

# Upstream keeps frame pointers for crash dumps. ESP-IDF omits them unless the
# application asks for backtraces through CONFIG_ESP_SYSTEM_USE_FRAME_POINTER,
# so follow that setting instead of overriding it.
if(NOT CONFIG_ESP_SYSTEM_USE_FRAME_POINTER)
    target_compile_options(yogacore PRIVATE "SHELL:-fomit-frame-pointer")
endif()
