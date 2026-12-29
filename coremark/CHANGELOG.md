## 1.2.0

- Synced CoreMark sources to upstream v1.02
- Port data types now use fixed-width types, matching the upstream v1.02 ports:
  `ee_s32`/`ee_u32`/`ee_ptr_int` are `int32_t`/`uint32_t`/`intptr_t`, and
  `ee_f32` is `float`
- The timing port keeps the microsecond resolution of `esp_timer_get_time()` in
  a 64-bit tick counter, instead of a 32-bit millisecond one
- `ITERATIONS` can be set at build time (for example with
  `EXTRA_CFLAGS=-DITERATIONS=20000`); the default 0 lets CoreMark calibrate the
  iteration count automatically
- `COMPILER_FLAGS` moved out of the port header: it is composed by the CMake
  build (including toolchain flags such as `-march`/`-mabi`/`-mtune`), which is
  the only place where the compile options are known, and is passed to the C
  code in the generated `coremark_compile_flags.h` header. The reported flags
  only list the options that are in effect for the CoreMark objects (overridden
  IDF defaults and non-codegen flags are left out)
- Enabled `-fshrink-wrap` (to override `-fno-shrink-wrap` injected by ESP-IDF
  in `-Og` builds) and component-scoped LTO (`-flto` finalized via relocatable
  link into `libcoremark.a`)
- The component requires the GCC toolchain (`IDF_TOOLCHAIN=gcc`); configuring
  with Clang now fails with an explicit error since the optimization and LTO
  options are GCC-specific
