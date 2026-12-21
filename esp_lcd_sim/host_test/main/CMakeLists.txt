idf_component_register(SRCS "test_app_main.c"
                            "test_esp_lcd_sim.c"
                       PRIV_INCLUDE_DIRS "."
                       PRIV_REQUIRES console esp_lcd unity
                       WHOLE_ARCHIVE)

target_link_libraries(${COMPONENT_LIB} PRIVATE SDL3::SDL3)
