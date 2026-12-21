// =============================================================================
// kernel_dpi_call.cpp — IEEE 1800-2023 §35 DPI-C Import Call Marshaling
// =============================================================================

/// @file kernel_dpi_call.cpp
/// @brief Implements `Kernel::Impl::EvalDpiCall`: marshals input/inout/open-array
///        arguments, routes built-in UVM and IEEE 1801 UPF DPI bridges, invokes
///        external `-sv_lib` DPI-C imports with resolved context scope, and
///        writes back output/inout arguments.

#include <fmt/format.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

Kernel::Impl::EvalVal Kernel::Impl::EvalDpiCall(
    const ir::SimDesign& design, const StateBuffer& state, const ir::SimSubprogram& sub,
    const std::vector<ir::IrExprPtr>& args,
    const std::vector<std::optional<ir::IrLvalue>>& arg_lvals,
    const std::vector<Logic4>& caller_locals, uint64_t now, uint32_t rec_depth) {
  std::vector<DpiArgVal> dpi_args;
  dpi_args.reserve(sub.args.size());
  for (size_t i = 0; i < sub.args.size(); ++i) {
    DpiArgVal dv;
    dv.bits = Logic4::Zero(sub.args[i].width, sub.args[i].is_signed);
    if (sub.args[i].is_open_array && i < args.size()) {
      (void)MarshalDpiOpenArrayIn(design, state, sub.args[i], *args[i], caller_locals, now,
                                  rec_depth, dv);
    } else if (sub.args[i].dir != ir::ArgDir::kOutput && i < args.size()) {
      const EvalVal av =
          EvalExpr(design, state, *args[i], caller_locals, now, rec_depth + 1, sub.args[i].width);
      dv.is_string = av.is_string || (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = av.is_real || (sub.args[i].dpi_type == ir::DpiTypeKind::kReal) ||
                   (sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal);
      dv.real_val = dv.is_real ? EvalValAsDouble(av) : 0.0;
      dv.str = av.str;
      dv.bits = dv.is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(dv.real_val), false)
                           : av.logic.Resize(sub.args[i].width, sub.args[i].is_signed);
    } else {
      dv.is_string = (sub.args[i].dpi_type == ir::DpiTypeKind::kString);
      dv.is_real = (sub.args[i].dpi_type == ir::DpiTypeKind::kReal) ||
                   (sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal);
    }
    dpi_args.push_back(std::move(dv));
  }

  // Built-in Accellera UVM 1.2 & 1800.2-2020 cmdline, POSIX regex & HDL backdoor DPI bridge.
  StateBuffer* target_state = (mut_state_for_calls_ != nullptr)
                                  ? mut_state_for_calls_
                                  : (owner_kernel_ != nullptr ? &owner_kernel_->state_ : nullptr);
  if (target_state != nullptr) {
    if (auto uvm_res = TryCallUvmDpiBridge(design, *target_state, sub, dpi_args, now);
        uvm_res.has_value()) {
      for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
        const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
        if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
          std::vector<Logic4> fallback_locs = caller_locals;
          std::vector<Logic4>& clocs =
              (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
          CommitBlockingLvalue(design, *target_state, *lv,
                               dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                               clocs, now, current_proc_,
                               dpi_args[i].is_string
                                   ? std::optional<std::string_view>(dpi_args[i].str)
                                   : std::nullopt);
        }
      }
      return *uvm_res;
    }
  }

  // Built-in IEEE 1801 `package UPF;` DPI-C bridge (`systemc_lp_upf_pkg.sv` / builtin `UPF`):
  // routes directly into the attached `sim::PowerIntentEngine` so standard SV
  // `import UPF::*;` testbenches work out-of-the-box without external `-sv_lib`.
  if (auto upf_res = TryCallUpfDpiBridge(design, sub, dpi_args, now); upf_res.has_value()) {
    return *upf_res;
  }

  if (owner_kernel_ == nullptr || owner_kernel_->dpi_ == nullptr) {
    runtime_error = Error::Make(
        ErrorCode::kRuntime,
        fmt::format("DPI-C import '{}' invoked without loaded library (-sv_lib)", sub.dpi_c_name),
        sub.loc);
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
  }

  // Resolve DPI context scope (IEEE 1800-2023 §35.5.3): declaration scope > exec scope > process.
  std::string_view scope_path;
  if (sub.dpi_scope.IsValid() && sub.dpi_scope.Index() < design.scopes.size()) {
    scope_path = design.scopes[sub.dpi_scope.Index()].full_path;
  } else if (current_exec_scope_.IsValid() && current_exec_scope_.Index() < design.scopes.size()) {
    scope_path = design.scopes[current_exec_scope_.Index()].full_path;
  } else if (current_proc_.IsValid() && current_proc_.Index() < design.processes.size()) {
    const ScopeId psc = design.processes[current_proc_.Index()].scope;
    if (psc.IsValid() && psc.Index() < design.scopes.size()) {
      scope_path = design.scopes[psc.Index()].full_path;
    }
  }

  auto res = owner_kernel_->dpi_->CallImport(sub, scope_path, dpi_args);
  if (!res.has_value()) {
    runtime_error = res.error();
    stop_requested = true;
    return EvalVal{.is_string = false, .logic = Logic4::AllX(sub.return_width, sub.return_signed)};
  }

  // Write back `output` / `inout` arguments (open arrays, reals, strings, and packed vectors).
  if (mut_state_for_calls_ != nullptr) {
    for (size_t i = 0; i < sub.args.size() && i < arg_lvals.size(); ++i) {
      const std::optional<ir::IrLvalue>& lv = arg_lvals[i];
      if (sub.args[i].dir != ir::ArgDir::kInput && lv.has_value()) {
        std::vector<Logic4> fallback_locs = caller_locals;
        std::vector<Logic4>& clocs =
            (caller_locals_for_calls_ != nullptr) ? *caller_locals_for_calls_ : fallback_locs;
        if (sub.args[i].is_open_array && dpi_args[i].is_open_array) {
          MarshalDpiOpenArrayOut(design, *mut_state_for_calls_, sub.args[i], *lv, clocs,
                                 dpi_args[i]);
        } else if (sub.args[i].dpi_type == ir::DpiTypeKind::kReal ||
                   sub.args[i].dpi_type == ir::DpiTypeKind::kShortReal) {
          const double rv =
              dpi_args[i].is_real
                  ? dpi_args[i].real_val
                  : std::bit_cast<double>(dpi_args[i].bits.Resize(64, false).ToU64().value_or(0));
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv,
                               Logic4::FromU64(64u, std::bit_cast<uint64_t>(rv), false), clocs, now,
                               current_proc_);
        } else {
          CommitBlockingLvalue(design, *mut_state_for_calls_, *lv,
                               dpi_args[i].bits.Resize(sub.args[i].width, sub.args[i].is_signed),
                               clocs, now, current_proc_,
                               dpi_args[i].is_string
                                   ? std::optional<std::string_view>(dpi_args[i].str)
                                   : std::nullopt);
        }
      }
    }
  }

  if (sub.returns_void) {
    return EvalVal{.is_string = false, .logic = Logic4::Zero(1)};
  }
  return EvalVal{
      .is_string = res->is_string,
      .is_real = res->is_real,
      .real_val = res->real_val,
      .logic = res->is_real ? Logic4::FromU64(64, std::bit_cast<uint64_t>(res->real_val), false)
                            : res->bits.Resize(sub.return_width, sub.return_signed),
      .str = std::move(res->str),
  };
}

}  // namespace svpp::sim
