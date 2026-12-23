# Coding standard

## Language / style
- C (GNU11 as configured by CMake).
- Follow `src/.clang-format`; PRs check changed C files with `scripts/ci_clang_format.sh` via `.github/workflows/ci.yml`.
- Indentation uses tabs in this codebase (see `src/.clang-format`: `UseTab: Always`, `IndentWidth: 8`, `ColumnLimit: 150`).
- Keep functions small and direct; prefer early returns for validation failures.

## Conventions
- Use existing helpers/types: `snap_alloc`/`snap_alloc0`/`snap_realloc`, `log_error`/`log_verbose`/`log_debug`, `VECTOR_*`, `taskqueue` APIs.
- Keep wire-format assumptions explicit (`pcmChunk.size` is `uint16_t`, packet layouts are packed structs).
- Preserve ownership rules:
  - do not free/repoint `inputpipe.chunk.data` except through inputpipe/chunk lifecycle.
  - when encoding into a separate owned buffer, pass/send a chunk copy.
- On decode/encode failure, log and fail safe (drop packet or degrade to empty PCM as the surrounding code expects).

## Error handling
- Server/client code often logs and continues; use `exit_error` only for unrecoverable setup/programming errors consistent with existing code.
- Validate external/network input lengths before reading fields.

## Comments
- Add comments only where needed for non-obvious invariants/protocol/ownership constraints.
- Do not add boilerplate comments.

## Build hygiene
- New source files used by both binaries go in `COMMON_DEPS` (`src/CMakeLists.txt`).
- Linker flags/libs are centralized in top-level `CMakeLists.txt`; keep dependency discovery consistent.
- Update `debian/control` Build-Depends when adding system libraries.

## Tests
- Add/extend tests in `src/server-test.c` or `src/client-test.c` near related cases.
- Tests use the local `_assert/_verify/FAIL` macros; keep them deterministic.
