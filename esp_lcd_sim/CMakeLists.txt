idf_component_register(SRCS "src/esp_lcd_sim.c"
                            "src/esp_lcd_sim_sdl_backend.c"
                            "src/esp_lcd_sim_console.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_lcd
                       REQUIRED_IDF_TARGETS linux)

target_compile_definitions(${COMPONENT_LIB} PRIVATE "$<$<TARGET_EXISTS:idf::console>:ESP_LCD_SIM_WITH_CONSOLE>")
target_link_libraries(${COMPONENT_LIB} PRIVATE "$<TARGET_NAME_IF_EXISTS:idf::console>")

# Only build a static SDL3, and none of the SDL samples, tests or install rules.
set(SDL_STATIC ON)
set(SDL_SHARED OFF)
set(SDL_TEST_LIBRARY OFF)
set(SDL_TESTS OFF)
set(SDL_EXAMPLES OFF)
set(SDL_INSTALL OFF)

# Subsystems the panel does not use: Video opens the window, Render presents
# the frame buffer, everything else is dead weight.
set(_lcd_sim_disabled_subsystems AUDIO CAMERA JOYSTICK HAPTIC HIDAPI POWER
                                  SENSOR DIALOG TRAY GPU)
foreach(_lcd_sim_sub IN LISTS _lcd_sim_disabled_subsystems)
    set(SDL_${_lcd_sim_sub} OFF)
endforeach()

# Optional third party libraries SDL would otherwise pick up
set(SDL_LIBICONV OFF)
set(SDL_FRIBIDI OFF)
set(SDL_LIBTHAI OFF)
set(SDL_DBUS OFF)
set(SDL_IBUS OFF)
set(SDL_LIBURING OFF)
set(SDL_LIBUDEV OFF)
# Audio is disabled, so CheckPipewire() is skipped; keep the option off so
# SDL's configure summary reports Wanted: OFF instead of Wanted: ON.
set(SDL_PIPEWIRE OFF)

# Video drivers that are tied to a board/DRM or GPU: off everywhere.
# Headless fallback uses SDL's dummy driver, so offscreen is unused too.
set(SDL_KMSDRM OFF)
set(SDL_RPI OFF)
set(SDL_ROCKCHIP OFF)
set(SDL_VIVANTE OFF)
set(SDL_OFFSCREEN OFF)

# Wayland decorations: let SDL prefer the compositor's xdg-decoration and
# fall back to libdecor (loaded dynamically, so no build/runtime dependency is
# added when the library is missing).
set(SDL_WAYLAND_LIBDECOR ON)

# Render drivers the panel does not need. The backend lets SDL pick its
# renderer, and with these off the only accelerated one left is OpenGL ES;
# software remains SDL's fallback.
set(SDL_OPENGL OFF)
set(SDL_VULKAN OFF)
set(SDL_RENDER_GPU OFF)
set(SDL_RENDER_VULKAN OFF)

# Do not record dlopen dependencies in .note.dlopen sections.
set(SDL_DLOPEN_NOTES OFF)
# RPATH only matters to an installed shared SDL; we link SDL3 statically.
set(SDL_RPATH OFF)

# Allow the console build on Linux so a machine without desktop packages
# can still build (the preview then falls back to headless mode).
set(SDL_UNIX_CONSOLE_BUILD ON)

add_subdirectory("SDL")

# ESP-IDF injects -Wall -Wextra -Werror into this directory's COMPILE_OPTIONS,
# whereas SDL3 upstream builds without -Werror. Suppress the specific warnings
# tripped by ESP-IDF's stricter flags until fixed upstream.
target_compile_options(SDL3-static PRIVATE
    -Wno-cast-function-type
    -Wno-missing-field-initializers
    -Wno-undef
    $<$<C_COMPILER_ID:GNU>:-Wno-maybe-uninitialized>
)

target_link_libraries(${COMPONENT_LIB} PRIVATE SDL3::SDL3)
