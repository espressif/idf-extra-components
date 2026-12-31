# clang-tidy CI setup

The `test_app` project compiles every component in this repository so that
clang-tidy can analyze them with a real compilation database. CI runs it in the
`espressif/idf:latest` container (see `.github/workflows/clang-tidy.yml`).

## Reproduce the CI result locally

Use the exact same entry point as CI, with the same environment:

```bash
cd .github/clang-tidy/test_app
export IDF_TOOLCHAIN=clang
export IDF_TARGET=esp32
idf.py reconfigure
idf.py clang-check @build/clang_check_args --run-clang-tidy-py run-clang-tidy
```

The report is written to `warnings.txt` in the project directory. Results match
CI as long as your ESP-IDF and esp-clang versions match the CI container.

Notes:

- A bare `idf.py clang-check` (without `@build/clang_check_args`) does **not**
  match CI: pyclang's default `-header-filter` floods the report with ESP-IDF
  header warnings, and excluded third-party translation units are not skipped.
- IDEs (clangd) pick up the root `.clang-tidy` checks automatically, but they do
  not apply the header/source filters, so they may show extra diagnostics.
- CI additionally post-processes the report with `.github/filter_sarif.py`
  (drops `*_s` function suggestions unsupported by newlib and paths outside the
  repository), so the uploaded SARIF is a subset of `warnings.txt`.
- `-source-filter` is an option of `run-clang-tidy` (not clang-tidy itself) and
  requires a recent esp-clang toolchain (LLVM 19+). Older toolchains shipped
  with ESP-IDF v5.x may reject it.

## Single source of truth for exclusions

All file-level exclusions live in the repository-root `.clang-tidy`, in
`ExcludeHeaderFilterRegex`:

- clang-tidy uses it directly to suppress diagnostics from excluded headers.
- `generate_args.py` (invoked from `test_app/CMakeLists.txt` at configure time)
  derives the `run-clang-tidy -source-filter` from it, so excluded translation
  units are skipped before clang-tidy even starts.

To exclude a new third-party directory, generated code, or submodule, add one
entry to that regex — nothing else needs to change.

`generate_args.py` also cross-checks `.gitmodules`: if a submodule path is not
covered by the regex, `idf.py reconfigure` fails with an error telling you which
entry to add. This keeps the hand-maintained list from drifting when new
submodules are merged.
