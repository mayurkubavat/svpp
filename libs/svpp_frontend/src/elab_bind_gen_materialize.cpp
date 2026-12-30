/**
 * @file elab_bind_gen_materialize.cpp
 * @brief Generate-nested `bind` materialization and cross-branch `defparam` hoisting (IEEE 1800
 * §23.10/§23.11).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <unordered_set>
#include <utility>

#include "config_libmap.hpp"
#include "elab_bind_gen.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::frontend::detail {

namespace {

using IntEnv = std::unordered_map<std::string, int64_t>;

std::optional<int64_t> EvalGenConstI64(const lang::Expr* e, const IntEnv& env) {
  if (e == nullptr) {
    return std::nullopt;
  }
  return std::visit(
      [&](const auto& node) -> std::optional<int64_t> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IntLiteralExpr>) {
          if (auto lv = Logic4::ParseSvLiteral(node.raw); lv.has_value()) {
            if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
              return static_cast<int64_t>(*u);
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.package_scope.empty() && node.scope_chain.empty()) {
            if (const auto it = env.find(node.name); it != env.end()) {
              return it->second;
            }
          }
          return std::nullopt;
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          const auto v = EvalGenConstI64(node.operand.get(), env);
          if (!v.has_value()) {
            return std::nullopt;
          }
          switch (node.op) {
            case lang::UnaryOp::kPlus:
              return v;
            case lang::UnaryOp::kMinus:
              return static_cast<int64_t>(0ULL - static_cast<uint64_t>(*v));
            case lang::UnaryOp::kBitNot:
              return static_cast<int64_t>(~static_cast<uint64_t>(*v));
            case lang::UnaryOp::kLogNot:
              return (*v == 0) ? 1 : 0;
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          const auto lhs = EvalGenConstI64(node.lhs.get(), env);
          const auto rhs = EvalGenConstI64(node.rhs.get(), env);
          if (!lhs.has_value() || !rhs.has_value()) {
            return std::nullopt;
          }
          const int64_t a = *lhs;
          const int64_t b = *rhs;
          const auto ua = static_cast<uint64_t>(a);
          const auto ub = static_cast<uint64_t>(b);
          switch (node.op) {
            case lang::BinaryOp::kAdd:
              return static_cast<int64_t>(ua + ub);
            case lang::BinaryOp::kSub:
              return static_cast<int64_t>(ua - ub);
            case lang::BinaryOp::kMul:
              return static_cast<int64_t>(ua * ub);
            case lang::BinaryOp::kDiv:
              if (b == 0) {
                return std::nullopt;
              }
              if (a == std::numeric_limits<int64_t>::min() && b == -1) {
                return a;
              }
              return a / b;
            case lang::BinaryOp::kMod:
              if (b == 0) {
                return std::nullopt;
              }
              if (a == std::numeric_limits<int64_t>::min() && b == -1) {
                return 0;
              }
              return a % b;
            case lang::BinaryOp::kBitAnd:
              return static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
            case lang::BinaryOp::kBitOr:
              return static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
            case lang::BinaryOp::kBitXor:
              return static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
            case lang::BinaryOp::kLogAnd:
              return (a != 0 && b != 0) ? 1 : 0;
            case lang::BinaryOp::kLogOr:
              return (a != 0 || b != 0) ? 1 : 0;
            case lang::BinaryOp::kEq:
            case lang::BinaryOp::kCaseEq:
              return (a == b) ? 1 : 0;
            case lang::BinaryOp::kNeq:
            case lang::BinaryOp::kCaseNeq:
              return (a != b) ? 1 : 0;
            case lang::BinaryOp::kLt:
              return (a < b) ? 1 : 0;
            case lang::BinaryOp::kLe:
              return (a <= b) ? 1 : 0;
            case lang::BinaryOp::kGt:
              return (a > b) ? 1 : 0;
            case lang::BinaryOp::kGe:
              return (a >= b) ? 1 : 0;
            case lang::BinaryOp::kShl:
            case lang::BinaryOp::kAShl:
              if (b < 0) {
                return std::nullopt;
              }
              return (b < 64) ? std::optional<int64_t>(static_cast<int64_t>(ua << ub))
                              : std::optional<int64_t>(0);
            case lang::BinaryOp::kShr:
              if (b < 0) {
                return std::nullopt;
              }
              return (b < 64) ? std::optional<int64_t>(static_cast<int64_t>(ua >> ub))
                              : std::optional<int64_t>(0);
            case lang::BinaryOp::kAShr: {
              if (b < 0) {
                return std::nullopt;
              }
              if (b >= 64) {
                return std::optional<int64_t>(a < 0 ? -1 : 0);
              }
              if (ub == 0u) {
                return std::optional<int64_t>(a);
              }
              const uint64_t shifted = ua >> ub;
              const uint64_t res = (a < 0) ? (shifted | (~uint64_t{0} << (64u - ub))) : shifted;
              return std::optional<int64_t>(static_cast<int64_t>(res));
            }
            default:
              return std::nullopt;
          }
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          const auto c = EvalGenConstI64(node.cond.get(), env);
          if (!c.has_value()) {
            return std::nullopt;
          }
          return (*c != 0) ? EvalGenConstI64(node.then_expr.get(), env)
                           : EvalGenConstI64(node.else_expr.get(), env);
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          if (node.callee != nullptr && node.args.size() == 1u) {
            if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
                cid != nullptr && cid->name == "$clog2") {
              const auto v = EvalGenConstI64(node.args[0].get(), env);
              if (!v.has_value() || *v < 0) {
                return std::nullopt;
              }
              if (*v <= 1) {
                return 0;
              }
              uint64_t rem = static_cast<uint64_t>(*v) - 1u;
              int64_t bits = 0;
              while (rem > 0u) {
                rem >>= 1u;
                ++bits;
              }
              return bits;
            }
          }
          return std::nullopt;
        } else {
          return std::nullopt;
        }
      },
      e->node);
}

std::optional<int64_t> EvalBracketIndexText(std::string_view text, const IntEnv& env) {
  text = svpp::base::TrimAscii(text);
  if (text.empty()) {
    return std::nullopt;
  }
  // Handle simple `lhs + rhs` / `lhs - rhs` / `lhs * rhs` / identifier / integer literal.
  for (const char op : {'+', '-'}) {
    const size_t pos = text.rfind(op);
    if (pos != std::string_view::npos && pos > 0u) {
      const auto l = EvalBracketIndexText(text.substr(0, pos), env);
      const auto r = EvalBracketIndexText(text.substr(pos + 1u), env);
      if (l.has_value() && r.has_value()) {
        return (op == '+') ? (*l + *r) : (*l - *r);
      }
    }
  }
  if (const size_t pos = text.rfind('*'); pos != std::string_view::npos && pos > 0u) {
    const auto l = EvalBracketIndexText(text.substr(0, pos), env);
    const auto r = EvalBracketIndexText(text.substr(pos + 1u), env);
    if (l.has_value() && r.has_value()) {
      return (*l) * (*r);
    }
  }
  if (const auto it = env.find(std::string(text)); it != env.end()) {
    return it->second;
  }
  char* endp = nullptr;
  const std::string s(text);
  const long long v = std::strtoll(s.c_str(), &endp, 10);
  if (endp != nullptr && *endp == '\0') {
    return static_cast<int64_t>(v);
  }
  return std::nullopt;
}

std::string EvalTargetScopeBrackets(std::string_view raw, const IntEnv& env) {
  std::string out;
  out.reserve(raw.size());
  size_t i = 0u;
  while (i < raw.size()) {
    if (raw[i] == '[') {
      const size_t close = raw.find(']', i + 1u);
      if (close != std::string_view::npos) {
        const std::string_view inner = raw.substr(i + 1u, close - (i + 1u));
        out.push_back('[');
        if (const auto val = EvalBracketIndexText(inner, env); val.has_value()) {
          out += std::to_string(*val);
        } else {
          out.append(inner);
        }
        out.push_back(']');
        i = close + 1u;
        continue;
      }
    }
    out.push_back(raw[i++]);
  }
  return out;
}

void CollectInstPathsAndMods(const lang::ElaboratedInstance& inst,
                             std::unordered_set<std::string>& inst_paths,
                             std::unordered_map<std::string, const lang::ElaboratedInstance*>& by_p,
                             std::vector<const lang::ElaboratedInstance*>& all_insts) {
  inst_paths.insert(inst.full_path);
  by_p.emplace(inst.full_path, &inst);
  all_insts.push_back(&inst);
  for (const lang::ElaboratedInstance& ch : inst.children) {
    CollectInstPathsAndMods(ch, inst_paths, by_p, all_insts);
  }
}

void FillInstanceIntEnv(const lang::ElaboratedInstance& inst, const lang::ElaboratedDesign& elab,
                        IntEnv& env) {
  if (const lang::UnitScopeTables* us = inst.UnitScope(); us != nullptr) {
    for (const auto& [k, v] : us->enum_constants) {
      if (auto u = v.Resize(64u, v.IsSigned()).ToU64(); u.has_value()) {
        env.insert_or_assign(k, static_cast<int64_t>(*u));
      }
    }
    for (const auto& [k, cv] : us->params) {
      if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
        if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
          env.insert_or_assign(k, static_cast<int64_t>(*u));
        }
      }
    }
  } else {
    for (const auto& [k, v] : elab.unit_enums) {
      if (auto u = v.Resize(64u, v.IsSigned()).ToU64(); u.has_value()) {
        env.insert_or_assign(k, static_cast<int64_t>(*u));
      }
    }
  }
  for (const auto& [k, v] : inst.EnumConstants()) {
    if (auto u = v.Resize(64u, v.IsSigned()).ToU64(); u.has_value()) {
      env.insert_or_assign(k, static_cast<int64_t>(*u));
    }
  }
  for (const auto& [k, cv] : inst.Params()) {
    if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      if (auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
        env.insert_or_assign(k, static_cast<int64_t>(*u));
      }
    }
  }
}

void ApplyStepLocalParams(const StashedGenerateBinds::GenStep& step, IntEnv& env,
                          IntEnv& gen_locals) {
  for (const auto& lp : step.local_params) {
    if (const auto val = EvalGenConstI64(lp.init_expr.get(), env); val.has_value()) {
      env.insert_or_assign(lp.name, *val);
      gen_locals.insert_or_assign(lp.name, *val);
    }
  }
}

bool UnitAlreadyHasBind(const lang::CompilationUnit& cu, const lang::BindDecl& cand) {
  for (const lang::ModuleItem& ui : cu.unit_items) {
    if (const auto* bd = std::get_if<lang::BindDecl>(&ui.node); bd != nullptr) {
      if (bd->target_scope == cand.target_scope && bd->inst.module_type == cand.inst.module_type &&
          bd->inst.inst_name == cand.inst.inst_name &&
          bd->target_instances == cand.target_instances) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool MaterializeGenerateNestedBinds(const lang::ElaboratedDesign& elab,
                                    const StashedGenerateBinds& stashed,
                                    lang::CompilationUnit& cu) {
  if (stashed.Empty()) {
    return false;
  }
  std::unordered_set<std::string> inst_paths;
  std::unordered_map<std::string, const lang::ElaboratedInstance*> inst_by_path;
  std::vector<const lang::ElaboratedInstance*> all_insts;
  for (const lang::ElaboratedInstance& root : elab.roots) {
    CollectInstPathsAndMods(root, inst_paths, inst_by_path, all_insts);
  }
  std::unordered_set<std::string> known_modules;
  for (const lang::ModuleDecl& m : cu.modules) {
    known_modules.insert(m.name);
    known_modules.insert(std::string(StripLibMangle(m.name)));
  }

  bool added_any = false;
  for (const lang::ElaboratedInstance* inst : all_insts) {
    const std::string_view logical_mod = StripLibMangle(inst->module_name);
    for (const StashedGenerateBinds::Entry& entry : stashed.entries) {
      if (entry.owner_module_name != inst->module_name &&
          StripLibMangle(entry.owner_module_name) != logical_mod) {
        continue;
      }
      IntEnv base_env;
      FillInstanceIntEnv(*inst, elab, base_env);
      IntEnv genvars;

      auto eval_chain = [&](auto&& self, size_t step_idx, const std::string& gen_prefix,
                            const IntEnv& cur_env, const IntEnv& cur_genvars) -> void {
        if (step_idx >= entry.gen_chain.size()) {
          // Resolve `target_scope` and substitute genvars into `#(...)` and port connections.
          const std::string eval_target =
              EvalTargetScopeBrackets(entry.bind_decl.target_scope, cur_env);
          const bool is_mod_target = eval_target.find('.') == std::string::npos &&
                                     eval_target.find('[') == std::string::npos &&
                                     known_modules.contains(eval_target);

          std::string resolved_target = eval_target;
          if (!is_mod_target) {
            const std::string gen_rel_path =
                gen_prefix.empty()
                    ? fmt::format("{}.{}", inst->full_path, eval_target)
                    : fmt::format("{}.{}.{}", inst->full_path, gen_prefix, eval_target);
            const std::string inst_rel_path = fmt::format("{}.{}", inst->full_path, eval_target);
            if (inst_paths.contains(eval_target)) {
              resolved_target = eval_target;
            } else if (!gen_prefix.empty() && inst_paths.contains(gen_rel_path)) {
              resolved_target = gen_rel_path;
            } else if (inst_paths.contains(inst_rel_path)) {
              resolved_target = inst_rel_path;
            } else {
              resolved_target = gen_rel_path;
            }
          }

          // IEEE 1800-2023 §23.11: identifiers in `bind` parameter overrides and port connections
          // resolve in the target scope first; unconditionally exclude target-scope declarations.
          IntEnv param_subst = cur_env;
          IntEnv port_subst = cur_env;
          auto erase_target_inst_names = [&](const lang::ElaboratedInstance& tgt) {
            for (const auto& [tp_name, _] : tgt.Params()) {
              param_subst.erase(tp_name);
              port_subst.erase(tp_name);
            }
            for (const auto& [ec_name, _] : tgt.EnumConstants()) {
              param_subst.erase(ec_name);
              port_subst.erase(ec_name);
            }
            for (const auto& p : tgt.Body().ports) {
              port_subst.erase(p.name);
            }
            for (const auto& s : tgt.Body().signals) {
              port_subst.erase(s.name);
            }
          };
          if (const auto tit = inst_by_path.find(resolved_target); tit != inst_by_path.end()) {
            erase_target_inst_names(*tit->second);
          } else if (is_mod_target) {
            for (const lang::ElaboratedInstance* ti : all_insts) {
              if (ti->module_name == resolved_target ||
                  StripLibMangle(ti->module_name) == resolved_target) {
                erase_target_inst_names(*ti);
              }
            }
            for (const lang::ModuleDecl& m : cu.modules) {
              if (m.name == resolved_target || StripLibMangle(m.name) == resolved_target) {
                for (const auto& p : m.params) {
                  param_subst.erase(p.name);
                  port_subst.erase(p.name);
                }
                for (const auto& pt : m.ports) {
                  port_subst.erase(pt.name);
                }
                for (const auto& it : m.items) {
                  if (const auto* pd = std::get_if<lang::ParamDecl>(&it.node); pd != nullptr) {
                    param_subst.erase(pd->name);
                    port_subst.erase(pd->name);
                  } else if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd != nullptr) {
                    port_subst.erase(vd->name);
                  }
                }
                break;
              }
            }
          }

          lang::BindDecl concrete;
          concrete.target_scope = resolved_target;
          concrete.loc = entry.bind_decl.loc;
          for (const std::string& filt : entry.bind_decl.target_instances) {
            const std::string ef = EvalTargetScopeBrackets(filt, cur_env);
            const std::string gen_filt = fmt::format("{}.{}.{}", inst->full_path, gen_prefix, ef);
            if (!gen_prefix.empty() && ef.find('.') == std::string::npos &&
                inst_paths.contains(gen_filt)) {
              concrete.target_instances.push_back(gen_filt);
            } else {
              concrete.target_instances.push_back(ef);
            }
          }
          concrete.inst.module_type = entry.bind_decl.inst.module_type;
          concrete.inst.inst_name = entry.bind_decl.inst.inst_name;
          concrete.inst.loc = entry.bind_decl.inst.loc;
          if (entry.bind_decl.inst.array_range.has_value()) {
            concrete.inst.array_range =
                CloneRangeDim(*entry.bind_decl.inst.array_range, &param_subst);
          }
          for (const auto& ov : entry.bind_decl.inst.param_overrides) {
            concrete.inst.param_overrides.push_back(CloneNamedConn(ov, &param_subst));
          }
          for (const auto& pc : entry.bind_decl.inst.port_conns) {
            concrete.inst.port_conns.push_back(CloneNamedConn(pc, &port_subst));
          }

          if (!UnitAlreadyHasBind(cu, concrete)) {
            const SourceLoc loc = concrete.loc;
            cu.unit_items.push_back(lang::ModuleItem{.node = std::move(concrete), .loc = loc});
            added_any = true;
          }
          return;
        }

        const StashedGenerateBinds::GenStep& step = entry.gen_chain[step_idx];
        if (!step.is_for) {
          const auto cond = EvalGenConstI64(step.cond.get(), cur_env);
          if (!cond.has_value()) {
            return;
          }
          const bool take_then = (*cond != 0);
          if (take_then == step.is_else) {
            return;
          }
          const std::string& lbl = step.label;
          const std::string next_pfx =
              lbl.empty() ? gen_prefix
                          : (gen_prefix.empty() ? lbl : fmt::format("{}.{}", gen_prefix, lbl));
          IntEnv next_env = cur_env;
          IntEnv next_gv = cur_genvars;
          ApplyStepLocalParams(step, next_env, next_gv);
          self(self, step_idx + 1u, next_pfx, next_env, next_gv);
          return;
        }

        const auto init_v = EvalGenConstI64(step.init_expr.get(), cur_env);
        if (!init_v.has_value()) {
          return;
        }
        int64_t cur = *init_v;
        for (uint32_t iter = 0u; iter < 4096u; ++iter) {
          IntEnv next_env = cur_env;
          IntEnv next_gv = cur_genvars;
          next_env.insert_or_assign(step.var_name, cur);
          next_gv.insert_or_assign(step.var_name, cur);
          const auto cond = EvalGenConstI64(step.cond.get(), next_env);
          if (!cond.has_value() || *cond == 0) {
            break;
          }
          ApplyStepLocalParams(step, next_env, next_gv);
          const std::string lbl = step.label.empty() ? fmt::format("genblk[{}]", cur)
                                                     : fmt::format("{}[{}]", step.label, cur);
          const std::string next_pfx =
              gen_prefix.empty() ? lbl : fmt::format("{}.{}", gen_prefix, lbl);
          self(self, step_idx + 1u, next_pfx, next_env, next_gv);

          if (step.step_expr != nullptr) {
            if (const auto* u = std::get_if<lang::UnaryExpr>(&step.step_expr->node);
                u != nullptr &&
                (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc)) {
              ++cur;
            } else if (const auto* u2 = std::get_if<lang::UnaryExpr>(&step.step_expr->node);
                       u2 != nullptr &&
                       (u2->op == lang::UnaryOp::kPostDec || u2->op == lang::UnaryOp::kPreDec)) {
              --cur;
            } else {
              const auto next_val = EvalGenConstI64(step.step_expr.get(), next_env);
              if (!next_val.has_value()) {
                break;
              }
              cur = *next_val;
            }
          } else {
            break;
          }
        }
      };

      eval_chain(eval_chain, 0u, {}, base_env, genvars);
    }
  }
  return added_any;
}

bool HoistCrossBranchDefparams(const lang::ElaboratedDesign& elab, lang::CompilationUnit& cu) {
  if (elab.roots.empty()) {
    return false;
  }
  std::unordered_set<std::string> root_names;
  for (const lang::ElaboratedInstance& r : elab.roots) {
    root_names.insert(r.inst_name);
  }
  std::unordered_map<std::string, const lang::ElaboratedInstance*> by_path;
  std::unordered_set<std::string> inst_paths;
  std::vector<const lang::ElaboratedInstance*> all_insts;
  for (const lang::ElaboratedInstance& r : elab.roots) {
    CollectInstPathsAndMods(r, inst_paths, by_path, all_insts);
  }

  // Find rooted defparams declared inside non-root instances (or inside generate blocks) whose
  // target instance does not yet hold the defparam value.
  std::vector<lang::DefparamOverride> to_hoist;
  for (const lang::ElaboratedInstance* inst : all_insts) {
    if (inst->canonical_body == nullptr || inst->canonical_body->defparams.empty()) {
      continue;
    }
    const bool is_root = root_names.contains(inst->full_path);
    for (const lang::CanonicalDefparam& dp : inst->canonical_body->defparams) {
      if (is_root && dp.gen_prefix.empty()) {
        continue;
      }
      const size_t last_dot = dp.target_path.rfind('.');
      if (last_dot == std::string::npos || last_dot + 1u >= dp.target_path.size()) {
        continue;
      }
      const std::string target_inst = dp.target_path.substr(0, last_dot);
      const std::string param_name = dp.target_path.substr(last_dot + 1u);
      const size_t first_dot = target_inst.find('.');
      const std::string first_seg =
          (first_dot == std::string::npos) ? target_inst : target_inst.substr(0, first_dot);
      if (!root_names.contains(first_seg)) {
        continue;
      }
      const auto tit = by_path.find(target_inst);
      if (tit == by_path.end()) {
        continue;
      }
      const auto* desired_lv = std::get_if<Logic4>(&dp.value);
      if (desired_lv == nullptr) {
        continue;
      }
      const auto desired_u = desired_lv->Resize(64u, desired_lv->IsSigned()).ToU64();
      if (!desired_u.has_value()) {
        continue;
      }
      bool already_matches = false;
      if (const lang::ConstValue* pv = tit->second->FindParam(param_name); pv != nullptr) {
        if (const auto* cur_lv = std::get_if<Logic4>(pv); cur_lv != nullptr) {
          if (const auto cur_u = cur_lv->Resize(64u, cur_lv->IsSigned()).ToU64();
              cur_u.has_value() && *cur_u == *desired_u) {
            already_matches = true;
          }
        }
      }
      if (already_matches) {
        continue;
      }
      const auto signed_val = static_cast<int64_t>(*desired_u);
      lang::ExprPtr lit_expr;
      if (signed_val < 0) {
        lit_expr = std::make_unique<lang::Expr>(lang::Expr{
            .node =
                lang::UnaryExpr{
                    .op = lang::UnaryOp::kMinus,
                    .operand = std::make_unique<lang::Expr>(
                        lang::Expr{.node = lang::IntLiteralExpr{.raw = std::to_string(-signed_val)},
                                   .loc = dp.loc})},
            .loc = dp.loc,
        });
      } else {
        lit_expr = std::make_unique<lang::Expr>(lang::Expr{
            .node = lang::IntLiteralExpr{.raw = std::to_string(signed_val)},
            .loc = dp.loc,
        });
      }
      to_hoist.push_back(lang::DefparamOverride{
          .target_path = dp.target_path,
          .value = std::move(lit_expr),
          .loc = dp.loc,
      });
    }
  }

  if (to_hoist.empty()) {
    return false;
  }
  bool hoisted_any = false;
  for (auto& ov : to_hoist) {
    std::string target_root = elab.roots.front().module_name;
    const size_t dot = ov.target_path.find('.');
    if (dot != std::string::npos && dot > 0u) {
      const std::string_view first = std::string_view(ov.target_path).substr(0, dot);
      for (const lang::ElaboratedInstance& root : elab.roots) {
        if (root.inst_name == first || root.module_name == first) {
          target_root = root.module_name;
          break;
        }
      }
    }
    for (lang::ModuleDecl& mod : cu.modules) {
      if (mod.name == target_root) {
        lang::DefparamDecl decl;
        decl.loc = ov.loc;
        const SourceLoc loc = decl.loc;
        decl.overrides.push_back(std::move(ov));
        mod.items.push_back(lang::ModuleItem{.node = std::move(decl), .loc = loc});
        hoisted_any = true;
        break;
      }
    }
  }
  return hoisted_any;
}

}  // namespace svpp::frontend::detail
