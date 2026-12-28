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

bool IsExternalBackdoorCallName(std::string_view name) noexcept {
  return name == "$sdf_annotate" || name == "uvm_hdl_force" || name == "uvm_hdl_deposit" ||
         name == "uvm_hdl_force_time";
}

/// Collects all plain unqualified root identifiers referenced anywhere inside an lvalue expression
/// and records every hierarchical `MemberExpr::member` leaf into `analysis.xmr_written_leaf_names`.
void CollectWrittenRootIdents(const lang::Expr* expr, std::unordered_set<std::string>* local_out,
                              PortCollapseAnalysis& analysis) {
  if (expr == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (local_out != nullptr && node.package_scope.empty() && node.scope_chain.empty() &&
              !node.name.empty()) {
            local_out->insert(node.name);
          }
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          if (!node.member.empty()) {
            analysis.xmr_written_leaf_names.insert(node.member);
          }
          CollectWrittenRootIdents(node.base.get(), local_out, analysis);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr> ||
                             std::is_same_v<T, lang::SliceExpr>) {
          CollectWrittenRootIdents(node.base.get(), local_out, analysis);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            CollectWrittenRootIdents(el.get(), local_out, analysis);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (const auto& it : node.items) {
            CollectWrittenRootIdents(it.value.get(), local_out, analysis);
          }
        }
      },
      expr->node);
}

/// Records `force`/`release`/`assign`/`deassign` LHS targets (both local and hierarchical).
void RecordForceLhs(const lang::Expr* expr, const lang::ModuleDecl* owner_mod,
                    PortCollapseAnalysis& out) {
  if (expr == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (owner_mod != nullptr && node.package_scope.empty() && node.scope_chain.empty() &&
              !node.name.empty()) {
            out.forced_local_names[owner_mod].insert(node.name);
            out.body_written_local_names[owner_mod].insert(node.name);
          }
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          if (!node.member.empty()) {
            out.forced_xmr_leaf_names.insert(node.member);
            out.xmr_written_leaf_names.insert(node.member);
          }
          RecordForceLhs(node.base.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr> ||
                             std::is_same_v<T, lang::SliceExpr>) {
          RecordForceLhs(node.base.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            RecordForceLhs(el.get(), owner_mod, out);
          }
        }
      },
      expr->node);
}

void ScanExprForWrites(const lang::Expr* expr, const lang::ModuleDecl* owner_mod,
                       PortCollapseAnalysis& out) {
  if (expr == nullptr) {
    return;
  }
  auto* local_dst = (owner_mod != nullptr) ? &out.body_written_local_names[owner_mod] : nullptr;
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          if (node.op == lang::UnaryOp::kPreInc || node.op == lang::UnaryOp::kPreDec ||
              node.op == lang::UnaryOp::kPostInc || node.op == lang::UnaryOp::kPostDec) {
            CollectWrittenRootIdents(node.operand.get(), local_dst, out);
          }
          ScanExprForWrites(node.operand.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          CollectWrittenRootIdents(node.lhs.get(), local_dst, out);
          ScanExprForWrites(node.lhs.get(), owner_mod, out);
          ScanExprForWrites(node.rhs.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          ScanExprForWrites(node.lhs.get(), owner_mod, out);
          ScanExprForWrites(node.rhs.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          ScanExprForWrites(node.cond.get(), owner_mod, out);
          ScanExprForWrites(node.then_expr.get(), owner_mod, out);
          ScanExprForWrites(node.else_expr.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          ScanExprForWrites(node.value.get(), owner_mod, out);
          for (const auto& r : node.ranges) {
            ScanExprForWrites(r.low.get(), owner_mod, out);
            ScanExprForWrites(r.high.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          ScanExprForWrites(node.base.get(), owner_mod, out);
          ScanExprForWrites(node.index.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          ScanExprForWrites(node.base.get(), owner_mod, out);
          ScanExprForWrites(node.lhs.get(), owner_mod, out);
          ScanExprForWrites(node.rhs.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          ScanExprForWrites(node.base.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            ScanExprForWrites(el.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          ScanExprForWrites(node.count.get(), owner_mod, out);
          for (const auto& el : node.elements) {
            ScanExprForWrites(el.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (const auto& it : node.items) {
            ScanExprForWrites(it.value.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          ScanExprForWrites(node.operand.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
          ScanExprForWrites(node.array_size.get(), owner_mod, out);
          for (const auto& a : node.args) {
            ScanExprForWrites(a.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::TaggedExpr>) {
          ScanExprForWrites(node.value.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::MatchesExpr>) {
          ScanExprForWrites(node.expr.get(), owner_mod, out);
          ScanExprForWrites(node.literal_pat.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          ScanExprForWrites(node.callee.get(), owner_mod, out);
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
                  CollectWrittenRootIdents(node.args[0].get(), local_dst, out);
                }
              } else if (fn == "$value$plusargs" || fn == "$ferror") {
                if (node.args.size() >= 2u) {
                  CollectWrittenRootIdents(node.args[1].get(), local_dst, out);
                }
              } else if (fn == "$sscanf" || fn == "$fscanf") {
                for (size_t i = 2u; i < node.args.size(); ++i) {
                  CollectWrittenRootIdents(node.args[i].get(), local_dst, out);
                }
              } else if (fn == "randomize" ||
                         (!fn.starts_with("$") &&
                          out.subprograms_with_writable_args.contains(cid->name))) {
                for (const auto& a : node.args) {
                  CollectWrittenRootIdents(a.get(), local_dst, out);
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
                  CollectWrittenRootIdents(a.get(), local_dst, out);
                }
              } else if (!node.args.empty() &&
                         (mem->member == "get" || mem->member == "peek" ||
                          mem->member == "try_get" || mem->member == "try_peek" ||
                          mem->member == "first" || mem->member == "last" ||
                          mem->member == "next" || mem->member == "prev")) {
                CollectWrittenRootIdents(node.args[0].get(), local_dst, out);
              }
            }
          }
          for (const auto& a : node.args) {
            ScanExprForWrites(a.get(), owner_mod, out);
          }
          ScanExprForWrites(node.array_with_expr.get(), owner_mod, out);
        }
      },
      expr->node);
}

void ScanStmt(const lang::Stmt* stmt, const lang::ModuleDecl* owner_mod,
              PortCollapseAnalysis& out) {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          for (const auto& lv : node.local_vars) {
            ScanExprForWrites(lv.init.get(), owner_mod, out);
          }
          for (const auto& s : node.stmts) {
            ScanStmt(s.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          for (const auto& lv : node.locals) {
            ScanExprForWrites(lv.init.get(), owner_mod, out);
          }
          for (const auto& b : node.branches) {
            ScanStmt(b.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
          auto* local_dst =
              (owner_mod != nullptr) ? &out.body_written_local_names[owner_mod] : nullptr;
          CollectWrittenRootIdents(node.lhs.get(), local_dst, out);
          ScanExprForWrites(node.lhs.get(), owner_mod, out);
          ScanExprForWrites(node.rhs.get(), owner_mod, out);
          ScanExprForWrites(node.intra_delay.get(), owner_mod, out);
          ScanExprForWrites(node.intra_cycle_delay.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>) {
          RecordForceLhs(node.lhs.get(), owner_mod, out);
          ScanExprForWrites(node.rhs.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
          ScanExprForWrites(node.expr.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          ScanExprForWrites(node.cond.get(), owner_mod, out);
          ScanStmt(node.then_branch.get(), owner_mod, out);
          ScanStmt(node.else_branch.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          ScanExprForWrites(node.selector.get(), owner_mod, out);
          for (const auto& item : node.items) {
            for (const auto& pat : item.patterns) {
              ScanExprForWrites(pat.get(), owner_mod, out);
            }
            ScanStmt(item.body.get(), owner_mod, out);
          }
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          for (const auto& iv : node.init_vars) {
            ScanExprForWrites(iv.init.get(), owner_mod, out);
          }
          for (const auto& is : node.init_stmts) {
            ScanStmt(is.get(), owner_mod, out);
          }
          ScanExprForWrites(node.cond.get(), owner_mod, out);
          for (const auto& ss : node.step_stmts) {
            ScanStmt(ss.get(), owner_mod, out);
          }
          ScanStmt(node.body.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ForeachStmt> ||
                             std::is_same_v<T, lang::ForeverStmt> ||
                             std::is_same_v<T, lang::EventCtrlStmt>) {
          ScanStmt(node.body.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                             std::is_same_v<T, lang::WaitStmt>) {
          ScanExprForWrites(node.cond.get(), owner_mod, out);
          ScanStmt(node.body.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          ScanExprForWrites(node.count.get(), owner_mod, out);
          ScanStmt(node.body.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
          ScanExprForWrites(node.delay.get(), owner_mod, out);
          ScanStmt(node.body.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
          ScanExprForWrites(node.cycles.get(), owner_mod, out);
          ScanStmt(node.body.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
          ScanExprForWrites(node.value.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::WaitOrderStmt> ||
                             std::is_same_v<T, lang::ExpectStmt>) {
          ScanStmt(node.pass_stmt.get(), owner_mod, out);
          ScanStmt(node.fail_stmt.get(), owner_mod, out);
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
          ScanExprForWrites(node.cond.get(), owner_mod, out);
          ScanStmt(node.pass_stmt.get(), owner_mod, out);
          ScanStmt(node.fail_stmt.get(), owner_mod, out);
        }
      },
      stmt->node);
}

void CollectWritableSubprogramsFromClass(const lang::ClassDecl& cls, PortCollapseAnalysis& out) {
  for (const auto& m : cls.methods) {
    for (const auto& a : m.args) {
      if (a.dir != lang::PortDir::kInput) {
        out.subprograms_with_writable_args.insert(m.name);
        break;
      }
    }
  }
  for (const auto& nc : cls.nested_classes) {
    CollectWritableSubprogramsFromClass(nc, out);
  }
}

void ScanClassMethodsForForces(const lang::ClassDecl& cls, const lang::ModuleDecl* owner_mod,
                               PortCollapseAnalysis& out) {
  for (const auto& f : cls.fields) {
    ScanExprForWrites(f.init.get(), owner_mod, out);
  }
  for (const auto& m : cls.methods) {
    for (const auto& lv : m.local_vars) {
      ScanExprForWrites(lv.init.get(), owner_mod, out);
    }
    for (const auto& s : m.body) {
      ScanStmt(s.get(), owner_mod, out);
    }
  }
  for (const auto& nc : cls.nested_classes) {
    ScanClassMethodsForForces(nc, owner_mod, out);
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
      break;
    }
  }
}

void CollectWritableSubprogramsFromItems(std::span<const lang::ModuleItem> items,
                                         PortCollapseAnalysis& out) {
  for (const auto& item : items) {
    if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
      for (const auto& a : sub->args) {
        if (a.dir != lang::PortDir::kInput) {
          out.subprograms_with_writable_args.insert(sub->name);
          break;
        }
      }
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
          CollectAllPlainIdents(node.base.get(), out, member_out);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          CollectAllPlainIdents(node.base.get(), out, member_out);
          CollectAllPlainIdents(node.index.get(), out, member_out);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          CollectAllPlainIdents(node.base.get(), out, member_out);
          CollectAllPlainIdents(node.lhs.get(), out, member_out);
          CollectAllPlainIdents(node.rhs.get(), out, member_out);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                             std::is_same_v<T, lang::StreamExpr>) {
          for (const auto& el : node.elements) {
            CollectAllPlainIdents(el.get(), out, member_out);
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          CollectAllPlainIdents(node.count.get(), out, member_out);
          for (const auto& el : node.elements) {
            CollectAllPlainIdents(el.get(), out, member_out);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          for (const auto& it : node.items) {
            CollectAllPlainIdents(it.value.get(), out, member_out);
          }
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr> ||
                             std::is_same_v<T, lang::CastExpr>) {
          CollectAllPlainIdents(node.operand.get(), out, member_out);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          CollectAllPlainIdents(node.lhs.get(), out, member_out);
          CollectAllPlainIdents(node.rhs.get(), out, member_out);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          CollectAllPlainIdents(node.cond.get(), out, member_out);
          CollectAllPlainIdents(node.then_expr.get(), out, member_out);
          CollectAllPlainIdents(node.else_expr.get(), out, member_out);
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
    if (sub == nullptr) {
      continue;
    }
    for (const auto& a : sub->args) {
      if (a.dir != lang::PortDir::kInput) {
        port_collapse_.subprograms_with_writable_args.insert(sub->name);
        break;
      }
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
  for (const auto& item : unit_items_) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
      ScanExprForWrites(vd->init.get(), nullptr, port_collapse_);
    }
  }
  for (const auto& [_, sub] : elab_.unit_subprograms) {
    if (sub != nullptr) {
      for (const auto& lv : sub->local_vars) {
        ScanExprForWrites(lv.init.get(), nullptr, port_collapse_);
      }
      for (const auto& s : sub->body) {
        ScanStmt(s.get(), nullptr, port_collapse_);
      }
    }
  }
  for (const auto& [_, cls] : elab_.unit_classes) {
    if (cls != nullptr) {
      ScanClassMethodsForForces(*cls, nullptr, port_collapse_);
    }
  }
  for (const auto& [_, pkg] : elab_.packages) {
    if (pkg == nullptr) {
      continue;
    }
    for (const auto& item : pkg->items) {
      if (const auto* vd = std::get_if<lang::VarDecl>(&item.node); vd != nullptr) {
        ScanExprForWrites(vd->init.get(), nullptr, port_collapse_);
      } else if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
        for (const auto& lv : sub->local_vars) {
          ScanExprForWrites(lv.init.get(), nullptr, port_collapse_);
        }
        for (const auto& s : sub->body) {
          ScanStmt(s.get(), nullptr, port_collapse_);
        }
      } else if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
        ScanClassMethodsForForces(*cls, nullptr, port_collapse_);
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

  auto scan_module_items = [&](auto&& self, const lang::ModuleDecl* m,
                               std::span<const lang::ModuleItem> items) -> void {
    auto& body_written = port_collapse_.body_written_local_names[m];
    auto& child_written = port_collapse_.child_written_local_names[m];
    auto& clocking_names = port_collapse_.clocking_local_names[m];
    auto& strength_names = port_collapse_.has_strength_or_delay[m];

    for (const auto& item : items) {
      std::visit(
          [&](const auto& node) {
            using T = std::decay_t<decltype(node)>;
            if constexpr (std::is_same_v<T, lang::VarDecl>) {
              if (node.init != nullptr) {
                body_written.insert(node.name);
                ScanExprForWrites(node.init.get(), m, port_collapse_);
              }
              if (!node.type.drive_strength.Empty() ||
                  node.type.charge_strength != lang::ChargeStrength::kNone) {
                strength_names.insert(node.name);
              }
            } else if constexpr (std::is_same_v<T, lang::ContinuousAssignDecl>) {
              CollectWrittenRootIdents(node.lhs.get(), &body_written, port_collapse_);
              ScanExprForWrites(node.lhs.get(), m, port_collapse_);
              ScanExprForWrites(node.rhs.get(), m, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::ProcessDecl>) {
              ScanStmt(node.body.get(), m, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::SubprogramDecl>) {
              for (const auto& lv : node.local_vars) {
                ScanExprForWrites(lv.init.get(), m, port_collapse_);
              }
              for (const auto& s : node.body) {
                ScanStmt(s.get(), m, port_collapse_);
              }
            } else if constexpr (std::is_same_v<T, lang::ClassDecl>) {
              ScanClassMethodsForForces(node, m, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::ConcurrentAssertDecl>) {
              ScanStmt(node.pass_stmt.get(), m, port_collapse_);
              ScanStmt(node.fail_stmt.get(), m, port_collapse_);
            } else if constexpr (std::is_same_v<T, lang::GateInstDecl>) {
              if (!node.terminals.empty()) {
                CollectWrittenRootIdents(node.terminals[0].get(), &body_written, port_collapse_);
              }
              if (node.kind == lang::GateKind::kSwitchBidi && node.terminals.size() >= 2u) {
                CollectWrittenRootIdents(node.terminals[1].get(), &body_written, port_collapse_);
              }
              if (gate_has_delay_tok(node.loc)) {
                port_collapse_.modules_with_specify.insert(m);
              }
            } else if constexpr (std::is_same_v<T, lang::AliasDecl>) {
              for (const auto& n : node.nets) {
                CollectWrittenRootIdents(n.get(), &body_written, port_collapse_);
              }
            } else if constexpr (std::is_same_v<T, lang::ClockingDecl>) {
              for (const auto& ev : node.event.terms) {
                CollectAllPlainIdents(ev.expr.get(), clocking_names,
                                      &port_collapse_.clocking_xmr_leaf_names);
              }
              for (const auto& cs : node.signals) {
                if (!cs.name.empty()) {
                  clocking_names.insert(cs.name);
                  body_written.insert(cs.name);
                }
                CollectAllPlainIdents(cs.target_expr.get(), clocking_names,
                                      &port_collapse_.clocking_xmr_leaf_names);
                CollectWrittenRootIdents(cs.target_expr.get(), &body_written, port_collapse_);
              }
            } else if constexpr (std::is_same_v<T, lang::SpecifyBlockDecl>) {
              port_collapse_.modules_with_specify.insert(m);
            } else if constexpr (std::is_same_v<T, lang::ModuleInstDecl>) {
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
                    CollectAllPlainIdents(nc.expr.get(), child_written,
                                          &port_collapse_.xmr_written_leaf_names);
                  } else if (!matched_port_name.empty()) {
                    child_written.insert(matched_port_name);
                  }
                }
              }
            } else if constexpr (std::is_same_v<T, lang::GenerateIfDecl>) {
              self(self, m, node.then_items);
              self(self, m, node.else_items);
            } else if constexpr (std::is_same_v<T, lang::GenerateForDecl>) {
              self(self, m, node.body_items);
            }
          },
          item.node);
    }
  };

  for (const lang::ModuleDecl* m : all_mods) {
    if (m->is_primitive) {
      port_collapse_.modules_with_specify.insert(m);
    }
    scan_module_items(scan_module_items, m, m->items);
  }
  if (port_collapse_.disable_all_collapse) {
    preserve_port_signals_ = true;
    port_collapse_ = {};
  }
}

}  // namespace svpp::frontend::detail
