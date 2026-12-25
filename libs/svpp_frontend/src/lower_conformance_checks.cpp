/**
 * @file lower_conformance_checks.cpp
 * @brief `always_ff` single-driver validation and `foreach` dimension validation.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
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

  auto add_net_target = [&](const std::optional<ir::NetDriverTarget>& nt, uint32_t pidx,
                            ir::SimProcessKind kind, SourceLoc loc) {
    if (!nt || !nt->net.IsValid() || nt->net.Index() >= design_.nets.size())
      return;
    const SignalId sid = design_.nets[nt->net.Index()].signal;
    if (!sid.IsValid() || sid.Index() >= design_.signals.size())
      return;
    const uint32_t lo = nt->slice_lsb;
    sig_writes[sid.Index()].push_back(
        BitRangeWrite{pidx, kind, lo, lo + std::max<uint32_t>(1u, nt->width) - 1u, loc});
  };
  for (size_t pi = 0; pi < design_.processes.size(); ++pi) {
    if (var_init_proc_ids_.contains(static_cast<uint32_t>(pi)))
      continue;
    const ir::SimProcess& proc = design_.processes[pi];
    const auto pidx = static_cast<uint32_t>(pi);
    std::unordered_set<uint32_t> visited_subs;
    if (proc.body != nullptr)
      CollectProcessStmtDrivers(design_, *proc.body, pidx, proc.kind, visited_subs, sig_writes,
                                arr_writes);
    add_net_target(proc.cont_net_target, pidx, proc.kind, proc.loc);
    if (proc.gate_spec.has_value()) {
      add_net_target(proc.gate_spec->net_target, pidx, proc.kind, proc.loc);
      if (proc.gate_spec->direct_target.has_value())
        CollectProcessLvalDrivers(design_, *proc.gate_spec->direct_target, pidx, proc.kind,
                                  proc.loc, sig_writes, arr_writes);
    }
  }
  auto report_multi = [&](std::string_view kind_str, std::string_view name,
                          SourceLoc loc) -> Status {
    const Error err =
        Error::Make(ErrorCode::kElaboration,
                    fmt::format("{} '{}' driven by always_ff cannot be driven by another process "
                                "(IEEE 1800-2023 §9.2.2.4)",
                                kind_str, name),
                    loc);
    if (!Recovering())
      return std::unexpected(err);
    RecordLowerError(err);
    return OkStatus();
  };
  for (const auto& [sig_idx, writes] : sig_writes) {
    if (sig_idx >= design_.signals.size() || writes.size() < 2u)
      continue;
    bool reported = false;
    for (size_t i = 0; i < writes.size() && !reported; ++i) {
      if (writes[i].kind != ir::SimProcessKind::kAlwaysFf)
        continue;
      for (size_t j = 0; j < writes.size(); ++j) {
        if (writes[i].proc_idx == writes[j].proc_idx || writes[i].lo > writes[j].hi ||
            writes[j].lo > writes[i].hi)
          continue;
        SVPP_RETURN_IF_ERROR(report_multi("variable", design_.signals[sig_idx].name,
                                          writes[j].loc.IsKnown() ? writes[j].loc : writes[i].loc));
        reported = true;
        break;
      }
    }
  }
  for (const auto& [arr_idx, writes] : arr_writes) {
    if (arr_idx >= design_.arrays.size() || writes.size() < 2u)
      continue;
    bool reported = false;
    for (size_t i = 0; i < writes.size() && !reported; ++i) {
      if (writes[i].kind != ir::SimProcessKind::kAlwaysFf)
        continue;
      for (size_t j = 0; j < writes.size(); ++j) {
        if (writes[i].proc_idx == writes[j].proc_idx ||
            (writes[i].const_elem && writes[j].const_elem &&
             *writes[i].const_elem != *writes[j].const_elem))
          continue;
        SVPP_RETURN_IF_ERROR(report_multi("array", design_.arrays[arr_idx].name,
                                          writes[j].loc.IsKnown() ? writes[j].loc : writes[i].loc));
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

  auto is_iter_hvl = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kQueue || k == ir::HvlKind::kDynArray ||
           k == ir::HvlKind::kAssocArray || k == ir::HvlKind::kString ||
           k == ir::HvlKind::kFixedArrayRef;
  };
  auto is_non_iter_hvl = [](ir::HvlKind k) noexcept {
    return k == ir::HvlKind::kClassObject || k == ir::HvlKind::kSemaphore ||
           k == ir::HvlKind::kMailbox || k == ir::HvlKind::kEvent;
  };
  auto eval_hvl_or_type_dims = [&](ir::HvlKind hk, ir::HvlKind ek, size_t explicit_udims,
                                   const lang::ResolvedType* rt) -> std::optional<size_t> {
    if (is_iter_hvl(hk)) {
      const size_t udims =
          explicit_udims > 0u ? explicit_udims : (ek != ir::HvlKind::kNone ? 2u : 1u);
      return udims + (rt ? CountExplicitPackedDims(*rt) : 0u);
    }
    if (is_non_iter_hvl(hk))
      return 0u;
    if (rt != nullptr) {
      const uint32_t pd = CountExplicitPackedDims(*rt);
      if (pd > 0u || IsKnownNonArrayType(*rt))
        return pd;
    }
    return std::nullopt;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&target_e->node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        const auto dit = fb->slot_unpacked_dims.find(lit->second);
        const auto tit = fb->type_by_name.find(id->name);
        max_dims = eval_hvl_or_type_dims(lm.hvl_kind, lm.hvl_elem_kind,
                                         dit != fb->slot_unpacked_dims.end() ? dit->second : 0u,
                                         tit != fb->type_by_name.end() ? &tit->second : nullptr);
      } else if (const auto stit = fb->static_signals.find(id->name);
                 stit != fb->static_signals.end() &&
                 stit->second.Index() < design_.signals.size()) {
        const ir::SimSignal& s = design_.signals[stit->second.Index()];
        const auto dit = fb->static_sig_unpacked_dims.find(stit->second.raw);
        const auto tit = fb->static_types.find(id->name);
        max_dims =
            eval_hvl_or_type_dims(s.hvl_kind, s.hvl_elem_kind,
                                  dit != fb->static_sig_unpacked_dims.end() ? dit->second : 0u,
                                  tit != fb->static_types.end() ? &tit->second : nullptr);
      }
    }
    if (!max_dims.has_value() && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end())
        max_dims = field_max_dims(cdef.fields[fit->second]);
    }
    if (!max_dims.has_value() && sidx.has_value()) {
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        size_t total = design_.arrays[aid->Index()].dims.size();
        if (fb != nullptr && fb->static_arrays.contains(id->name)) {
          if (const auto tit = fb->static_types.find(id->name); tit != fb->static_types.end())
            total += CountExplicitPackedDims(tit->second);
        } else if (const auto etit = scopes_[*sidx].array_elem_types.find(id->name);
                   etit != scopes_[*sidx].array_elem_types.end()) {
          total += CountExplicitPackedDims(etit->second);
        }
        max_dims = total;
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        size_t udims = 0u;
        if (is_iter_hvl(s.hvl_kind) && scopes_[*sidx].elab != nullptr) {
          for (const lang::ElaboratedSignal& es : scopes_[*sidx].elab->Signals())
            if (es.name == id->name && !es.unpacked_dims.empty()) {
              udims = es.unpacked_dims.size();
              break;
            }
        }
        const auto stit = scopes_[*sidx].signal_types.find(id->name);
        max_dims = eval_hvl_or_type_dims(
            s.hvl_kind, s.hvl_elem_kind, udims,
            stit != scopes_[*sidx].signal_types.end() ? &stit->second : nullptr);
        if (!max_dims.has_value())
          max_dims = (s.width <= 1u || s.is_real) ? 0u : 1u;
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
        else if constexpr (std::is_same_v<T, ir::CLoopFoldExpr>)
          return mk(ir::CLoopFoldExpr{n.iter_var, n.iter_width, n.iter_signed, c(n.init_expr),
                                      c(n.limit_expr), n.cond_op, n.cond_signed, n.cmp_width,
                                      c(n.step_expr), n.acc_var, n.result_width, n.result_signed,
                                      n.reverse_fold, c(n.init_acc), c(n.body_expr), n.max_iters});
        else {
          ir::CInsideExpr out{.value = c(n.value), .ranges = {}};
          for (const auto& r : n.ranges)
            out.ranges.push_back({c(r.low), c(r.high), r.is_tol_plus_minus, r.is_tol_plus_pct});
          return mk(std::move(out));
        }
      },
      ce.node);
}

uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;

namespace {
ir::ConstraintExprPtr MkCrv(ir::ConstraintExprVariant v, SourceLoc loc) {
  return std::make_shared<ir::ConstraintExpr>(ir::ConstraintExpr{.node = std::move(v), .loc = loc});
}
}  // namespace

std::optional<int64_t> CrvPureConstI64(const ir::ConstraintExprPtr& e) noexcept {
  const auto* ce = e ? std::get_if<ir::CConstExpr>(&e->node) : nullptr;
  const auto u = (ce && ce->value.IsKnown()) ? ce->value.Resize(64u, ce->value.IsSigned()).ToU64()
                                             : std::nullopt;
  return u ? std::optional<int64_t>(static_cast<int64_t>(*u)) : std::nullopt;
}

ir::ConstraintExprPtr CrvPureFoldU(ir::CUnaryOp op, ir::ConstraintExprPtr opnd, SourceLoc loc) {
  const auto* ce = std::get_if<ir::CConstExpr>(&opnd->node);
  if (ce && ce->value.IsKnown() && ce->value.Width() <= 64u) {
    if (op == ir::CUnaryOp::kPlus)
      return opnd;
    if (const auto u = ce->value.Resize(64u, ce->value.IsSigned()).ToU64()) {
      const uint32_t w = std::max<uint32_t>(1u, ce->value.Width());
      const uint64_t m = (w >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1u), r = *u & m;
      using U = ir::CUnaryOp;
      if (op == U::kMinus || op == U::kBitNot)
        return MkCrv(ir::CConstExpr{Logic4::FromU64(w, ((op == U::kMinus) ? (~r + 1u) : ~r) & m,
                                                    ce->value.IsSigned())},
                     loc);
      const bool b = (op == U::kLogNot || op == U::kRedNor) ? !r
                     : (op == U::kRedAnd)                   ? (r == m)
                     : (op == U::kRedNand)                  ? (r != m)
                     : (op == U::kRedOr)                    ? (r != 0u)
                     : (op == U::kRedXor)                   ? ((std::popcount(r) & 1) != 0)
                                                            : ((std::popcount(r) & 1) == 0);
      return MkCrv(ir::CConstExpr{Logic4::FromU64(1u, b, false)}, loc);
    }
  }
  return MkCrv(ir::CUnaryExpr{op, std::move(opnd)}, loc);
}

ir::ConstraintExprPtr CrvPureFoldB(ir::CBinaryOp op, ir::ConstraintExprPtr lhs,
                                   ir::ConstraintExprPtr rhs, SourceLoc loc) {
  const auto* lc = std::get_if<ir::CConstExpr>(&lhs->node);
  const auto* rc = std::get_if<ir::CConstExpr>(&rhs->node);
  if (lc && rc && lc->value.IsKnown() && rc->value.IsKnown() && lc->value.Width() <= 64u &&
      rc->value.Width() <= 64u) {
    const uint32_t w = std::max(lc->value.Width(), rc->value.Width()), lw = lc->value.Width();
    const bool sgn = lc->value.IsSigned() && rc->value.IsSigned();
    const auto lu = lc->value.Resize(64u, sgn).ToU64(), ru = rc->value.Resize(64u, sgn).ToU64();
    if (lu && ru) {
      const uint64_t a = *lu, b = *ru, lm = (lw >= 64u) ? ~uint64_t{0} : ((uint64_t{1} << lw) - 1u);
      const auto sa = static_cast<int64_t>(a), sb = static_cast<int64_t>(b);
      using O = ir::CBinaryOp;
      if (op >= O::kLogAnd && op <= O::kGe) {
        const bool v = (op == O::kLogAnd)    ? (a && b)
                       : (op == O::kLogOr)   ? (a || b)
                       : (op == O::kImplies) ? (!a || b)
                       : (op == O::kIff)     ? ((a != 0u) == (b != 0u))
                       : (op == O::kEq)      ? (a == b)
                       : (op == O::kNeq)     ? (a != b)
                       : (op == O::kLt)      ? (sgn ? sa < sb : a < b)
                       : (op == O::kLe)      ? (sgn ? sa <= sb : a <= b)
                       : (op == O::kGt)      ? (sgn ? sa > sb : a > b)
                                             : (sgn ? sa >= sb : a >= b);
        return MkCrv(ir::CConstExpr{Logic4::FromU64(1u, v, false)}, loc);
      }
      if (op >= O::kShl) {
        const auto sl = lc->value.Resize(64u, lc->value.IsSigned()).ToU64();
        const auto sr = rc->value.Resize(64u, false).ToU64();
        if (!sl || !sr)
          return MkCrv(ir::CBinaryExpr{op, std::move(lhs), std::move(rhs)}, loc);
        const uint64_t sh = *sr;
        const auto ssa = static_cast<int64_t>(*sl);
        const uint64_t v = (op == O::kShl || op == O::kAShl) ? (sh >= 64u ? 0u : (*sl << sh))
                           : (op == O::kAShr && lc->value.IsSigned())
                               ? static_cast<uint64_t>(sh >= 64u ? (ssa < 0 ? -1 : 0) : (ssa >> sh))
                               : (sh >= 64u ? 0u : ((*sl & lm) >> sh));
        return MkCrv(ir::CConstExpr{Logic4::FromU64(lw, v, lc->value.IsSigned())}, loc);
      }
      if ((op != O::kDiv && op != O::kMod) || b != 0u) {
        const bool md = (sgn && sa == std::numeric_limits<int64_t>::min() && sb == -1);
        const uint64_t v =
            (op == O::kAdd)   ? (a + b)
            : (op == O::kSub) ? (a - b)
            : (op == O::kMul) ? (a * b)
            : (op == O::kDiv)
                ? (md ? static_cast<uint64_t>(sa) : (sgn ? static_cast<uint64_t>(sa / sb) : a / b))
            : (op == O::kMod)    ? (md ? 0u : (sgn ? static_cast<uint64_t>(sa % sb) : a % b))
            : (op == O::kBitAnd) ? (a & b)
            : (op == O::kBitOr)  ? (a | b)
            : (op == O::kBitXor) ? (a ^ b)
                                 : ~(a ^ b);
        return MkCrv(ir::CConstExpr{Logic4::FromU64(w, v, sgn)}, loc);
      }
    }
  }
  return MkCrv(ir::CBinaryExpr{op, std::move(lhs), std::move(rhs)}, loc);
}

ir::ConstraintExprPtr CrvPureFoldT(ir::ConstraintExprPtr c, ir::ConstraintExprPtr t,
                                   ir::ConstraintExprPtr e, SourceLoc loc) {
  if (const auto cv = CrvPureConstI64(c))
    return *cv ? std::move(t) : std::move(e);
  return MkCrv(ir::CTernaryExpr{std::move(c), std::move(t), std::move(e)}, loc);
}

ir::ConstraintExprPtr CrvPureFoldSlice(ir::ConstraintExprPtr base, uint32_t msb, uint32_t lsb,
                                       SourceLoc loc) {
  if (msb < lsb)
    std::swap(msb, lsb);
  const uint32_t sw = msb - lsb + 1u;
  if (const auto* ce = std::get_if<ir::CConstExpr>(&base->node); ce && ce->value.IsKnown()) {
    Logic4 out = Logic4::Zero(sw, false);
    for (uint32_t b = 0u; b < sw; ++b)
      out.SetBit(b, (lsb + b < ce->value.Width()) ? ce->value.Bit(lsb + b) : Bit4::kZero);
    return MkCrv(ir::CConstExpr{std::move(out)}, loc);
  }
  return MkCrv(ir::CSliceExpr{std::move(base), msb, lsb}, loc);
}

ir::ConstraintExprPtr CrvPureCastFor(ir::ConstraintExprPtr val, uint32_t w, bool sgn) {
  if (!val || w == 0u || w > 4096u)
    return val;
  if (const auto* ce = std::get_if<ir::CConstExpr>(&val->node); ce && ce->value.IsKnown())
    return MkCrv(ir::CConstExpr{ce->value.Resize(w, ce->value.IsSigned()).Resize(w, sgn)},
                 val->loc);
  if (const auto* cc = std::get_if<ir::CCastExpr>(&val->node);
      cc && cc->target_width == w && cc->target_signed == sgn)
    return val;
  const SourceLoc vloc = val->loc;
  return MkCrv(ir::CCastExpr{w, sgn, std::move(val)}, vloc);
}

ir::ConstraintExprPtr CrvPureMatchCasezLit(const ir::ConstraintExprPtr& sel, const lang::Expr& pat,
                                           bool allow_x) {
  const auto* lit = std::get_if<lang::IntLiteralExpr>(&pat.node);
  auto lv = lit ? Logic4::ParseSvLiteral(lit->raw) : std::nullopt;
  if (!lv || lv->IsKnown())
    return nullptr;
  const uint32_t pw = std::max<uint32_t>({1u, lv->Width(), InferConstraintExprWidth(*sel)});
  Logic4 msk = Logic4::Zero(pw, false), val = Logic4::Zero(pw, false);
  for (uint32_t b = 0u; b < pw; ++b) {
    const Bit4 bit = (b < lv->Width()) ? lv->Bit(b) : Bit4::kZero;
    if (bit == Bit4::kX) {
      if (!allow_x)
        return MkCrv(ir::CConstExpr{Logic4::Zero(1u, false)}, pat.loc);
      continue;
    }
    if (bit != Bit4::kZ) {
      msk.SetBit(b, Bit4::kOne);
      val.SetBit(b, bit);
    }
  }
  return CrvPureFoldB(ir::CBinaryOp::kEq,
                      CrvPureFoldB(ir::CBinaryOp::kBitAnd, CloneConstraintExpr(*sel),
                                   MkCrv(ir::CConstExpr{msk}, pat.loc), pat.loc),
                      MkCrv(ir::CConstExpr{val}, pat.loc), pat.loc);
}

}  // namespace svpp::frontend::detail
