/**
 * @file lower_conformance_checks.cpp
 * @brief `always_ff` single-driver validation and `foreach` dimension validation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsKnownNonArrayType(const lang::ResolvedType& rt) {
  switch (rt.kind) {
    case lang::BaseTypeKind::kByte:
    case lang::BaseTypeKind::kShortint:
    case lang::BaseTypeKind::kInt:
    case lang::BaseTypeKind::kLongint:
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kTime:
    case lang::BaseTypeKind::kReal:
    case lang::BaseTypeKind::kChandle:
    case lang::BaseTypeKind::kEvent:
    case lang::BaseTypeKind::kVoid:
      return rt.packed_dims.empty();
    case lang::BaseTypeKind::kBit:
    case lang::BaseTypeKind::kLogic:
      return rt.packed_dims.empty() && rt.width <= 1u && rt.msb == 0 && rt.lsb == 0;
    default:
      return false;
  }
}

uint32_t CountExplicitPackedDims(const lang::ResolvedType& rt) {
  if (!rt.packed_dims.empty()) {
    return static_cast<uint32_t>(rt.packed_dims.size());
  }
  // Predefined integer atom types (`int`, `byte`, `shortint`, `longint`, `integer`, `time`)
  // have no explicit packed range dimension for `foreach` (§12.7.3).
  if (rt.kind == lang::BaseTypeKind::kByte || rt.kind == lang::BaseTypeKind::kShortint ||
      rt.kind == lang::BaseTypeKind::kInt || rt.kind == lang::BaseTypeKind::kLongint ||
      rt.kind == lang::BaseTypeKind::kInteger || rt.kind == lang::BaseTypeKind::kTime ||
      rt.kind == lang::BaseTypeKind::kReal || rt.kind == lang::BaseTypeKind::kString ||
      rt.kind == lang::BaseTypeKind::kChandle || rt.kind == lang::BaseTypeKind::kEvent ||
      rt.kind == lang::BaseTypeKind::kVoid) {
    return 0u;
  }
  if (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
    return 1u;
  }
  return 0u;
}

struct BitRangeWrite {
  uint32_t proc_idx = 0;
  ir::SimProcessKind kind = ir::SimProcessKind::kInitial;
  uint32_t lo = 0;
  uint32_t hi = 0;
  SourceLoc loc = SourceLoc::Unknown();
};

struct ArrayElemWrite {
  uint32_t proc_idx = 0;
  ir::SimProcessKind kind = ir::SimProcessKind::kInitial;
  std::optional<int64_t> const_elem;
  SourceLoc loc = SourceLoc::Unknown();
};

void CollectProcessLvalDrivers(
    const ir::SimDesign& design, const ir::IrLvalue& lv, uint32_t proc_idx, ir::SimProcessKind kind,
    SourceLoc loc, std::unordered_map<size_t, std::vector<BitRangeWrite>>& sig_writes,
    std::unordered_map<size_t, std::vector<ArrayElemWrite>>& arr_writes) {
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (!target.signal.IsValid() || target.signal.Index() >= design.signals.size()) {
            return;
          }
          const ir::SimSignal& s = design.signals[target.signal.Index()];
          uint32_t lo = 0u;
          uint32_t hi = (s.width > 0u) ? (s.width - 1u) : 0u;
          if (target.slice.has_value() && target.slice->parent == nullptr &&
              target.slice->lsb_expr == nullptr && target.slice->width > 0u) {
            lo = target.slice->lsb;
            hi = lo + target.slice->width - 1u;
          }
          sig_writes[target.signal.Index()].push_back(
              BitRangeWrite{.proc_idx = proc_idx, .kind = kind, .lo = lo, .hi = hi, .loc = loc});
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          if (!target.array.IsValid() || target.array.Index() >= design.arrays.size()) {
            return;
          }
          std::optional<int64_t> const_idx;
          if (target.indices.size() == 1u && target.indices[0] != nullptr) {
            if (const auto* ce = std::get_if<ir::ConstExpr>(&target.indices[0]->node);
                ce != nullptr && ce->value.IsKnown()) {
              const_idx = static_cast<int64_t>(
                  ce->value.Resize(64, ce->value.IsSigned()).ToU64().value_or(0));
            }
          }
          arr_writes[target.array.Index()].push_back(ArrayElemWrite{
              .proc_idx = proc_idx, .kind = kind, .const_elem = const_idx, .loc = loc});
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          for (const ir::IrLvalue& part : target.parts) {
            CollectProcessLvalDrivers(design, part, proc_idx, kind, loc, sig_writes, arr_writes);
          }
        }
      },
      lv.target);
}

void CollectProcessStmtDrivers(
    const ir::SimDesign& design, const ir::IrStmt& stmt, uint32_t proc_idx, ir::SimProcessKind kind,
    std::unordered_set<uint32_t>& visited_subs,
    std::unordered_map<size_t, std::vector<BitRangeWrite>>& sig_writes,
    std::unordered_map<size_t, std::vector<ArrayElemWrite>>& arr_writes) {
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          for (const ir::IrStmtPtr& st : node.stmts) {
            if (st != nullptr) {
              CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          CollectProcessLvalDrivers(design, node.lhs, proc_idx, kind, stmt.loc, sig_writes,
                                    arr_writes);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          if (node.then_branch != nullptr) {
            CollectProcessStmtDrivers(design, *node.then_branch, proc_idx, kind, visited_subs,
                                      sig_writes, arr_writes);
          }
          if (node.else_branch != nullptr) {
            CollectProcessStmtDrivers(design, *node.else_branch, proc_idx, kind, visited_subs,
                                      sig_writes, arr_writes);
          }
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          for (const ir::CaseIrItem& arm : node.items) {
            if (arm.body != nullptr) {
              CollectProcessStmtDrivers(design, *arm.body, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          for (const ir::IrStmtPtr& st : node.init) {
            if (st != nullptr) {
              CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
          if (node.body != nullptr) {
            CollectProcessStmtDrivers(design, *node.body, proc_idx, kind, visited_subs, sig_writes,
                                      arr_writes);
          }
          for (const ir::IrStmtPtr& st : node.step) {
            if (st != nullptr) {
              CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                             std::is_same_v<T, ir::RepeatIrStmt> ||
                             std::is_same_v<T, ir::ForeverIrStmt> ||
                             std::is_same_v<T, ir::DelayIrStmt> ||
                             std::is_same_v<T, ir::EventWaitIrStmt> ||
                             std::is_same_v<T, ir::WaitCondIrStmt>) {
          if (node.body != nullptr) {
            CollectProcessStmtDrivers(design, *node.body, proc_idx, kind, visited_subs, sig_writes,
                                      arr_writes);
          }
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          for (const ir::IrStmtPtr& br : node.branches) {
            if (br != nullptr) {
              CollectProcessStmtDrivers(design, *br, proc_idx, kind, visited_subs, sig_writes,
                                        arr_writes);
            }
          }
        } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
          if (node.subprogram_id < design.subprograms.size() &&
              visited_subs.insert(node.subprogram_id).second) {
            for (const ir::IrStmtPtr& st : design.subprograms[node.subprogram_id].body) {
              if (st != nullptr) {
                CollectProcessStmtDrivers(design, *st, proc_idx, kind, visited_subs, sig_writes,
                                          arr_writes);
              }
            }
          }
          for (const auto& lv : node.arg_lvals) {
            if (lv.has_value()) {
              CollectProcessLvalDrivers(design, *lv, proc_idx, kind, stmt.loc, sig_writes,
                                        arr_writes);
            }
          }
        }
      },
      stmt.node);
}

}  // namespace

Status Lowerer::ValidateAlwaysFfMultiDrivers() const {
  std::unordered_map<size_t, std::vector<BitRangeWrite>> sig_writes;
  std::unordered_map<size_t, std::vector<ArrayElemWrite>> arr_writes;

  for (size_t pi = 0; pi < design_.processes.size(); ++pi) {
    if (var_init_proc_ids_.contains(static_cast<uint32_t>(pi))) {
      continue;
    }
    const ir::SimProcess& proc = design_.processes[pi];
    const auto pidx = static_cast<uint32_t>(pi);
    std::unordered_set<uint32_t> visited_subs;
    if (proc.body != nullptr) {
      CollectProcessStmtDrivers(design_, *proc.body, pidx, proc.kind, visited_subs, sig_writes,
                                arr_writes);
    }
    if (proc.cont_net_target.has_value() && proc.cont_net_target->net.IsValid() &&
        proc.cont_net_target->net.Index() < design_.nets.size()) {
      const SignalId sid = design_.nets[proc.cont_net_target->net.Index()].signal;
      if (sid.IsValid() && sid.Index() < design_.signals.size()) {
        const uint32_t lo = proc.cont_net_target->slice_lsb;
        const uint32_t hi = lo + std::max<uint32_t>(1u, proc.cont_net_target->width) - 1u;
        sig_writes[sid.Index()].push_back(BitRangeWrite{
            .proc_idx = pidx, .kind = proc.kind, .lo = lo, .hi = hi, .loc = proc.loc});
      }
    }
    if (proc.gate_spec.has_value()) {
      if (proc.gate_spec->net_target.has_value() && proc.gate_spec->net_target->net.IsValid() &&
          proc.gate_spec->net_target->net.Index() < design_.nets.size()) {
        const SignalId sid = design_.nets[proc.gate_spec->net_target->net.Index()].signal;
        if (sid.IsValid() && sid.Index() < design_.signals.size()) {
          const uint32_t lo = proc.gate_spec->net_target->slice_lsb;
          const uint32_t hi = lo + std::max<uint32_t>(1u, proc.gate_spec->net_target->width) - 1u;
          sig_writes[sid.Index()].push_back(BitRangeWrite{
              .proc_idx = pidx, .kind = proc.kind, .lo = lo, .hi = hi, .loc = proc.loc});
        }
      }
      if (proc.gate_spec->direct_target.has_value()) {
        CollectProcessLvalDrivers(design_, *proc.gate_spec->direct_target, pidx, proc.kind,
                                  proc.loc, sig_writes, arr_writes);
      }
    }
  }

  for (const auto& [sig_idx, writes] : sig_writes) {
    if (sig_idx >= design_.signals.size() || writes.size() < 2u) {
      continue;
    }
    bool reported = false;
    for (size_t i = 0; i < writes.size() && !reported; ++i) {
      if (writes[i].kind != ir::SimProcessKind::kAlwaysFf) {
        continue;
      }
      for (size_t j = 0; j < writes.size(); ++j) {
        if (writes[i].proc_idx == writes[j].proc_idx) {
          continue;
        }
        const bool overlaps = (writes[i].lo <= writes[j].hi) && (writes[j].lo <= writes[i].hi);
        if (!overlaps) {
          continue;
        }
        const ir::SimSignal& s = design_.signals[sig_idx];
        const Error err = Error::Make(
            ErrorCode::kElaboration,
            fmt::format("variable '{}' driven by always_ff cannot be driven by another process "
                        "(IEEE 1800-2023 §9.2.2.4)",
                        s.name),
            writes[j].loc.IsKnown() ? writes[j].loc : writes[i].loc);
        if (!Recovering()) {
          return std::unexpected(err);
        }
        RecordLowerError(err);
        reported = true;
        break;
      }
    }
  }

  for (const auto& [arr_idx, writes] : arr_writes) {
    if (arr_idx >= design_.arrays.size() || writes.size() < 2u) {
      continue;
    }
    bool reported = false;
    for (size_t i = 0; i < writes.size() && !reported; ++i) {
      if (writes[i].kind != ir::SimProcessKind::kAlwaysFf) {
        continue;
      }
      for (size_t j = 0; j < writes.size(); ++j) {
        if (writes[i].proc_idx == writes[j].proc_idx) {
          continue;
        }
        const bool overlaps = !writes[i].const_elem.has_value() ||
                              !writes[j].const_elem.has_value() ||
                              (*writes[i].const_elem == *writes[j].const_elem);
        if (!overlaps) {
          continue;
        }
        const ir::SimArray& a = design_.arrays[arr_idx];
        const Error err = Error::Make(
            ErrorCode::kElaboration,
            fmt::format("array '{}' driven by always_ff cannot be driven by another process "
                        "(IEEE 1800-2023 §9.2.2.4)",
                        a.name),
            writes[j].loc.IsKnown() ? writes[j].loc : writes[i].loc);
        if (!Recovering()) {
          return std::unexpected(err);
        }
        RecordLowerError(err);
        reported = true;
        break;
      }
    }
  }
  return OkStatus();
}

Status Lowerer::ValidateForeachTargetDims(const lang::ForeachStmt& node, std::optional<size_t> sidx,
                                          const LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                          SourceLoc loc) const {
  if (node.array_expr == nullptr || node.loop_vars.empty()) {
    return OkStatus();
  }
  const size_t nvars = node.loop_vars.size();
  std::optional<size_t> max_dims;
  size_t prefix_depth = 0u;
  const lang::Expr* target_e = node.array_expr.get();
  while (const auto* ix = std::get_if<lang::IndexExpr>(&target_e->node)) {
    if (ix->base == nullptr) {
      break;
    }
    ++prefix_depth;
    target_e = ix->base.get();
  }

  auto field_max_dims = [](const ir::ClassFieldMeta& fm) -> std::optional<size_t> {
    if (!fm.unpacked_dims.empty()) {
      return fm.unpacked_dims.size() + fm.packed_dim_count;
    }
    if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
        fm.hvl_kind == ir::HvlKind::kDynArray || fm.hvl_kind == ir::HvlKind::kAssocArray ||
        fm.hvl_kind == ir::HvlKind::kString) {
      return ((fm.hvl_elem_kind != ir::HvlKind::kNone) ? 2u : 1u) + fm.packed_dim_count;
    }
    if (fm.packed_dim_count > 0u) {
      return fm.packed_dim_count;
    }
    if (fm.hvl_kind != ir::HvlKind::kNone || fm.is_real || fm.width <= 1u) {
      return 0u;
    }
    return std::nullopt;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&target_e->node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray ||
            lm.hvl_kind == ir::HvlKind::kAssocArray || lm.hvl_kind == ir::HvlKind::kString ||
            lm.hvl_kind == ir::HvlKind::kFixedArrayRef) {
          size_t udims = (lm.hvl_elem_kind != ir::HvlKind::kNone) ? 2u : 1u;
          if (const auto dit = fb->slot_unpacked_dims.find(lit->second);
              dit != fb->slot_unpacked_dims.end() && dit->second > 0u) {
            udims = dit->second;
          }
          max_dims = udims;
          if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
            max_dims = udims + CountExplicitPackedDims(tit->second);
          }
        } else if (lm.hvl_kind == ir::HvlKind::kClassObject ||
                   lm.hvl_kind == ir::HvlKind::kSemaphore || lm.hvl_kind == ir::HvlKind::kMailbox ||
                   lm.hvl_kind == ir::HvlKind::kEvent) {
          max_dims = 0u;
        } else if (const auto tit = fb->type_by_name.find(id->name);
                   tit != fb->type_by_name.end()) {
          const uint32_t pd = CountExplicitPackedDims(tit->second);
          if (pd > 0u || IsKnownNonArrayType(tit->second)) {
            max_dims = pd;
          }
        }
      } else if (const auto stit = fb->static_signals.find(id->name);
                 stit != fb->static_signals.end() &&
                 stit->second.Index() < design_.signals.size()) {
        const ir::SimSignal& s = design_.signals[stit->second.Index()];
        if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray ||
            s.hvl_kind == ir::HvlKind::kAssocArray || s.hvl_kind == ir::HvlKind::kString) {
          size_t udims = (s.hvl_elem_kind != ir::HvlKind::kNone) ? 2u : 1u;
          if (const auto dit = fb->static_sig_unpacked_dims.find(stit->second.raw);
              dit != fb->static_sig_unpacked_dims.end() && dit->second > 0u) {
            udims = dit->second;
          }
          max_dims = udims;
          if (const auto tit = fb->static_types.find(id->name); tit != fb->static_types.end()) {
            max_dims = udims + CountExplicitPackedDims(tit->second);
          }
        } else if (const auto tit = fb->static_types.find(id->name);
                   tit != fb->static_types.end()) {
          const uint32_t pd = CountExplicitPackedDims(tit->second);
          if (pd > 0u || IsKnownNonArrayType(tit->second)) {
            max_dims = pd;
          }
        }
      }
    }
    if (!max_dims.has_value() && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        max_dims = field_max_dims(cdef.fields[fit->second]);
      }
    }
    if (!max_dims.has_value() && sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        size_t total = arr.dims.size();
        if (fb != nullptr && fb->static_arrays.contains(id->name)) {
          if (const auto tit = fb->static_types.find(id->name); tit != fb->static_types.end()) {
            total += CountExplicitPackedDims(tit->second);
          }
        } else if (const auto etit = scopes_[*sidx].array_elem_types.find(id->name);
                   etit != scopes_[*sidx].array_elem_types.end()) {
          total += CountExplicitPackedDims(etit->second);
        }
        max_dims = total;
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray ||
            s.hvl_kind == ir::HvlKind::kAssocArray || s.hvl_kind == ir::HvlKind::kString) {
          size_t udims = (s.hvl_elem_kind != ir::HvlKind::kNone) ? 2u : 1u;
          if (scopes_[*sidx].elab != nullptr) {
            for (const lang::ElaboratedSignal& es : scopes_[*sidx].elab->Signals()) {
              if (es.name == id->name && !es.unpacked_dims.empty()) {
                udims = es.unpacked_dims.size();
                break;
              }
            }
          }
          max_dims = udims;
          if (const auto stit = scopes_[*sidx].signal_types.find(id->name);
              stit != scopes_[*sidx].signal_types.end()) {
            max_dims = udims + CountExplicitPackedDims(stit->second);
          }
        } else if (s.hvl_kind == ir::HvlKind::kClassObject ||
                   s.hvl_kind == ir::HvlKind::kSemaphore || s.hvl_kind == ir::HvlKind::kMailbox ||
                   s.hvl_kind == ir::HvlKind::kEvent) {
          max_dims = 0u;
        } else if (const auto stit = scopes_[*sidx].signal_types.find(id->name);
                   stit != scopes_[*sidx].signal_types.end()) {
          const uint32_t pd = CountExplicitPackedDims(stit->second);
          if (pd > 0u || IsKnownNonArrayType(stit->second)) {
            max_dims = pd;
          }
        } else if (s.width <= 1u || s.is_real) {
          max_dims = 0u;
        } else {
          max_dims = 1u;
        }
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&target_e->node);
             mem != nullptr && mem->base != nullptr) {
    const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
    if (cdef == nullptr) {
      cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
    }
    if (cdef != nullptr) {
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        max_dims = field_max_dims(cdef->fields[fit->second]);
      }
    }
  }
  if (!max_dims.has_value()) {
    if (const auto assoc = TryResolveAssocArrayExpr(*target_e, sidx, fb, pkg_ctx);
        assoc.has_value()) {
      max_dims = (assoc->elem_kind != ir::HvlKind::kNone) ? 2u : 1u;
    }
  }
  if (!max_dims.has_value()) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&target_e->node); id != nullptr) {
      int64_t left = 0;
      int64_t right = 0;
      if (TryResolveConstArrayForeachBounds(*id, sidx, fb, pkg_ctx, left, right)) {
        max_dims = 1u;
      }
    }
  }

  if (max_dims.has_value()) {
    const size_t avail = (*max_dims > prefix_depth) ? (*max_dims - prefix_depth) : 0u;
    if (avail == 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          "foreach target is not an array or iterable type (IEEE 1800-2023 §12.7.3)", loc));
    }
    if (nvars > avail) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("foreach specifies {} loop variables, exceeding array's {} dimension(s) "
                      "(IEEE 1800-2023 §12.7.3)",
                      nvars, avail),
          loc));
    }
  }
  return OkStatus();
}

std::optional<Result<ir::IrLvalue>> Lowerer::TryLowerNestedHvlIndexLval(const lang::IndexExpr& ix,
                                                                        std::optional<size_t> sidx,
                                                                        LocalFrameBuilder* fb,
                                                                        SourceLoc loc) {
  if (!ix.base || !std::holds_alternative<lang::IndexExpr>(ix.base->node))
    return std::nullopt;
  auto dim_to_hvl = [](lang::RangeDim::Kind k) noexcept {
    return (k == lang::RangeDim::Kind::kQueue)         ? ir::HvlKind::kQueue
           : (k == lang::RangeDim::Kind::kAssociative) ? ir::HvlKind::kAssocArray
                                                       : ir::HvlKind::kDynArray;
  };
  size_t depth = 1u;
  const lang::Expr* root_e = ix.base.get();
  while (const auto* nix = root_e ? std::get_if<lang::IndexExpr>(&root_e->node) : nullptr) {
    if (!nix->base)
      break;
    ++depth;
    root_e = nix->base.get();
  }
  const auto* oid = root_e ? std::get_if<lang::IdentExpr>(&root_e->node) : nullptr;
  if (!oid || !oid->scope_chain.empty() || !oid->package_scope.empty())
    return std::nullopt;
  ir::HvlKind nested_hk = ir::HvlKind::kNone, next_hk = ir::HvlKind::kNone;
  size_t total_udims = 0u;
  uint32_t ew = 32u;
  bool esg = true, e4 = false, estr = false, ereal = false, found = false;
  ClassId cid = ClassId::Invalid();
  auto from_meta = [&](const auto& m) {
    nested_hk = next_hk = m.hvl_elem_kind;
    ew = m.hvl_elem_width;
    esg = m.hvl_elem_signed;
    e4 = m.hvl_elem_four_state;
    estr = m.hvl_elem_is_string;
    ereal = m.hvl_elem_is_real;
    cid = m.class_id;
    found = true;
  };
  if (fb) {
    if (const auto lit = fb->slot_by_name.find(oid->name); lit != fb->slot_by_name.end()) {
      from_meta((*fb->slots)[lit->second]);
      if (const auto d = fb->slot_unpacked_dims.find(lit->second);
          d != fb->slot_unpacked_dims.end())
        total_udims = d->second;
    } else if (const auto stit = fb->static_signals.find(oid->name);
               stit != fb->static_signals.end()) {
      from_meta(design_.signals[stit->second.Index()]);
      if (const auto d = fb->static_sig_unpacked_dims.find(stit->second.raw);
          d != fb->static_sig_unpacked_dims.end())
        total_udims = d->second;
    }
  }
  if (!found && current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
    const auto& cdef = design_.classes[current_class_.Index()];
    if (cdef.field_index.contains(oid->name))
      return std::nullopt;
    if (const auto sf = cdef.static_fields.find(oid->name); sf != cdef.static_fields.end())
      from_meta(design_.signals[sf->second.Index()]);
  }
  if (!found && sidx) {
    if (const auto sit = scopes_[*sidx].signals.find(oid->name);
        sit != scopes_[*sidx].signals.end()) {
      const auto& sig = design_.signals[sit->second.Index()];
      from_meta(sig);
      if (scopes_[*sidx].elab)
        for (const auto& es : scopes_[*sidx].elab->Signals())
          if (es.name == sig.name) {
            total_udims = es.unpacked_dims.size();
            if (depth <= total_udims)
              nested_hk = dim_to_hvl(es.unpacked_dims[depth - 1u].kind);
            if (depth < total_udims)
              next_hk = dim_to_hvl(es.unpacked_dims[depth].kind);
            break;
          }
    }
  }
  if (!found || nested_hk == ir::HvlKind::kNone ||
      !((total_udims > 0u) ? (depth <= total_udims) : (depth == 2u)))
    return std::nullopt;
  auto he = LowerExpr(*ix.base, sidx, fb, nullptr, current_pkg_ctx_);
  if (!he)
    return Result<ir::IrLvalue>(std::unexpected(std::move(he).error()));
  auto ke = LowerExpr(*ix.index, sidx, fb, nullptr, current_pkg_ctx_);
  if (!ke)
    return Result<ir::IrLvalue>(std::unexpected(std::move(ke).error()));
  const bool more = (total_udims > depth), is_str = (nested_hk == ir::HvlKind::kString);
  const bool is_cls = !more && !is_str && cid.IsValid(), is_estr = !more && !is_str && estr;
  const bool is_hdl = more || is_cls || is_estr;
  (void)loc;
  return Result<ir::IrLvalue>(ir::IrLvalue{
      .target = ir::HvlIndexLval{.handle_expr = std::move(*he),
                                 .kind = nested_hk,
                                 .elem_is_real = !is_str && !more && ereal,
                                 .key_expr = std::move(*ke)},
      .width = is_str ? 8u : (is_hdl ? 64u : ew),
      .is_signed = (is_str || is_hdl) ? false : esg,
      .four_state = (is_str || is_hdl) ? false : e4,
      .is_real = !is_str && !more && ereal,
      .hvl_kind =
          is_str ? ir::HvlKind::kNone
                 : (more ? next_hk
                         : (is_estr ? ir::HvlKind::kString
                                    : (is_cls ? ir::HvlKind::kClassObject : ir::HvlKind::kNone))),
      .class_id = is_cls ? cid : ClassId::Invalid(),
  });
}

ir::ConstraintExprPtr CloneConstraintExpr(const ir::ConstraintExpr& ce) {
  auto mk = [&](ir::ConstraintExprVariant v) {
    return std::make_shared<ir::ConstraintExpr>(
        ir::ConstraintExpr{.node = std::move(v), .loc = ce.loc});
  };
  auto c = [](const ir::ConstraintExprPtr& p) -> ir::ConstraintExprPtr {
    return p ? CloneConstraintExpr(*p) : nullptr;
  };
  return std::visit(
      [&](const auto& n) -> ir::ConstraintExprPtr {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::CConstExpr> || std::is_same_v<T, ir::CVarRefExpr> ||
                      std::is_same_v<T, ir::CArraySizeExpr>)
          return mk(n);
        else if constexpr (std::is_same_v<T, ir::CArrayIndexExpr>)
          return mk(ir::CArrayIndexExpr{n.array_name, c(n.index), n.elem_width, n.elem_signed,
                                        n.field_suffix});
        else if constexpr (std::is_same_v<T, ir::CArrayReduceExpr>)
          return mk(ir::CArrayReduceExpr{n.array_name, n.op, c(n.with_expr), n.item_var,
                                         n.index_var, n.elem_width, n.elem_signed, n.is_obj_array});
        else if constexpr (std::is_same_v<T, ir::CUnaryExpr>)
          return mk(ir::CUnaryExpr{n.op, c(n.operand)});
        else if constexpr (std::is_same_v<T, ir::CBinaryExpr>)
          return mk(ir::CBinaryExpr{n.op, c(n.lhs), c(n.rhs)});
        else if constexpr (std::is_same_v<T, ir::CTernaryExpr>)
          return mk(ir::CTernaryExpr{c(n.cond), c(n.then_expr), c(n.else_expr)});
        else if constexpr (std::is_same_v<T, ir::CSliceExpr>)
          return mk(ir::CSliceExpr{c(n.base), n.msb, n.lsb});
        else if constexpr (std::is_same_v<T, ir::CCastExpr>)
          return mk(ir::CCastExpr{n.target_width, n.target_signed, c(n.operand)});
        else if constexpr (std::is_same_v<T, ir::CSysFuncExpr>)
          return mk(ir::CSysFuncExpr{n.kind, c(n.arg)});
        else {
          ir::CInsideExpr out{.value = c(n.value), .ranges = {}};
          for (const auto& r : n.ranges)
            out.ranges.push_back({c(r.low), c(r.high), r.is_tol_plus_minus, r.is_tol_plus_pct});
          return mk(std::move(out));
        }
      },
      ce.node);
}

}  // namespace svpp::frontend::detail
