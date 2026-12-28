# CoreMark for ESP-IDF

[![Component Registry](https://components.espressif.com/components/espressif/coremark/badge.svg)](https://components.espressif.com/components/espressif/coremark)

This component ports the [EEMBC CoreMark® benchmark](https://github.com/eembc/coremark) (v1.02) to ESP-IDF. It builds the benchmark sources, provides a 64-bit microsecond timing port backed by `esp_timer`, records the effective compiler flags for CoreMark's runtime report, and applies targeted compiler and linker optimizations out of the box.

> [!NOTE]
> The component requires the GCC toolchain (the default ESP-IDF toolchain); the Clang toolchain (`IDF_TOOLCHAIN=clang`) is not supported because the applied optimization and LTO options are GCC-specific.

## Optimizations Enabled

To measure CPU performance accurately without requiring changes to the host application's build configuration, the component applies the following optimizations solely to CoreMark:

- **Aggressive optimization (`-O3`)**: Overrides the project's global optimization level (`-Og`, `-O2`, or `-Os`) for CoreMark source files.
- **Re-enabled codegen passes**: Adds `-fshrink-wrap`, `-fjump-tables`, and `-ftree-switch-conversion` to override the defaults ESP-IDF disables globally (`-fno-jump-tables`, `-fno-tree-switch-conversion`, and `-fno-shrink-wrap` in `-Og` builds).
- **Component-scoped LTO**: Compiles CoreMark with `-flto` and finalizes it via a relocatable link (`-r -flto -flinker-output=nolto-rel`) into a single standard object inside `libcoremark.a`. This allows cross-file inlining of hot helpers (such as CRC and matrix routines) without requiring `CONFIG_COMPILER_LTO_LINKTIME` in the application.
- **IRAM placement**: Places CoreMark code and read-only data into internal RAM via `linker.lf` so execution is not throttled by flash cache misses. Because LTO is finalized before archiving into `libcoremark.a`, ESP-IDF's `ldgen` placement rules continue to match cleanly.

For broader application-level tuning (such as CPU frequency or `CONFIG_COMPILER_OPTIMIZATION_PERF=y`), see the [ESP-IDF Performance guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/performance/index.html).

## Running the Benchmark

The quickest way to run CoreMark on a board and view the full output is the bundled `examples/coremark_example` project:

```bash
idf.py create-project-from-example "espressif/coremark:coremark_example"
```

See `examples/coremark_example/README.md` for build instructions and sample output on ESP32-C3.

If you prefer to embed the benchmark in an existing project, add `espressif/coremark` with `idf.py add-dependency espressif/coremark` and call CoreMark's `int main(void)` entry point from your application.

By default `ITERATIONS` is 0, which lets CoreMark calibrate the iteration count so that the run lasts at least 10 seconds, as required by the CoreMark run and reporting rules. To run a fixed number of iterations, define `ITERATIONS` at build time, for example `EXTRA_CFLAGS=-DITERATIONS=20000 idf.py build`.

## Legal

CoreMark is a trademark of EEMBC and EEMBC is a registered trademark of the Embedded Microprocessor Benchmark Consortium.

CoreMark source code is Copyright (c) 2009 EEMBC. The source code is distributed under Apache 2.0 license with additional restrictions regarding the use of the benchmark. See [LICENSE](LICENSE) for details.

Any additional code in this component ("port layer") is Copyright (c) 2022-2026 Espressif Systems (Shanghai) Co. Ltd. and is licensed under the Apache 2.0 license.
