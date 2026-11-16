# SPIFFS Image Generation Example

This example generates a SPIFFS partition image from `spiffs_image/` during the build using `spiffs_create_partition_image()`, flashes it alongside the application, mounts the partition without formatting, and reads the pre-populated files.

## Build and Flash

```bash
idf.py set-target esp32
idf.py -p PORT flash monitor
```

Exit the serial monitor with `Ctrl-]`.
