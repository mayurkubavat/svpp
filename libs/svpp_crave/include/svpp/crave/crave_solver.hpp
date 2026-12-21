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
//   * Implementation translation units under `libs/svpp_crave/src/` compile with
//     `-fexceptions -frtti`, catch EVERY exception (`std::exception`,
//     `std::string`, `const char*`, `...`) at the boundary, and translate it
//     into `svpp::Error` / `svpp::Result<T>`.
//   * Global mutable state inside CRAVE (`FactoryMetaSMT::solver_type_`,
//     `set_sv_signedness`, `RandcState` registry) is serialized behind an
//     adapter-level mutex while each solver owns its own deterministic
//     `std::mt19937` stream entered via `crave::ScopedRngGuard`.
// =============================================================================

/// @file crave_solver.hpp
/// @brief Public leaf adapter factory and backend configuration for Accellera CRAVE.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

#include "svpp/sim/crv_port.hpp"

/// @brief Leaf Accellera CRAVE constraint solver adapter namespace.
namespace svpp::crave_adapter {

/// @brief CRAVE metaSMT solver backend selection (`--solver z3|cudd`).
enum class CraveBackend : uint8_t {
  kZ3,    ///< Z3 SMT bit-vector solver backend.
  kCudd,  ///< CUDD BDD solver backend.
};

/// @brief Configuration options passed to `CreateCraveSolver()`.
struct CraveOptions {
  CraveBackend backend = CraveBackend::kZ3;  ///< Selected metaSMT backend engine.
  uint32_t seed = 1;                         ///< Initial PRNG seed (`0` is normalized to `1`).
};

/// @brief Checks whether the requested CRAVE backend is compiled into this build.
/// @param backend Target CRAVE solver backend to query.
/// @return `true` if `backend` is available at runtime; `false` otherwise.
[[nodiscard]] bool IsCraveBackendAvailable(CraveBackend backend) noexcept;

/// @brief Parses a backend name (`"z3"` or `"cudd"`, case-insensitive) into `CraveBackend`.
/// @param name Backend name string to parse.
/// @return Matching `CraveBackend` enumerator, or `std::nullopt` if unrecognized.
[[nodiscard]] std::optional<CraveBackend> ParseCraveBackend(std::string_view name) noexcept;

/// @brief Constructs a concrete `sim::ConstraintSolver` backed by Accellera CRAVE.
/// @param options Backend selection and deterministic PRNG seed configuration.
/// @return Newly allocated CRAVE-backed `sim::ConstraintSolver` instance.
[[nodiscard]] std::unique_ptr<sim::ConstraintSolver> CreateCraveSolver(CraveOptions options = {});

}  // namespace svpp::crave_adapter
