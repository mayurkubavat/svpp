// =============================================================================
// svpp/crave/crave_solver.hpp — Leaf Accellera CRAVE Adapter (IEEE 1800 §18)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `libs/svpp_crave` is a strict leaf adapter implementing `svpp::sim::ConstraintSolver`
// using the installed Accellera CRAVE library (with both Z3 SMT and CUDD BDD
// metaSMT backends).
//
// Separation-of-concerns boundary:
//   * This public header includes ZERO `crave`, `metaSMT`, `z3`, `cudd`, `Boost`,
//     or `SystemC` headers so core `svl` libraries remain 100% `-fno-exceptions
//     -fno-rtti` and free of third-party solver contamination.
//   * `src/crave_solver.cpp` compiles with `-fexceptions -frtti`, catches EVERY
//     exception (`std::exception`, `std::string`, `const char*`, `...`) at the
//     boundary, and translates it into `svpp::Error` / `svpp::Result<T>`.
//   * Global mutable state inside CRAVE (`FactoryMetaSMT::solver_type_`,
//     `set_sv_signedness`, `RandcState` registry) is serialized behind an
//     adapter-level mutex while each solver owns its own deterministic
//     `std::mt19937` stream entered via `crave::ScopedRngGuard`.
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

#include "svpp/sim/crv_port.hpp"

namespace svpp::crave_adapter {

/// CRAVE metaSMT solver backend selection (`--solver z3|cudd`).
enum class CraveBackend : uint8_t {
  kZ3,
  kCudd,
};

/// Configuration for `CreateCraveSolver()`.
struct CraveOptions {
  CraveBackend backend = CraveBackend::kZ3;
  uint32_t seed = 1;
};

/// Returns true if the requested CRAVE backend (`Z3` or `CUDD`) is compiled in.
[[nodiscard]] bool IsCraveBackendAvailable(CraveBackend backend) noexcept;

/// Parses `"z3"` / `"cudd"` (case-insensitive) into `CraveBackend`.
[[nodiscard]] std::optional<CraveBackend> ParseCraveBackend(std::string_view name) noexcept;

/// Constructs a concrete `sim::ConstraintSolver` backed by Accellera CRAVE.
[[nodiscard]] std::unique_ptr<sim::ConstraintSolver> CreateCraveSolver(CraveOptions options = {});

}  // namespace svpp::crave_adapter
