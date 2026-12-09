# SPIFFS Example

This example mounts a SPIFFS partition through the ESP-IDF VFS layer, writes a file, renames it, reads it back, and unmounts the partition.

## Build and Flash

```bash
idf.py set-target esp32
idf.py -p PORT flash monitor
```

Exit the serial monitor with `Ctrl-]`.
