---
date: 2026-11-27
milestone: cpp-c0
tags: [svl, cpp23, architecture, arena, logic4, state-buffer, taskflow, gate]
status: completed
---

# C++23 Migration Milestone C0: Build System, Quality Gate, and `libs/svl_base`

## Context & Goal
Milestone `C0` establishes the zero-Rust, modern C++23 (`-std=c++23 -fno-exceptions -fno-rtti`) foundation on branch `cpp-rewrite` (with the verified Rust `v0.4` baseline preserved on annotated tag `archive/rust-v0.4` at `cd72646`).

Design goals:
- **Self-documenting, read-to-learn architecture:** literate module header banners, IEEE 1800-2023 clause citations, ASCII memory diagrams, and companion walkthrough (`docs/internals/00-base-and-memory-layout.md`).
- **Google-aligned C++23 engineering:** `std::expected<T, svl::Error>` + `SVL_ASSIGN_OR_RETURN` / `SVL_RETURN_IF_ERROR` / `SVL_CHECK`, strong dense ID types (`SignalId`, `ProcessId`, `ScopeId`, `ArrayId`, `NetId`), bump-pointer `Arena` with `std::is_trivially_destructible_v` constraint, and `alignas(128) PartitionWriteLog` for Apple Silicon / Linux cache-line isolation.
- **Cross-platform macOS + Linux CMake Presets:** `dev`, `release`, `asan-ubsan`, `tsan`, `linux-gcc`, and `linux-clang` using Ninja + `ccache`, `{fmt}`, `yyjson`, header-only `Taskflow v3.9.0`, and static `GoogleTest v1.15.2`.

## Key Engineering Catches During Verification
1. **FetchContent target aliasing:** When `yyjson` and `Taskflow` are populated via CMake `FetchContent`, their raw targets (`yyjson`, `Taskflow`) lack the `yyjson::yyjson` / `Taskflow::Taskflow` namespace aliases provided by installed `find_package(... CONFIG)` configs. Added explicit `if(TARGET X AND NOT TARGET X::X) add_library(X::X ALIAS X)` guards in `cmake/Dependencies.cmake`.
2. **Avoiding Conda dylib pollution & enabling sanitizer instrumentation on GoogleTest:** `find_package(GTest)` initially resolved `/opt/miniconda3/lib/libgtest_main.1.11.0.dylib` (missing `@rpath` and uninstrumented for ASan/TSan). Switched `Dependencies.cmake` to always build `googletest v1.15.2` statically from source so ASan/UBSan/TSan instrument the test harness cleanly.
3. **Clang-tidy C++23 strictness (`-warnings-as-errors=*`):** Resolved all 25 findings across `libs/svl_base` (designated initializers, `std::ranges::{sort,fill,all_of,find}`, `uint8_t` underlying type for `ErrorCode`, `std::vector<std::byte>` slabs in `Arena`, and `fmt::print(stderr, ...)` inside `svl::detail::ReportCheckFailure` for `SVL_CHECK`).
4. **Preserving golden SystemC fixtures:** Excluded `tests/fixtures/` from `clang-format` in `scripts/gate.sh` so the 10 preserved IEEE 1666 dual-DUT fixtures remain byte-identical to `archive/rust-v0.4`.

## Verification
Ran `./scripts/gate.sh` (all 6 stages passed, exit code 0):
- `[1/6]` `clang-format --dry-run --Werror` — clean.
- `[2/6]` `dev` preset (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Werror -fno-exceptions -fno-rtti`) — 6/6 GoogleTests passed.
- `[3/6]` `clang-tidy` (`-warnings-as-errors=*`) — 0 user warnings.
- `[4/6]` Acyclic `#include` DAG & zero-HTTP/zero-Rust purity check — clean.
- `[5/6]` `asan-ubsan` preset — 6/6 GoogleTests passed, 0 leaks/UB.
- `[6/6]` `tsan` (including `ParallelLogTest.TaskflowDisjointPartitionLogsAreRaceFree`) + `release` (`-O3 -march=native`) — 6/6 GoogleTests passed.

## Next
Proceed to Milestone `C1`: clean-room IEEE 1800-2023 C++23 frontend (`libs/svl_lang`, zero `slang` dependency) + `docs/internals/01-frontend-svl-lang.md`.
