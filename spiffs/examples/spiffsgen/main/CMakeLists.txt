idf_component_register(SRCS "spiffsgen_example_main.c"
                       PRIV_REQUIRES spiffs
                       INCLUDE_DIRS ".")

# Create a SPIFFS image from ../spiffs_image sized to the 'storage' partition
# and flash it automatically as part of 'idf.py flash'.
spiffs_create_partition_image(storage ../spiffs_image FLASH_IN_PROJECT)
