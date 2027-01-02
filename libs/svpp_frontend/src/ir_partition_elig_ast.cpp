/// @file ir_partition_elig_ast.cpp
/// @brief Exhaustive AST scanner for upward-XMR detection, const-eval package
///        dependencies, and combinational package function calls in partition eligibility.

#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include <vector>

#include "ir_partition_internal.hpp"

namespace svpp::frontend::ir_part_detail {

namespace {

namespace lang = sv::syntax;

void AddConstEvalPkg(ModuleAstScanState& st, std::string_view pkg) {
  if (!pkg.empty() && pkg != "std" && pkg != "$unit") st.const_eval_pkgs.emplace(pkg);
}

void RecordSubPkgCall(ModuleAstScanState& st, std::string_view pkg) {
  if (!st.active_subprogram.empty() && !pkg.empty() && pkg != "std" && pkg != "$unit") {
    st.sub_pkg_calls[st.active_subprogram].emplace(pkg);
  }
}

void CheckHierRootName(std::string_view root_name, ModuleAstScanState& st,
                       const std::unordered_set<std::string>& scoped_locals) {
  if (root_name == "$root") {
    st.saw_upward_xmr = true;
    return;
  }
  if (!root_name.empty() && root_name[0] != '$' && root_name != "this" && root_name != "super" &&
      !st.local_decls.contains(std::string(root_name)) &&
      !scoped_locals.contains(std::string(root_name))) {
    st.saw_upward_xmr = true;
  }
}

void ScanExpr(const lang::Expr* expr, ModuleAstScanState& st,
              const std::unordered_set<std::string>& scoped_locals, bool in_const_eval,
              bool in_comb_ctx);
void ScanStmt(const lang::Stmt* stmt, ModuleAstScanState& st,
              std::unordered_set<std::string>& scoped_locals, bool in_comb_ctx);
void ScanModuleItems(std::span<const lang::ModuleItem> items, ModuleAstScanState& st,
                     std::unordered_set<std::string>& scoped_locals);
void ScanClassDecl(const lang::ClassDecl& cls, ModuleAstScanState& st,
                   std::unordered_set<std::string>& scoped_locals);
void ScanCovergroupDecl(const lang::CovergroupDecl& cg, ModuleAstScanState& st,
                        std::unordered_set<std::string>& scoped_locals);
void ScanSubprogramDecl(const lang::SubprogramDecl& sub, ModuleAstScanState& st,
                        std::unordered_set<std::string>& scoped_locals, bool record_sub_deps);

void ScanRangeDimsConst(std::span<const lang::RangeDim> dims, ModuleAstScanState& st,
                        const std::unordered_set<std::string>& scoped_locals) {
  for (const lang::RangeDim& d : dims) {
    ScanExpr(d.msb.get(), st, scoped_locals, true, false);
    ScanExpr(d.lsb.get(), st, scoped_locals, true, false);
  }
}

void ScanDataType(const lang::DataType& dt, ModuleAstScanState& st,
                  const std::unordered_set<std::string>& scoped_locals) {
  if (!dt.package_name.empty()) st.imported_pkgs.insert(std::string(dt.package_name));
  ScanRangeDimsConst(dt.packed_dims, st, scoped_locals);
  for (const auto& seg : dt.scope_segments) {
    for (const auto& pa : seg.param_args) {
      if (pa.type_val) ScanDataType(*pa.type_val, st, scoped_locals);
      ScanExpr(pa.expr_val.get(), st, scoped_locals, true, false);
    }
  }
  for (const auto& pa : dt.class_param_args) {
    if (pa.type_val) ScanDataType(*pa.type_val, st, scoped_locals);
    ScanExpr(pa.expr_val.get(), st, scoped_locals, true, false);
  }
  for (const auto& sf : dt.struct_fields) {
    if (sf.type) ScanDataType(*sf.type, st, scoped_locals);
    ScanRangeDimsConst(sf.unpacked_dims, st, scoped_locals);
    ScanExpr(sf.default_init.get(), st, scoped_locals, false, false);
  }
  for (const auto& em : dt.enum_members) {
    ScanExpr(em.value.get(), st, scoped_locals, true, false);
    ScanExpr(em.range_start.get(), st, scoped_locals, true, false);
    ScanExpr(em.range_end.get(), st, scoped_locals, true, false);
  }
  if (dt.enum_base) ScanDataType(*dt.enum_base, st, scoped_locals);
  ScanExpr(dt.type_op_expr.get(), st, scoped_locals, true, false);
}

void ScanEventControl(const lang::EventControl& ec, ModuleAstScanState& st,
                      const std::unordered_set<std::string>& scoped_locals) {
  for (const auto& t : ec.terms) {
    ScanExpr(t.expr.get(), st, scoped_locals, false, false);
    ScanExpr(t.iff_expr.get(), st, scoped_locals, false, false);
  }
}

void ScanConstraintItem(const lang::AstConstraintItem& ci, ModuleAstScanState& st,
                        std::unordered_set<std::string>& scoped_locals) {
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::AstConstraintExpr>) {
          ScanExpr(n.expr.get(), st, scoped_locals, false, false);
        } else if constexpr (std::is_same_v<T, lang::AstDistConstraint>) {
          ScanExpr(n.target.get(), st, scoped_locals, false, false);
          for (const auto& it : n.items) {
            ScanExpr(it.low.get(), st, scoped_locals, false, false);
            ScanExpr(it.high.get(), st, scoped_locals, false, false);
            ScanExpr(it.weight.get(), st, scoped_locals, false, false);
          }
        } else if constexpr (std::is_same_v<T, lang::AstSolveOrder>) {
          for (const auto& e : n.before_exprs) ScanExpr(e.get(), st, scoped_locals, false, false);
          for (const auto& e : n.after_exprs) ScanExpr(e.get(), st, scoped_locals, false, false);
        } else if constexpr (std::is_same_v<T, lang::AstImplicationConstraint>) {
          ScanExpr(n.cond.get(), st, scoped_locals, false, false);
          for (const auto& sub : n.body) ScanConstraintItem(sub, st, scoped_locals);
        } else if constexpr (std::is_same_v<T, lang::AstIfElseConstraint>) {
          ScanExpr(n.cond.get(), st, scoped_locals, false, false);
          for (const auto& sub : n.then_body) ScanConstraintItem(sub, st, scoped_locals);
          for (const auto& sub : n.else_body) ScanConstraintItem(sub, st, scoped_locals);
        } else if constexpr (std::is_same_v<T, lang::AstUniqueConstraint>) {
          for (const auto& t : n.targets) ScanExpr(t.get(), st, scoped_locals, false, false);
        } else if constexpr (std::is_same_v<T, lang::AstForeachConstraint>) {
          ScanExpr(n.array_expr.get(), st, scoped_locals, false, false);
          std::vector<std::string> added;
          if (!n.iter_var.empty() && scoped_locals.insert(n.iter_var).second) {
            added.push_back(n.iter_var);
          }
          for (const auto& v : n.iter_vars) {
            if (!v.empty() && scoped_locals.insert(v).second) added.push_back(v);
          }
          for (const auto& sub : n.body) ScanConstraintItem(sub, st, scoped_locals);
          for (const auto& nm : added) scoped_locals.erase(nm);
        }
      },
      ci.node);
}

void ScanSvaSeqExpr(const lang::SvaSeqExpr* seq, ModuleAstScanState& st,
                    const std::unordered_set<std::string>& scoped_locals) {
  if (seq == nullptr) return;
  ScanExpr(seq->expr.get(), st, scoped_locals, false, false);
  ScanExpr(seq->min_expr.get(), st, scoped_locals, true, false);
  ScanExpr(seq->max_expr.get(), st, scoped_locals, true, false);
  ScanSvaSeqExpr(seq->lhs.get(), st, scoped_locals);
  ScanSvaSeqExpr(seq->rhs.get(), st, scoped_locals);
  for (const auto& ma : seq->match_items) ScanExpr(ma.rhs.get(), st, scoped_locals, false, false);
  for (const auto& mc : seq->match_calls) ScanExpr(mc.get(), st, scoped_locals, false, false);
  if (seq->clock_event.has_value()) ScanEventControl(*seq->clock_event, st, scoped_locals);
}

void ScanSvaPropExpr(const lang::SvaPropExpr* prop, ModuleAstScanState& st,
                     const std::unordered_set<std::string>& scoped_locals) {
  if (prop == nullptr) return;
  ScanExpr(prop->range_min_expr.get(), st, scoped_locals, true, false);
  ScanExpr(prop->range_max_expr.get(), st, scoped_locals, true, false);
  ScanSvaSeqExpr(prop->seq.get(), st, scoped_locals);
  ScanExpr(prop->cond.get(), st, scoped_locals, false, false);
  ScanSvaPropExpr(prop->lhs.get(), st, scoped_locals);
  ScanSvaPropExpr(prop->rhs.get(), st, scoped_locals);
  if (prop->clock_event.has_value()) ScanEventControl(*prop->clock_event, st, scoped_locals);
}

void ScanSvaPropertyExpr(const lang::SvaPropertyExpr& pe, ModuleAstScanState& st,
                         const std::unordered_set<std::string>& scoped_locals) {
  if (pe.clock_event.has_value()) ScanEventControl(*pe.clock_event, st, scoped_locals);
  ScanExpr(pe.disable_iff.get(), st, scoped_locals, false, false);
  for (const auto& a : pe.ref_args) ScanExpr(a.get(), st, scoped_locals, false, false);
  auto scan_steps = [&](const auto& steps) {
    for (const auto& s : steps) {
      ScanExpr(s.min_delay_expr.get(), st, scoped_locals, true, false);
      ScanExpr(s.max_delay_expr.get(), st, scoped_locals, true, false);
      ScanExpr(s.expr.get(), st, scoped_locals, false, false);
      for (const auto& a : s.seq_args) ScanExpr(a.get(), st, scoped_locals, false, false);
    }
  };
  scan_steps(pe.antecedent);
  scan_steps(pe.consequent);
  ScanSvaPropExpr(pe.root_prop.get(), st, scoped_locals);
  ScanSvaSeqExpr(pe.root_seq.get(), st, scoped_locals);
}

void ScanExpr(const lang::Expr* expr, ModuleAstScanState& st,
              const std::unordered_set<std::string>& scoped_locals, bool in_const_eval,
              bool in_comb_ctx) {
  if (expr == nullptr) return;
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (n.name == "$root") st.saw_upward_xmr = true;
          if (!n.package_scope.empty()) {
            st.imported_pkgs.insert(std::string(n.package_scope));
            if (in_const_eval) AddConstEvalPkg(st, n.package_scope);
          } else if (!n.scope_chain.empty()) {
            st.imported_pkgs.insert(n.scope_chain.front().name);
            if (in_const_eval) AddConstEvalPkg(st, n.scope_chain.front().name);
          } else if (in_const_eval && !n.name.empty() && n.name[0] != '$' &&
                     !st.local_decls.contains(n.name) && !scoped_locals.contains(n.name)) {
            for (const std::string& p : st.imported_pkgs) AddConstEvalPkg(st, p);
          }
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          const lang::Expr* cur = n.base.get();
          while (cur != nullptr) {
            if (const auto* m = std::get_if<lang::MemberExpr>(&cur->node)) cur = m->base.get();
            else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node)) cur = ix->base.get();
            else break;
          }
          if (cur != nullptr) {
            if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node)) {
              if (id->name == "$root") {
                st.saw_upward_xmr = true;
              } else if (id->package_scope.empty() && id->scope_chain.empty()) {
                CheckHierRootName(id->name, st, scoped_locals);
              }
            }
          }
          ScanExpr(n.base.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          ScanExpr(n.base.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.index.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          ScanExpr(n.base.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.lhs.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.rhs.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          ScanExpr(n.operand.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          ScanExpr(n.lhs.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.rhs.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          ScanExpr(n.cond.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.then_expr.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.else_expr.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          for (const auto& el : n.elements) {
            ScanExpr(el.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          ScanExpr(n.count.get(), st, scoped_locals, true, in_comb_ctx);
          for (const auto& el : n.elements) {
            ScanExpr(el.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          }
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          if (n.callee != nullptr) {
            if (const auto* cid = std::get_if<lang::IdentExpr>(&n.callee->node)) {
              if (!cid->name.empty() && cid->name[0] != '$') {
                const bool track_body = in_const_eval || in_comb_ctx;
                if (!cid->package_scope.empty()) {
                  if (track_body) AddConstEvalPkg(st, cid->package_scope);
                  RecordSubPkgCall(st, cid->package_scope);
                } else if (!cid->scope_chain.empty()) {
                  if (track_body) AddConstEvalPkg(st, cid->scope_chain.front().name);
                  RecordSubPkgCall(st, cid->scope_chain.front().name);
                } else if (st.local_subprograms.contains(cid->name)) {
                  if (track_body) st.comb_called_local_subs.insert(cid->name);
                  if (!st.active_subprogram.empty()) {
                    st.sub_local_calls[st.active_subprogram].insert(cid->name);
                  }
                } else {
                  if (track_body) {
                    for (const std::string& p : st.imported_pkgs) AddConstEvalPkg(st, p);
                  }
                  for (const std::string& p : st.imported_pkgs) RecordSubPkgCall(st, p);
                }
              }
            }
          }
          ScanExpr(n.callee.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          for (const auto& arg : n.args) {
            ScanExpr(arg.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          }
          if (n.clocking_arg) ScanEventControl(*n.clocking_arg, st, scoped_locals);
          ScanExpr(n.array_with_expr.get(), st, scoped_locals, false, in_comb_ctx);
          if (!n.with_constraints.empty()) {
            std::unordered_set<std::string> wc_locals = scoped_locals;
            for (const auto& wc : n.with_constraints) ScanConstraintItem(wc, st, wc_locals);
          }
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          if (in_const_eval && !n.package_scope.empty()) AddConstEvalPkg(st, n.package_scope);
          if (n.target_data_type) ScanDataType(*n.target_data_type, st, scoped_locals);
          ScanExpr(n.width_expr.get(), st, scoped_locals, true, in_comb_ctx);
          ScanExpr(n.operand.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          if (in_const_eval && !n.package_scope.empty()) AddConstEvalPkg(st, n.package_scope);
          if (n.target_data_type) ScanDataType(*n.target_data_type, st, scoped_locals);
          ScanExpr(n.size_expr.get(), st, scoped_locals, true, in_comb_ctx);
          for (const auto& pi : n.items) {
            ScanExpr(pi.key_expr.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
            ScanExpr(pi.value.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          }
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          ScanExpr(n.value.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          for (const auto& r : n.ranges) {
            ScanExpr(r.low.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
            ScanExpr(r.high.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          ScanExpr(n.lhs.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.rhs.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::StreamExpr>) {
          if (n.slice_type) ScanDataType(*n.slice_type, st, scoped_locals);
          ScanExpr(n.slice_expr.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          for (const auto& el : n.elements) {
            ScanExpr(el.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          }
        } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
          ScanExpr(n.array_size.get(), st, scoped_locals, false, in_comb_ctx);
          for (const auto& a : n.args) ScanExpr(a.get(), st, scoped_locals, false, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::TypeArgExpr>) {
          if (n.type) ScanDataType(*n.type, st, scoped_locals);
        } else if constexpr (std::is_same_v<T, lang::TypeOpExpr>) {
          if (n.data_type) ScanDataType(*n.data_type, st, scoped_locals);
          ScanExpr(n.expr.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::TaggedExpr>) {
          ScanExpr(n.value.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::MatchesExpr>) {
          ScanExpr(n.expr.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
          ScanExpr(n.literal_pat.get(), st, scoped_locals, in_const_eval, in_comb_ctx);
        }
      },
      expr->node);
}

void ScanStmt(const lang::Stmt* stmt, ModuleAstScanState& st,
              std::unordered_set<std::string>& scoped_locals, bool in_comb_ctx) {
  if (stmt == nullptr) return;
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          std::vector<std::string> added;
          for (const auto& imp : n.local_imports) {
            if (!imp.package_name.empty()) st.imported_pkgs.insert(imp.package_name);
          }
          for (const auto& td : n.local_typedefs) {
            if (td != nullptr) {
              ScanDataType(td->type, st, scoped_locals);
              ScanRangeDimsConst(td->unpacked_dims, st, scoped_locals);
            }
          }
          for (const lang::VarDecl& lv : n.local_vars) {
            ScanDataType(lv.type, st, scoped_locals);
            ScanRangeDimsConst(lv.unpacked_dims, st, scoped_locals);
            ScanExpr(lv.init.get(), st, scoped_locals, lv.is_localparam, in_comb_ctx);
            if (!lv.name.empty() && scoped_locals.insert(lv.name).second) added.push_back(lv.name);
          }
          for (const auto& s : n.stmts) ScanStmt(s.get(), st, scoped_locals, in_comb_ctx);
          for (const std::string& nm : added) scoped_locals.erase(nm);
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          std::vector<std::string> added;
          for (const auto& imp : n.local_imports) {
            if (!imp.package_name.empty()) st.imported_pkgs.insert(imp.package_name);
          }
          for (const lang::VarDecl& lv : n.locals) {
            ScanDataType(lv.type, st, scoped_locals);
            ScanRangeDimsConst(lv.unpacked_dims, st, scoped_locals);
            ScanExpr(lv.init.get(), st, scoped_locals, lv.is_localparam, in_comb_ctx);
            if (!lv.name.empty() && scoped_locals.insert(lv.name).second) added.push_back(lv.name);
          }
          for (const auto& b : n.branches) ScanStmt(b.get(), st, scoped_locals, in_comb_ctx);
          for (const std::string& nm : added) scoped_locals.erase(nm);
        } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
          ScanExpr(n.lhs.get(), st, scoped_locals, false, in_comb_ctx);
          ScanExpr(n.rhs.get(), st, scoped_locals, false, in_comb_ctx);
          ScanExpr(n.intra_delay.get(), st, scoped_locals, false, false);
          ScanExpr(n.intra_cycle_delay.get(), st, scoped_locals, false, false);
          if (n.intra_ev.has_value()) ScanEventControl(*n.intra_ev, st, scoped_locals);
        } else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>) {
          ScanExpr(n.lhs.get(), st, scoped_locals, false, false);
          ScanExpr(n.rhs.get(), st, scoped_locals, false, false);
        } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
          ScanExpr(n.expr.get(), st, scoped_locals, false, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          ScanExpr(n.cond.get(), st, scoped_locals, false, in_comb_ctx);
          ScanStmt(n.then_branch.get(), st, scoped_locals, in_comb_ctx);
          ScanStmt(n.else_branch.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          ScanExpr(n.selector.get(), st, scoped_locals, false, in_comb_ctx);
          for (const auto& ci : n.items) {
            for (const auto& pat : ci.patterns) {
              ScanExpr(pat.get(), st, scoped_locals, false, in_comb_ctx);
            }
            ScanStmt(ci.body.get(), st, scoped_locals, in_comb_ctx);
          }
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          std::vector<std::string> added;
          for (const lang::VarDecl& iv : n.init_vars) {
            ScanDataType(iv.type, st, scoped_locals);
            ScanExpr(iv.init.get(), st, scoped_locals, false, in_comb_ctx);
            if (!iv.name.empty() && scoped_locals.insert(iv.name).second) added.push_back(iv.name);
          }
          for (const auto& s : n.init_stmts) ScanStmt(s.get(), st, scoped_locals, in_comb_ctx);
          ScanExpr(n.cond.get(), st, scoped_locals, false, in_comb_ctx);
          for (const auto& s : n.step_stmts) ScanStmt(s.get(), st, scoped_locals, in_comb_ctx);
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
          for (const std::string& nm : added) scoped_locals.erase(nm);
        } else if constexpr (std::is_same_v<T, lang::ForeachStmt>) {
          ScanExpr(n.array_expr.get(), st, scoped_locals, false, in_comb_ctx);
          std::vector<std::string> added;
          for (const std::string& lv : n.loop_vars) {
            if (!lv.empty() && scoped_locals.insert(lv).second) added.push_back(lv);
          }
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
          for (const std::string& nm : added) scoped_locals.erase(nm);
        } else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                             std::is_same_v<T, lang::WaitStmt>) {
          ScanExpr(n.cond.get(), st, scoped_locals, false, in_comb_ctx);
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::WaitOrderStmt>) {
          for (const auto& e : n.events) ScanExpr(e.get(), st, scoped_locals, false, false);
          ScanStmt(n.pass_stmt.get(), st, scoped_locals, in_comb_ctx);
          ScanStmt(n.fail_stmt.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::DisableStmt>) {
          if (!n.is_disable_fork && !n.target_block.empty()) {
            const size_t dot = n.target_block.find('.');
            if (dot != std::string::npos) {
              CheckHierRootName(std::string_view(n.target_block).substr(0u, dot), st,
                                scoped_locals);
            }
          }
        } else if constexpr (std::is_same_v<T, lang::TriggerStmt>) {
          ScanExpr(n.delay.get(), st, scoped_locals, false, false);
          ScanExpr(n.event_expr.get(), st, scoped_locals, false, false);
        } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
          ScanExpr(n.cycles.get(), st, scoped_locals, false, false);
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          ScanExpr(n.count.get(), st, scoped_locals, false, in_comb_ctx);
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::ForeverStmt>) {
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
          ScanExpr(n.delay.get(), st, scoped_locals, false, false);
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
          ScanEventControl(n.control, st, scoped_locals);
          ScanStmt(n.body.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
          ScanExpr(n.value.get(), st, scoped_locals, false, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
          ScanExpr(n.cond.get(), st, scoped_locals, false, in_comb_ctx);
          ScanStmt(n.pass_stmt.get(), st, scoped_locals, in_comb_ctx);
          ScanStmt(n.fail_stmt.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::ExpectStmt>) {
          if (n.prop) ScanSvaPropertyExpr(*n.prop, st, scoped_locals);
          ScanStmt(n.pass_stmt.get(), st, scoped_locals, in_comb_ctx);
          ScanStmt(n.fail_stmt.get(), st, scoped_locals, in_comb_ctx);
        } else if constexpr (std::is_same_v<T, lang::CheckerInstStmt>) {
          for (const auto& [pn, ex] : n.port_conns) {
            (void)pn;
            ScanExpr(ex.get(), st, scoped_locals, false, false);
          }
        }
      },
      stmt->node);
}

void ScanSubprogramDecl(const lang::SubprogramDecl& sub, ModuleAstScanState& st,
                        std::unordered_set<std::string>& scoped_locals, bool record_sub_deps) {
  std::vector<std::string> added;
  const std::string prev_sub = st.active_subprogram;
  if (record_sub_deps && !sub.name.empty()) st.active_subprogram = sub.name;
  for (const auto& imp : sub.local_imports) {
    if (!imp.package_name.empty()) st.imported_pkgs.insert(imp.package_name);
  }
  ScanDataType(sub.return_type, st, scoped_locals);
  for (const auto& td : sub.local_typedefs) {
    ScanDataType(td.type, st, scoped_locals);
    ScanRangeDimsConst(td.unpacked_dims, st, scoped_locals);
  }
  for (const auto& a : sub.args) {
    ScanDataType(a.type, st, scoped_locals);
    ScanRangeDimsConst(a.unpacked_dims, st, scoped_locals);
    ScanExpr(a.default_value.get(), st, scoped_locals, false, false);
    if (!a.name.empty() && scoped_locals.insert(a.name).second) added.push_back(a.name);
  }
  for (const auto& lv : sub.local_vars) {
    ScanDataType(lv.type, st, scoped_locals);
    ScanRangeDimsConst(lv.unpacked_dims, st, scoped_locals);
    ScanExpr(lv.init.get(), st, scoped_locals, lv.is_localparam, false);
    if (!lv.name.empty() && scoped_locals.insert(lv.name).second) added.push_back(lv.name);
  }
  for (const auto& s : sub.body) ScanStmt(s.get(), st, scoped_locals, false);
  for (const std::string& nm : added) scoped_locals.erase(nm);
  st.active_subprogram = prev_sub;
}

void ScanCovergroupDecl(const lang::CovergroupDecl& cg, ModuleAstScanState& st,
                        std::unordered_set<std::string>& scoped_locals) {
  std::vector<std::string> added;
  auto push_args = [&](const auto& args) {
    for (const auto& a : args) {
      ScanDataType(a.type, st, scoped_locals);
      ScanRangeDimsConst(a.unpacked_dims, st, scoped_locals);
      ScanExpr(a.default_value.get(), st, scoped_locals, false, false);
      if (!a.name.empty() && scoped_locals.insert(a.name).second) added.push_back(a.name);
    }
  };
  push_args(cg.args);
  push_args(cg.sample_args);
  if (cg.event.has_value()) ScanEventControl(*cg.event, st, scoped_locals);
  for (const auto& opt : cg.options) ScanExpr(opt.value.get(), st, scoped_locals, false, false);
  for (const auto& fn : cg.functions) ScanSubprogramDecl(fn, st, scoped_locals, false);
  for (const auto& cp : cg.coverpoints) {
    ScanExpr(cp.expr.get(), st, scoped_locals, false, false);
    ScanExpr(cp.iff_expr.get(), st, scoped_locals, false, false);
    for (const auto& b : cp.bins) {
      ScanExpr(b.fixed_count.get(), st, scoped_locals, true, false);
      for (const auto& r : b.ranges) {
        ScanExpr(r.low.get(), st, scoped_locals, false, false);
        ScanExpr(r.high.get(), st, scoped_locals, false, false);
      }
      ScanExpr(b.set_expr.get(), st, scoped_locals, false, false);
      ScanExpr(b.with_expr.get(), st, scoped_locals, false, false);
      ScanExpr(b.iff_expr.get(), st, scoped_locals, false, false);
    }
  }
  for (const auto& cr : cg.crosses) {
    ScanExpr(cr.iff_expr.get(), st, scoped_locals, false, false);
    for (const auto& fn : cr.functions) ScanSubprogramDecl(fn, st, scoped_locals, false);
    for (const auto& cb : cr.bins) {
      ScanExpr(cb.select_expr.get(), st, scoped_locals, false, false);
      ScanExpr(cb.with_expr.get(), st, scoped_locals, false, false);
      ScanExpr(cb.matches_expr.get(), st, scoped_locals, false, false);
      ScanExpr(cb.iff_expr.get(), st, scoped_locals, false, false);
    }
  }
  for (const std::string& nm : added) scoped_locals.erase(nm);
}

void ScanClassDecl(const lang::ClassDecl& cls, ModuleAstScanState& st,
                   std::unordered_set<std::string>& scoped_locals) {
  std::vector<std::string> added;
  auto add_local = [&](const std::string& nm) {
    if (!nm.empty() && scoped_locals.insert(nm).second) added.push_back(nm);
  };
  for (const auto& imp : cls.imports) {
    if (!imp.package_name.empty()) st.imported_pkgs.insert(imp.package_name);
  }
  for (const auto& p : cls.params) add_local(p.name);
  for (const auto& p : cls.local_params) add_local(p.name);
  for (const auto& td : cls.typedefs) add_local(td.name);
  for (const auto& f : cls.fields) add_local(f.name);
  for (const auto& m : cls.methods) add_local(m.name);
  for (const auto& cg : cls.covergroups) add_local(cg.name);
  for (const auto& nc : cls.nested_classes) add_local(nc.name);
  for (const auto& p : cls.params) {
    ScanDataType(p.type, st, scoped_locals);
    ScanExpr(p.default_value.get(), st, scoped_locals, true, false);
  }
  for (const auto& p : cls.local_params) {
    ScanDataType(p.type, st, scoped_locals);
    ScanExpr(p.default_value.get(), st, scoped_locals, true, false);
  }
  for (const auto& f : cls.fields) {
    ScanDataType(f.type, st, scoped_locals);
    ScanRangeDimsConst(f.unpacked_dims, st, scoped_locals);
    ScanExpr(f.init.get(), st, scoped_locals, false, false);
  }
  for (const auto& m : cls.methods) ScanSubprogramDecl(m, st, scoped_locals, false);
  for (const auto& c : cls.constraints) {
    for (const auto& ci : c.items) ScanConstraintItem(ci, st, scoped_locals);
  }
  for (const auto& cg : cls.covergroups) ScanCovergroupDecl(cg, st, scoped_locals);
  for (const auto& nc : cls.nested_classes) ScanClassDecl(nc, st, scoped_locals);
  for (const std::string& nm : added) scoped_locals.erase(nm);
}

[[nodiscard]] bool IsStarEventCtrl(const lang::Stmt* body) noexcept {
  if (body == nullptr) return false;
  if (const auto* ec = std::get_if<lang::EventCtrlStmt>(&body->node)) {
    return ec->control.is_star;
  }
  return false;
}

void ScanModuleItems(std::span<const lang::ModuleItem> items, ModuleAstScanState& st,
                     std::unordered_set<std::string>& scoped_locals) {
  for (const lang::ModuleItem& item : items) {
    std::visit(
        [&](const auto& n) {
          using T = std::decay_t<decltype(n)>;
          if constexpr (std::is_same_v<T, lang::ParamDecl>) {
            ScanDataType(n.type, st, scoped_locals);
            ScanRangeDimsConst(n.unpacked_dims, st, scoped_locals);
            ScanExpr(n.default_value.get(), st, scoped_locals, true, false);
          } else if constexpr (std::is_same_v<T, lang::VarDecl>) {
            ScanDataType(n.type, st, scoped_locals);
            ScanRangeDimsConst(n.unpacked_dims, st, scoped_locals);
            ScanExpr(n.init.get(), st, scoped_locals, n.is_localparam, false);
          } else if constexpr (std::is_same_v<T, lang::TypedefDecl>) {
            ScanDataType(n.type, st, scoped_locals);
            ScanRangeDimsConst(n.unpacked_dims, st, scoped_locals);
          } else if constexpr (std::is_same_v<T, lang::ContinuousAssignDecl>) {
            ScanExpr(n.lhs.get(), st, scoped_locals, false, true);
            ScanExpr(n.rhs.get(), st, scoped_locals, false, true);
            ScanExpr(n.delay.get(), st, scoped_locals, false, false);
          } else if constexpr (std::is_same_v<T, lang::AliasDecl>) {
            for (const auto& net : n.nets) ScanExpr(net.get(), st, scoped_locals, false, true);
          } else if constexpr (std::is_same_v<T, lang::DefaultDisableIffDecl>) {
            ScanExpr(n.cond.get(), st, scoped_locals, false, false);
          } else if constexpr (std::is_same_v<T, lang::ElabSeverityDecl>) {
            for (const auto& a : n.args) ScanExpr(a.get(), st, scoped_locals, true, false);
          } else if constexpr (std::is_same_v<T, lang::ProcessDecl>) {
            const bool is_comb = (n.kind == lang::ProcessKind::kAlwaysComb) ||
                                 (n.kind == lang::ProcessKind::kAlwaysLatch) ||
                                 (n.kind == lang::ProcessKind::kAlways &&
                                  IsStarEventCtrl(n.body.get()));
            ScanStmt(n.body.get(), st, scoped_locals, is_comb);
          } else if constexpr (std::is_same_v<T, lang::SubprogramDecl>) {
            ScanSubprogramDecl(n, st, scoped_locals, true);
          } else if constexpr (std::is_same_v<T, lang::DpiImportDecl>) {
            ScanDataType(n.return_type, st, scoped_locals);
            for (const auto& a : n.args) {
              ScanDataType(a.type, st, scoped_locals);
              ScanRangeDimsConst(a.unpacked_dims, st, scoped_locals);
              ScanExpr(a.default_value.get(), st, scoped_locals, false, false);
            }
          } else if constexpr (std::is_same_v<T, lang::GateInstDecl>) {
            if (n.array_range.has_value()) {
              ScanExpr(n.array_range->msb.get(), st, scoped_locals, true, false);
              ScanExpr(n.array_range->lsb.get(), st, scoped_locals, true, false);
            }
            for (const auto& t : n.terminals) ScanExpr(t.get(), st, scoped_locals, false, false);
          } else if constexpr (std::is_same_v<T, lang::ModuleInstDecl>) {
            if (n.array_range.has_value()) {
              ScanExpr(n.array_range->msb.get(), st, scoped_locals, true, false);
              ScanExpr(n.array_range->lsb.get(), st, scoped_locals, true, false);
            }
            for (const auto& po : n.param_overrides) {
              ScanExpr(po.expr.get(), st, scoped_locals, true, false);
            }
            for (const auto& pc : n.port_conns) {
              ScanExpr(pc.expr.get(), st, scoped_locals, false, false);
            }
          } else if constexpr (std::is_same_v<T, lang::GenerateIfDecl>) {
            ScanExpr(n.cond.get(), st, scoped_locals, true, false);
            ScanModuleItems(n.then_items, st, scoped_locals);
            ScanModuleItems(n.else_items, st, scoped_locals);
          } else if constexpr (std::is_same_v<T, lang::GenerateForDecl>) {
            ScanExpr(n.init_expr.get(), st, scoped_locals, true, false);
            ScanExpr(n.cond_expr.get(), st, scoped_locals, true, false);
            ScanExpr(n.step_expr.get(), st, scoped_locals, true, false);
            ScanModuleItems(n.body_items, st, scoped_locals);
          } else if constexpr (std::is_same_v<T, lang::ClockingDecl>) {
            if (n.is_default_ref && !n.default_ref_scope.empty()) {
              CheckHierRootName(n.default_ref_scope, st, scoped_locals);
            }
            ScanEventControl(n.event, st, scoped_locals);
            for (const auto& s : n.signals) {
              ScanExpr(s.target_expr.get(), st, scoped_locals, false, false);
            }
          } else if constexpr (std::is_same_v<T, lang::ClassDecl>) {
            ScanClassDecl(n, st, scoped_locals);
          } else if constexpr (std::is_same_v<T, lang::ConstraintDecl>) {
            for (const auto& ci : n.items) ScanConstraintItem(ci, st, scoped_locals);
          } else if constexpr (std::is_same_v<T, lang::CovergroupDecl>) {
            ScanCovergroupDecl(n, st, scoped_locals);
          } else if constexpr (std::is_same_v<T, lang::SvaNamedDecl>) {
            std::vector<std::string> added;
            for (const auto& fa : n.formal_args) {
              if (!fa.empty() && scoped_locals.insert(fa).second) added.push_back(fa);
            }
            for (const auto& lv : n.local_vars) {
              ScanDataType(lv.type, st, scoped_locals);
              ScanExpr(lv.init.get(), st, scoped_locals, false, false);
              if (!lv.name.empty() && scoped_locals.insert(lv.name).second) added.push_back(lv.name);
            }
            ScanSvaPropertyExpr(n.body, st, scoped_locals);
            for (const auto& nm : added) scoped_locals.erase(nm);
          } else if constexpr (std::is_same_v<T, lang::ConcurrentAssertDecl>) {
            ScanSvaPropertyExpr(n.prop, st, scoped_locals);
            ScanStmt(n.pass_stmt.get(), st, scoped_locals, false);
            ScanStmt(n.fail_stmt.get(), st, scoped_locals, false);
          } else if constexpr (std::is_same_v<T, lang::SpecifyBlockDecl>) {
            for (const auto& sp : n.specparams) {
              ScanExpr(sp.value_expr.get(), st, scoped_locals, true, false);
            }
            for (const auto& p : n.paths) {
              for (const auto& s : p.sources) {
                if (s.find('.') != std::string::npos) st.saw_upward_xmr = true;
              }
              for (const auto& d : p.dests) {
                if (d.find('.') != std::string::npos) st.saw_upward_xmr = true;
              }
            }
            for (const auto& tc : n.timing_checks) {
              ScanExpr(tc.limit1.get(), st, scoped_locals, true, false);
              ScanExpr(tc.limit2.get(), st, scoped_locals, true, false);
              if (tc.reference_event.signal.find('.') != std::string::npos ||
                  (tc.data_event.has_value() &&
                   tc.data_event->signal.find('.') != std::string::npos)) {
                st.saw_upward_xmr = true;
              }
            }
          }
        },
        item.node);
  }
}

}  // namespace

void ScanModuleAstForPartition(const lang::ModuleDecl& mod,
                               std::span<const lang::ModuleItem> unit_items,
                               ModuleAstScanState& st) {
  std::unordered_set<std::string> scoped_locals;
  ScanModuleItems(unit_items, st, scoped_locals);
  for (const lang::ParamDecl& pd : mod.params) {
    ScanDataType(pd.type, st, scoped_locals);
    ScanRangeDimsConst(pd.unpacked_dims, st, scoped_locals);
    ScanExpr(pd.default_value.get(), st, scoped_locals, true, false);
  }
  for (const lang::PortDecl& pt : mod.ports) {
    ScanDataType(pt.type, st, scoped_locals);
    ScanRangeDimsConst(pt.unpacked_dims, st, scoped_locals);
    ScanExpr(pt.default_value.get(), st, scoped_locals, true, false);
  }
  ScanModuleItems(mod.items, st, scoped_locals);

  // Propagate package calls from any local subprogram reachable from combinational/const-eval.
  std::deque<std::string> q(st.comb_called_local_subs.begin(), st.comb_called_local_subs.end());
  std::unordered_set<std::string> visited(st.comb_called_local_subs.begin(),
                                          st.comb_called_local_subs.end());
  while (!q.empty()) {
    const std::string cur = std::move(q.front());
    q.pop_front();
    if (const auto pit = st.sub_pkg_calls.find(cur); pit != st.sub_pkg_calls.end()) {
      for (const std::string& p : pit->second) AddConstEvalPkg(st, p);
    }
    if (const auto lit = st.sub_local_calls.find(cur); lit != st.sub_local_calls.end()) {
      for (const std::string& next : lit->second) {
        if (visited.insert(next).second) q.push_back(next);
      }
    }
  }
}

}  // namespace svpp::frontend::ir_part_detail
