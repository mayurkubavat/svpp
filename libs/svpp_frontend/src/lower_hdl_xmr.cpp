/**
 * @file lower_hdl_xmr.cpp
 * @brief Lowering for native event-driven hierarchical HDL control system tasks
 *        (`$hdl_xmr_force`, `$hdl_xmr_release`, `$hdl_xmr_deposit`,
 *        `$hdl_xmr_mirror`, `$hdl_xmr_mirror_force`, `$hdl_xmr`,
 *        `$xm_force`, `$xm_release`, `$xm_deposit`, `$xm_mirror`,
 *        `$xm_mirror_force`).
 */
#include <fmt/format.h>

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

std::optional<ir::HdlXmrOpIrStmt::Kind> HdlXmrTaskKind(std::string_view name) noexcept {
  using K = ir::HdlXmrOpIrStmt::Kind;
  if (name == "$hdl_xmr_force" || name == "$xm_force") {
    return K::kForce;
  }
  if (name == "$hdl_xmr_release" || name == "$xm_release") {
    return K::kRelease;
  }
  if (name == "$hdl_xmr_deposit" || name == "$xm_deposit") {
    return K::kDeposit;
  }
  if (name == "$hdl_xmr_mirror" || name == "$hdl_xmr" || name == "$xm_mirror") {
    return K::kMirror;
  }
  if (name == "$hdl_xmr_mirror_force" || name == "$xm_mirror_force") {
    return K::kMirrorForce;
  }
  return std::nullopt;
}

/// Parses a quoted numeric/SV literal value used with `$xm_force`/`$xm_deposit` (e.g. `"8'hAB"`,
/// `"1'b1"`, `"1'bx"`, `"'hFF"`, `"42"`).
std::optional<Logic4> TryParseXmStringValueLiteral(std::string_view raw) {
  while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
    raw.remove_prefix(1u);
  }
  while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
    raw.remove_suffix(1u);
  }
  if (raw.empty()) {
    return std::nullopt;
  }
  if (raw.find('\'') != std::string_view::npos) {
    if (auto lv = Logic4::ParseSvLiteral(raw); lv.has_value()) {
      return lv;
    }
    if (raw.front() == '\'') {
      const std::string sized = fmt::format("64{}", raw);
      if (auto lv = Logic4::ParseSvLiteral(sized); lv.has_value()) {
        return lv;
      }
    }
    return std::nullopt;
  }
  uint64_t val = 0u;
  const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), val, 10);
  if (ec == std::errc{} && ptr == raw.data() + raw.size()) {
    return Logic4::FromU64(64u, val, false);
  }
  return std::nullopt;
}

std::string ExtractDottedPathText(const lang::Expr& expr) {
  std::vector<std::string> parts;
  const lang::Expr* cur = &expr;
  while (cur != nullptr) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      parts.push_back(mem->member);
      cur = mem->base.get();
    } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node); id != nullptr) {
      parts.push_back(id->name);
      break;
    } else {
      return {};
    }
  }
  std::string full;
  for (size_t k = parts.size(); k-- > 0u;) {
    if (!full.empty()) {
      full.push_back('.');
    }
    full += parts[k];
  }
  return full;
}

}  // namespace

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerHdlXmrStmt(
    const lang::CallExpr& call, std::string_view name, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  const auto kind = HdlXmrTaskKind(name);
  if (!kind.has_value()) {
    return std::nullopt;
  }
  const size_t min_args = (*kind == ir::HdlXmrOpIrStmt::Kind::kRelease) ? 1u : 2u;
  if (call.args.size() < min_args || call.args[0] == nullptr ||
      (min_args >= 2u && call.args[1] == nullptr)) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("{} requires at least {} argument(s)", name, min_args), loc));
  }

  auto is_string_expr = [&](const lang::Expr& ex) -> bool {
    if (std::holds_alternative<lang::StringLiteralExpr>(ex.node) ||
        std::holds_alternative<lang::CallExpr>(ex.node) ||
        std::holds_alternative<lang::ConcatExpr>(ex.node) ||
        std::holds_alternative<lang::BinaryExpr>(ex.node) ||
        std::holds_alternative<lang::TernaryExpr>(ex.node) ||
        std::holds_alternative<lang::CastExpr>(ex.node)) {
      return true;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&ex.node); id != nullptr) {
      if (id->package_scope.empty() && id->scope_chain.empty()) {
        if (fb != nullptr) {
          if (fb->local_str_params.contains(id->name)) {
            return true;
          }
          if (const auto it = fb->slot_by_name.find(id->name);
              it != fb->slot_by_name.end() && fb->slots != nullptr &&
              it->second < fb->slots->size()) {
            return (*fb->slots)[it->second].hvl_kind == ir::HvlKind::kString;
          }
          if (const auto sit = fb->static_signals.find(id->name);
              sit != fb->static_signals.end() && sit->second.Index() < design_.signals.size()) {
            return design_.signals[sit->second.Index()].hvl_kind == ir::HvlKind::kString;
          }
        }
        if (current_class_.IsValid()) {
          const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
          if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
            return cdef.fields[fit->second].hvl_kind == ir::HvlKind::kString;
          }
          if (const auto sfit = cdef.static_fields.find(id->name);
              sfit != cdef.static_fields.end() && sfit->second.Index() < design_.signals.size()) {
            return design_.signals[sfit->second.Index()].hvl_kind == ir::HvlKind::kString;
          }
          if (const auto cp = ClassParameter(current_class_, id->name, ex.loc, true);
              cp != nullptr) {
            return std::holds_alternative<ir::StringConstExpr>(cp->node);
          }
        }
        if (sidx.has_value()) {
          const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
          if (b.signal.has_value() && b.signal->Index() < design_.signals.size()) {
            return design_.signals[b.signal->Index()].hvl_kind == ir::HvlKind::kString;
          }
          if (b.array.has_value()) {
            return false;
          }
          if (const lang::ConstValue* pv = LookupScopeParam(*sidx, id->name); pv != nullptr) {
            return std::holds_alternative<std::string>(*pv);
          }
        }
      }
      if (!id->scope_chain.empty()) {
        if (const auto se = TryLowerScopedStaticExpr(*id, sidx, ex.loc); se.has_value() && *se) {
          if (std::holds_alternative<ir::StringConstExpr>((*se)->node)) {
            return true;
          }
          if (const auto* sr = std::get_if<ir::SignalReadExpr>(&(*se)->node);
              sr != nullptr && sr->signal.IsValid() &&
              sr->signal.Index() < design_.signals.size()) {
            return design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kString;
          }
        }
      }
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, ex.loc);
          psid.has_value() && psid->Index() < design_.signals.size()) {
        return design_.signals[psid->Index()].hvl_kind == ir::HvlKind::kString;
      }
      if (const auto lpi = TryLowerLocalImportIdent(*id, sidx, fb, pkg_ctx, ex.loc);
          lpi != nullptr) {
        return std::holds_alternative<ir::StringConstExpr>(lpi->node);
      }
      if (const auto pci = TryLowerPackageConstIdent(*id, sidx, pkg_ctx, ex.loc);
          pci != nullptr) {
        return std::holds_alternative<ir::StringConstExpr>(pci->node);
      }
      return false;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&ex.node);
        mem != nullptr && mem->base != nullptr) {
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          return cdef->fields[fit->second].hvl_kind == ir::HvlKind::kString;
        }
      }
      if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb); ts.has_value()) {
        const ScopeBinding b = LookupScopeBinding(*ts, mem->member);
        if (b.signal.has_value() && b.signal->Index() < design_.signals.size()) {
          return design_.signals[b.signal->Index()].hvl_kind == ir::HvlKind::kString;
        }
        if (const lang::ConstValue* pv = LookupScopeParam(*ts, mem->member); pv != nullptr) {
          return std::holds_alternative<std::string>(*pv);
        }
      }
    }
    return false;
  };

  auto lower_path_arg = [&](const lang::Expr& arg_expr) -> Result<ir::IrExprPtr> {
    if (is_string_expr(arg_expr)) {
      return LowerExpr(arg_expr, sidx, fb, nullptr, pkg_ctx);
    }

    // Peel optional trailing slice and index selectors from direct hierarchical HDL target.
    const lang::Expr* cur = &arg_expr;
    const lang::SliceExpr* outer_slice = nullptr;
    if (const auto* sl = std::get_if<lang::SliceExpr>(&cur->node);
        sl != nullptr && sl->base != nullptr) {
      outer_slice = sl;
      cur = sl->base.get();
    }
    std::vector<const lang::Expr*> rev_indices;
    while (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node)) {
      if (ix->base == nullptr || ix->index == nullptr) {
        break;
      }
      rev_indices.push_back(ix->index.get());
      cur = ix->base.get();
    }

    // Resolve base signal or unpacked array canonical path.
    std::string base_path;
    if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (sidx.has_value()) {
        const ScopeBinding b = LookupScopeBinding(*sidx, id->name);
        if (b.signal.has_value() && b.signal->Index() < design_.signals.size()) {
          base_path = design_.signals[b.signal->Index()].full_path;
        } else if (b.array.has_value() && b.array->Index() < design_.arrays.size()) {
          base_path = design_.arrays[b.array->Index()].full_path;
        }
      }
      if (base_path.empty()) {
        if (rev_indices.empty() && outer_slice == nullptr) {
          if (auto lowered = LowerExpr(*cur, sidx, fb, nullptr, pkg_ctx);
              lowered.has_value() && *lowered != nullptr) {
            bool is_str = std::holds_alternative<ir::StringConstExpr>((*lowered)->node);
            if (!is_str) {
              if (const auto* sr = std::get_if<ir::SignalReadExpr>(&(*lowered)->node);
                  sr != nullptr && sr->signal.IsValid() &&
                  sr->signal.Index() < design_.signals.size()) {
                is_str = design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kString;
              }
            }
            if (is_str) {
              return lowered;
            }
          }
        }
        base_path = id->name;
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node);
               mem != nullptr && mem->base != nullptr) {
      if (const auto ts = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb); ts.has_value()) {
        const ScopeBinding b = LookupScopeBinding(*ts, mem->member);
        if (b.signal.has_value() && b.signal->Index() < design_.signals.size()) {
          base_path = design_.signals[b.signal->Index()].full_path;
        } else if (b.array.has_value() && b.array->Index() < design_.arrays.size()) {
          base_path = design_.arrays[b.array->Index()].full_path;
        } else if (*ts < scopes_.size()) {
          base_path =
              design_.scopes[scopes_[*ts].scope_id.Index()].full_path + "." + mem->member;
        }
      }
      if (base_path.empty()) {
        const std::string raw = ExtractDottedPathText(*cur);
        if (design_.FindSignal(raw).has_value() || design_.FindArray(raw).has_value()) {
          base_path = raw;
        } else if (!raw.empty() && sidx.has_value() && *sidx < scopes_.size()) {
          const std::string qualified =
              design_.scopes[scopes_[*sidx].scope_id.Index()].full_path + "." + raw;
          if (design_.FindSignal(qualified).has_value() ||
              design_.FindArray(qualified).has_value()) {
            base_path = qualified;
          } else {
            base_path = raw;
          }
        } else {
          base_path = raw;
        }
      }
    }
    if (base_path.empty()) {
      return LowerExpr(arg_expr, sidx, fb, nullptr, pkg_ctx);
    }

    const size_t eval_sidx = sidx.value_or(scopes_.size());
    std::string fmt_str = base_path;
    std::vector<ir::IrExprPtr> dyn_args;
    auto append_idx_expr = [&](const lang::Expr& ie) -> Status {
      if (auto c = EvalStaticI64(ie, eval_sidx, fb); c.has_value()) {
        fmt_str += fmt::format("{}", *c);
        return OkStatus();
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr le, LowerExpr(ie, sidx, fb, nullptr, pkg_ctx));
      fmt_str += "%0d";
      dyn_args.push_back(std::move(le));
      return OkStatus();
    };

    for (size_t k = rev_indices.size(); k-- > 0u;) {
      fmt_str.push_back('[');
      SVPP_RETURN_IF_ERROR(append_idx_expr(*rev_indices[k]));
      fmt_str.push_back(']');
    }
    if (outer_slice != nullptr && outer_slice->lhs != nullptr && outer_slice->rhs != nullptr) {
      fmt_str.push_back('[');
      SVPP_RETURN_IF_ERROR(append_idx_expr(*outer_slice->lhs));
      if (outer_slice->kind == lang::SliceKind::kIndexedPlus) {
        fmt_str += "+:";
      } else if (outer_slice->kind == lang::SliceKind::kIndexedMinus) {
        fmt_str += "-:";
      } else {
        fmt_str.push_back(':');
      }
      SVPP_RETURN_IF_ERROR(append_idx_expr(*outer_slice->rhs));
      fmt_str.push_back(']');
    }

    if (dyn_args.empty()) {
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(fmt_str)}, .loc = arg_expr.loc});
    }
    ir::SysFuncIrExpr sf{.kind = ir::SysFuncKind::kSformatf};
    sf.args.push_back(std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(fmt_str)}, .loc = arg_expr.loc}));
    for (auto& da : dyn_args) {
      sf.args.push_back(std::move(da));
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = arg_expr.loc});
  };

  ir::HdlXmrOpIrStmt stmt;
  stmt.kind = *kind;
  if (sidx.has_value() && *sidx < scopes_.size()) {
    stmt.caller_scope = scopes_[*sidx].scope_id;
  }
  const bool is_xm_alias = name.starts_with("$xm_");
  if (*kind == ir::HdlXmrOpIrStmt::Kind::kMirror ||
      *kind == ir::HdlXmrOpIrStmt::Kind::kMirrorForce) {
    // `$xm_mirror(dst, src)` / `$xm_mirror_force(dst, src)` take destination first and source
    // second, whereas `HdlXmrOpIrStmt` stores `arg0 = src` and `arg1 = dst`.
    const lang::Expr& src_arg = is_xm_alias ? *call.args[1] : *call.args[0];
    const lang::Expr& dst_arg = is_xm_alias ? *call.args[0] : *call.args[1];
    SVPP_ASSIGN_OR_RETURN(stmt.arg0, lower_path_arg(src_arg));
    SVPP_ASSIGN_OR_RETURN(stmt.arg1, lower_path_arg(dst_arg));
  } else {
    SVPP_ASSIGN_OR_RETURN(stmt.arg0, lower_path_arg(*call.args[0]));
    if (*kind == ir::HdlXmrOpIrStmt::Kind::kForce || *kind == ir::HdlXmrOpIrStmt::Kind::kDeposit) {
      if (is_xm_alias) {
        if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&call.args[1]->node);
            sl != nullptr) {
          if (auto parsed = TryParseXmStringValueLiteral(sl->value); parsed.has_value()) {
            stmt.arg1 = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = std::move(*parsed)},
                .loc = call.args[1]->loc,
            });
          }
        }
      }
      if (stmt.arg1 == nullptr) {
        SVPP_ASSIGN_OR_RETURN(stmt.arg1, LowerExpr(*call.args[1], sidx, fb, nullptr, pkg_ctx));
      }
    }
  }
  return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(stmt), .loc = loc});
}

}  // namespace svpp::frontend::detail
