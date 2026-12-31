/**
 * @file timescale_sfcu_rewrite.cpp
 * @brief Exhaustive `$unit::` AST rewriter for IEEE 1800-2023 §3.12.1 `-sfcu` compilation units.
 */

#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

#include "timescale_unit.hpp"

namespace svpp::frontend::detail {
namespace {

void RewriteQualified(std::string& name, std::string_view unit_pkg) {
  if (name == "$unit") {
    name = std::string(unit_pkg);
  } else if (name.starts_with("$unit::")) {
    name = std::string(unit_pkg) + name.substr(5u);
  }
}

void RewriteQualified(lang::CompactString& name, std::string_view unit_pkg) {
  if (name == "$unit") {
    name = std::string(unit_pkg);
  } else if (name.starts_with("$unit::")) {
    name = std::string(unit_pkg) + name.substr(5u);
  }
}

void RwExpr(const lang::ExprPtr& p, std::string_view u) {
  if (p != nullptr) {
    RewriteUnitScopeExpr(*p, u);
  }
}

void RwStmt(const lang::StmtPtr& p, std::string_view u) {
  if (p != nullptr) {
    RewriteUnitScopeStmt(*p, u);
  }
}

void RwType(const std::unique_ptr<lang::DataType>& p, std::string_view u) {
  if (p != nullptr) {
    RewriteUnitScopeType(*p, u);
  }
}

void RewriteClassParamArgs(lang::CompactVector<lang::ClassParamArg>& args, std::string_view u) {
  for (auto& a : args) {
    RwType(a.type_val, u);
    RwExpr(a.expr_val, u);
  }
}

void RewriteScopeChain(lang::CompactVector<lang::ScopeSegment>& chain, std::string_view u) {
  if (!chain.empty() && chain[0].name == "$unit") {
    chain[0].name = std::string(u);
  }
  for (auto& seg : chain) {
    RewriteClassParamArgs(seg.param_args, u);
  }
}

void RewriteEventControl(lang::EventControl& ev, std::string_view u) {
  for (auto& term : ev.terms) {
    RwExpr(term.expr, u);
    RwExpr(term.iff_expr, u);
  }
}

void RewriteVarDecl(lang::VarDecl& vd, std::string_view u) {
  RewriteUnitScopeType(vd.type, u);
  for (auto& ud : vd.unpacked_dims) {
    RewriteUnitScopeRangeDim(ud, u);
  }
  RwExpr(vd.init, u);
}

void RewriteParamDecl(lang::ParamDecl& pd, std::string_view u) {
  RewriteUnitScopeType(pd.type, u);
  for (auto& ud : pd.unpacked_dims) {
    RewriteUnitScopeRangeDim(ud, u);
  }
  RwExpr(pd.default_value, u);
}

void RewriteTypedefDecl(lang::TypedefDecl& td, std::string_view u) {
  RewriteUnitScopeType(td.type, u);
  for (auto& ud : td.unpacked_dims) {
    RewriteUnitScopeRangeDim(ud, u);
  }
  if (td.nettype_resolve_pkg == "$unit") {
    td.nettype_resolve_pkg = std::string(u);
  }
}

void RewriteSubprogramArg(lang::SubprogramArg& arg, std::string_view u) {
  RewriteUnitScopeType(arg.type, u);
  for (auto& ud : arg.unpacked_dims) {
    RewriteUnitScopeRangeDim(ud, u);
  }
  RwExpr(arg.default_value, u);
}

void RewriteSubprogramDecl(lang::SubprogramDecl& sub, std::string_view u) {
  RewriteUnitScopeType(sub.return_type, u);
  for (auto& a : sub.args) {
    RewriteSubprogramArg(a, u);
  }
  for (auto& td : sub.local_typedefs) {
    RewriteTypedefDecl(td, u);
  }
  for (auto& lv : sub.local_vars) {
    RewriteVarDecl(lv, u);
  }
  for (auto& s : sub.body) {
    RwStmt(s, u);
  }
}

void RewriteConstraintItem(lang::AstConstraintItem& item, std::string_view u) {
  std::visit(
      [&](auto& c) {
        using C = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<C, lang::AstConstraintExpr>) {
          RwExpr(c.expr, u);
        } else if constexpr (std::is_same_v<C, lang::AstDistConstraint>) {
          RwExpr(c.target, u);
          for (auto& di : c.items) {
            RwExpr(di.low, u);
            RwExpr(di.high, u);
            RwExpr(di.weight, u);
          }
        } else if constexpr (std::is_same_v<C, lang::AstImplicationConstraint>) {
          RwExpr(c.cond, u);
          for (auto& sub : c.body) {
            RewriteConstraintItem(sub, u);
          }
        } else if constexpr (std::is_same_v<C, lang::AstIfElseConstraint>) {
          RwExpr(c.cond, u);
          for (auto& sub : c.then_body) {
            RewriteConstraintItem(sub, u);
          }
          for (auto& sub : c.else_body) {
            RewriteConstraintItem(sub, u);
          }
        } else if constexpr (std::is_same_v<C, lang::AstUniqueConstraint>) {
          for (auto& t : c.targets) {
            RwExpr(t, u);
          }
        } else if constexpr (std::is_same_v<C, lang::AstForeachConstraint>) {
          RwExpr(c.array_expr, u);
          for (auto& sub : c.body) {
            RewriteConstraintItem(sub, u);
          }
        }
      },
      item.node);
}

void RewriteConstraintDecl(lang::ConstraintDecl& cd, std::string_view u) {
  RewriteQualified(cd.class_scope, u);
  for (auto& ci : cd.items) {
    RewriteConstraintItem(ci, u);
  }
}

void RewriteBinRange(lang::AstBinRange& br, std::string_view u) {
  RwExpr(br.low, u);
  RwExpr(br.high, u);
}

void RewriteCrossSelect(lang::AstCrossSelectExpr& sel, std::string_view u) {
  std::visit(
      [&](auto& s) {
        using S = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<S, lang::AstCrossBinsof>) {
          for (auto& r : s.intersect_ranges) {
            RewriteBinRange(r, u);
          }
        } else if constexpr (std::is_same_v<S, lang::AstCrossNot>) {
          if (s.operand != nullptr) {
            RewriteCrossSelect(*s.operand, u);
          }
        } else if constexpr (std::is_same_v<S, lang::AstCrossBinOp>) {
          if (s.lhs != nullptr) {
            RewriteCrossSelect(*s.lhs, u);
          }
          if (s.rhs != nullptr) {
            RewriteCrossSelect(*s.rhs, u);
          }
        }
      },
      sel.node);
}

void RewriteCovergroupDecl(lang::CovergroupDecl& cg, std::string_view u) {
  for (auto& a : cg.args) {
    RewriteSubprogramArg(a, u);
  }
  for (auto& sa : cg.sample_args) {
    RewriteSubprogramArg(sa, u);
  }
  if (cg.event.has_value()) {
    RewriteEventControl(*cg.event, u);
  }
  for (auto& opt : cg.options) {
    RwExpr(opt.value, u);
  }
  for (auto& td : cg.typedefs) {
    RewriteTypedefDecl(td, u);
  }
  for (auto& fn : cg.functions) {
    RewriteSubprogramDecl(fn, u);
  }
  for (auto& cp : cg.coverpoints) {
    RwExpr(cp.expr, u);
    RwExpr(cp.iff_expr, u);
    for (auto& b : cp.bins) {
      RwExpr(b.fixed_count, u);
      for (auto& r : b.ranges) {
        RewriteBinRange(r, u);
      }
      RwExpr(b.set_expr, u);
      for (auto& seq : b.transitions) {
        for (auto& st : seq) {
          for (auto& r : st.values) {
            RewriteBinRange(r, u);
          }
          RwExpr(st.min_rep, u);
          RwExpr(st.max_rep, u);
        }
      }
      RwExpr(b.with_expr, u);
      RwExpr(b.iff_expr, u);
    }
    for (auto& opt : cp.options) {
      RwExpr(opt.value, u);
    }
  }
  for (auto& cr : cg.crosses) {
    RwExpr(cr.iff_expr, u);
    for (auto& b : cr.bins) {
      if (b.select != nullptr) {
        RewriteCrossSelect(*b.select, u);
      }
      RwExpr(b.select_expr, u);
      RwExpr(b.with_expr, u);
      RwExpr(b.matches_expr, u);
      RwExpr(b.iff_expr, u);
    }
    for (auto& opt : cr.options) {
      RwExpr(opt.value, u);
    }
    for (auto& td : cr.typedefs) {
      RewriteTypedefDecl(td, u);
    }
    for (auto& fn : cr.functions) {
      RewriteSubprogramDecl(fn, u);
    }
  }
}

void RewriteClassDecl(lang::ClassDecl& cls, std::string_view u) {
  RewriteQualified(cls.base_name, u);
  RewriteClassParamArgs(cls.base_param_args, u);
  for (auto& eb : cls.extra_bases) {
    RewriteQualified(eb.name, u);
    RewriteClassParamArgs(eb.param_args, u);
  }
  for (auto& imp : cls.implements_list) {
    RewriteQualified(imp.name, u);
    RewriteClassParamArgs(imp.param_args, u);
  }
  for (auto& p : cls.params) {
    RewriteParamDecl(p, u);
  }
  for (auto& lp : cls.local_params) {
    RewriteParamDecl(lp, u);
  }
  for (auto& td : cls.typedefs) {
    RewriteTypedefDecl(td, u);
  }
  for (auto& f : cls.fields) {
    RewriteVarDecl(f, u);
  }
  for (auto& m : cls.methods) {
    RewriteSubprogramDecl(m, u);
  }
  for (auto& c : cls.constraints) {
    RewriteConstraintDecl(c, u);
  }
  for (auto& cg : cls.covergroups) {
    RewriteCovergroupDecl(cg, u);
  }
  for (auto& nc : cls.nested_classes) {
    RewriteClassDecl(nc, u);
  }
}

void RewriteSvaSeqExpr(lang::SvaSeqExpr& seq, std::string_view u) {
  RwExpr(seq.expr, u);
  if (seq.lhs != nullptr) {
    RewriteSvaSeqExpr(*seq.lhs, u);
  }
  if (seq.rhs != nullptr) {
    RewriteSvaSeqExpr(*seq.rhs, u);
  }
  RwExpr(seq.min_expr, u);
  RwExpr(seq.max_expr, u);
  for (auto& mi : seq.match_items) {
    RwExpr(mi.rhs, u);
  }
  for (auto& mc : seq.match_calls) {
    RwExpr(mc, u);
  }
  if (seq.clock_event.has_value()) {
    RewriteEventControl(*seq.clock_event, u);
  }
}

void RewriteSvaPropExpr(lang::SvaPropExpr& prop, std::string_view u) {
  RwExpr(prop.range_min_expr, u);
  RwExpr(prop.range_max_expr, u);
  if (prop.seq != nullptr) {
    RewriteSvaSeqExpr(*prop.seq, u);
  }
  RwExpr(prop.cond, u);
  if (prop.lhs != nullptr) {
    RewriteSvaPropExpr(*prop.lhs, u);
  }
  if (prop.rhs != nullptr) {
    RewriteSvaPropExpr(*prop.rhs, u);
  }
  if (prop.clock_event.has_value()) {
    RewriteEventControl(*prop.clock_event, u);
  }
}

void RewriteSvaPropertyExpr(lang::SvaPropertyExpr& prop, std::string_view u) {
  if (prop.clock_event.has_value()) {
    RewriteEventControl(*prop.clock_event, u);
  }
  RwExpr(prop.disable_iff, u);
  for (auto& a : prop.ref_args) {
    RwExpr(a, u);
  }
  auto rewrite_steps = [&](auto& steps) {
    for (auto& st : steps) {
      RwExpr(st.min_delay_expr, u);
      RwExpr(st.max_delay_expr, u);
      RwExpr(st.expr, u);
      for (auto& sa : st.seq_args) {
        RwExpr(sa, u);
      }
    }
  };
  rewrite_steps(prop.antecedent);
  rewrite_steps(prop.consequent);
  if (prop.root_prop != nullptr) {
    RewriteSvaPropExpr(*prop.root_prop, u);
  }
  if (prop.root_seq != nullptr) {
    RewriteSvaSeqExpr(*prop.root_seq, u);
  }
}

void RewriteModuleInst(lang::ModuleInstDecl& mi, std::string_view u) {
  if (mi.array_range.has_value()) {
    RewriteUnitScopeRangeDim(*mi.array_range, u);
  }
  for (auto& po : mi.param_overrides) {
    RwExpr(po.expr, u);
  }
  for (auto& pc : mi.port_conns) {
    RwExpr(pc.expr, u);
  }
}

}  // namespace

void RewriteUnitScopeRangeDim(lang::RangeDim& dim, std::string_view u) {
  RwExpr(dim.msb, u);
  RwExpr(dim.lsb, u);
  RewriteQualified(dim.assoc_key_type, u);
}

void RewriteUnitScopeType(lang::DataType& dt, std::string_view u) {
  if (dt.package_name == "$unit") {
    dt.package_name = std::string(u);
  }
  RewriteQualified(dt.type_name, u);
  RewriteScopeChain(dt.scope_segments, u);
  RewriteClassParamArgs(dt.class_param_args, u);
  for (auto& d : dt.packed_dims) {
    RewriteUnitScopeRangeDim(d, u);
  }
  for (auto& m : dt.struct_fields) {
    RwType(m.type, u);
    for (auto& ud : m.unpacked_dims) {
      RewriteUnitScopeRangeDim(ud, u);
    }
    RwExpr(m.default_init, u);
  }
  for (auto& em : dt.enum_members) {
    RwExpr(em.value, u);
    RwExpr(em.range_start, u);
    RwExpr(em.range_end, u);
  }
  RwType(dt.enum_base, u);
  RwExpr(dt.type_op_expr, u);
}

void RewriteUnitScopeExpr(lang::Expr& expr, std::string_view u) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (n.package_scope == "$unit") {
            n.package_scope = std::string(u);
          }
          RewriteScopeChain(n.scope_chain, u);
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          RwExpr(n.operand, u);
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          RwExpr(n.lhs, u);
          RwExpr(n.rhs, u);
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          RwExpr(n.cond, u);
          RwExpr(n.then_expr, u);
          RwExpr(n.else_expr, u);
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          RwExpr(n.callee, u);
          for (auto& a : n.args) {
            RwExpr(a, u);
          }
          if (n.clocking_arg != nullptr) {
            RewriteEventControl(*n.clocking_arg, u);
          }
          for (auto& c : n.with_constraints) {
            RewriteConstraintItem(c, u);
          }
          RwExpr(n.array_with_expr, u);
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          RwExpr(n.base, u);
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          RwExpr(n.base, u);
          RwExpr(n.index, u);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          RwExpr(n.base, u);
          RwExpr(n.lhs, u);
          RwExpr(n.rhs, u);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          for (auto& el : n.elements) {
            RwExpr(el, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          RwExpr(n.count, u);
          for (auto& el : n.elements) {
            RwExpr(el, u);
          }
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          if (n.package_scope == "$unit") {
            n.package_scope = std::string(u);
          }
          RewriteQualified(n.target_type, u);
          RewriteScopeChain(n.scope_chain, u);
          RwType(n.target_data_type, u);
          RwExpr(n.width_expr, u);
          RwExpr(n.operand, u);
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          if (n.package_scope == "$unit") {
            n.package_scope = std::string(u);
          }
          RewriteQualified(n.target_type, u);
          RewriteScopeChain(n.scope_chain, u);
          RwType(n.target_data_type, u);
          RwExpr(n.size_expr, u);
          for (auto& it : n.items) {
            RwExpr(it.key_expr, u);
            RwExpr(it.value, u);
          }
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          RwExpr(n.value, u);
          for (auto& r : n.ranges) {
            RwExpr(r.low, u);
            RwExpr(r.high, u);
          }
        } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
          RwExpr(n.array_size, u);
          for (auto& a : n.args) {
            RwExpr(a, u);
          }
          RewriteQualified(n.class_scope, u);
          RewriteScopeChain(n.scope_chain, u);
        } else if constexpr (std::is_same_v<T, lang::TypeArgExpr>) {
          RwType(n.type, u);
        } else if constexpr (std::is_same_v<T, lang::TypeOpExpr>) {
          RwType(n.data_type, u);
          RwExpr(n.expr, u);
        } else if constexpr (std::is_same_v<T, lang::TaggedExpr>) {
          RwExpr(n.value, u);
        } else if constexpr (std::is_same_v<T, lang::MatchesExpr>) {
          RwExpr(n.expr, u);
          RwExpr(n.literal_pat, u);
        } else if constexpr (std::is_same_v<T, lang::StreamExpr>) {
          RwType(n.slice_type, u);
          RwExpr(n.slice_expr, u);
          for (auto& el : n.elements) {
            RwExpr(el, u);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          RwExpr(n.lhs, u);
          RwExpr(n.rhs, u);
        }
      },
      expr.node);
}

void RewriteUnitScopeStmt(lang::Stmt& stmt, std::string_view u) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::BlockStmt>) {
          for (auto& td : n.local_typedefs) {
            if (td != nullptr) {
              RewriteTypedefDecl(*td, u);
            }
          }
          for (auto& lv : n.local_vars) {
            RewriteVarDecl(lv, u);
          }
          for (auto& s : n.stmts) {
            RwStmt(s, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
          for (auto& lv : n.locals) {
            RewriteVarDecl(lv, u);
          }
          for (auto& b : n.branches) {
            RwStmt(b, u);
          }
        } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
          RwExpr(n.lhs, u);
          RwExpr(n.rhs, u);
          RwExpr(n.intra_delay, u);
          RwExpr(n.intra_cycle_delay, u);
          if (n.intra_ev.has_value()) {
            RewriteEventControl(*n.intra_ev, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>) {
          RwExpr(n.lhs, u);
          RwExpr(n.rhs, u);
        } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
          RwExpr(n.expr, u);
        } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
          RwExpr(n.cond, u);
          RwStmt(n.then_branch, u);
          RwStmt(n.else_branch, u);
        } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
          RwExpr(n.selector, u);
          for (auto& ci : n.items) {
            for (auto& p : ci.patterns) {
              RwExpr(p, u);
            }
            RwStmt(ci.body, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
          for (auto& iv : n.init_vars) {
            RewriteVarDecl(iv, u);
          }
          for (auto& s : n.init_stmts) {
            RwStmt(s, u);
          }
          RwExpr(n.cond, u);
          for (auto& s : n.step_stmts) {
            RwStmt(s, u);
          }
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::ForeachStmt>) {
          RwExpr(n.array_expr, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::WhileStmt>) {
          RwExpr(n.cond, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
          RwExpr(n.count, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::ForeverStmt>) {
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
          RwExpr(n.delay, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
          RewriteEventControl(n.control, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::WaitStmt>) {
          RwExpr(n.cond, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::WaitOrderStmt>) {
          for (auto& ev : n.events) {
            RwExpr(ev, u);
          }
          RwStmt(n.pass_stmt, u);
          RwStmt(n.fail_stmt, u);
        } else if constexpr (std::is_same_v<T, lang::TriggerStmt>) {
          RwExpr(n.delay, u);
          RwExpr(n.event_expr, u);
        } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
          RwExpr(n.cycles, u);
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
          RwExpr(n.value, u);
        } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
          RwExpr(n.cond, u);
          RwStmt(n.pass_stmt, u);
          RwStmt(n.fail_stmt, u);
        } else if constexpr (std::is_same_v<T, lang::ExpectStmt>) {
          if (n.prop != nullptr) {
            RewriteSvaPropertyExpr(*n.prop, u);
          }
          RwStmt(n.pass_stmt, u);
          RwStmt(n.fail_stmt, u);
        } else if constexpr (std::is_same_v<T, lang::CheckerInstStmt>) {
          for (auto& [pname, pexpr] : n.port_conns) {
            (void)pname;
            RwExpr(pexpr, u);
          }
        }
      },
      stmt.node);
}

void RewriteUnitScopeItem(lang::ModuleItem& item, std::string_view u) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, lang::VarDecl>) {
          RewriteVarDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::ParamDecl>) {
          RewriteParamDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::TypedefDecl>) {
          RewriteTypedefDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::AliasDecl>) {
          for (auto& net : n.nets) {
            RwExpr(net, u);
          }
        } else if constexpr (std::is_same_v<T, lang::DefaultDisableIffDecl>) {
          RwExpr(n.cond, u);
        } else if constexpr (std::is_same_v<T, lang::ElabSeverityDecl>) {
          for (auto& a : n.args) {
            RwExpr(a, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ContinuousAssignDecl>) {
          RwExpr(n.lhs, u);
          RwExpr(n.rhs, u);
          RwExpr(n.delay, u);
        } else if constexpr (std::is_same_v<T, lang::GateInstDecl>) {
          if (n.array_range.has_value()) {
            RewriteUnitScopeRangeDim(*n.array_range, u);
          }
          for (auto& term : n.terminals) {
            RwExpr(term, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ModuleInstDecl>) {
          RewriteModuleInst(n, u);
        } else if constexpr (std::is_same_v<T, lang::BindDecl>) {
          RewriteModuleInst(n.inst, u);
        } else if constexpr (std::is_same_v<T, lang::DefparamDecl>) {
          for (auto& ov : n.overrides) {
            RwExpr(ov.value, u);
          }
        } else if constexpr (std::is_same_v<T, lang::GenerateIfDecl>) {
          RwExpr(n.cond, u);
          for (auto& sub : n.then_items) {
            RewriteUnitScopeItem(sub, u);
          }
          for (auto& sub : n.else_items) {
            RewriteUnitScopeItem(sub, u);
          }
        } else if constexpr (std::is_same_v<T, lang::GenerateForDecl>) {
          RwExpr(n.init_expr, u);
          RwExpr(n.cond_expr, u);
          RwExpr(n.step_expr, u);
          for (auto& sub : n.body_items) {
            RewriteUnitScopeItem(sub, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ProcessDecl>) {
          RwStmt(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::SubprogramDecl>) {
          RewriteSubprogramDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::DpiImportDecl>) {
          RewriteUnitScopeType(n.return_type, u);
          for (auto& a : n.args) {
            RewriteSubprogramArg(a, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ClockingDecl>) {
          RewriteEventControl(n.event, u);
          for (auto& sig : n.signals) {
            RwExpr(sig.target_expr, u);
          }
        } else if constexpr (std::is_same_v<T, lang::ClassDecl>) {
          RewriteClassDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::ConstraintDecl>) {
          RewriteConstraintDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::CovergroupDecl>) {
          RewriteCovergroupDecl(n, u);
        } else if constexpr (std::is_same_v<T, lang::SvaNamedDecl>) {
          for (auto& lv : n.local_vars) {
            RewriteVarDecl(lv, u);
          }
          RewriteSvaPropertyExpr(n.body, u);
        } else if constexpr (std::is_same_v<T, lang::ConcurrentAssertDecl>) {
          RewriteSvaPropertyExpr(n.prop, u);
          RwStmt(n.pass_stmt, u);
          RwStmt(n.fail_stmt, u);
        } else if constexpr (std::is_same_v<T, lang::SpecifyBlockDecl>) {
          for (auto& sp : n.specparams) {
            RwExpr(sp.value_expr, u);
          }
          for (auto& tc : n.timing_checks) {
            RwExpr(tc.limit1, u);
            RwExpr(tc.limit2, u);
          }
        }
      },
      item.node);
}

}  // namespace svpp::frontend::detail
