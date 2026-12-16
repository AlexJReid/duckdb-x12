# Agent notes

DuckDB extension for X12 EDI, in C++23 on DuckDB's stable C extension API (`third_party/duckdb/duckdb_extension.h`, C API v1.5.6). No DuckDB source build.

## Layout

- `src/x12/`: the reader. Pull-based, one segment per `Reader::next()`, over any `ByteSource`. **No DuckDB types here.**
- `src/duckdb/`: glue. `api.hpp` holds RAII handles for every `duckdb_*` object that needs destroying; `functions.cpp` registers `read_x12` (table function, streams files through DuckDB's file system, one file per thread, projection pushdown) and `x12_parse` (scalar, returns `LIST<STRUCT>`).
- `tests/core_tests.cpp`: reader tests (envelope validation, strict/tolerant modes, chunk boundaries, Windows-1252 fallback, limits).
- `tests/extension_tests.cpp`: loads the built extension into libduckdb and checks it through SQL.
- `bench/`, `scripts/bench.sh`: synthetic benchmark.

## Invariants

- Errors and warnings carry a stable code and position (`X12.ENVELOPE.SE_COUNT at segment 12 (SE01), byte 345`). **Never put X12 data values in a message.** The filename is fine.
- No exception may unwind into DuckDB: every callback runs inside `api::guard`.
- Element text handed to DuckDB is valid UTF-8 (the reader falls back to Windows-1252 per element), which is why it uses `duckdb_unsafe_vector_assign_string_element_len`. Envelope fields are raw and go through the validating assign.
- Envelope validation covers 4010/5010 ISA/GS/ST/SE/GE/IEA and TA1 rules. Change behaviour only on purpose, with a test.
- Fixtures are byte-exact (`.gitattributes` marks them `-text`).
- The `.duckdb_extension` is the module plus a 512-byte metadata footer from `scripts/append_metadata.py`; the API version in it must match `DUCKDB_EXTENSION_API_VERSION_*` in `CMakeLists.txt`.

## Build and test

```sh
scripts/download_duckdb.sh 2.0.1   # libduckdb into third_party/libduckdb for tests and bench
cmake --preset release && cmake --build --preset release && ctest --preset release
cmake --preset asan && cmake --build --preset asan && ctest --preset asan
```

On macOS, CMake uses Homebrew LLVM (`/opt/homebrew/opt/llvm`) when no compiler is given: Apple clang's ASan runtime deadlocks at start-up on macOS 26. Put a timeout on any sanitizer run. Benchmarks must use the `release` preset; `scripts/bench.sh` refuses anything else.

Warnings are errors (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow`, `/W4 /WX` on MSVC). CI (`.github/workflows/ci.yml`) builds Linux x64/arm64, macOS arm64, Windows x64 and a Linux ASan job.
