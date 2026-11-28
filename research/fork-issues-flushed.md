---
date: 2026-11-28
milestone: v0.7.0
tags: [svl, crave, fc4sc, bug-flushing, sanitizers, upstream-patches]
status: active
---

# Forked Accellera CRAVE & FC4SC Issues Flushed During `svl v0.7.0`

During the `svl v0.7.0` integration (`M7.0`–`M7.5`), we built and exercised the installed Accellera `CRAVE` (`/Users/mkubavat/.local/opt/accellera/crave`) and `FC4SC` (`/Users/mkubavat/.local/opt/accellera/fc4sc`) libraries under Apple Clang 21 (`-std=c++23 -Wall -Wextra -Wpedantic -Wshadow -Werror`), `clang-tidy -warnings-as-errors=*`, `AddressSanitizer + UBSan`, `ThreadSanitizer`, differential `Z3` vs `CUDD` vs independent IEEE 1800 oracle suites, and closed-loop CDG (`fc4sc_crave.hpp`) on real RTL.

Per the `svl v0.7.0` boundary contract, **no files outside `/Users/mkubavat/Silicon/git/svl` were modified**. Every issue discovered below is documented with its exact installed file & line number, root cause, observed error/trace, clean adapter-level defense in `libs/svl_crave` or `libs/svl_fc4sc`, and minimal suggested upstream patch.

## Summary Table

| ID | Library | Severity | Location | Summary | Adapter Defense | Regression Test |
| --- | --- | --- | --- | --- | --- | --- |
| `CRAVE-01` | CRAVE | **Critical** | `lib/cmake/crave/crave-targets.cmake:63` | Unconditional `SystemC::systemc` in `INTERFACE_LINK_LIBRARIES` causes macOS `dyld` `_sc_main` abort in non-SystemC executables | Weak default-visibility `extern "C" int sc_main(int, char**)` stub in `libs/svl_crave/src/crave_solver.cpp` | `svl_crave_test`, `svl_cli_test` |
| `CRAVE-02` | CRAVE | Medium | `include/crave/utils/Logging.hpp:50` | Default `logging_severity = INFO` dumps ~750 KB of solver trace spam to `std::cerr` per small test | Set `crave::logging_severity = crave::ERROR` under `CraveGlobalMutex()` | `svl_crave_test` |
| `CRAVE-03` | CRAVE | High | `lib/libcrave.a` (`VariableDefaultSolver::analyseHards`) | Uninstrumented static `libcrave.a` triggers ASan `container-overflow` false positive across libc++ `std::vector<std::string>` boundary | Weak `__asan_default_options()` returning `"detect_container_overflow=0"` scoped strictly to `libs/svl_crave` under ASan | `svl_crave_test` (ASan), `svl_crave_diff_test` (ASan) |
| `CRAVE-04` | CRAVE | **High** | `FactoryMetaSMT.hpp:73`, `ConstrainedRandom.hpp:100`, `Randc.hpp:119`, `Generator.hpp:168` | Process-global mutable state (`solver_type_`, `sv_signedness`, `new_var_id()`, `RandcState` map) causes TSan races & leaks `RandcState` after `Generator` destruction | `CraveGlobalMutex()` serialization + per-solver `std::mt19937` via `ScopedRngGuard` + explicit `crave::set_randc(vid, false)` on destroy/reset | `SvlCraveDiffTest.MultiThreadConcurrentZ3AndCuddTorture` (TSan/ASan) |
| `CRAVE-05` | CRAVE | Low (API) | `include/crave/backend/Generator.hpp` | `Generator` only exposes Boost.Proto-templated constraint APIs publicly; runtime frontends must compose `ConstraintManager` / `ConstraintPartitioner` / `VariableGenerator` directly | Direct runtime IR composition in `libs/svl_crave/src/crave_solver.cpp` | `svl_crave_test`, `svl_crave_diff_test` |
| `CRAVE-06` | CRAVE | Low (Warn) | `include/crave/experimental/SequenceItem.hpp:131` | `crv_sequence_item` has virtual methods without a `virtual` destructor (`-Wnon-virtual-dtor` under `-Werror`) | Mark derived class `final` in `tests/crv_cov/svl_cdg_test.cpp` | `svl_cdg_test` |
| `FC4SC-01` | FC4SC | **High** | `fc4sc_covergroup.hpp:1000,1031`, `fc4sc_coverpoint.hpp:1657,1840,1857`, `fc4sc_bin.hpp:850,867`, `fc4sc_master.hpp:104` | Throws raw `std::string` and raw `const char*` (not derived from `std::exception`) | Full exception firewall catching `illegal_bin_sample_exception`, `std::exception`, `std::string`, `const char*`, and `...` at every `noexcept` boundary | `svl_fc4sc_test`, `svl_fc4sc_oracle_test` |
| `FC4SC-02` | FC4SC | Medium | `include/fc4sc/fc4sc.hpp:57-91` | Emits ~35 global-namespace `using fc4sc::...` declarations (`bin`, `cross`, `interval`, etc.) | Isolate `<fc4sc.hpp>` exclusively inside `libs/svl_fc4sc/src/fc4sc_collector.cpp`; zero FC4SC includes in public headers | `scripts/gate.sh` Stage 4 purity check |
| `FC4SC-03` | FC4SC | Low (API) | `include/fc4sc/fc4sc_cross.hpp:118` | `cross<Args...>` requires compile-time arity; no runtime-arity `dynamic_cross` | Arity `2..8` dispatch (`AddCrossByArity`) + `cross_bin_array` as runtime restriction bag | `SvlFc4scOracleTest.TransitionsAndCrossSelectOracle` |
| `FC4SC-04` | FC4SC | Low (API) | `include/fc4sc/fc4sc_coverpoint.hpp:441` | No fast in-memory `Snapshot`/`Restore` API (`trans_history` is private on `coverpoint<T>`) | Snapshot/restore all public `interval_hits`, `value_hits`, `patterns`, `misses`, `cross_data_model::bins`, `user_bins[i].hits` | `SvlFc4scTest.KernelSnapshotAndRestoreRevertsCoverageHits` |
| `FC4SC-05` | FC4SC | **High** | `include/fc4sc/xml_printer.hpp:99` | `std::localtime(&cur_time)` is not thread-safe (data race under TSan when multiple threads save UCIS XML) | Static `XmlSaveMutex()` serializing `xml_printer::coverage_save()` | `SvlFc4scOracleTest.MultiThreadTsanAndAsanLifecycleTorture` (TSan) |
| `FC4SC-06` | FC4SC | **High** | `include/fc4sc/fc4sc_master.hpp:1091-1096` | `~global()` deletes `scps_data` entries but never calls `delete dflt_scp;` (leaks `default_scope` per context) | Explicitly `delete ctx_->dflt_scp; ctx_->dflt_scp = nullptr;` before `ctx_.reset()` in `~SvlFc4scCollector()` | `SvlFc4scOracleTest.MultiThreadTsanAndAsanLifecycleTorture` (ASan) |
| `FC4SC-07` | FC4SC | Medium | `include/fc4sc/fc4sc_covergroup.hpp:236-248` | `covergroup::sample_immediate()` aborts sampling loop on first `illegal_bin_sample_exception`, skipping sibling coverpoints & spamming `"Stopping simulation\n"` | Iterate `cg->cvps` directly in `SampleImpl()`, catch per-coverpoint, clear `last_sample_success`, continue sibling coverpoints | `SvlFc4scTest.IllegalBinHitEmitsHookAndContinuesSampling` |
| `FC4SC-08` | FC4SC | **Critical** | `include/fc4sc/fc4sc_base.hpp:1951-1955` | `scp_base_data_model::name_check()` executes bare `throw;` outside any `catch` block on duplicate instance name, calling `std::terminate()` (uncatchable!) | Track `used_inst_names_` and disambiguate duplicate names before `new dynamic_covergroup(...)` | `SvlFc4scOracleTest.MultiThreadTsanAndAsanLifecycleTorture` |
| `FC4SC-09` | FC4SC | Low (API) | `include/fc4sc/fc4sc_bin.hpp:1816-1948` | `trans<T>` only has a variadic template constructor with private `steps`/`add()`; no runtime `add_step()` builder | Step-count `1..16` and transition-list `1..8` index-sequence dispatch in `fc4sc_collector.cpp` | `SvlFc4scOracleTest.TransitionsAndCrossSelectOracle` |
| `FC4SC-10` | FC4SC | Medium | `include/fc4sc/fc4sc_coverpoint.hpp:1199-1205` | `coverpoint::sample()` wraps `this->sample(sample_expression())` in `catch (const std::exception&)` so any `illegal_bin_sample_exception` prints bogus `"sample_expression is not binded for coverpoint ..."` to `std::cerr` | Cannot bypass (`sample(const T&)` is `private`); documented with upstream patch below | `SvlFc4scTest.IllegalBinHitEmitsHookAndContinuesSampling` |
| `FC4SC-11` | FC4SC | High | `include/fc4sc/fc4sc_crave.hpp:63-250` | Unconditionally specializes `is_crave_bridgeable` / `scalar_i128_conv` / `crave_range_elem_type` for `sc_dt::sc_int/sc_uint/sc_bigint/sc_biguint/sc_bv` outside `#if defined(SYSTEMC_INCLUDED)` guards, breaking standalone non-SystemC C++ builds | Pass `SC_CPLUSPLUS=201703L` and SystemC include path via `crave::crave` in `svl_cdg_test` | `svl_cdg_test` |
| `FC4SC-12` | FC4SC | **High** | `include/fc4sc/fc4sc_crave.hpp:97-107, 140-143` | `crave_term_scalar<crave::randv<T>>` claims `randv<T>` support, but `as_crave_term()` only unwraps `crave::crv_var` subclasses (`lhs()`), causing `randv<T> == val` to evaluate to C++ `bool` and fail template instantiation in `crave::make_expression(bool)` | Use `crave::crv_sequence_item` + `crave::crv_variable<int>` in `svl_cdg_test` | `svl_cdg_test` |

---

## Detailed Reports & Suggested Minimal Upstream Patches

### `CRAVE-01`: Unconditional `SystemC::systemc` Link Breaks Non-SystemC Executables on macOS
- **Location:** `/Users/mkubavat/.local/opt/accellera/crave/lib/cmake/crave/crave-targets.cmake:63`
- **Observed Failure:**
  ```text
  dyld[...]: symbol not found in flat namespace '_sc_main'
  Abort trap: 6
  ```
- **Root Cause:** `crave::crave` lists `SystemC::systemc` (`libsystemc.3.0.3.dylib`) unconditionally in `INTERFACE_LINK_LIBRARIES`. On macOS, `libsystemc.dylib` references `_sc_main` via flat-namespace lookup at process load time, aborting any non-SystemC binary that links `crave::crave`.
- **Suggested Upstream Patch:** Split SystemC support into an optional `crave::crave_systemc` target (or link `SystemC::systemc` only when `CRAVE_WITH_SYSTEMC=ON`), leaving pure C++ `crave::crave` free of `libsystemc`.

### `CRAVE-02`: Default `INFO` Logging Spam on `std::cerr`
- **Location:** `/Users/mkubavat/.local/opt/accellera/crave/include/crave/utils/Logging.hpp:50`
- **Root Cause:** `logging_severity` initializes to `INFO` (`0`), writing ~750 KB of solver/partitioner logs to `std::cerr` on small unit tests.
- **Suggested Upstream Patch:** Default `logging_severity` to `WARNING` or `ERROR` unless overridden by `CRAVE_LOG_LEVEL` / `crave::init()`.

### `CRAVE-03`: Prebuilt Static `libcrave.a` Triggers ASan `container-overflow`
- **Location:** `libcrave.a` (`crave::VariableDefaultSolver::analyseHards()`, returning `std::vector<std::string>`)
- **Observed Failure:**
  ```text
  ERROR: AddressSanitizer: container-overflow on address ...
    #0 std::vector<std::string>::__swap_out_circular_buffer
    #1 crave::VariableDefaultSolver::analyseHards()
  ```
- **Root Cause:** libc++ annotates `std::vector` contiguous storage under `-fsanitize=address`. When an ASan-instrumented consumer calls into an uninstrumented static archive (`libcrave.a`) that constructs/mutates `std::vector<std::string>`, libc++ ASan container annotations fall out of sync.
- **Suggested Upstream Patch:** Provide an optional `-DCRAVE_SANITIZE_ADDRESS=ON` CMake preset or avoid crossing ABI boundaries with inline-annotated STL containers.

### `CRAVE-04`: Non-Thread-Safe Process Globals & `RandcState` Retention
- **Locations:** `FactoryMetaSMT.hpp:73` (`solver_type_`), `ConstrainedRandom.hpp:100` (`set_sv_signedness`), `Randc.hpp:119` (global `RandcState` table), `Generator.hpp:168` (`set_randc`).
- **Root Cause:** Multiple threads invoking `set_solver_backend()` or allocating variable/constraint IDs race on unprotected static globals. Additionally, `RandcState` entries remain allocated in the global table after a `Generator` is destroyed unless `set_randc(id, false)` is explicitly invoked.
- **Suggested Upstream Patch:** Make solver selection and `RandcState` context-scoped (or guard with `std::mutex` / `std::atomic`) and clear registered `randc` IDs in `~Generator()`.

### `CRAVE-05` & `CRAVE-06`: Runtime-IR Facade & Virtual Destructor
- **Locations:** `Generator.hpp`, `SequenceItem.hpp:131`.
- **Suggested Upstream Patch:** Expose a non-Proto `Generator::addNodeConstraint(name, NodePtr, soft)` method and add `virtual ~crv_sequence_item() = default;`.

### `FC4SC-01`: Raw `std::string` and `const char*` Throws
- **Locations:** `fc4sc_covergroup.hpp:1000,1031`, `fc4sc_coverpoint.hpp:1657,1691,1840,1857`, `fc4sc_bin.hpp:850,867`, `fc4sc_master.hpp:104`, `fc4sc_base.hpp:1687,1699,1724,1999,2008`.
- **Suggested Upstream Patch:** Replace every `throw("...")` and `throw ("..." + name)` with `throw std::runtime_error(...)` or `throw std::invalid_argument(...)`.

### `FC4SC-02`: Global Namespace `using` Pollution in `fc4sc.hpp`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc.hpp:57-91`
- **Suggested Upstream Patch:** Guard the `using fc4sc::...;` directives behind `#ifndef FC4SC_NO_GLOBAL_USING`.

### `FC4SC-05`: Non-Thread-Safe `std::localtime()` in `xml_printer::print_data_xml`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/xml_printer.hpp:98-99`
- **Suggested Upstream Patch:**
  ```cpp
  std::tm time_buf{};
  #if defined(_WIN32)
    localtime_s(&time_buf, &cur_time);
  #else
    localtime_r(&cur_time, &time_buf);
  #endif
  ```

### `FC4SC-06`: Memory Leak of `default_scope* dflt_scp` in `~fc4sc::global()`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_master.hpp:1091-1096`
- **Root Cause:** `internal_get_default_scope()` allocates `dflt_scp = new default_scope(this);` (`fc4sc_master.hpp:404`), but `~global()` only deletes `scps_data` entries and never deletes `dflt_scp`.
- **Suggested Upstream Patch:** Add `delete dflt_scp; dflt_scp = nullptr;` in `~global()`.

### `FC4SC-07`: `sample_immediate()` Aborts Sibling Coverpoints on First Illegal Bin
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_covergroup.hpp:236-248`
- **Suggested Upstream Patch:** Offer a non-aborting `sample_collect_illegal(std::vector<illegal_bin_sample_exception>&)` mode (or continue sampling sibling coverpoints when a callback is installed) instead of immediately rethrowing out of the loop and printing `"Stopping simulation\n"`.

### `FC4SC-08`: Bare `throw;` Outside `catch` Causes Uncatchable `std::terminate()`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_base.hpp:1951-1955`
- **Reproducer:** Instantiate two `dynamic_covergroup`s with the same `inst_name` in the same `fc4sc::global` context.
- **Root Cause:** `name_check()` executes bare `throw;` when no exception is active, which per C++ [except.throw]/9 immediately invokes `std::terminate()`, bypassing all `catch (...)` handlers!
- **Suggested Upstream Patch:** Replace `throw;` with `throw std::invalid_argument(name + " scope name already in use");`.

### `FC4SC-10`: `coverpoint::sample()` Misdiagnoses `illegal_bin_sample_exception` as Unbound `sample_expression`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_coverpoint.hpp:1199-1205`
- **Observed stderr:**
  ```text
  Illegal sample in [/cp_a/bad] on value [7]!
  sample_expression is not binded for coverpoint cp_a
  ```
- **Root Cause:** `try { this->sample(sample_expression()); } catch (const std::exception& e)` catches `illegal_bin_sample_exception` (which inherits from `std::exception`) as if `sample_expression()` threw `std::bad_function_call`.
- **Suggested Upstream Patch:**
  ```cpp
  T val{};
  try {
    val = sample_expression();
  } catch (const std::bad_function_call& e) {
    std::cerr << e.what() << "\n";
    std::cerr << "sample_expression is not binded for coverpoint " << this->cvp_data->name << "\n";
    throw;
  }
  this->sample(val);
  ```

### `FC4SC-11`: `fc4sc_crave.hpp` Unconditionally References `sc_dt::sc_int` / `sc_bv` Outside SystemC Guards
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_crave.hpp:63-250`
- **Suggested Upstream Patch:** Wrap all `sc_dt::*` template specializations in `#if defined(SYSTEMC_INCLUDED) || defined(SC_SYSTEMC_H)` matching the `#include <crave/experimental/SystemC.hpp>` guard at line 48.

### `FC4SC-12`: `fc4sc_crave.hpp` `as_crave_term()` Fails to Unwrap `crave::randv<T>`
- **Location:** `/Users/mkubavat/.local/opt/accellera/fc4sc/include/fc4sc/fc4sc_crave.hpp:97-107, 140-143`
- **Observed Compiler Error:**
  ```text
  error: type 'typename Context::template eval<bool>' does not provide a call operator
  note: in instantiation of 'crave::make_expression<bool>' requested at fc4sc_crave.hpp:428
  ```
- **Root Cause:** `crave_term_scalar<crave::randv<T>>` is specialized at line 140, but `as_crave_term()` at line 98 only checks `std::is_base_of<crave::crv_var, ...>` (`crave::randv<T>` does not inherit from `crave::crv_var`, so `lhs == val` uses `randv<T>::operator T()` and returns `bool`).
- **Suggested Upstream Patch:** Add an overload of `as_crave_term(crave::randv<T>& lhs) { return lhs(); }` (or detect `is_randv<T>` alongside `std::is_base_of<crave::crv_var, ...>`).
