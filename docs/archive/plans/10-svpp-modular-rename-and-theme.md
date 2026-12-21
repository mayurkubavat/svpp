# 10 — Modularization, `sv++` (`svpp`) Rename & Apple Calendar Studio Theme

## 1. Pass A — Zero-Behavior-Change Modularization & File-Size Guardrail

All 10 `.cpp` translation units exceeding 1,000 LOC under `libs/` and `apps/` were split into cohesive **180–919 LOC** translation units sharing private `src/*_internal.hpp` headers with **zero public header/API changes**:

| Former Megafile | Split Translation Units |
| --- | --- |
| `libs/svpp_lang/src/parser.cpp` (3,658 LOC) | `parser_{core,decl,class,sva,crv_cov,stmt,expr}.cpp` + `parser_internal.hpp` |
| `libs/svpp_frontend/src/lower.cpp` (5,849 LOC) | `lower_{scope,behavior,class,crv,cov,stmt,lvalue,expr,sva,helpers}.cpp` + `lower_internal.hpp` |
| `libs/svpp_sim/src/kernel.cpp` (5,544 LOC) | `kernel_{ops,scheduler,state,expr,hvl,crv_cov,systasks,stmt,sva}.cpp` + `kernel_internal.hpp` |
| `libs/svpp_lp/src/lp_engine.cpp` (3,142 LOC) | `lp_{engine,expr,bind,iso_ret,eval}.cpp` + `lp_internal.hpp` |
| `libs/svpp_fc4sc/src/fc4sc_collector.cpp` (1,818 LOC) | `fc4sc_{collector,bins,ucis}.cpp` + `fc4sc_internal.hpp` |
| `libs/svpp_crave/src/crave_solver.cpp` (1,175 LOC) | `crave_{solver,lower}.cpp` + `crave_internal.hpp` |
| `libs/svpp_wavedb/src/wavedb.cpp` (1,077 LOC) | `wavedb.cpp`, `wavedb_evidence.cpp` + `wavedb_internal.hpp` |
| `libs/svpp_vpi/src/vpi.cpp` (1,067 LOC) | `vpi_{session,abi}.cpp` + `vpi_internal.hpp` |
| `libs/svpp_mcp/src/server.cpp` (1,023 LOC) | `server.cpp`, `server_tools.cpp` + `server_internal.hpp` |
| `apps/svpp/main.cpp` (1,338 LOC) | `cli_{args,evidence}.cpp`, `main.cpp` + `cli_internal.hpp` |

Stage 4 of `scripts/gate.sh` now enforces the file-size guardrail across `libs/` and `apps/`:
- **Warning:** `.cpp` > 800 LOC
- **Hard failure:** `.cpp` > 1,200 LOC

## 2. Pass B1 — Canonical `sv++` (`svpp`) Naming Matrix (`g++`/`clang++` Pattern)

| Surface | Value |
| --- | --- |
| User-facing CLI command | `sv++` (symlink `sv++ -> svpp` created via CMake `POST_BUILD` and in `scripts/install_macos_app.sh`) |
| Canonical ASCII binary | `svpp` |
| macOS App Bundle | `/Applications/SV++.app` (`CFBundleIdentifier`: `com.mayurkubavat.svpp`, host binary `svpp-studio`) |
| C++ Namespace & Headers | `svpp::`, `libs/svpp_*/include/svpp/*` |
| CMake Targets & Options | `svpp`, `svpp_*`, `svpp::*`, `SVPP_ENABLE_{CRAVE,FC4SC,LP,SYSTEMC}`, `SVPP_HAS_UVM_SYSTEMC` |
| Wire Schemas & MCP Server | `svpp.evidence/1`, `svpp.ui_state/1`, `svpp.run/1`, `svpp.stats/1`, `svpp.power/1`, MCP server name `"svpp"` |

## 3. Pass B2 — Apple Calendar–Style `sv++` Icon Generator

`scripts/generate_app_icon.py` deterministically renders:
- `apps/svpp-studio/assets/svpp-icon.svg` (1024×1024 macOS squircle: pure white `#FFFFFF` body, `#FF3B30` coral-red top header band with uppercase `SIM` label, bold `#1D1D1F` centerpiece `sv++`, hairline border & macOS depth shadow)
- `apps/svpp-studio/public/favicon.svg` and `apps/svpp-studio/public/logo.svg`
- Full retina `.iconset` (`16×16` through `512×512@2x`) compiled via `rsvg-convert` + `iconutil` into `AppIcon.icns` (`--icns <path>`).

## 4. Pass B3 — Swappable Studio Theme Engine

`apps/svpp-studio/src/themes.ts` drives all Studio surfaces (App chrome, Dockview `--dv-*`, CodeMirror 6 dynamic `Compartment`, HiDPI `TraceView` `<canvas>` via `readWaveformPalette`, and `ConeSchematic`) from semantic CSS custom properties bound to `document.documentElement.dataset.theme` and persisted in `localStorage` under `svpp.theme`:

1. **`apple-calendar-light`** *(default)* — Pure white `#FFFFFF` canvas, `#F5F5F7` chrome, `#E5E5EA`/`#D1D1D6` hairlines, `#1D1D1F` primary ink, `#FF3B30` Apple Calendar Red accent, high-contrast Apple HIG waveform palette.
2. **`apple-calendar-dark`** — Native macOS Dark Calendar (`#1C1C1E` / `#2C2C2E` / `#FF453A`).
3. **`silicon-dark`** — Classic dark EDA waveform workbench palette (`#1E1E1C` / `#5FB3AB`).
4. **`high-contrast`** — High-contrast monochrome + red/blue light theme for reviews and projectors.
