#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

# Locate clang-format / clang-tidy (prefer PATH, fall back to Homebrew LLVM on macOS).
find_llvm_tool() {
    local tool="$1"
    if command -v "$tool" >/dev/null 2>&1; then
        command -v "$tool"
        return 0
    fi
    for dir in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin; do
        if [[ -x "${dir}/${tool}" ]]; then
            echo "${dir}/${tool}"
            return 0
        fi
    done
    return 1
}

CLANG_FORMAT="$(find_llvm_tool clang-format || true)"
CLANG_TIDY="$(find_llvm_tool clang-tidy || true)"

echo "==> [1/6] Checking C++23 formatting (clang-format)"
CPP_FILES=()
while IFS= read -r -d '' f; do
    CPP_FILES+=("$f")
done < <(find libs apps/svpp apps/svpp-studio/host tests -path 'tests/fixtures' -prune -o -type f \( -name '*.hpp' -o -name '*.cpp' \) -print0 2>/dev/null)

if [[ ${#CPP_FILES[@]} -gt 0 ]]; then
    if [[ -n "${CLANG_FORMAT}" ]]; then
        "${CLANG_FORMAT}" --dry-run --Werror "${CPP_FILES[@]}"
    else
        echo "WARNING: clang-format not installed; skipping format check."
    fi
fi

echo "==> [2/6] Building & testing Debug preset (strict -Werror, -fno-exceptions -fno-rtti)"
cmake --preset dev
cmake --build --preset dev
ctest --preset dev --output-on-failure

echo "==> [3/6] Running clang-tidy static analysis"
if [[ -n "${CLANG_TIDY}" && -f out/build/dev/compile_commands.json ]]; then
    LIB_SRCS=()
    while IFS= read -r -d '' f; do
        LIB_SRCS+=("$f")
    done < <(find libs -type f -name '*.cpp' -print0 2>/dev/null)
    if [[ ${#LIB_SRCS[@]} -gt 0 ]]; then
        EXTRA_ARGS=(--extra-arg="-Wno-missing-designated-field-initializers")
        if [[ "$(uname -s)" == "Darwin" ]]; then
            SDK_PATH="$(xcrun --show-sdk-path)"
            EXTRA_ARGS+=(--extra-arg="-isysroot${SDK_PATH}")
        fi
        "${CLANG_TIDY}" -p out/build/dev "${EXTRA_ARGS[@]}" "${LIB_SRCS[@]}"
    fi
else
    echo "WARNING: clang-tidy not available; skipping static analysis."
fi

echo "==> [4/6] Checking strict acyclic #include DAG & purity boundaries"
# svpp_base must never include higher-layer svpp/svlang headers or HTTP/socket/LLM headers.
if grep -rnE '#include[[:space:]]*[<"](sv/(syntax|sema)/|svpp/(ir|frontend|sim|wavedb|control|query|sc|dpi|vpi|mcp|ai|crave|fc4sc|lp|ams|tcl)/)' libs/svpp_base/ ; then
    echo "ERROR: libs/svpp_base violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"](sv/(syntax|sema)/|svpp/(frontend|sim|wavedb|control|query|sc|dpi|vpi|mcp|ai|crave|fc4sc|lp|ams|tcl)/)' libs/svpp_ir/ ; then
    echo "ERROR: libs/svpp_ir must never depend on sv::syntax/sv::sema or higher layers!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"](sv/(syntax|sema)/|svpp/(frontend|wavedb|control|query|sc|dpi|vpi|mcp|ai|crave|fc4sc|lp|ams|tcl)/)' libs/svpp_sim/ ; then
    echo "ERROR: libs/svpp_sim must never depend on sv::syntax/sv::sema or higher layers!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]svpp/(crave|fc4sc|lp|ams|tcl)/' libs/svpp_base/ libs/svpp_ir/ libs/svpp_frontend/ libs/svpp_sim/ libs/svpp_wavedb/ libs/svpp_control/ libs/svpp_query/ libs/svpp_mcp/ libs/svpp_sc/ libs/svpp_dpi/ libs/svpp_vpi/ libs/svpp_sdk/ libs/svpp_ai/ ; then
    echo "ERROR: core/cosim libraries must NEVER depend on leaf adapters svpp_crave, svpp_fc4sc, svpp_lp, svpp_ams, or svpp_tcl!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"](crave/|fc4sc|z3|cudd|boost/|systemc|sysc_lp/|systemc-lp|uvm|tcl\.h)' libs/svpp_base/ libs/svpp_ir/ libs/svpp_frontend/ libs/svpp_sim/ libs/svpp_wavedb/ libs/svpp_control/ libs/svpp_query/ libs/svpp_mcp/ libs/svpp_dpi/ libs/svpp_vpi/ libs/svpp_sdk/ ; then
    echo "ERROR: core/cosim libraries must have ZERO CRAVE/FC4SC/Z3/CUDD/Boost/SystemC/systemc-lp/UVM/Tcl header dependencies!"
    exit 1
fi
# Strictly isolate tcl.h to libs/svpp_tcl/src/ only (zero tcl.h in public headers, other libs, or apps).
if grep -rnE --exclude-dir=node_modules '#include[[:space:]]*[<"](.*/)?tcl\.h[>"]' libs/ apps/ | grep -v '^libs/svpp_tcl/src/' ; then
    echo "ERROR: tcl.h must ONLY be included inside libs/svpp_tcl/src/!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]svpp/tcl/' apps/svpp-studio/host/ ; then
    echo "ERROR: apps/svpp-studio/host must NEVER depend on svpp_tcl!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]svpp/control/' libs/svpp_wavedb/ ; then
    echo "ERROR: libs/svpp_wavedb must never depend on svpp_control!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"](sv/(syntax|sema)/|svpp/(query|sc|dpi|vpi|sdk)/)' libs/svpp_control/ ; then
    echo "ERROR: libs/svpp_control violates acyclic include DAG!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"](sys/socket\.h|netdb\.h|arpa/inet\.h|curl/|boost/beast|httplib\.h)' libs/svpp_base/ libs/svpp_ir/ libs/svpp_frontend/ libs/svpp_sim/ libs/svpp_wavedb/ libs/svpp_control/ libs/svpp_query/ libs/svpp_mcp/ libs/svpp_sc/ libs/svpp_dpi/ libs/svpp_vpi/ libs/svpp_sdk/ ; then
    echo "ERROR: core/cosim libraries must have zero HTTP/network socket dependencies!"
    exit 1
fi
if grep -rnE '#include[[:space:]]*[<"]svpp/(frontend|mcp|ai)/' libs/svpp_wavedb/ libs/svpp_control/ libs/svpp_query/ libs/svpp_sc/ libs/svpp_dpi/ libs/svpp_vpi/ ; then
    echo "ERROR: svpp_wavedb/svpp_control/svpp_query/svpp_sc/svpp_dpi/svpp_vpi violate acyclic include DAG!"
    exit 1
fi
# Optional leaf adapters svpp_crave, svpp_fc4sc, svpp_lp, svpp_ams & svpp_tcl must never pull frontend/HTTP/MCP/AI headers.
for adapter_dir in libs/svpp_crave libs/svpp_fc4sc libs/svpp_lp libs/svpp_ams libs/svpp_tcl; do
    if [[ -d "${adapter_dir}" ]]; then
        if grep -rnE '#include[[:space:]]*[<"]svpp/(frontend|mcp|ai)/' "${adapter_dir}" ; then
            echo "ERROR: ${adapter_dir} violates leaf adapter DAG boundary!"
            exit 1
        fi
        if grep -rnE '#include[[:space:]]*[<"](sys/socket\.h|netdb\.h|arpa/inet\.h|curl/|boost/beast|httplib\.h)' "${adapter_dir}" ; then
            echo "ERROR: ${adapter_dir} must have zero HTTP/network socket dependencies!"
            exit 1
        fi
    fi
done
# Ensure zero Rust files remain in the C++23 tree.
if find libs apps/svpp tests -name '*.rs' | grep -q . ; then
    echo "ERROR: Rust source file found inside C++23 tree!"
    exit 1
fi
# Enforce overlay-aware state reads (`ReadEffectiveSignal` / `ReadEffectiveBitWithOverlay` /
# `ReadArrayElemWithOverlay`) across `libs/svpp_sim/src` outside raw-buffer infrastructure TUs.
if grep -rnE '(\.|->)Read(Effective|EffectiveBit|ArrayElem)\(' libs/svpp_sim/src \
    | grep -vE '^libs/svpp_sim/src/(kernel_internal\.hpp|kernel_sva_sampled\.cpp|clocking_runtime\.cpp|checkpoint\.cpp|checkpoint_load\.cpp|hvl_gc\.cpp|vcd\.cpp|kernel_dump_tr\.cpp|code_coverage\.cpp|kernel_pure_eval\.cpp|kernel_pure_stmt\.cpp|kernel_gls_timing\.cpp|kernel_gls_tchk\.cpp|kernel_gls_timing_paths\.cpp|kernel_gate_switch\.cpp|kernel_gate_switch_eval\.cpp|kernel_state\.cpp|kernel_debug_force\.cpp|kernel_profiler_debug\.cpp|kernel_scheduler_init\.cpp|kernel_scheduler\.cpp|kernel_regions\.cpp|kernel_hvl_stmt\.cpp):' ; then
    echo "ERROR: Raw StateBuffer::Read(Effective|EffectiveBit|ArrayElem) outside infrastructure allowlist! Use ReadEffectiveSignal / ReadEffectiveBitWithOverlay / ReadArrayElemWithOverlay."
    exit 1
fi
# Enforce ScopeContext lookup helpers (`FindDirect*`, `FindSignalType`, `FindArrayElemType`,
# `LookupScope*`) across `libs/svpp_frontend/src` (excluding `SimClockingBlock::signals`).
if grep -rnE '(->|\.)(signal_types|array_elem_types|signals|arrays)\.(find|contains|at)\(' libs/svpp_frontend/src \
    | grep -vE '^libs/svpp_frontend/src/(lower_context\.hpp|lower_helpers\.cpp):' \
    | grep -vE '(^|[^[:alnum:]_])cb\.signals\.(find|contains|at)\(' ; then
    echo "ERROR: Direct ScopeContext map lookup outside lower_context.hpp / lower_helpers.cpp! Use FindDirect* / FindSignalType / FindArrayElemType / LookupScope*."
    exit 1
fi
# File-size guardrail on `libs/` and `apps/` `.cpp` files (warn >800 LOC, fail >1,200 LOC).
SIZE_FAIL=0
while IFS= read -r -d '' cppf; do
    lines="$(wc -l < "${cppf}" | tr -d '[:space:]')"
    if (( lines > 1200 )); then
        echo "ERROR: ${cppf} has ${lines} LOC (exceeds hard limit of 1200 LOC)!"
        SIZE_FAIL=1
    elif (( lines > 800 )); then
        echo "WARNING: ${cppf} has ${lines} LOC (exceeds soft target of 800 LOC)"
    fi
done < <(find libs apps -path '*/node_modules' -prune -o -type f -name '*.cpp' -print0 2>/dev/null)
if (( SIZE_FAIL != 0 )); then
    exit 1
fi
echo "Module DAG, purity & file-size boundaries clean."

echo "==> [5/6] Building & testing ASan + UBSan preset"
cmake --preset asan-ubsan
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan --output-on-failure

echo "==> [6/6] Building & testing ThreadSanitizer (TSan) & Release presets"
cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan --output-on-failure
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure

echo "svpp C++23 gate: ALL CHECKS PASSED"
