/**
 * @file lower_uvm_class.cpp
 * @brief Parameterized class mangling, specialization overrides, base resolution, and static field
 * initialization.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

bool IsExplicitIntegralParamType(const lang::DataType& dt) noexcept {
  return dt.kind == lang::BaseTypeKind::kByte || dt.kind == lang::BaseTypeKind::kBit ||
         dt.kind == lang::BaseTypeKind::kInt || dt.kind == lang::BaseTypeKind::kInteger ||
         dt.kind == lang::BaseTypeKind::kShortint || dt.kind == lang::BaseTypeKind::kLongint ||
         (dt.kind == lang::BaseTypeKind::kLogic && !dt.packed_dims.empty());
}

}  // namespace

std::string Lowerer::ResolveClassSpecMangledName(std::string_view base_name,
                                                 const std::vector<lang::ClassParamArg>& ast_args,
                                                 std::optional<size_t> sidx) const {
  // Look up base ClassDecl if available so we know parameter kinds.
  const lang::ClassDecl* base_cls = nullptr;
  if (const auto bit = design_.class_by_name.find(std::string(base_name));
      bit != design_.class_by_name.end() && bit->second.Index() < class_ast_by_id_.size()) {
    base_cls = class_ast_by_id_[bit->second.Index()];
  }

  std::vector<lang::ClassSpecArg> resolved;
  resolved.reserve(ast_args.size());
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ClassParamArg& arg = ast_args[ai];
    lang::ClassSpecArg sa;
    sa.param_name = arg.param_name;

    const lang::ParamDecl* pdecl = nullptr;
    if (base_cls != nullptr) {
      if (!arg.param_name.empty()) {
        for (const lang::ParamDecl& p : base_cls->params) {
          if (p.name == arg.param_name) {
            pdecl = &p;
            break;
          }
        }
      } else if (ai < base_cls->params.size()) {
        pdecl = &base_cls->params[ai];
      }
    }

    if (arg.is_type && arg.type_val != nullptr) {
      sa.is_type = true;
      sa.type_val = ResolveAstTypeQuick(*arg.type_val, sidx);
    } else if (arg.expr_val != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node); id != nullptr) {
        bool handled = false;
        if (id->package_scope.empty() && id->scope_chain.empty()) {
          ClassId walk = current_class_;
          for (uint32_t d = 0u;
               d < 32u && walk.IsValid() && walk.Index() < class_param_envs_.size(); ++d) {
            const ClassParamEnv& cpenv = class_param_envs_[walk.Index()];
            if (const auto sit = cpenv.str_params.find(id->name); sit != cpenv.str_params.end()) {
              sa.is_string = true;
              sa.string_val = sit->second;
              handled = true;
              break;
            }
            if (const auto vit = cpenv.val_params.find(id->name); vit != cpenv.val_params.end()) {
              sa.value_val = vit->second;
              handled = true;
              break;
            }
            if (const auto tit = cpenv.type_params.find(id->name); tit != cpenv.type_params.end()) {
              sa.is_type = true;
              sa.type_val = tit->second;
              handled = true;
              break;
            }
            if (const auto tdit = cpenv.typedefs.find(id->name); tdit != cpenv.typedefs.end()) {
              sa.is_type = true;
              sa.type_val = tdit->second;
              handled = true;
              break;
            }
            walk = (walk.Index() < design_.classes.size())
                       ? design_.classes[walk.Index()].base_class
                       : ClassId::Invalid();
          }
        }
        if (!handled) {
          const bool looks_type = (pdecl != nullptr && pdecl->is_type_param) ||
                                  design_.class_by_name.contains(id->name);
          if (!looks_type) {
            if (auto sv = EvalStaticString(*arg.expr_val, sidx.value_or(scopes_.size()));
                sv.has_value()) {
              sa.is_string = true;
              sa.string_val = std::move(*sv);
              handled = true;
            } else if (auto iv = EvalStaticI64(*arg.expr_val, sidx.value_or(scopes_.size()));
                       iv.has_value()) {
              sa.value_val = Logic4::FromI64(32, *iv, true);
              handled = true;
            }
          }
          if (!handled) {
            lang::DataType ndt;
            ndt.kind = lang::BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            ndt.package_name = id->package_scope;
            sa.is_type = true;
            sa.type_val = ResolveAstTypeQuick(ndt, sidx);
          }
        }
      } else if (auto sv = EvalStaticString(*arg.expr_val, sidx.value_or(scopes_.size()));
                 sv.has_value()) {
        sa.is_string = true;
        sa.string_val = std::move(*sv);
      } else if (auto iv = EvalStaticI64(*arg.expr_val, sidx.value_or(scopes_.size()));
                 iv.has_value()) {
        sa.value_val = Logic4::FromI64(32, *iv, true);
      }
    }
    resolved.push_back(std::move(sa));
  }
  std::string raw = lang::FormatClassSpecMangledName(base_name, resolved);
  if (base_cls == nullptr || base_cls->params.empty()) {
    return raw;
  }

  // Canonicalize parameter list in declaration order, filling omitted default parameters
  // (including dependent type parameters like `type RSP = REQ`, IEEE 1800-2023 §8.25).
  std::vector<std::optional<lang::ClassSpecArg>> slots(base_cls->params.size());
  for (size_t ai = 0; ai < resolved.size(); ++ai) {
    size_t target_idx = base_cls->params.size();
    if (!resolved[ai].param_name.empty()) {
      for (size_t pi = 0; pi < base_cls->params.size(); ++pi) {
        if (base_cls->params[pi].name == resolved[ai].param_name) {
          target_idx = pi;
          break;
        }
      }
    } else if (ai < base_cls->params.size()) {
      target_idx = ai;
    }
    if (target_idx < slots.size()) {
      lang::ClassSpecArg norm = resolved[ai];
      norm.param_name.clear();
      if (norm.is_type && !norm.type_val.type_name.empty()) {
        if (const auto cit = design_.class_by_name.find(norm.type_val.type_name);
            cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
          norm.type_val.type_name = design_.classes[cit->second.Index()].name;
        }
      }
      slots[target_idx] = std::move(norm);
    }
  }

  ClassParamEnv local_penv;
  std::vector<lang::ClassSpecArg> canonical_args;
  canonical_args.reserve(base_cls->params.size());
  for (size_t pi = 0; pi < base_cls->params.size(); ++pi) {
    const lang::ParamDecl& p = base_cls->params[pi];
    lang::ClassSpecArg sa;
    if (slots[pi].has_value()) {
      sa = *slots[pi];
    } else if (p.is_type_param) {
      sa.is_type = true;
      if (p.type.kind == lang::BaseTypeKind::kNamed &&
          local_penv.type_params.contains(p.type.type_name)) {
        sa.type_val = local_penv.type_params.at(p.type.type_name);
      } else {
        sa.type_val = ResolveAstTypeQuick(p.type, sidx);
      }
    } else if (p.default_value != nullptr) {
      if (const auto* id = std::get_if<lang::IdentExpr>(&p.default_value->node);
          id != nullptr && local_penv.val_params.contains(id->name)) {
        sa.value_val = local_penv.val_params.at(id->name);
      } else if (const auto* id2 = std::get_if<lang::IdentExpr>(&p.default_value->node);
                 id2 != nullptr && local_penv.str_params.contains(id2->name)) {
        sa.is_string = true;
        sa.string_val = local_penv.str_params.at(id2->name);
      } else if (auto sv = EvalStaticString(*p.default_value, sidx.value_or(scopes_.size()));
                 sv.has_value()) {
        sa.is_string = true;
        sa.string_val = std::move(*sv);
      } else if (auto cv = EvalStaticLogic(*p.default_value, sidx.value_or(scopes_.size()));
                 cv.has_value()) {
        sa.value_val = *cv;
      }
    }
    if (sa.is_type && !sa.type_val.type_name.empty()) {
      if (const auto cit = design_.class_by_name.find(sa.type_val.type_name);
          cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
        sa.type_val.type_name = design_.classes[cit->second.Index()].name;
      }
    }
    if (p.is_type_param || sa.is_type) {
      local_penv.type_params.insert_or_assign(p.name, sa.type_val);
    } else if (sa.is_string) {
      local_penv.str_params.insert_or_assign(p.name, sa.string_val);
    } else {
      local_penv.val_params.insert_or_assign(p.name, sa.value_val);
    }
    canonical_args.push_back(std::move(sa));
  }
  std::string canonical = lang::FormatClassSpecMangledName(base_name, canonical_args);
  if (design_.class_by_name.contains(canonical)) {
    return canonical;
  }
  if (design_.class_by_name.contains(raw)) {
    return raw;
  }
  return canonical;
}

void Lowerer::ApplyClassSpecOverrides(ClassId cid, const lang::ClassDecl& cls,
                                      const lang::ClassSpecialization& spec) {
  const ClassId saved = current_class_;
  current_class_ = cid;
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  std::vector<const lang::ClassSpecArg*> override_by_param(cls.params.size(), nullptr);
  for (size_t ai = 0; ai < spec.args.size(); ++ai) {
    const lang::ClassSpecArg& a = spec.args[ai];
    size_t target_idx = cls.params.size();
    if (!a.param_name.empty()) {
      for (size_t pi = 0; pi < cls.params.size(); ++pi) {
        if (cls.params[pi].name == a.param_name) {
          target_idx = pi;
          break;
        }
      }
    } else if (ai < cls.params.size()) {
      target_idx = ai;
    }
    if (target_idx < cls.params.size()) {
      override_by_param[target_idx] = &a;
    }
  }
  // Apply overrides and defaulted parameters in declaration order so dependent widths
  // (e.g. `class C #(int W = 8, logic [W-1:0] MASK = 0)`) coerce against the final `W`.
  for (size_t i = 0; i < cls.params.size(); ++i) {
    const lang::ParamDecl& p = cls.params[i];
    const bool is_real_t =
        !p.is_type_param &&
        (p.type.kind == lang::BaseTypeKind::kReal ||
         (p.type.kind == lang::BaseTypeKind::kNamed &&
          ResolveAstTypeQuick(p.type, std::nullopt).kind == lang::BaseTypeKind::kReal));
    if (const lang::ClassSpecArg* a = override_by_param[i]; a != nullptr) {
      if (p.is_type_param || a->is_type) {
        lang::ResolvedType tv = a->type_val;
        if (!tv.type_name.empty()) {
          if (const auto cit = design_.class_by_name.find(tv.type_name);
              cit != design_.class_by_name.end() && cit->second.Index() < design_.classes.size()) {
            tv.type_name = design_.classes[cit->second.Index()].name;
          }
        }
        penv.type_params.insert_or_assign(p.name, std::move(tv));
      } else if (a->is_string) {
        penv.str_params.insert_or_assign(p.name, a->string_val);
      } else if (is_real_t) {
        if (const auto u = a->value_val.Resize(64u, a->value_val.IsSigned()).ToU64()) {
          penv.real_params.insert_or_assign(
              p.name, a->value_val.IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                              : static_cast<double>(*u));
        }
      } else {
        penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, a->value_val));
      }
      continue;
    }
    if (p.is_type_param) {
      penv.type_params.insert_or_assign(p.name, ResolveAstTypeQuick(p.type, std::nullopt));
    } else if (p.default_value != nullptr) {
      if (is_real_t) {
        if (auto rv = EvalStaticReal(*p.default_value, scopes_.size()); rv.has_value()) {
          penv.real_params.insert_or_assign(p.name, *rv);
        }
      } else if (p.type.kind == lang::BaseTypeKind::kString) {
        if (auto sv = EvalStaticString(*p.default_value, scopes_.size()); sv.has_value()) {
          penv.str_params.insert_or_assign(p.name, std::move(*sv));
        }
      } else if (auto sv = EvalStaticString(*p.default_value, scopes_.size()); sv.has_value()) {
        if (IsExplicitIntegralParamType(p.type)) {
          const lang::ResolvedType prt = ResolveAstTypeQuick(p.type, std::nullopt);
          penv.val_params.insert_or_assign(
              p.name, PackStringLiteralToLogic4(*sv, prt.width, prt.is_signed));
        } else {
          penv.str_params.insert_or_assign(p.name, std::move(*sv));
        }
      } else if (auto cv = EvalStaticLogic(*p.default_value, scopes_.size()); cv.has_value()) {
        penv.val_params.insert_or_assign(p.name, CoerceClassParamLogic(p.type, *cv));
      } else if (auto rv = EvalStaticReal(*p.default_value, scopes_.size()); rv.has_value()) {
        penv.real_params.insert_or_assign(p.name, *rv);
      }
    }
  }
  current_class_ = saved;
}

void Lowerer::PopulateClassLocalParamsAndTypedefs(ClassId cid, const lang::ClassDecl& cls) {
  const ClassId saved = current_class_;
  current_class_ = cid;
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});
  const size_t eval_sidx = scopes_.size();
  auto register_enum_members = [&](const lang::DataType& dt) {
    if (dt.kind != lang::BaseTypeKind::kEnum) {
      return;
    }
    int64_t next_v = 0;
    uint32_t ew = 32u;
    bool esigned = true;
    if (dt.enum_base != nullptr) {
      const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, std::nullopt);
      if (brt.width > 0u) {
        ew = brt.width;
        esigned = brt.is_signed;
      }
    }
    for (const lang::EnumMemberDecl& em : dt.enum_members) {
      if (em.value != nullptr) {
        if (auto cv = EvalStaticLogic(*em.value, eval_sidx); cv.has_value()) {
          if (auto u = cv->Resize(64, cv->IsSigned()).ToU64(); u.has_value()) {
            next_v = static_cast<int64_t>(*u);
          }
        }
      }
      class_param_envs_[cid.Index()].val_params.insert_or_assign(
          em.name, Logic4::FromI64(ew, next_v, esigned));
      ++next_v;
    }
  };
  auto eval_array_local_param = [&](const lang::ParamDecl& lp) {
    const lang::RangeDim& dim = lp.unpacked_dims[0];
    int64_t left = 0;
    int64_t right = -1;
    if (dim.kind == lang::RangeDim::Kind::kSize && dim.msb != nullptr) {
      auto sz = EvalStaticI64(*dim.msb, eval_sidx);
      if (!sz.has_value() || *sz <= 0 || *sz > 4096) {
        return;
      }
      left = 0;
      right = *sz - 1;
    } else if (dim.kind == lang::RangeDim::Kind::kRange && dim.msb != nullptr &&
               dim.lsb != nullptr) {
      auto hi = EvalStaticI64(*dim.msb, eval_sidx);
      auto lo = EvalStaticI64(*dim.lsb, eval_sidx);
      if (!hi.has_value() || !lo.has_value()) {
        return;
      }
      const uint64_t dist = (*hi >= *lo)
                                ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
      if (dist >= 4096u) {
        return;
      }
      left = *hi;
      right = *lo;
    } else {
      return;
    }
    const uint64_t span = (right >= left)
                              ? (static_cast<uint64_t>(right) - static_cast<uint64_t>(left))
                              : (static_cast<uint64_t>(left) - static_cast<uint64_t>(right));
    const auto count = static_cast<size_t>(span + 1u);
    const lang::ResolvedType ert = ResolveAstTypeQuick(lp.type, std::nullopt);
    const bool is_str = (ert.kind == lang::BaseTypeKind::kString);
    const bool is_real = (ert.kind == lang::BaseTypeKind::kReal);
    const uint32_t elem_w = (ert.width > 0u) ? ert.width : 32u;
    auto eval_elem = [&](const lang::Expr& ex) -> std::optional<lang::ConstValue> {
      if (is_str) {
        if (auto sv = EvalStaticString(ex, eval_sidx); sv.has_value()) {
          return lang::ConstValue(std::move(*sv));
        }
        return std::nullopt;
      }
      if (auto sv = EvalStaticString(ex, eval_sidx); sv.has_value()) {
        return is_real ? std::nullopt
                       : std::optional<lang::ConstValue>(
                             PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
      }
      if (is_real) {
        if (auto rv = EvalStaticReal(ex, eval_sidx); rv.has_value()) {
          return lang::ConstValue(*rv);
        }
        return std::nullopt;
      }
      if (auto cv = EvalStaticLogic(ex, eval_sidx); cv.has_value()) {
        Logic4 elem = cv->Resize(elem_w, cv->IsSigned());
        if (elem.IsSigned() != ert.is_signed) {
          elem = elem.Resize(elem_w, ert.is_signed);
        }
        if (!ert.four_state) {
          elem = elem.ToTwoState();
        }
        return lang::ConstValue(std::move(elem));
      }
      return std::nullopt;
    };
    const lang::ConstValue def_val =
        is_str ? lang::ConstValue(std::string{})
               : (is_real ? lang::ConstValue(0.0) : lang::ConstValue(DefaultInitForType(ert)));
    std::vector<lang::ConstValue> elems(count, def_val);
    bool ok = true;
    if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&lp.default_value->node);
        pat != nullptr) {
      const bool keyed = !pat->items.empty() && pat->items[0].key.has_value();
      if (keyed) {
        for (const lang::PatternItem& item : pat->items) {
          if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
            if (auto dv = eval_elem(*item.value); dv.has_value()) {
              std::ranges::fill(elems, *dv);
            } else {
              ok = false;
            }
          }
        }
        const bool asc = left <= right;
        for (const lang::PatternItem& item : pat->items) {
          if (!item.key.has_value() || *item.key == "default" || item.value == nullptr) {
            continue;
          }
          int64_t key = 0;
          const char* end = item.key->data() + item.key->size();
          const auto parsed = std::from_chars(item.key->data(), end, key);
          bool resolved_key = (parsed.ec == std::errc{} && parsed.ptr == end);
          if (!resolved_key && item.key_expr != nullptr) {
            if (auto kv = EvalStaticI64(*item.key_expr, eval_sidx); kv.has_value()) {
              key = *kv;
              resolved_key = true;
            }
          }
          if (!resolved_key) {
            continue;
          }
          if (asc ? (key < left || key > right) : (key > left || key < right)) {
            continue;
          }
          const auto slot = static_cast<size_t>(asc ? (key - left) : (left - key));
          if (auto ev = eval_elem(*item.value); ev.has_value() && slot < elems.size()) {
            elems[slot] = std::move(*ev);
          } else {
            ok = false;
          }
        }
      } else {
        size_t pos = 0u;
        for (const lang::PatternItem& item : pat->items) {
          if (item.value == nullptr) {
            continue;
          }
          if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
              item.is_replication && rep != nullptr && rep->count != nullptr) {
            auto rcnt = EvalStaticI64(*rep->count, eval_sidx);
            if (!rcnt.has_value() || *rcnt < 0) {
              ok = false;
              break;
            }
            for (int64_t r = 0; r < *rcnt && pos < count; ++r) {
              for (const lang::ExprPtr& re : rep->elements) {
                if (re == nullptr || pos >= count) {
                  break;
                }
                if (auto ev = eval_elem(*re); ev.has_value()) {
                  elems[pos++] = std::move(*ev);
                } else {
                  ok = false;
                }
              }
            }
          } else if (pos < count) {
            if (auto ev = eval_elem(*item.value); ev.has_value()) {
              elems[pos++] = std::move(*ev);
            } else {
              ok = false;
            }
          }
        }
        if (pos == 0u && !pat->items.empty()) {
          ok = false;
        }
      }
    } else if (const auto* cat = std::get_if<lang::ConcatExpr>(&lp.default_value->node);
               cat != nullptr) {
      size_t pos = 0u;
      for (const lang::ExprPtr& ce : cat->elements) {
        if (ce == nullptr || pos >= count) {
          break;
        }
        if (auto ev = eval_elem(*ce); ev.has_value()) {
          elems[pos++] = std::move(*ev);
        } else {
          ok = false;
        }
      }
    } else {
      ok = false;
    }
    if (ok) {
      class_param_envs_[cid.Index()].array_params.insert_or_assign(
          lp.name, ClassConstArrayParam{.elems = std::move(elems),
                                        .left = left,
                                        .right = right,
                                        .is_four_state = ert.four_state,
                                        .elem_type = ert});
    }
  };
  const bool is_concrete = cls.params.empty() || design_.classes[cid.Index()].name != cls.name;
  auto instantiate_expr_specs = [&](auto&& self, const lang::Expr* ex) -> void {
    if (!is_concrete || ex == nullptr) {
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            for (const lang::ScopeSegment& seg : node.scope_chain) {
              if (!seg.param_args.empty()) {
                InstantiateNestedClassSpec(seg.name, seg.param_args);
              }
            }
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            self(self, node.lhs.get());
            self(self, node.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            self(self, node.operand.get());
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            self(self, node.cond.get());
            self(self, node.then_expr.get());
            self(self, node.else_expr.get());
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            self(self, node.operand.get());
            self(self, node.width_expr.get());
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            self(self, node.base.get());
            self(self, node.index.get());
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            self(self, node.base.get());
            self(self, node.lhs.get());
            self(self, node.rhs.get());
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
            self(self, node.callee.get());
            for (const auto& a : node.args) {
              self(self, a.get());
            }
          } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
            for (const auto& item : node.items) {
              self(self, item.key_expr.get());
              self(self, item.value.get());
            }
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr> ||
                               std::is_same_v<T, lang::ReplicateExpr>) {
            for (const auto& el : node.elements) {
              self(self, el.get());
            }
          }
        },
        ex->node);
  };
  auto eval_local_params = [&]() {
    for (const lang::ParamDecl& lp : cls.local_params) {
      if (lp.default_value != nullptr) {
        instantiate_expr_specs(instantiate_expr_specs, lp.default_value.get());
      }
      for (const lang::RangeDim& ud : lp.unpacked_dims) {
        instantiate_expr_specs(instantiate_expr_specs, ud.msb.get());
        instantiate_expr_specs(instantiate_expr_specs, ud.lsb.get());
      }
      if (lp.is_type_param) {
        if (is_concrete && !lp.type.class_param_args.empty()) {
          InstantiateNestedClassSpec(lp.type.type_name, lp.type.class_param_args);
        }
        class_param_envs_[cid.Index()].type_params.insert_or_assign(
            lp.name, ResolveAstTypeQuick(lp.type, std::nullopt));
      } else if (!lp.unpacked_dims.empty() && lp.default_value != nullptr) {
        eval_array_local_param(lp);
      } else if (lp.default_value != nullptr) {
        const bool is_real_t =
            lp.type.kind == lang::BaseTypeKind::kReal ||
            (lp.type.kind == lang::BaseTypeKind::kNamed &&
             ResolveAstTypeQuick(lp.type, std::nullopt).kind == lang::BaseTypeKind::kReal);
        if (is_real_t) {
          if (auto rv = EvalStaticReal(*lp.default_value, eval_sidx); rv.has_value()) {
            class_param_envs_[cid.Index()].real_params.insert_or_assign(lp.name, *rv);
          }
        } else if (lp.type.kind == lang::BaseTypeKind::kString) {
          if (auto sv = EvalStaticString(*lp.default_value, eval_sidx); sv.has_value()) {
            class_param_envs_[cid.Index()].str_params.insert_or_assign(lp.name, std::move(*sv));
          }
        } else if (auto sv = EvalStaticString(*lp.default_value, eval_sidx); sv.has_value()) {
          if (IsExplicitIntegralParamType(lp.type)) {
            const lang::ResolvedType prt = ResolveAstTypeQuick(lp.type, std::nullopt);
            class_param_envs_[cid.Index()].val_params.insert_or_assign(
                lp.name, PackStringLiteralToLogic4(*sv, prt.width, prt.is_signed));
          } else {
            class_param_envs_[cid.Index()].str_params.insert_or_assign(lp.name, std::move(*sv));
          }
        } else if (auto cv = EvalStaticLogic(*lp.default_value, eval_sidx); cv.has_value()) {
          class_param_envs_[cid.Index()].val_params.insert_or_assign(
              lp.name, CoerceClassParamLogic(lp.type, *cv));
        } else if (auto rv = EvalStaticReal(*lp.default_value, eval_sidx); rv.has_value()) {
          class_param_envs_[cid.Index()].real_params.insert_or_assign(lp.name, *rv);
        }
      }
    }
  };
  auto eval_typedefs = [&]() {
    for (const lang::TypedefDecl& td : cls.typedefs) {
      if (is_concrete && td.type.kind == lang::BaseTypeKind::kNamed &&
          !td.type.class_param_args.empty()) {
        InstantiateNestedClassSpec(td.type.type_name, td.type.class_param_args);
      }
      const lang::ResolvedType rt = ResolveAstTypeQuick(td.type, std::nullopt);
      register_enum_members(td.type);
      class_param_envs_[cid.Index()].typedefs.insert_or_assign(td.name, rt);
    }
  };
  // Evaluate localparams before typedefs so `localparam W = ...; typedef logic [W-1:0] t;`
  // resolves widths accurately, then re-evaluate once so `localparam N = $bits(t);` also resolves.
  eval_local_params();
  eval_typedefs();
  if (!cls.local_params.empty() && !cls.typedefs.empty()) {
    eval_local_params();
    eval_typedefs();
  }
  for (const lang::VarDecl& f : cls.fields) {
    register_enum_members(f.type);
  }
  if (is_concrete) {
    ScanClassMethodAndFieldSpecs(cid, cls, std::nullopt);
  }
  auto instantiate_base_ref = [&](std::string_view raw_base,
                                  const lang::CompactVector<lang::ClassParamArg>& explicit_args) {
    if (!is_concrete || raw_base.empty()) {
      return;
    }
    const ResolvedBaseTypedef resolved = ResolveTypedefChainForBase(cid, raw_base, std::nullopt);
    if (!explicit_args.empty()) {
      InstantiateNestedClassSpec(resolved.base_name, explicit_args);
    } else if (resolved.param_args != nullptr && !resolved.param_args->empty()) {
      const ScopedPkgCtx td_pkg_guard(current_pkg_ctx_, resolved.def_pkg);
      InstantiateNestedClassSpec(resolved.base_name, *resolved.param_args);
    }
  };
  instantiate_base_ref(cls.base_name, cls.base_param_args);
  for (const lang::ClassBaseRef& extra : cls.extra_bases) {
    instantiate_base_ref(extra.name, extra.param_args);
  }
  for (const lang::ClassBaseRef& iface : cls.implements_list) {
    instantiate_base_ref(iface.name, iface.param_args);
  }
  current_class_ = saved;
}

void Lowerer::RegisterClassStaticField(ir::SimClassDef& def, const lang::VarDecl& f) {
  if (def.static_fields.contains(f.name)) {
    return;
  }
  const lang::ResolvedType frt = ResolveAstTypeQuick(f.type, std::nullopt);
  ir::HvlKind hk = ClassifyHvlKind(frt, {});
  bool key_is_str = false;
  bool elem_is_str = (frt.kind == lang::BaseTypeKind::kString);
  uint32_t elem_w = frt.width;
  bool elem_sg = frt.is_signed;

  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  const auto& eff_udims = *EffectiveUnpackedDims(f.type, &f.unpacked_dims, std::nullopt);
  if (!eff_udims.empty()) {
    const lang::RangeDim& ud = eff_udims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue) {
      hk = ir::HvlKind::kQueue;
    } else if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      hk = ir::HvlKind::kDynArray;
    } else if (const auto aki = TryResolveAssocKeyDim(ud); aki.has_value()) {
      hk = ir::HvlKind::kAssocArray;
      key_is_str = aki->is_string;
      key_cid = aki->key_class_id;
      key_eid = aki->key_enum_id;
    }
  }

  ClassId fcid = ClassId::Invalid();
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       frt.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto fit = design_.class_by_name.find(frt.type_name);
        fit != design_.class_by_name.end()) {
      fcid = fit->second;
    }
  }

  Logic4 init_val = (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : DefaultInitForType(frt);
  const bool is_real = frt.kind == lang::BaseTypeKind::kReal;
  bool needs_init = f.init != nullptr;
  if (needs_init && hk == ir::HvlKind::kNone && !is_real) {
    if (auto cv = EvalStaticLogic(*f.init, scopes_.size()); cv.has_value()) {
      init_val = cv->Resize(frt.width, frt.is_signed);
      needs_init = false;
    }
  }

  std::vector<ir::StructFieldInfo> sfields;
  sfields.reserve(frt.struct_fields.size());
  for (const lang::ResolvedStructField& sf : frt.struct_fields)
    sfields.push_back({sf.name, sf.lsb_offset, sf.width, sf.is_signed, sf.four_state, sf.is_real});
  const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
  design_.signals.push_back(ir::SimSignal{
      .id = ssid,
      .scope = ScopeId::Invalid(),
      .name = def.name + "::" + f.name,
      .full_path = def.name + "::" + f.name,
      .width = (hk != ir::HvlKind::kNone) ? 64u : frt.width,
      .msb = frt.msb,
      .lsb = frt.lsb,
      .is_signed = (hk != ir::HvlKind::kNone) ? false : frt.is_signed,
      .four_state = (hk != ir::HvlKind::kNone) ? false : frt.four_state,
      .net_kind = NetKind::kVar,
      .hvl_kind = hk,
      .class_id = fcid,
      .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(frt) : std::nullopt,
      .hvl_key_is_string = key_is_str,
      .hvl_key_class_id = key_cid,
      .hvl_key_enum_id = key_eid,
      .hvl_elem_is_string = elem_is_str,
      .hvl_elem_kind = eff_udims.size() == 1u && ClassifyHvlKind(frt, {}) == ir::HvlKind::kProcess
                           ? ir::HvlKind::kProcess
                           : LookupInnerElemHvlKind(f.type, f.unpacked_dims, std::nullopt),
      .hvl_elem_width = elem_w,
      .hvl_elem_signed = elem_sg,
      .queue_capacity = QueueCapacity(eff_udims, scopes_.size()),
      .elem_queue_capacity = InnerQueueCapacity(f.type, f.unpacked_dims, std::nullopt),
      .init_val = std::move(init_val),
      .struct_fields = std::move(sfields),
      .loc = f.loc,
      .is_real = is_real && hk == ir::HvlKind::kNone,
      .is_shortreal = frt.is_shortreal,
      .is_const = f.is_const,
  });
  if (eff_udims.size() == 1u)
    BindStaticProcessArray(design_.signals.back(), eff_udims[0], scopes_.size());
  if (!eff_udims.empty() || !frt.struct_fields.empty() || !frt.packed_dims.empty() ||
      frt.width > 1u || frt.kind == lang::BaseTypeKind::kString) {
    if (def.id.Index() >= class_field_types_.size())
      class_field_types_.resize(design_.classes.size());
    lang::ResolvedType crt = frt;
    auto resolve_udim = [&](const lang::RangeDim& ud) {
      lang::ResolvedUnpackedDim rud{.kind = ud.kind};
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb) {
        if (const auto n = EvalStaticI64(*ud.msb, scopes_.size()); n && *n > 0)
          rud.right = static_cast<int32_t>(*n - 1), rud.count = static_cast<uint32_t>(*n);
      } else if (ud.kind == lang::RangeDim::Kind::kRange && ud.msb && ud.lsb) {
        if (const auto l = EvalStaticI64(*ud.msb, scopes_.size()),
            r = EvalStaticI64(*ud.lsb, scopes_.size());
            l && r) {
          const uint64_t ul = static_cast<uint64_t>(*l), ur = static_cast<uint64_t>(*r);
          rud.left = static_cast<int32_t>(*l), rud.right = static_cast<int32_t>(*r),
          rud.count = static_cast<uint32_t>((*l >= *r ? ul - ur : ur - ul) + 1u);
        }
      }
      return rud;
    };
    if (!f.unpacked_dims.empty()) {
      std::vector<lang::ResolvedUnpackedDim> comb;
      for (const lang::RangeDim& ud : f.unpacked_dims)
        comb.push_back(resolve_udim(ud));
      comb.insert(comb.end(), crt.unpacked_dims.begin(), crt.unpacked_dims.end());
      crt.unpacked_dims = std::move(comb);
    } else if (crt.unpacked_dims.empty()) {
      for (const lang::RangeDim& ud : eff_udims)
        crt.unpacked_dims.push_back(resolve_udim(ud));
    }
    class_field_types_[def.id.Index()].insert_or_assign(f.name, std::move(crt));
  }
  const auto* cls = class_ast_by_id_[def.id.Index()];
  if (needs_init && (cls->params.empty() || def.name != cls->name))
    global_inits_.push_back({.decl = &f,
                             .signal = ssid,
                             .pkg_name = class_pkg_by_id_[def.id.Index()],
                             .owner_class = def.id});
  def.static_fields.emplace(f.name, ssid);
  def.static_field_access.emplace(f.name,
                                  ir::ClassMemberAccess{f.is_local, f.is_protected, f.is_const,
                                                        f.is_const && (f.init != nullptr), def.id});
}

}  // namespace svpp::frontend::detail
