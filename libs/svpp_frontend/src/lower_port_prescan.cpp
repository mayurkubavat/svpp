/**
 * @file lower_port_prescan.cpp
 * @brief O(AST) pre-scan collecting force targets, writers, clocking references, and specify/UDP
 *        markers to guard input/output port feedthrough collapsing.
 */
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>

#include "lower_gate_switch_util.hpp"
#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

struct PrescanCtx {
  const lang::ModuleDecl* owner_mod = nullptr;
  bool in_generate = false;
};

bool IsExternalBackdoorCallName(std::string_view name) noexcept {
  return name == "$sdf_annotate" || name == "uvm_hdl_force" || name == "uvm_hdl_deposit" ||
         name == "uvm_hdl_force_time" || name == "uvm_hdl_release" ||
         name == "uvm_hdl_release_and_read" || name == "$hdl_xmr_force" ||
         name == "$hdl_xmr_release" || name == "$hdl_xmr_deposit" || name == "$hdl_xmr_mirror" ||
         name == "$hdl_xmr_mirror_force" || name == "$hdl_xmr" || name == "$xm_force" ||
         name == "$xm_release" || name == "$xm_deposit" || name == "$xm_mirror" ||
         name == "$xm_mirror_force";
}

void InsertFallbackLeaf(std::string_view leaf, PortCollapseXmrKind kind,
                        PortCollapseAnalysis& out) {
  if (leaf.empty()) {
    return;
  }
  const std::string key(leaf);
  if (kind == PortCollapseXmrKind::kForce) {
    out.forced_xmr_leaf_names.insert(key);
    out.xmr_written_leaf_names.insert(key);
  } else if (kind == PortCollapseXmrKind::kWrite) {
    out.xmr_written_leaf_names.insert(key);
  } else {
    out.clocking_xmr_leaf_names.insert(key);
  }
}

/// Records plain unqualified identifiers into `local_out` and structured hierarchical XMR targets
/// into `out.recorded_xmrs` (falling back to terminal leaf only for unextractable member bases).
void RecordTargetExpr(const lang::Expr* expr, PrescanCtx pctx, PortCollapseXmrKind kind,
                      std::unordered_set<std::string>* local_out, PortCollapseAnalysis& out,
                      bool walk_full_expr = false) {
  if (expr == nullptr) {
    return;
  }
  if (const std::string_view leaf = FindTerminalXmrLeaf(expr); !leaf.empty()) {
    RecordedXmrTarget tgt{
        .owner_mod = pctx.owner_mod, .in_generate = pctx.in_generate, .kind = kind};
    if (ExtractPortCollapseXmrChain(expr, tgt) && !tgt.segments.empty()) {
      out.recorded_xmrs.push_back(std::move(tgt));
    } else {
      InsertFallbackLeaf(leaf, kind, out);
    }
    return;
  }
  auto rec = [&](const lang::Expr* e, bool full) {
    RecordTargetExpr(e, pctx, kind, local_out, out, full);
  };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.package_scope.empty() && node.scope_chain.empty() && !node.name.empty()) {
            if (local_out != nullptr) {
              local_out->insert(node.name);
            }
            if (kind == PortCollapseXmrKind::kForce && pctx.owner_mod != nullptr) {
              out.forced_local_names[pctx.owner_mod].insert(node.name);
              out.body_written_local_names[pctx.owner_mod].insert(node.name);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          rec(node.base.get(), walk_full_expr);
          if (walk_full_expr) {
            rec(node.index.get(), true);
          }
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          rec(node.base.get(), walk_full_expr);
          if (walk_full_expr) {
            rec(node.lhs.get(), true);
            rec(node.rhs.get(), true);
          }
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            rec(el.get(), walk_full_expr);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (const auto& it : node.items) {
            rec(it.value.get(), walk_full_expr);
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          if (walk_full_expr) {
            rec(node.count.get(), true);
            for (const auto& el : node.elements) {
              rec(el.get(), true);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr> ||
                             std::is_same_v<T, lang::CastExpr>) {
          if (walk_full_expr) {
            rec(node.operand.get(), true);
          }
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          if (walk_full_expr) {
            rec(node.lhs.get(), true);
            rec(node.rhs.get(), true);
          }
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          if (walk_full_expr) {
            rec(node.cond.get(), true);
            rec(node.then_expr.get(), true);
            rec(node.else_expr.get(), true);
          }
        }
      },
      expr->node);
}

void CollectWrittenRootIdents(const lang::Expr* expr, PrescanCtx pctx,
                              std::unordered_set<std::string>* local_out,
                              PortCollapseAnalysis& analysis) {
  RecordTargetExpr(expr, pctx, PortCollapseXmrKind::kWrite, local_out, analysis, false);
}

void RecordForceLhs(const lang::Expr* expr, PrescanCtx pctx, PortCollapseAnalysis& out) {
  RecordTargetExpr(expr, pctx, PortCollapseXmrKind::kForce, nullptr, out, false);
}

void ScanExprForWrites(const lang::Expr* expr, PrescanCtx pctx, PortCollapseAnalysis& out) {
  if (expr == nullptr) {
    return;
  }
  auto* local_dst =
      (pctx.owner_mod != nullptr) ? &out.body_written_local_names[pctx.owner_mod] : nullptr;
  auto scan = [&](const lang::Expr* e) { ScanExprForWrites(e, pctx, out); };
  auto write = [&](const lang::Expr* e) { CollectWrittenRootIdents(e, pctx, local_dst, out); };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          if (node.op == lang::UnaryOp::kPreInc || node.op == lang::UnaryOp::kPreDec ||
              node.op == lang::UnaryOp::kPostInc || node.op == lang::UnaryOp::kPostDec) {
            write(node.operand.get());
          }
          scan(node.operand.get());
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          write(node.lhs.get());
          scan(node.lhs.get());
          scan(node.rhs.get());
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          scan(node.lhs.get());
          scan(node.rhs.get());
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          scan(node.cond.get());
          scan(node.then_expr.get());
          scan(node.else_expr.get());
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          scan(node.value.get());
          for (const auto& r : node.ranges) {
            scan(r.low.get());
            scan(r.high.get());
          }
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          scan(node.base.get());
          scan(node.index.get());
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          scan(node.base.get());
          scan(node.lhs.get());
          scan(node.rhs.get());
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          scan(node.base.get());
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            scan(el.get());
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          scan(node.count.get());
          for (const auto& el : node.elements) {
            scan(el.get());
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (const auto& it : node.items) {
            scan(it.value.get());
          }
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          scan(node.operand.get());
        } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
          scan(node.array_size.get());
          for (const auto& a : node.args) {
            scan(a.get());
          }
        } else if constexpr (std::is_same_v<T, lang::TaggedExpr>) {
          scan(node.value.get());
        } else if constexpr (std::is_same_v<T, lang::MatchesExpr>) {
          scan(node.expr.get());
          scan(node.literal_pat.get());
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          scan(node.callee.get());
          if (node.callee != nullptr) {
            if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
                cid != nullptr) {
              const std::string_view fn(cid->name);
              if (IsExternalBackdoorCallName(fn)) {
                out.disable_all_collapse = true;
              }
              if (fn == "$cast" || fn == "$fgets" || fn == "$fread" || fn == "$random" ||
                  fn == "$sformat" || fn == "$swrite" || fn.starts_with("$dist_")) {
                if (!node.args.empty()) {
                  write(node.args[0].get());
                }
              } else if (fn == "$value$plusargs" || fn == "$ferror") {
                if (node.args.size() >= 2u) {
                  write(node.args[1].get());
                }
              } else if (fn == "$sscanf" || fn == "$fscanf") {
                for (size_t i = 2u; i < node.args.size(); ++i) {
                  write(node.args[i].get());
                }
              } else if (fn == "randomize" ||
                         (!fn.starts_with("$") &&
                          out.subprograms_with_writable_args.contains(cid->name))) {
                for (const auto& a : node.args) {
                  write(a.get());
                }
              }
            } else if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
                       mem != nullptr) {
              if (IsExternalBackdoorCallName(mem->member)) {
                out.disable_all_collapse = true;
              }
              if (mem->member == "randomize" ||
                  out.subprograms_with_writable_args.contains(mem->member)) {
                for (const auto& a : node.args) {
                  write(a.get());
                }
              } else if (!node.args.empty() &&
                         (mem->member == "get" || mem->member == "peek" ||
                          mem->member == "try_get" || mem->member == "try_peek" ||
                          mem->member == "first" || mem->member == "last" ||
                          mem->member == "next" || mem->member == "prev")) {
                write(node.args[0].get());
              }
            }
          }
          for (const auto& a : node.args) {
            scan(a.get());
          }
          scan(node.array_with_expr.get());
        }
      },
      expr->node);
}

void ScanStmt(const lang::Stmt* stmt, PrescanCtx pctx, PortCollapseAnalysis& out) {
  if (stmt == nullptr) {
    return;
  }
  auto scan_e = [&](const lang::Expr* e) { ScanExprForWrites(e, pctx, out); };
  auto scan_s = [&](const lang::Stmt* s) { ScanStmt(s, pctx, out); };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          for (const auto& lv : node.local_vars) {
            scan_e(lv.init.get());
          }
          for (const auto& s : node.stmts) {
            scan_s(s.get());
          }
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          for (const auto& lv : node.locals) {
            scan_e(lv.init.get());
          }
          for (const auto& b : node.branches) {
            scan_s(b.get());
          }
        } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
          auto* local_dst =
              (pctx.owner_mod != nullptr) ? &out.body_written_local_names[pctx.owner_mod] : nullptr;
          CollectWrittenRootIdents(node.lhs.get(), pctx, local_dst, out);
          scan_e(node.lhs.get());
          scan_e(node.rhs.get());
          scan_e(node.intra_delay.get());
          scan_e(node.intra_cycle_delay.get());
        } else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>) {
          RecordForceLhs(node.lhs.get(), pctx, out);
          scan_e(node.rhs.get());
        } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
          scan_e(node.expr.get());
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          scan_e(node.cond.get());
          scan_s(node.then_branch.get());
          scan_s(node.else_branch.get());
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          scan_e(node.selector.get());
          for (const auto& item : node.items) {
            for (const auto& pat : item.patterns) {
              scan_e(pat.get());
            }
            scan_s(item.body.get());
          }
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          for (const auto& iv : node.init_vars) {
            scan_e(iv.init.get());
          }
          for (const auto& is : node.init_stmts) {
            scan_s(is.get());
          }
          scan_e(node.cond.get());
          for (const auto& ss : node.step_stmts) {
            scan_s(ss.get());
          }
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::ForeachStmt> ||
                             std::is_same_v<T, lang::ForeverStmt>) {
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
          if (pctx.owner_mod != nullptr) {
            if (node.control.is_star) {
              out.modules_with_star_event.insert(pctx.owner_mod);
            } else {
              auto& emap = out.event_sensitive_local_edges[pctx.owner_mod];
              for (const lang::EventTerm& term : node.control.terms) {
                if (term.expr == nullptr) {
                  continue;
                }
                if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node);
                    id != nullptr && id->package_scope.empty() && id->scope_chain.empty() &&
                    !id->name.empty()) {
                  const uint8_t m = (term.edge == lang::EdgeKind::kPosedge) ? kPortEventPosedge
                                    : (term.edge == lang::EdgeKind::kNegedge)
                                        ? kPortEventNegedge
                                        : (kPortEventAny | kPortEventPosedge | kPortEventNegedge);
                  emap[id->name] |= m;
                } else {
                  std::unordered_set<std::string> ev_ids;
                  CollectAllPlainIdents(term.expr.get(), ev_ids);
                  for (const std::string& name : ev_ids) {
                    emap[name] |= (kPortEventAny | kPortEventPosedge | kPortEventNegedge);
                  }
                }
              }
            }
          }
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                             std::is_same_v<T, lang::WaitStmt>) {
          scan_e(node.cond.get());
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          scan_e(node.count.get());
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
          scan_e(node.delay.get());
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
          scan_e(node.cycles.get());
          scan_s(node.body.get());
        } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
          scan_e(node.value.get());
        } else if constexpr (std::is_same_v<T, lang::WaitOrderStmt> ||
                             std::is_same_v<T, lang::ExpectStmt>) {
          scan_s(node.pass_stmt.get());
          scan_s(node.fail_stmt.get());
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
          scan_e(node.cond.get());
          scan_s(node.pass_stmt.get());
          scan_s(node.fail_stmt.get());
        }
      },
      stmt->node);
}

void CollectWritableSubprogram(const lang::SubprogramDecl& sub, PortCollapseAnalysis& out) {
  for (const auto& a : sub.args) {
    if (a.dir != lang::PortDir::kInput) {
      out.subprograms_with_writable_args.insert(sub.name);
      return;
    }
  }
}

void ScanSubprogramBody(const lang::SubprogramDecl& sub, PrescanCtx pctx,
                        PortCollapseAnalysis& out) {
  for (const auto& lv : sub.local_vars) {
    ScanExprForWrites(lv.init.get(), pctx, out);
  }
  for (const auto& s : sub.body) {
    ScanStmt(s.get(), pctx, out);
  }
}

void CollectWritableSubprogramsFromClass(const lang::ClassDecl& cls, PortCollapseAnalysis& out) {
  for (const auto& m : cls.methods) {
    CollectWritableSubprogram(m, out);
  }
  for (const auto& nc : cls.nested_classes) {
    CollectWritableSubprogramsFromClass(nc, out);
  }
}

void ScanClassMethodsForForces(const lang::ClassDecl& cls, PrescanCtx pctx,
                               PortCollapseAnalysis& out) {
  for (const auto& f : cls.fields) {
    ScanExprForWrites(f.init.get(), pctx, out);
  }
  for (const auto& m : cls.methods) {
    ScanSubprogramBody(m, pctx, out);
  }
  for (const auto& nc : cls.nested_classes) {
    ScanClassMethodsForForces(nc, pctx, out);
  }
}

void RecordDpiImportForCollapse(const lang::DpiImportDecl& dpi, PortCollapseAnalysis& out) {
  if (dpi.is_export) {
    return;
  }
  if (IsExternalBackdoorCallName(dpi.sv_name) || IsExternalBackdoorCallName(dpi.c_name)) {
    out.disable_all_collapse = true;
  }
  for (const auto& a : dpi.args) {
    if (a.dir != lang::PortDir::kInput) {
      out.subprograms_with_writable_args.insert(dpi.sv_name);
      return;
    }
  }
}

void CollectWritableSubprogramsFromItems(std::span<const lang::ModuleItem> items,
                                         PortCollapseAnalysis& out) {
  for (const auto& item : items) {
    if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
      CollectWritableSubprogram(*sub, out);
    } else if (const auto* dpi = std::get_if<lang::DpiImportDecl>(&item.node); dpi != nullptr) {
      RecordDpiImportForCollapse(*dpi, out);
    } else if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
      CollectWritableSubprogramsFromClass(*cls, out);
    } else if (const auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectWritableSubprogramsFromItems(gif->then_items, out);
      CollectWritableSubprogramsFromItems(gif->else_items, out);
    } else if (const auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectWritableSubprogramsFromItems(gfor->body_items, out);
    }
  }
}

}  // namespace

void CollectAllPlainIdents(const lang::Expr* expr, std::unordered_set<std::string>& out,
                           std::unordered_set<std::string>* member_out) {
  if (expr == nullptr) {
    return;
  }
  auto rec = [&](const lang::Expr* e) { CollectAllPlainIdents(e, out, member_out); };
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.package_scope.empty() && node.scope_chain.empty() && !node.name.empty()) {
            out.insert(node.name);
          }
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          if (member_out != nullptr && !node.member.empty()) {
            member_out->insert(node.member);
          }
          rec(node.base.get());
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          rec(node.base.get());
          rec(node.index.get());
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          rec(node.base.get());
          rec(node.lhs.get());
          rec(node.rhs.get());
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            rec(el.get());
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          rec(node.count.get());
          for (const auto& el : node.elements) {
            rec(el.get());
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (const auto& it : node.items) {
            rec(it.value.get());
          }
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr> ||
                             std::is_same_v<T, lang::CastExpr>) {
          rec(node.operand.get());
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          rec(node.lhs.get());
          rec(node.rhs.get());
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          rec(node.cond.get());
          rec(node.then_expr.get());
          rec(node.else_expr.get());
        }
      },
      expr->node);
}

void Lowerer::PreScanPortCollapse() {
  port_collapse_ = {};
  if (preserve_port_signals_) {
    return;
  }

  std::unordered_set<const lang::ModuleDecl*> all_mods;
  all_mods.reserve(elab_.module_decls.size());
  for (const auto& [_, mdecl] : elab_.module_decls) {
    if (mdecl != nullptr) {
      all_mods.insert(mdecl);
    }
  }
  auto walk_insts = [&](auto&& self, const lang::ElaboratedInstance& inst) -> void {
    if (inst.decl != nullptr) {
      all_mods.insert(inst.decl);
    }
    for (const auto& ch : inst.children) {
      self(self, ch);
    }
  };
  for (const auto& root : elab_.roots) {
    walk_insts(walk_insts, root);
  }

  // First pass: collect subprograms & DPI imports with output/inout/ref formal arguments.
  CollectWritableSubprogramsFromItems(unit_items_, port_collapse_);
  for (const auto& [_, dpi] : elab_.unit_dpi_decls) {
    if (dpi != nullptr) {
      RecordDpiImportForCollapse(*dpi, port_collapse_);
    }
  }
  for (const auto& [_, sub] : elab_.unit_subprograms) {
    if (sub != nullptr) {
      CollectWritableSubprogram(*sub, port_collapse_);
    }
  }
  for (const auto& [_, cls] : elab_.unit_classes) {
    if (cls != nullptr) {
      CollectWritableSubprogramsFromClass(*cls, port_collapse_);
    }
  }
  for (const auto& [_, pkg] : elab_.packages) {
    if (pkg != nullptr) {
      CollectWritableSubprogramsFromItems(pkg->items, port_collapse_);
    }
  }
  for (const lang::ModuleDecl* m : all_mods) {
    CollectWritableSubprogramsFromItems(m->items, port_collapse_);
  }

  // Scan $unit and packages for hierarchical writes/forces and external backdoor calls.
  const PrescanCtx kUnitCtx{};
  for (const auto& item : unit_items_) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
      ScanExprForWrites(vd->init.get(), kUnitCtx, port_collapse_);
    }
  }
  for (const auto& [_, sub] : elab_.unit_subprograms) {
    if (sub != nullptr) {
      ScanSubprogramBody(*sub, kUnitCtx, port_collapse_);
    }
  }
  for (const auto& [_, cls] : elab_.unit_classes) {
    if (cls != nullptr) {
      ScanClassMethodsForForces(*cls, kUnitCtx, port_collapse_);
    }
  }
  for (const auto& [_, pkg] : elab_.packages) {
    if (pkg == nullptr) {
      continue;
    }
    for (const auto& item : pkg->items) {
      if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
        ScanExprForWrites(vd->init.get(), kUnitCtx, port_collapse_);
      } else if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
        ScanSubprogramBody(*sub, kUnitCtx, port_collapse_);
      } else if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
        ScanClassMethodsForForces(*cls, kUnitCtx, port_collapse_);
      }
    }
  }

  auto gate_has_delay_tok = [&](SourceLoc gate_loc) -> bool {
    if (!gate_loc.IsKnown() || tokens_.empty()) {
      return false;
    }
    const auto lit = token_idx_by_loc_.find(PackLocKey(gate_loc));
    if (lit == token_idx_by_loc_.end()) {
      return false;
    }
    for (size_t i = lit->second + 1u; i < tokens_.size() && i <= lit->second + 8u; ++i) {
      const auto& tk = tokens_[i];
      if (tk.kind == lang::TokenKind::kHash || tk.text == "#") {
        return true;
      }
      if (tk.kind == lang::TokenKind::kSemicolon || tk.kind == lang::TokenKind::kLParen) {
        break;
      }
    }
    return false;
  };

  auto scan_inst_port_conns = [&](const lang::ModuleDecl* m, bool in_gen,
                                  const lang::ModuleInstDecl& node) {
    auto& child_written = port_collapse_.child_written_local_names[m];
    const PrescanCtx pctx{.owner_mod = m, .in_generate = in_gen};
    const lang::ModuleDecl* child_decl = nullptr;
    if (const auto mit = elab_.module_decls.find(node.module_type);
        mit != elab_.module_decls.end()) {
      child_decl = mit->second;
    }
    if (child_decl != nullptr && child_decl->is_primitive) {
      port_collapse_.modules_with_specify.insert(m);
    }
    size_t pos_idx = 0u;
    for (const auto& nc : node.port_conns) {
      if (nc.is_wildcard) {
        if (child_decl != nullptr) {
          for (const auto& cp : child_decl->ports) {
            if (cp.dir != lang::PortDir::kInput) {
              child_written.insert(cp.name);
            }
          }
        }
        continue;
      }
      bool may_write = true;
      std::string matched_port_name = nc.port_name;
      if (child_decl != nullptr) {
        const lang::PortDecl* cp = nullptr;
        if (!nc.port_name.empty()) {
          for (const auto& cand : child_decl->ports) {
            if (cand.name == nc.port_name) {
              cp = &cand;
              break;
            }
          }
        } else if (pos_idx < child_decl->ports.size()) {
          cp = &child_decl->ports[pos_idx];
          matched_port_name = cp->name;
        }
        if (cp != nullptr && cp->dir == lang::PortDir::kInput) {
          may_write = false;
        }
      }
      if (nc.port_name.empty()) {
        ++pos_idx;
      }
      if (nc.is_unconnected) {
        continue;
      }
      if (may_write) {
        if (nc.expr != nullptr) {
          RecordTargetExpr(nc.expr.get(), pctx, PortCollapseXmrKind::kWrite, &child_written,
                           port_collapse_, /*walk_full_expr=*/true);
        } else if (!matched_port_name.empty()) {
          child_written.insert(matched_port_name);
        }
      }
    }
  };

  auto scan_module_items = [&](auto&& self, const lang::ModuleDecl* m, bool in_gen,
                               std::span<const lang::ModuleItem> items) -> void {
    auto& body_written = port_collapse_.body_written_local_names[m];
    auto& clocking_names = port_collapse_.clocking_local_names[m];
    auto& strength_names = port_collapse_.has_strength_or_delay[m];
    const PrescanCtx pctx{.owner_mod = m, .in_generate = in_gen};

    for (const auto& item : items) {
      std::visit(
          [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, lang::VarDecl>) {
              if (node.init != nullptr) {
                body_written.insert(node.name);
                ScanExprForWrites(node.init.get(), pctx, port_collapse_);
              }
              if (!node.type.drive_strength.Empty() ||
                  node.type.charge_strength != lang::ChargeStrength::kNone) {
                strength_names.insert(node.name);
              }
            } else if constexpr (std::is_same_v<T, lang::ContinuousAssignDecl>) {
              CollectWrittenRootIdents(node.lhs.get(), pctx, &body_written, port_collapse_);
              ScanExprForWrites(node.lhs.get(), pctx, port_collapse_);
              ScanExprForWrites(node.rhs.get(), pctx, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::ProcessDecl>) {
              ScanStmt(node.body.get(), pctx, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::SubprogramDecl>) {
              ScanSubprogramBody(node, pctx, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::ClassDecl>) {
              ScanClassMethodsForForces(node, pctx, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::ConcurrentAssertDecl>) {
              ScanStmt(node.pass_stmt.get(), pctx, port_collapse_);
              ScanStmt(node.fail_stmt.get(), pctx, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::GateInstDecl>) {
              if (!node.terminals.empty()) {
                CollectWrittenRootIdents(node.terminals[0].get(), pctx, &body_written,
                                         port_collapse_);
              }
              if (node.kind == lang::GateKind::kSwitchBidi && node.terminals.size() >= 2u) {
                CollectWrittenRootIdents(node.terminals[1].get(), pctx, &body_written,
                                         port_collapse_);
              }
              if (gate_has_delay_tok(node.loc)) {
                port_collapse_.modules_with_specify.insert(m);
              }
            } else if constexpr (std::is_same_v<T, lang::AliasDecl>) {
              for (const auto& n : node.nets) {
                CollectWrittenRootIdents(n.get(), pctx, &body_written, port_collapse_);
              }
            } else if constexpr (std::is_same_v<T, lang::ClockingDecl>) {
              for (const auto& ev : node.event.terms) {
                RecordTargetExpr(ev.expr.get(), pctx, PortCollapseXmrKind::kClocking,
                                 &clocking_names, port_collapse_, /*walk_full_expr=*/true);
              }
              for (const auto& cs : node.signals) {
                if (!cs.name.empty()) {
                  clocking_names.insert(cs.name);
                  body_written.insert(cs.name);
                }
                RecordTargetExpr(cs.target_expr.get(), pctx, PortCollapseXmrKind::kClocking,
                                 &clocking_names, port_collapse_, /*walk_full_expr=*/true);
                CollectWrittenRootIdents(cs.target_expr.get(), pctx, &body_written, port_collapse_);
              }
            } else if constexpr (std::is_same_v<T, lang::SpecifyBlockDecl>) {
              port_collapse_.modules_with_specify.insert(m);
            } else if constexpr (std::is_same_v<T, lang::ModuleInstDecl>) {
              scan_inst_port_conns(m, in_gen, node);
            } else if constexpr (std::is_same_v<T, lang::GenerateIfDecl>) {
              self(self, m, true, node.then_items);
              self(self, m, true, node.else_items);
            } else if constexpr (std::is_same_v<T, lang::GenerateForDecl>) {
              self(self, m, true, node.body_items);
            }
          },
          item.node);
    }
  };

  for (const lang::ModuleDecl* m : all_mods) {
    if (m->is_primitive) {
      port_collapse_.modules_with_specify.insert(m);
    }
    scan_module_items(scan_module_items, m, false, m->items);
  }
  auto scan_bind_conns = [&](auto&& self, const lang::ElaboratedInstance& inst) -> void {
    for (const lang::ElaboratedInstance& ch : inst.children) {
      if (ch.is_bind && ch.inst_ast != nullptr && inst.decl != nullptr) {
        scan_inst_port_conns(inst.decl, ch.gen_ctx != nullptr, *ch.inst_ast);
      }
      self(self, ch);
    }
  };
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    scan_bind_conns(scan_bind_conns, root);
  }
  if (port_collapse_.disable_all_collapse) {
    preserve_port_signals_ = true;
    port_collapse_ = {};
    PropagateClockingPortRefs(elab_, port_collapse_);
    return;
  }
  ResolvePortCollapseXmrs(elab_, port_collapse_);
  if (href_manifest_ != nullptr && !href_manifest_->Empty()) {
    ApplyHrefManifestToPortCollapse(elab_, *href_manifest_, port_collapse_);
  }
}

}  // namespace svpp::frontend::detail
