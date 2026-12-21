#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

FUZZ_SECONDS="${SVPP_FUZZ_SECONDS:-15}"
FUZZ_MAX_LEN="${SVPP_FUZZ_MAX_LEN:-4096}"
FUZZ_TIMEOUT="${SVPP_FUZZ_TIMEOUT:-10}"
FUZZ_BUILD_DIR="${SVPP_FUZZ_BUILD_DIR:-out/build/fuzz}"
LP_MODE="${SVPP_ENABLE_LP:-AUTO}"

find_fuzz_clang() {
  local cand
  for cand in \
    "${SVPP_FUZZ_CXX:-}" \
    "/opt/homebrew/opt/llvm/bin/clang++" \
    "/usr/local/opt/llvm/bin/clang++" \
    "$(command -v clang++ 2>/dev/null || true)"; do
    if [[ -n "${cand}" && -x "${cand}" ]]; then
      echo "${cand}"
      return 0
    fi
  done
  return 1
}

FUZZ_CXX="$(find_fuzz_clang || true)"
if [[ -z "${FUZZ_CXX}" ]]; then
  echo "ERROR: Could not locate Clang with libFuzzer support." >&2
  echo "Hint: install Homebrew LLVM on macOS (brew install llvm) or set SVPP_FUZZ_CXX." >&2
  exit 1
fi
FUZZ_CC="${FUZZ_CXX%++}"
if [[ ! -x "${FUZZ_CC}" ]]; then
  FUZZ_CC="$(dirname "${FUZZ_CXX}")/clang"
fi

echo "==> LibFuzzer toolchain: ${FUZZ_CXX}"
"${FUZZ_CXX}" --version | head -n 1

echo "==> Configuring fuzz build in ${FUZZ_BUILD_DIR}"
cmake -S . -B "${FUZZ_BUILD_DIR}" -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER="${FUZZ_CC}" \
  -DCMAKE_CXX_COMPILER="${FUZZ_CXX}" \
  -DSVPP_ENABLE_FUZZERS=ON \
  -DSVPP_BUILD_TESTS=OFF \
  -DSVPP_ENABLE_CRAVE=OFF \
  -DSVPP_ENABLE_FC4SC=OFF \
  -DSVPP_ENABLE_AMS=OFF \
  -DSVPP_ENABLE_TCL=OFF \
  -DSVPP_ENABLE_LP="${LP_MODE}"

TARGETS=(
  svpp_fuzz_lexer_pp
  svpp_fuzz_parser_elab
  svpp_fuzz_vcd_loader
  svpp_fuzz_ui_command
  svpp_fuzz_sim_short
)

if grep -q '^SVPP_HAS_LP:.*=ON$' "${FUZZ_BUILD_DIR}/CMakeCache.txt" 2>/dev/null || \
   [[ -d "${FUZZ_BUILD_DIR}/libs/svpp_lp" ]]; then
  TARGETS+=(svpp_fuzz_upf_loader)
fi

echo "==> Building ${#TARGETS[@]} LibFuzzer targets: ${TARGETS[*]}"
cmake --build "${FUZZ_BUILD_DIR}" --target "${TARGETS[@]}"

if [[ "$(uname -s)" == "Darwin" ]]; then
  export ASAN_OPTIONS="abort_on_error=1:symbolize=1"
else
  export ASAN_OPTIONS="detect_leaks=1:abort_on_error=1:symbolize=1"
fi
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

FAIL=0
SUMMARY_LINES=()

for tgt in "${TARGETS[@]}"; do
  bin="${FUZZ_BUILD_DIR}/tests/fuzz/${tgt}"
  seed_dir="tests/fuzz/corpus/${tgt}"
  work_dir="${FUZZ_BUILD_DIR}/work_corpus/${tgt}"
  art_dir="${FUZZ_BUILD_DIR}/artifacts/${tgt}"
  log_file="${FUZZ_BUILD_DIR}/${tgt}.log"

  rm -rf "${work_dir}" "${art_dir}"
  mkdir -p "${work_dir}" "${art_dir}"
  if [[ -d "${seed_dir}" ]]; then
    cp -f "${seed_dir}"/* "${work_dir}/" 2>/dev/null || true
  fi

  rss_limit=1024
  if [[ "${tgt}" == "svpp_fuzz_upf_loader" ]]; then
    # macOS Tcl 8.5 slab allocator retains per-interp arenas across thousands of Tcl_CreateInterp calls.
    rss_limit=4096
  fi

  echo "==> Fuzzing ${tgt} (${FUZZ_SECONDS}s, max_len=${FUZZ_MAX_LEN}, timeout=${FUZZ_TIMEOUT}s)"
  if "${bin}" "${work_dir}" \
      -max_total_time="${FUZZ_SECONDS}" \
      -max_len="${FUZZ_MAX_LEN}" \
      -timeout="${FUZZ_TIMEOUT}" \
      -rss_limit_mb="${rss_limit}" \
      -print_final_stats=1 \
      -artifact_prefix="${art_dir}/" \
      >"${log_file}" 2>&1; then
    done_line="$(grep -E '^#[0-9]+[[:space:]]+DONE' "${log_file}" | tail -n 1 || true)"
    execs="$(grep -E '^stat::number_of_executed_units:' "${log_file}" | tail -n 1 | awk '{print $2}' || echo '0')"
    eps="$(grep -E '^stat::average_exec_per_sec:' "${log_file}" | tail -n 1 | awk '{print $2}' || echo '0')"
    corpus_cnt="$(find "${work_dir}" -maxdepth 1 -type f | wc -l | tr -d '[:space:]')"
    if [[ ! "${execs}" =~ ^[0-9]+$ ]] || (( execs == 0 )); then
      echo "    FAIL ${tgt}! Fuzzer executed 0 units (see ${log_file})" >&2
      tail -n 30 "${log_file}" >&2
      SUMMARY_LINES+=("  FAIL  ${tgt} (0 execs; see ${log_file})")
      FAIL=1
    else
      echo "    PASS ${tgt}: execs=${execs} exec/s=${eps} corpus=${corpus_cnt} (${done_line})"
      SUMMARY_LINES+=("  PASS  ${tgt}: execs=${execs}, exec/s=${eps}, corpus=${corpus_cnt}")
    fi
  else
    echo "    FAIL ${tgt}! Tail of ${log_file}:" >&2
    tail -n 60 "${log_file}" >&2
    echo "    Artifacts in ${art_dir}:" >&2
    ls -la "${art_dir}" >&2 || true
    SUMMARY_LINES+=("  FAIL  ${tgt} (see ${log_file})")
    FAIL=1
  fi
done

echo ""
echo "==> LibFuzzer Smoke Summary"
for line in "${SUMMARY_LINES[@]}"; do
  echo "${line}"
done

if (( FAIL != 0 )); then
  echo "LibFuzzer smoke suite FAILED." >&2
  exit 1
fi

echo "LibFuzzer smoke suite PASSED (0 crashes / 0 UBSan / 0 hangs)."
