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

bool AppendPackedDimsFromType(const lang::ResolvedType& rt,
                              std::vector<std::pair<int32_t, int32_t>>& dims) {
  if (!rt.packed_dims.empty()) {
    for (const auto& d : rt.packed_dims) {
      dims.push_back(d);
    }
    return true;
  }
  if (rt.kind == lang::BaseTypeKind::kReal || rt.kind == lang::BaseTypeKind::kString ||
      rt.kind == lang::BaseTypeKind::kChandle || rt.kind == lang::BaseTypeKind::kEvent ||
      rt.kind == lang::BaseTypeKind::kVoid) {
    return false;
  }
  if (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
    dims.emplace_back(rt.msb, rt.lsb);
    return true;
  }
  return false;
}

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

const lang::DataType* FindTypedefAstInItems(const std::vector<lang::ModuleItem>& items,
                                            std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node); td != nullptr) {
      if (td->name == name) {
        return &td->type;
      }
    }
  }
  return nullptr;
}

const lang::DataType* FindVarAstInItems(const std::vector<lang::ModuleItem>& items,
                                        std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd != nullptr) {
      if (vd->name == name) {
        return &vd->type;
      }
    }
  }
  return nullptr;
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
          if (target.slice.has_value() && target.slice->lsb_expr == nullptr &&
              target.slice->const_lsb >= 0 && target.slice->width > 0u) {
            lo = static_cast<uint32_t>(target.slice->const_lsb);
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

std::optional<size_t> Lowerer::ResolveHierarchicalScopeTarget(const lang::Expr& expr,
                                                              std::optional<size_t> sidx,
                                                              const LocalFrameBuilder* fb) const {
  std::vector<std::string> segs;
  bool is_rooted = false;
  if (!CollectHierarchicalPath(expr, sidx, segs, is_rooted) || segs.empty()) {
    return std::nullopt;
  }
  const std::string& head = segs[0];
  auto matches_scope = [](const lang::ElaboratedInstance& e, std::string_view n) noexcept {
    return e.inst_name == n || e.module_name == n || LogicalModuleName(e.module_name) == n;
  };

  std::optional<size_t> cur;
  if (is_rooted) {
    for (size_t r = 0; r < scopes_.size(); ++r) {
      if (!scopes_[r].parent_ctx_idx.has_value() && scopes_[r].elab != nullptr &&
          matches_scope(*scopes_[r].elab, head)) {
        cur = r;
        break;
      }
    }
  } else {
    // If `head` resolves to a direct child instance of current scope, start there.
    if (sidx.has_value() && *sidx < scopes_.size()) {
      if (const auto cit = scopes_[*sidx].child_scopes.find(head);
          cit != scopes_[*sidx].child_scopes.end()) {
        cur = cit->second;
      }
    }

    // Otherwise check if `head` is shadowed by a local/signal/class-field variable before doing
    // upward/root hierarchical scope search (IEEE 1800-2023 §23.7 / §23.8).
    if (!cur.has_value()) {
      if (fb != nullptr && (fb->slot_by_name.contains(head) || fb->static_signals.contains(head))) {
        return std::nullopt;
      }
      if (current_class_.IsValid() && current_class_.Index() < design_.classes.size()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (cdef.field_index.contains(head) || cdef.static_fields.contains(head)) {
          return std::nullopt;
        }
      }
      if (sidx.has_value() && *sidx < scopes_.size()) {
        const ScopeContext& sc = scopes_[*sidx];
        if (sc.signals.contains(head) || sc.arrays.contains(head) ||
            sc.inout_aliases.contains(head)) {
          return std::nullopt;
        }
      }

      // 1. Upward search through enclosing instance chain (IEEE 1800-2023 §23.8).
      if (sidx.has_value()) {
        std::optional<size_t> walk = sidx;
        for (uint32_t guard = 0; guard < 128u && walk.has_value(); ++guard) {
          const ScopeContext& sc = scopes_[*walk];
          if (sc.elab != nullptr && matches_scope(*sc.elab, head)) {
            cur = walk;
            break;
          }
          if (const auto cit = sc.child_scopes.find(head); cit != sc.child_scopes.end()) {
            cur = cit->second;
            break;
          }
          walk = sc.parent_ctx_idx;
        }
      }

      // 2. Top-level root module/instance name (IEEE 1800-2023 §23.6).
      if (!cur.has_value()) {
        for (size_t r = 0; r < scopes_.size(); ++r) {
          if (!scopes_[r].parent_ctx_idx.has_value() && scopes_[r].elab != nullptr &&
              matches_scope(*scopes_[r].elab, head)) {
            cur = r;
            break;
          }
        }
      }
    }
  }

  if (!cur.has_value()) {
    return std::nullopt;
  }

  // Walk remaining downward path segments (supporting generate-prefixed child keys).
  for (size_t i = 1u; i < segs.size(); ++i) {
    bool matched = false;
    std::string acc;
    for (size_t j = i; j < segs.size(); ++j) {
      if (!acc.empty()) {
        acc.push_back('.');
      }
      acc += segs[j];
      if (const auto cit = scopes_[*cur].child_scopes.find(acc);
          cit != scopes_[*cur].child_scopes.end()) {
        cur = cit->second;
        i = j;
        matched = true;
        break;
      }
    }
    if (!matched) {
      return std::nullopt;
    }
  }
  return cur;
}

const lang::DataType* Lowerer::FindStructAstDataType(const lang::DataType* ast_dt,
                                                     const lang::ResolvedType& rt,
                                                     std::optional<size_t> sidx,
                                                     std::string_view var_name) const {
  auto resolve_named = [&](std::string_view tname,
                           std::string_view pkg_name) -> const lang::DataType* {
    if (tname.empty()) {
      return nullptr;
    }
    if (!pkg_name.empty()) {
      if (const auto pit = elab_.packages.find(std::string(pkg_name));
          pit != elab_.packages.end() && pit->second != nullptr) {
        if (const auto* d = FindTypedefAstInItems(pit->second->items, tname); d != nullptr) {
          return d;
        }
      }
    }
    if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
        scopes_[*sidx].elab->decl != nullptr) {
      if (const auto* d = FindTypedefAstInItems(scopes_[*sidx].elab->decl->items, tname);
          d != nullptr) {
        return d;
      }
    }
    if (current_class_.IsValid()) {
      const size_t ci = current_class_.Index();
      if (ci < class_ast_by_id_.size() && class_ast_by_id_[ci] != nullptr) {
        for (const lang::TypedefDecl& td : class_ast_by_id_[ci]->typedefs) {
          if (td.name == tname) {
            return &td.type;
          }
        }
      }
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr &&
          class_owner_inst_by_id_[ci]->decl != nullptr) {
        if (const auto* d = FindTypedefAstInItems(class_owner_inst_by_id_[ci]->decl->items, tname);
            d != nullptr) {
          return d;
        }
      }
    }
    if (!current_pkg_ctx_.empty()) {
      if (const auto pit = elab_.packages.find(current_pkg_ctx_);
          pit != elab_.packages.end() && pit->second != nullptr) {
        if (const auto* d = FindTypedefAstInItems(pit->second->items, tname); d != nullptr) {
          return d;
        }
      }
    }
    for (const auto& [pname, pdecl] : elab_.packages) {
      (void)pname;
      if (pdecl != nullptr) {
        if (const auto* d = FindTypedefAstInItems(pdecl->items, tname); d != nullptr) {
          return d;
        }
      }
    }
    return nullptr;
  };

  const lang::DataType* cur = ast_dt;
  if (cur == nullptr && !var_name.empty() && sidx.has_value() && *sidx < scopes_.size() &&
      scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
    cur = FindVarAstInItems(scopes_[*sidx].elab->decl->items, var_name);
  }
  if (cur == nullptr && !rt.type_name.empty()) {
    cur = resolve_named(rt.type_name, "");
  }
  for (uint32_t guard = 0; guard < 16u && cur != nullptr; ++guard) {
    if (!cur->struct_fields.empty()) {
      return cur;
    }
    if (cur->kind == lang::BaseTypeKind::kNamed) {
      cur = resolve_named(cur->type_name, cur->package_name);
      continue;
    }
    break;
  }
  return nullptr;
}

const lang::CompactVector<lang::RangeDim>* Lowerer::LookupTypedefUnpackedDims(
    const lang::DataType& dt, std::optional<size_t> sidx) const {
  if (dt.kind != lang::BaseTypeKind::kNamed || dt.type_name.empty()) {
    return nullptr;
  }
  auto check_items =
      [&](std::span<const lang::ModuleItem> items) -> const lang::CompactVector<lang::RangeDim>* {
    for (const lang::ModuleItem& it : items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node);
          td != nullptr && td->name == dt.type_name && !td->unpacked_dims.empty()) {
        return &td->unpacked_dims;
      }
    }
    return nullptr;
  };
  if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size()) {
    ClassId walk = current_class_;
    for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
      if (dt.package_name.empty() && walk.Index() < class_param_envs_.size()) {
        const auto& tpud = class_param_envs_[walk.Index()].type_param_unpacked_dims;
        if (const auto tpit = tpud.find(dt.type_name);
            tpit != tpud.end() && tpit->second != nullptr) {
          return tpit->second;
        }
      }
      if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
        for (const lang::TypedefDecl& td : class_ast_by_id_[walk.Index()]->typedefs) {
          if (td.name == dt.type_name && !td.unpacked_dims.empty()) {
            return &td.unpacked_dims;
          }
        }
      }
      walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                     : ClassId::Invalid();
    }
  }
  if (!dt.package_name.empty()) {
    if (const auto pit = elab_.packages.find(dt.package_name);
        pit != elab_.packages.end() && pit->second != nullptr) {
      if (const auto* u = check_items(pit->second->items); u != nullptr) {
        return u;
      }
    }
    if (const auto cit = LookupClassByName(dt.package_name, sidx); cit.has_value()) {
      ClassId walk = *cit;
      for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
        if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
          for (const lang::TypedefDecl& td : class_ast_by_id_[walk.Index()]->typedefs) {
            if (td.name == dt.type_name && !td.unpacked_dims.empty()) {
              return &td.unpacked_dims;
            }
          }
        }
        walk = (walk.Index() < design_.classes.size()) ? design_.classes[walk.Index()].base_class
                                                       : ClassId::Invalid();
      }
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
      scopes_[*sidx].elab->decl != nullptr) {
    if (const auto* u = check_items(scopes_[*sidx].elab->decl->items); u != nullptr) {
      return u;
    }
  }
  if (!current_pkg_ctx_.empty()) {
    if (const auto pit = elab_.packages.find(current_pkg_ctx_);
        pit != elab_.packages.end() && pit->second != nullptr) {
      if (const auto* u = check_items(pit->second->items); u != nullptr) {
        return u;
      }
    }
  }
  if (!unit_items_.empty()) {
    if (const auto* u = check_items(unit_items_); u != nullptr) {
      return u;
    }
  }
  if (dt.package_name.empty()) {
    for (const auto& [pname, pdecl] : elab_.packages) {
      (void)pname;
      if (pdecl != nullptr) {
        if (const auto* u = check_items(pdecl->items); u != nullptr) {
          return u;
        }
      }
    }
  }
  return nullptr;
}

const lang::CompactVector<lang::RangeDim>* Lowerer::EffectiveUnpackedDims(
    const lang::DataType& dt, const lang::CompactVector<lang::RangeDim>* var_udims,
    std::optional<size_t> sidx) const {
  if (var_udims != nullptr && !var_udims->empty()) {
    return var_udims;
  }
  if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
      td_udims != nullptr && !td_udims->empty()) {
    return td_udims;
  }
  return var_udims;
}

ir::HvlKind Lowerer::LookupInnerElemHvlKind(const lang::DataType& dt,
                                            const lang::CompactVector<lang::RangeDim>& var_udims,
                                            std::optional<size_t> sidx) const {
  auto classify = [](lang::RangeDim::Kind k) {
    if (k == lang::RangeDim::Kind::kQueue)
      return ir::HvlKind::kQueue;
    if (k == lang::RangeDim::Kind::kDynamic)
      return ir::HvlKind::kDynArray;
    if (k == lang::RangeDim::Kind::kAssociative)
      return ir::HvlKind::kAssocArray;
    return ir::HvlKind::kNone;
  };
  if (!var_udims.empty()) {
    if (var_udims.size() >= 2u) {
      return classify(var_udims[1].kind);
    }
    if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
        td_udims != nullptr && !td_udims->empty()) {
      return classify((*td_udims)[0].kind);
    }
  } else if (const auto* td_udims = LookupTypedefUnpackedDims(dt, sidx);
             td_udims != nullptr && td_udims->size() >= 2u) {
    return classify((*td_udims)[1].kind);
  }
  return ir::HvlKind::kNone;
}

Logic4 Lowerer::ComputeStructDefaultInit(const lang::DataType* ast_dt, const lang::ResolvedType& rt,
                                         std::optional<size_t> sidx,
                                         std::string_view var_name) const {
  if (rt.struct_fields.empty() || rt.is_union) {
    return DefaultInitForType(rt);
  }
  const lang::DataType* sdt = FindStructAstDataType(ast_dt, rt, sidx, var_name);
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, rt.width), rt.is_signed);
  for (size_t i = 0; i < rt.struct_fields.size(); ++i) {
    const lang::ResolvedStructField& f = rt.struct_fields[i];
    if (f.width == 0u || f.is_void) {
      continue;
    }
    Logic4 fv = f.is_real ? Logic4::Zero(64, false)
                          : (f.four_state ? Logic4::AllX(f.width, f.is_signed)
                                          : Logic4::Zero(f.width, f.is_signed));
    const lang::StructFieldDecl* ast_f =
        (sdt != nullptr && i < sdt->struct_fields.size()) ? &sdt->struct_fields[i] : nullptr;
    if (ast_f != nullptr && ast_f->default_init != nullptr) {
      if (f.is_real) {
        if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&ast_f->default_init->node);
            rl != nullptr) {
          fv = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
        } else if (auto cv = EvalStaticLogic(*ast_f->default_init, sidx.value_or(0));
                   cv.has_value()) {
          const auto iv = static_cast<int64_t>(cv->Resize(64, cv->IsSigned()).ToU64().value_or(0));
          const auto dv = static_cast<double>(iv);
          fv = Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false);
        }
      } else if (auto cv = EvalStaticLogic(*ast_f->default_init, sidx.value_or(0));
                 cv.has_value()) {
        fv = cv->Resize(f.width, f.is_signed);
        if (!f.four_state) {
          fv = fv.ToTwoState();
        }
      }
    } else if (!f.sub_fields.empty()) {
      lang::ResolvedType sub_rt;
      sub_rt.width = f.width;
      sub_rt.is_signed = f.is_signed;
      sub_rt.four_state = f.four_state;
      sub_rt.struct_fields = f.sub_fields;
      fv = ComputeStructDefaultInit((ast_f != nullptr) ? ast_f->type.get() : nullptr, sub_rt, sidx,
                                    "");
    }
    for (uint32_t b = 0; b < f.width && (f.lsb_offset + b) < out.Width(); ++b) {
      out.SetBit(f.lsb_offset + b, fv.Bit(b));
    }
  }
  return out;
}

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

  if (TryResolveAssocArrayExpr(*node.array_expr, sidx, fb, pkg_ctx).has_value()) {
    max_dims = 1u;
    if (const auto* aid = std::get_if<lang::IdentExpr>(&node.array_expr->node);
        aid != nullptr && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(aid->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        if ((*fb->slots)[lit->second].hvl_elem_kind != ir::HvlKind::kNone) {
          max_dims = 2u;
        }
      }
    }
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&node.array_expr->node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray ||
            lm.hvl_kind == ir::HvlKind::kAssocArray || lm.hvl_kind == ir::HvlKind::kString ||
            lm.hvl_kind == ir::HvlKind::kFixedArrayRef) {
          max_dims = 1u;
          if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
            max_dims = 1u + CountExplicitPackedDims(tit->second);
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
      }
    }
    if (!max_dims.has_value() && current_class_.IsValid() &&
        current_class_.Index() < design_.classes.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        if (fm.is_array || fm.hvl_kind == ir::HvlKind::kQueue ||
            fm.hvl_kind == ir::HvlKind::kDynArray || fm.hvl_kind == ir::HvlKind::kAssocArray ||
            fm.hvl_kind == ir::HvlKind::kString) {
          max_dims = 1u;
        } else if (fm.hvl_kind != ir::HvlKind::kNone || fm.is_real || fm.width <= 1u) {
          max_dims = 0u;
        }
      }
    }
    if (!max_dims.has_value() && sidx.has_value()) {
      if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        size_t total = arr.dims.size();
        if (const auto etit = scopes_[*sidx].array_elem_types.find(id->name);
            etit != scopes_[*sidx].array_elem_types.end()) {
          total += CountExplicitPackedDims(etit->second);
        }
        max_dims = total;
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        if (s.hvl_kind == ir::HvlKind::kQueue || s.hvl_kind == ir::HvlKind::kDynArray ||
            s.hvl_kind == ir::HvlKind::kAssocArray || s.hvl_kind == ir::HvlKind::kString) {
          max_dims = 1u;
          if (const auto stit = scopes_[*sidx].signal_types.find(id->name);
              stit != scopes_[*sidx].signal_types.end()) {
            max_dims = 1u + CountExplicitPackedDims(stit->second);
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
  }

  if (max_dims.has_value()) {
    if (*max_dims == 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          "foreach target is not an array or iterable type (IEEE 1800-2023 §12.7.3)", loc));
    }
    if (nvars > *max_dims) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("foreach specifies {} loop variables, exceeding array's {} dimension(s) "
                      "(IEEE 1800-2023 §12.7.3)",
                      nvars, *max_dims),
          loc));
    }
  }
  return OkStatus();
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerArrayQueryCall(const lang::CallExpr& call,
                                                                     std::optional<size_t> sidx,
                                                                     LocalFrameBuilder* fb,
                                                                     const std::string& pkg_ctx,
                                                                     SourceLoc loc) {
  const auto* cid = std::get_if<lang::IdentExpr>(&call.callee->node);
  if (cid == nullptr) {
    return std::nullopt;
  }
  const std::string_view fn = cid->name;
  const bool is_dims_only = (fn == "$dimensions" || fn == "$unpacked_dimensions");
  const bool is_bound_fn = (fn == "$size" || fn == "$left" || fn == "$right" || fn == "$low" ||
                            fn == "$high" || fn == "$increment");
  if (!is_dims_only && !is_bound_fn) {
    return std::nullopt;
  }
  if (call.args.empty() || call.args[0] == nullptr) {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32, true)}, .loc = loc});
  }

  int64_t dim_arg = 1;
  if (is_bound_fn && call.args.size() >= 2u && call.args[1] != nullptr) {
    if (auto dv = EvalStaticI64(*call.args[1], sidx.value_or(0)); dv.has_value()) {
      dim_arg = *dv;
    }
  }

  std::vector<std::pair<int32_t, int32_t>> dims;
  uint32_t unpacked_count = 0u;
  bool is_dyn_dim1 = false;
  ir::HvlKind dyn_kind = ir::HvlKind::kNone;

  const lang::Expr& arg = *call.args[0];
  if (const auto* ta = std::get_if<lang::TypeArgExpr>(&arg.node);
      ta != nullptr && ta->type != nullptr) {
    const lang::ResolvedType rt = ResolveDataTypeFull(*ta->type, sidx);
    AppendPackedDimsFromType(rt, dims);
  } else if (const auto* id = std::get_if<lang::IdentExpr>(&arg.node); id != nullptr) {
    bool resolved = false;
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name);
          lit != fb->slot_by_name.end() && lit->second < fb->slots->size()) {
        const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
        resolved = true;
        if (lm.hvl_kind == ir::HvlKind::kDynArray && lm.fixed_array_size > 0u) {
          unpacked_count = 1u;
          const auto lo = static_cast<int32_t>(lm.fixed_array_lo);
          const int32_t hi = lo + static_cast<int32_t>(lm.fixed_array_size) - 1;
          dims.emplace_back(lm.fixed_array_descending ? hi : lo,
                            lm.fixed_array_descending ? lo : hi);
        } else if (lm.hvl_kind == ir::HvlKind::kDynArray || lm.hvl_kind == ir::HvlKind::kQueue ||
                   lm.hvl_kind == ir::HvlKind::kAssocArray) {
          unpacked_count = 1u;
          is_dyn_dim1 = true;
          dyn_kind = lm.hvl_kind;
          dims.emplace_back(0, -1);
        }
        if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
          AppendPackedDimsFromType(tit->second, dims);
        }
      }
    }
    if (!resolved && sidx.has_value()) {
      if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
        resolved = true;
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        unpacked_count = static_cast<uint32_t>(arr.dims.size());
        for (const auto& d : arr.dims) {
          dims.emplace_back(d.left, d.right);
        }
        if (const auto etit = scopes_[*sidx].array_elem_types.find(id->name);
            etit != scopes_[*sidx].array_elem_types.end()) {
          AppendPackedDimsFromType(etit->second, dims);
        } else if (arr.elem_width > 1u) {
          dims.emplace_back(static_cast<int32_t>(arr.elem_width) - 1, 0);
        }
      } else if (const auto sig = LookupScopeSignal(*sidx, id->name); sig.has_value()) {
        resolved = true;
        const ir::SimSignal& s = design_.signals[sig->Index()];
        if (s.hvl_kind == ir::HvlKind::kDynArray || s.hvl_kind == ir::HvlKind::kQueue ||
            s.hvl_kind == ir::HvlKind::kAssocArray) {
          unpacked_count = 1u;
          is_dyn_dim1 = true;
          dyn_kind = s.hvl_kind;
          dims.emplace_back(0, -1);
        }
        if (const auto stit = scopes_[*sidx].signal_types.find(id->name);
            stit != scopes_[*sidx].signal_types.end()) {
          AppendPackedDimsFromType(stit->second, dims);
        } else if (s.hvl_kind == ir::HvlKind::kNone && s.width > 1u && !s.is_real) {
          dims.emplace_back(static_cast<int32_t>(s.width) - 1, 0);
        }
      } else if (const auto tit = scopes_[*sidx].elab->typedefs.find(id->name);
                 tit != scopes_[*sidx].elab->typedefs.end()) {
        resolved = true;
        AppendPackedDimsFromType(tit->second, dims);
      }
    }
    if (!resolved) {
      if (const auto bit = block_typedefs_.find(id->name); bit != block_typedefs_.end()) {
        AppendPackedDimsFromType(bit->second, dims);
      }
    }
  }

  auto make_i32 = [&](int64_t v) -> ir::IrExprPtr {
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromI64(32, v, true)}, .loc = loc});
  };

  if (fn == "$unpacked_dimensions") {
    return make_i32(static_cast<int64_t>(unpacked_count));
  }
  if (fn == "$dimensions") {
    return make_i32(static_cast<int64_t>(dims.size()));
  }

  // Dynamic dim-1 runtime query for dynamic arrays, queues, and associative arrays.
  if (is_dyn_dim1 && dim_arg == 1) {
    if (fn == "$left" || fn == "$low") {
      return make_i32(0);
    }
    if (fn == "$increment") {
      return make_i32(-1);
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv, LowerExpr(arg, sidx, fb, nullptr, pkg_ctx));
    ir::HvlMethodCallIrExpr sz_call;
    sz_call.receiver = std::move(recv);
    sz_call.method = (dyn_kind == ir::HvlKind::kAssocArray) ? "num" : "size";
    ir::IrExprPtr sz_expr =
        std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sz_call), .loc = loc});
    if (fn == "$size") {
      return sz_expr;
    }
    // `$right` / `$high` for dynamic array/queue = `size() - 1`.
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::BinaryIrExpr{
                .op = ir::IrBinaryOp::kSub, .lhs = std::move(sz_expr), .rhs = make_i32(1)},
        .loc = loc,
    });
  }

  if (dim_arg < 1 || static_cast<size_t>(dim_arg) > dims.size()) {
    return make_i32(0);
  }
  const auto [left_b, right_b] = dims[static_cast<size_t>(dim_arg - 1)];
  if (fn == "$left") {
    return make_i32(left_b);
  }
  if (fn == "$right") {
    return make_i32(right_b);
  }
  if (fn == "$low") {
    return make_i32(std::min(left_b, right_b));
  }
  if (fn == "$high") {
    return make_i32(std::max(left_b, right_b));
  }
  if (fn == "$size") {
    const int64_t span = std::abs(static_cast<int64_t>(left_b) - static_cast<int64_t>(right_b)) + 1;
    return make_i32(span);
  }
  if (fn == "$increment") {
    return make_i32((left_b >= right_b) ? 1 : -1);
  }
  return make_i32(0);
}

}  // namespace svpp::frontend::detail
