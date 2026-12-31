// =============================================================================
// initreg_config.hpp — Deterministic Path-Hashed Register Initialization Helper
// =============================================================================

/// @file initreg_config.hpp
/// @brief Internal planner and deterministic SplitMix64/FNV-1a initializer for
///        `--initreg` / `--initreg-seed` / `--initreg-config` and `+initreg+*`
///        plusargs inside `svpp_sim`.

#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::sim::detail {

/// @brief Resolved `t = 0` register initialization plan merged from `RunOptions::initreg`,
///        `RunOptions::plusargs`, and any referenced `--initreg-config` file.
struct ResolvedInitRegPlan {
  InitRegMode default_mode = InitRegMode::kNone;
  uint64_t seed = 1u;
  std::vector<InitRegRule> rules;
  bool active = false;

  /// @brief Evaluates the effective `InitRegMode` for a signal or array in @p scope.
  [[nodiscard]] InitRegMode ModeForScope(const ir::SimDesign& design, ScopeId scope,
                                         std::string_view full_path) const noexcept;

  /// @brief Computes the initialized `Logic4` value for packed signal @p sig.
  [[nodiscard]] Logic4 InitSignalValue(const ir::SimDesign& design, const ir::SimSignal& sig,
                                       const Logic4& base_init) const;

  /// @brief Returns the active `InitRegMode` for unpacked array @p arr (`kNone` if ineligible).
  [[nodiscard]] InitRegMode ModeForArray(const ir::SimDesign& design,
                                         const ir::SimArray& arr) const noexcept;

  /// @brief Computes the uniform initialized element value for `kZero` / `kOne` arrays.
  [[nodiscard]] Logic4 InitArrayUniformValue(const ir::SimArray& arr, InitRegMode mode) const;

  /// @brief Populates every element of unpacked array @p arr in @p state with path+index-hashed
  ///        deterministic random bits.
  void PopulateRandomArray(StateBuffer& state, ArrayId aid, const ir::SimArray& arr) const;
};

/// @brief Resolves `RunOptions::initreg`, `+initreg+*` plusargs, and optional config file into a
///        deterministic plan, failing closed on missing/malformed config or invalid plusargs.
[[nodiscard]] Result<ResolvedInitRegPlan> ResolveInitRegPlan(const RunOptions& options);

}  // namespace svpp::sim::detail
