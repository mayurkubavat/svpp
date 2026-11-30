---
date: 2026-11-28
milestone: v0.8.0-svpp
tags: [svpp, refactor, modularization, theme, apple-calendar, studio]
status: complete
---

# `svl` → `sv++` (`svpp`) Modularization, Atomic Rename & Apple Calendar Studio Theme

## Summary

Executed cleanly on branch `feat/svpp-modular-and-theme` off `main` (`22b4056`) in two logically separated commits:

1. **Pass A — Zero-Behavior-Change Modularization + File-Size Guardrail:**
   - Split all 10 `.cpp` megafiles > 1,000 LOC (`lower.cpp` 5,849 LOC, `kernel.cpp` 5,544 LOC, `parser.cpp` 3,658 LOC, `lp_engine.cpp` 3,142 LOC, `fc4sc_collector.cpp` 1,818 LOC, `main.cpp` 1,338 LOC, `crave_solver.cpp` 1,175 LOC, `wavedb.cpp` 1,077 LOC, `vpi.cpp` 1,067 LOC, `server.cpp` 1,023 LOC) into cohesive 180–919 LOC translation units sharing private `src/*_internal.hpp` headers.
   - Added Stage 4 file-size guardrail to `scripts/gate.sh` (warn >800 LOC, fail >1,200 LOC).
   - Passed all 6 stages of `./scripts/gate.sh` (including `clang-tidy -warnings-as-errors=*` on all 58 library `.cpp` files, ASan+UBSan, TSan, and Release).

2. **Pass B — Atomic `svl` → `sv++` (`svpp`) Rename + Apple Calendar Logo & Swappable Theme Engine:**
   - Renamed `libs/svl_*` → `libs/svpp_*`, `include/svl/` → `include/svpp/`, `apps/svl` → `apps/svpp`, `apps/svl-studio` → `apps/svpp-studio`, `namespace svl` → `namespace svpp`, CMake targets/options `SVPP_ENABLE_*`, and test suites `svpp_*_test.cpp`.
   - Added CMake `POST_BUILD` symlink `sv++ -> svpp` beside `svpp` so `sv++ --version` and `svpp --version` both report `sv++ 0.8.0 (C++23)`.
   - Built deterministic Apple Calendar–style icon generator (`scripts/generate_app_icon.py`) producing `svpp-icon.svg`, `favicon.svg`, `logo.svg`, and verified macOS `AppIcon.icns`.
   - Implemented `apps/svpp-studio/src/themes.ts` with 4 live-swappable presets (`apple-calendar-light` default, `apple-calendar-dark`, `silicon-dark`, `high-contrast`), wired App shell, Dockview, CodeMirror 6 `Compartment`, and `TraceView` `<canvas>` to resolved CSS custom properties, persisted under `localStorage["svpp.theme"]`, and added Vitest coverage (`src/themes.test.ts`).

## Key Engineering Notes

- **Audit before mass rename:** Running a `git ls-files` token audit before Pass B caught IEEE 1800 DPI-C `svLogic`/`svLogicVecVal`, `ParseSvLiteral`, and `svlang` identifiers so case-sensitive prefix-aware replacement had zero false positives.
- **Node 25 + jsdom `localStorage` shim:** Node 25 injects an experimental stub `globalThis.localStorage` without `--localstorage-file` that shadows jsdom's `Storage`; installing a clean in-memory `Storage` fallback in `src/test/setup.ts` keeps Vitest theme persistence tests deterministic across Node versions.
