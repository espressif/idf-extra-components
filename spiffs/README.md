# SPIFFS

[![Component Registry](https://components.espressif.com/components/espressif/spiffs/badge.svg)](https://components.espressif.com/components/espressif/spiffs)

SPIFFS file system for SPI NOR flash, with ESP-IDF VFS integration (`esp_vfs_spiffs_register()`) and the `spiffs_create_partition_image()` CMake function for build-time images.

The file system core comes from [pellepl/spiffs](https://github.com/pellepl/spiffs), pinned as a git submodule. This component was previously part of ESP-IDF as `components/spiffs`.

New designs should use [LittleFS](https://components.espressif.com/components/joltwallet/littlefs) instead. It survives power loss during writes, has dynamic wear levelling and directories, and supports flash encryption. See [File System Considerations](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/file-system-considerations.html).

## Using the Component

Add the component to your project:

```bash
idf.py add-dependency espressif/spiffs
```

The API, the `CONFIG_SPIFFS_*` options, and the on-flash format are the same as in the ESP-IDF version, so existing images keep mounting.

### Partition Table

Define a `data` partition with subtype `spiffs` in your partition table CSV:

```csv
# Name,   Type, SubType, Offset,  Size, Flags
storage,  data, spiffs,  ,        1M,
```

### Mounting and File I/O

Register and mount the partition through the ESP-IDF VFS layer, then use standard C/POSIX file calls (`fopen`, `fread`, `fwrite`, `stat`, `unlink`, `rename`):

```c
#include "esp_spiffs.h"

esp_vfs_spiffs_conf_t conf = {
    .base_path = "/spiffs",
    .partition_label = "storage",
    .max_files = 5,
    .format_if_mount_failed = true,
};
ESP_ERROR_CHECK(esp_vfs_spiffs_register(&conf));

size_t total = 0, used = 0;
ESP_ERROR_CHECK(esp_spiffs_info(conf.partition_label, &total, &used));

/* ... standard file I/O under /spiffs ... */

ESP_ERROR_CHECK(esp_vfs_spiffs_unregister(conf.partition_label));
```

Other public helpers in `include/esp_spiffs.h`:

- `esp_spiffs_mounted()` — check whether a partition is mounted
- `esp_spiffs_format()` — format a partition
- `esp_spiffs_check()` — run a consistency check and repair on a mounted partition
- `esp_spiffs_gc()` — reclaim free space up to a requested size

### Build-Time Partition Images

To generate a SPIFFS image from a host directory during `idf.py build` and optionally flash it with `idf.py flash`, call `spiffs_create_partition_image()` from your component's `CMakeLists.txt`:

```cmake
spiffs_create_partition_image(storage ../spiffs_image FLASH_IN_PROJECT)
```

You can also invoke `spiffsgen.py` directly from the command line; run `python spiffsgen.py --help` for options.

## Configuration and Limitations

- Configuration options live under `Component config -> SPIFFS Configuration` (`CONFIG_SPIFFS_*` in `Kconfig`). Changing on-flash geometry options (`CONFIG_SPIFFS_PAGE_SIZE`, `CONFIG_SPIFFS_OBJ_NAME_LEN`, `CONFIG_SPIFFS_META_LENGTH`, `CONFIG_SPIFFS_USE_MAGIC`, `CONFIG_SPIFFS_USE_MAGIC_LENGTH`, `CONFIG_SPIFFS_MTIME_WIDE_64_BITS`) changes the on-flash format.
- SPIFFS is a flat file system: it has no real directories (slashes are stored as part of the filename).
- Flash encryption is not supported; `spiffs_create_partition_image()` always registers the image as plaintext.
- SPIFFS is not designed for power-loss safety during writes.

## Examples

- [examples/spiffs](examples/spiffs) — mounts a SPIFFS partition and performs basic file I/O (write, rename, read).
- [examples/spiffsgen](examples/spiffsgen) — generates a SPIFFS image at build time with `spiffs_create_partition_image()` and reads the pre-flashed files.

## License

ESP-IDF packaging and VFS integration are licensed under Apache-2.0. Upstream SPIFFS (`spiffs/` and `include/spiffs_config.h`) is licensed under the MIT License. See [LICENSE](LICENSE).
