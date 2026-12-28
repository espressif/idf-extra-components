idf_component_register(SRCS "freetype-example.c"
                       INCLUDE_DIRS ".")

# Create a partition named "fonts" with the bundled subset font.
littlefs_create_partition_image(fonts ${CMAKE_CURRENT_LIST_DIR}/assets FLASH_IN_PROJECT)
