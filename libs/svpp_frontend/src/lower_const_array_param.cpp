/**
 * @file lower_const_array_param.cpp
 * @brief Evaluation of constant unpacked-array `parameter`/`localparam` declarations
 * (fixed-size, typedef-carried dims, unsized `[]`/`[$]`, unpacked array concat/replication,
 * and mixed positional+`default:` patterns).
 */
#include <algorithm>
#include <charconv>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

constexpr uint32_t kMaxConstArrayConcatDepth = 16u;
constexpr size_t kMaxConstArrayElems = 4096u;

lang::Expr MakeKeyIdentExpr(std::string_view key, SourceLoc loc) {
  lang::IdentExpr id;
  std::vector<std::string> parts;
  for (size_t pos = 0u; pos <= key.size();) {
    const size_t sep = key.find("::", pos);
    if (sep == std::string_view::npos) {
      parts.emplace_back(key.substr(pos));
      break;
    }
    parts.emplace_back(key.substr(pos, sep - pos));
    pos = sep + 2u;
  }
  if (parts.size() <= 1u) {
    id.name = parts.empty() ? std::string(key) : std::move(parts[0]);
  } else {
    id.name = std::move(parts.back());
    parts.pop_back();
    if (parts.size() == 1u) {
      id.package_scope = parts[0];
    }
    for (std::string& seg : parts) {
      id.scope_chain.push_back(lang::ScopeSegment{.name = std::move(seg)});
    }
  }
  return lang::Expr{.node = std::move(id), .loc = loc};
}

}  // namespace

std::optional<ClassConstArrayParam> Lowerer::EvalConstArrayLocalParam(
    const lang::ResolvedType& ert, const lang::RangeDim& dim, const lang::Expr& init_expr,
    size_t eval_sidx, const LocalFrameBuilder* fb) const {
  auto eval_i64 = [&](const lang::Expr& ex) -> std::optional<int64_t> {
    auto r = EvalStaticI64(ex, eval_sidx, fb);
    return r.has_value() ? std::optional<int64_t>{*r} : std::nullopt;
  };
  const auto opt_sidx =
      (eval_sidx < scopes_.size()) ? std::optional<size_t>{eval_sidx} : std::nullopt;

  auto lookup_src_array = [&](const lang::IdentExpr& id) -> std::vector<lang::ConstValue> {
    std::vector<lang::ConstValue> src;
    if (const auto* ca = LookupClassConstArrayParam(id, opt_sidx, fb)) {
      src = ca->elems;
    }
    auto copy_agg = [&](const lang::AggregateConstValue& agg) {
      if (const auto* arr = agg.AsArray()) {
        for (const auto& el : arr->elements) {
          if (auto cv = lang::ToConstValue(el)) {
            src.push_back(std::move(*cv));
          }
        }
      }
    };
    auto probe_pkg = [&](const std::string& p) -> bool {
      if (p == "$unit") {
        if ((elab_.unit_scope != nullptr && elab_.unit_scope->params.contains(id.name)) ||
            elab_.unit_enums.contains(id.name)) {
          return false;
        }
        if (elab_.unit_scope != nullptr) {
          if (const auto it = elab_.unit_scope->aggregate_params.find(id.name);
              it != elab_.unit_scope->aggregate_params.end() && it->second != nullptr) {
            copy_agg(*it->second);
            return !src.empty();
          }
          if (const auto it = elab_.unit_scope->array_params.find(id.name);
              it != elab_.unit_scope->array_params.end()) {
            src = it->second;
            return !src.empty();
          }
        }
        for (const lang::ModuleItem& item : unit_items_) {
          const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
          if (pd != nullptr && pd->name == id.name) {
            if (auto ca = EvalParamDeclConstArray(*pd, opt_sidx, {});
                ca.has_value() && !ca->elems.empty()) {
              src = std::move(ca->elems);
              return true;
            }
          }
        }
        return false;
      }
      if (const auto pit = elab_.package_aggregate_params.find(p);
          pit != elab_.package_aggregate_params.end()) {
        if (const auto it = pit->second.find(id.name); it != pit->second.end() && it->second) {
          copy_agg(*it->second);
          return !src.empty();
        }
      }
      if (const auto pdit = elab_.packages.find(p);
          pdit != elab_.packages.end() && pdit->second != nullptr) {
        for (const lang::ModuleItem& item : pdit->second->items) {
          const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
          if (pd != nullptr && pd->name == id.name) {
            if (auto ca = EvalParamDeclConstArray(*pd, opt_sidx, p);
                ca.has_value() && !ca->elems.empty()) {
              src = std::move(ca->elems);
              return true;
            }
          }
        }
      }
      return false;
    };
    std::unordered_set<std::string> visited;
    auto search_pkg = [&](const std::string& p, bool unexp) {
      if (unexp) {
        visited.clear();
      }
      return VisitPackageGraph(elab_, p, id.name, visited, 0u, unexp, probe_pkg);
    };
    const bool unqual = id.package_scope.empty() && id.scope_chain.empty();
    if (src.empty() && !id.package_scope.empty() && id.scope_chain.size() <= 1u) {
      (void)search_pkg(id.package_scope, false);
    } else if (src.empty() && unqual) {
      if (IsConstArrayIdentShadowedInLocalOrClass(id.name, fb)) {
        return src;
      }
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      bool found = ForEachLocalImportPkg(
          id.name, [&](const std::string& p) { return search_pkg(p, false); }, fb);
      if (!found && !eff_pkg.empty()) {
        found = search_pkg(eff_pkg, true);
      }
      if (!found && current_class_.IsValid()) {
        ClassId w = current_class_;
        for (uint32_t d = 0u; d < 32u && w.IsValid() && !found; ++d) {
          if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr) {
            for (const auto& imp : class_ast_by_id_[w.Index()]->imports) {
              if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
                  (found = search_pkg(imp.package_name, false))) {
                break;
              }
            }
          }
          if (!found && w.Index() < class_pkg_by_id_.size() &&
              !class_pkg_by_id_[w.Index()].empty()) {
            found = search_pkg(class_pkg_by_id_[w.Index()], false);
          }
          w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                   : ClassId::Invalid();
        }
      }
      if (!found && opt_sidx && eff_pkg.empty()) {
        if (IsConstArrayIdentShadowedInModule(*opt_sidx, id.name)) {
          return src;
        }
        if (auto mod_ca = LookupModuleScopeConstArrayParam(*opt_sidx, id.name);
            mod_ca.has_value() && !mod_ca->elems.empty()) {
          src = std::move(mod_ca->elems);
          found = true;
        }
        if (!found && scopes_[*opt_sidx].elab != nullptr &&
            scopes_[*opt_sidx].elab->decl != nullptr) {
          for (const auto& item : scopes_[*opt_sidx].elab->decl->items) {
            if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name) &&
                (found = search_pkg(imp->package_name, false))) {
              break;
            }
          }
        }
      }
      if (!found) {
        if ((elab_.unit_scope != nullptr && elab_.unit_scope->params.contains(id.name)) ||
            elab_.unit_enums.contains(id.name)) {
          return src;
        }
        if (!probe_pkg("$unit")) {
          for (const auto& imp : elab_.unit_imports) {
            if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
                search_pkg(imp.package_name, false)) {
              break;
            }
          }
        }
      }
    }
    return src;
  };

  auto parse_key = [&](const lang::PatternItem& item, int64_t& out_key) -> bool {
    if (!item.key.has_value() || *item.key == "default") {
      return false;
    }
    const char* end = item.key->data() + item.key->size();
    const auto parsed = std::from_chars(item.key->data(), end, out_key);
    if (parsed.ec == std::errc{} && parsed.ptr == end) {
      return true;
    }
    if (item.key_expr != nullptr) {
      if (auto kv = eval_i64(*item.key_expr)) {
        out_key = *kv;
        return true;
      }
    }
    if (auto lit = Logic4::ParseSvLiteral(*item.key); lit.has_value() && lit->IsKnown()) {
      if (auto u = lit->Resize(64u, lit->IsSigned()).ToU64()) {
        out_key = static_cast<int64_t>(*u);
        return true;
      }
    }
    if (item.value != nullptr) {
      if (auto kv = eval_i64(MakeKeyIdentExpr(*item.key, item.value->loc))) {
        out_key = *kv;
        return true;
      }
    }
    return false;
  };

  const bool is_str = (ert.kind == lang::BaseTypeKind::kString);
  const bool is_real = (ert.kind == lang::BaseTypeKind::kReal);
  const uint32_t elem_w = (ert.width > 0u) ? ert.width : 32u;
  auto coerce_logic = [&](const Logic4& lv) {
    Logic4 out = lv.Resize(elem_w, lv.IsSigned());
    if (out.IsSigned() != ert.is_signed) {
      out = out.Resize(elem_w, ert.is_signed);
    }
    return ert.four_state ? out : out.ToTwoState();
  };
  auto coerce_cv = [&](const lang::ConstValue& src) -> std::optional<lang::ConstValue> {
    if (is_str) {
      if (const auto* sv = std::get_if<std::string>(&src)) {
        return lang::ConstValue(*sv);
      }
      if (const auto* lv = std::get_if<Logic4>(&src)) {
        return lang::ConstValue(UnpackLogicToString(*lv));
      }
      return std::nullopt;
    }
    if (is_real) {
      if (const auto* rv = std::get_if<double>(&src)) {
        return lang::ConstValue(*rv);
      }
      if (const auto* lv = std::get_if<Logic4>(&src); lv != nullptr && lv->IsKnown()) {
        if (const auto u = lv->Resize(64u, lv->IsSigned()).ToU64()) {
          return lang::ConstValue(lv->IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                                 : static_cast<double>(*u));
        }
      }
      return std::nullopt;
    }
    if (const auto* lv = std::get_if<Logic4>(&src)) {
      return lang::ConstValue(coerce_logic(*lv));
    }
    if (const auto* sv = std::get_if<std::string>(&src)) {
      return lang::ConstValue(PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
    }
    return std::nullopt;
  };
  auto eval_elem = [&](const lang::Expr& ex) -> std::optional<lang::ConstValue> {
    if (is_str) {
      if (auto sv = EvalStaticString(ex, eval_sidx, fb)) {
        return lang::ConstValue(std::move(*sv));
      }
      if (auto lv = EvalStaticLogic(ex, eval_sidx, fb)) {
        return lang::ConstValue(UnpackLogicToString(*lv));
      }
      return std::nullopt;
    }
    if (!is_real) {
      if (const auto* sp = std::get_if<lang::AssignPatternExpr>(&ex.node)) {
        if (auto pr = EvalStaticAssignPattern(*sp, &ert, eval_sidx, fb); pr && pr->has_value()) {
          return lang::ConstValue(coerce_logic(**pr));
        }
      }
    }
    if (auto sv = EvalStaticString(ex, eval_sidx, fb)) {
      return is_real ? std::nullopt
                     : std::optional<lang::ConstValue>(
                           PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
    }
    if (is_real) {
      auto rv = EvalStaticReal(ex, eval_sidx, fb);
      return rv ? std::optional<lang::ConstValue>(*rv) : std::nullopt;
    }
    if (auto cv = EvalStaticLogic(ex, eval_sidx, fb)) {
      return lang::ConstValue(coerce_logic(*cv));
    }
    if (auto rv = EvalStaticReal(ex, eval_sidx, fb)) {
      if (auto rounded = SafeRoundDoubleToI64(*rv); rounded.has_value()) {
        return lang::ConstValue(coerce_logic(Logic4::FromI64(elem_w, *rounded, ert.is_signed)));
      }
    }
    return std::nullopt;
  };

  // IEEE 1800-2023 §10.10 unpacked array concatenation / replication flattener.
  auto flatten_concat_item = [&](auto&& self, const lang::Expr& ex,
                                 std::vector<lang::ConstValue>& out, uint32_t depth) -> bool {
    if (depth > kMaxConstArrayConcatDepth || out.size() > kMaxConstArrayElems) {
      return false;
    }
    if (const auto* cat = std::get_if<lang::ConcatExpr>(&ex.node)) {
      for (const lang::ExprPtr& el : cat->elements) {
        if (!el || !self(self, *el, out, depth + 1u)) {
          return false;
        }
      }
      return true;
    }
    if (const auto* rep = std::get_if<lang::ReplicateExpr>(&ex.node)) {
      if (rep->count == nullptr) {
        return false;
      }
      const auto rcnt = eval_i64(*rep->count);
      if (!rcnt.has_value() || *rcnt < 0 || *rcnt > static_cast<int64_t>(kMaxConstArrayElems)) {
        return false;
      }
      std::vector<lang::ConstValue> unit;
      for (const lang::ExprPtr& re : rep->elements) {
        if (!re || !self(self, *re, unit, depth + 1u)) {
          return false;
        }
      }
      const auto repeat = static_cast<size_t>(*rcnt);
      if (repeat == 0u || unit.empty()) {
        return true;
      }
      if (repeat > kMaxConstArrayElems / unit.size() ||
          out.size() + repeat * unit.size() > kMaxConstArrayElems) {
        return false;
      }
      out.reserve(out.size() + repeat * unit.size());
      for (size_t r = 0u; r < repeat; ++r) {
        for (const lang::ConstValue& uv : unit) {
          out.push_back(uv);
        }
      }
      return true;
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&ex.node)) {
      if (std::vector<lang::ConstValue> src = lookup_src_array(*id); !src.empty()) {
        if (out.size() + src.size() > kMaxConstArrayElems) {
          return false;
        }
        for (const lang::ConstValue& sv : src) {
          auto cv = coerce_cv(sv);
          if (!cv.has_value()) {
            return false;
          }
          out.push_back(std::move(*cv));
        }
        return true;
      }
    }
    if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&ex.node)) {
      if (!ert.struct_fields.empty()) {
        if (auto ev = eval_elem(ex)) {
          if (out.size() >= kMaxConstArrayElems) {
            return false;
          }
          out.push_back(std::move(*ev));
          return true;
        }
      }
      for (const lang::PatternItem& item : pat->items) {
        if (item.key.has_value() || item.value == nullptr) {
          return false;
        }
        if (!self(self, *item.value, out, depth + 1u)) {
          return false;
        }
      }
      return true;
    }
    if (auto ev = eval_elem(ex)) {
      if (out.size() >= kMaxConstArrayElems) {
        return false;
      }
      out.push_back(std::move(*ev));
      return true;
    }
    return false;
  };

  int64_t left = 0;
  int64_t right = -1;
  size_t count = 0u;
  std::optional<std::vector<lang::ConstValue>> pre_flat;
  if (dim.kind == lang::RangeDim::Kind::kSize && dim.msb != nullptr) {
    const auto sz = eval_i64(*dim.msb);
    if (!sz || *sz <= 0 || *sz > static_cast<int64_t>(kMaxConstArrayElems)) {
      return std::nullopt;
    }
    left = 0;
    right = *sz - 1;
    count = static_cast<size_t>(*sz);
  } else if (dim.kind == lang::RangeDim::Kind::kRange && dim.msb != nullptr && dim.lsb != nullptr) {
    const auto hi = eval_i64(*dim.msb);
    const auto lo = eval_i64(*dim.lsb);
    if (!hi || !lo) {
      return std::nullopt;
    }
    const uint64_t dist = (*hi >= *lo) ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                       : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
    if (dist >= kMaxConstArrayElems) {
      return std::nullopt;
    }
    left = *hi;
    right = *lo;
    count = static_cast<size_t>(dist + 1u);
  } else if (dim.kind == lang::RangeDim::Kind::kDynamic ||
             dim.kind == lang::RangeDim::Kind::kQueue) {
    // Infer element count from initializer for unsized `[]` or queue `[$]` localparams.
    if (const auto* id = std::get_if<lang::IdentExpr>(&init_expr.node)) {
      count = lookup_src_array(*id).size();
    } else if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&init_expr.node)) {
      int64_t max_key = -1;
      bool any_named = false;
      size_t pos_cnt = 0u;
      for (const lang::PatternItem& item : pat->items) {
        if (item.key.has_value()) {
          if (*item.key != "default") {
            any_named = true;
            int64_t k = 0;
            if (parse_key(item, k) && k > max_key) {
              max_key = k;
            }
          }
          continue;
        }
        if (item.value == nullptr) {
          continue;
        }
        if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
            item.is_replication && rep != nullptr && rep->count != nullptr) {
          if (const auto rcnt = eval_i64(*rep->count); rcnt.has_value() && *rcnt >= 0) {
            if (*rcnt > static_cast<int64_t>(kMaxConstArrayElems)) {
              return std::nullopt;
            }
            pos_cnt += static_cast<size_t>(*rcnt) * rep->elements.size();
          }
        } else {
          ++pos_cnt;
        }
      }
      count = any_named ? ((max_key >= 0) ? static_cast<size_t>(max_key + 1) : 0u) : pos_cnt;
    } else if (std::holds_alternative<lang::ConcatExpr>(init_expr.node) ||
               std::holds_alternative<lang::ReplicateExpr>(init_expr.node)) {
      std::vector<lang::ConstValue> flat;
      if (!flatten_concat_item(flatten_concat_item, init_expr, flat, 0u)) {
        return std::nullopt;
      }
      count = flat.size();
      pre_flat = std::move(flat);
    } else {
      return std::nullopt;
    }
    if (count > kMaxConstArrayElems) {
      return std::nullopt;
    }
    left = 0;
    right = (count > 0u) ? static_cast<int64_t>(count - 1u) : -1;
  } else {
    return std::nullopt;
  }

  const lang::ConstValue def_val =
      is_str ? lang::ConstValue(std::string{})
             : (is_real ? lang::ConstValue(0.0) : lang::ConstValue(DefaultInitForType(ert)));
  std::vector<lang::ConstValue> elems(count, def_val);
  bool ok = true;

  if (const auto* id = std::get_if<lang::IdentExpr>(&init_expr.node)) {
    std::vector<lang::ConstValue> src = lookup_src_array(*id);
    if (src.empty() && count > 0u) {
      return std::nullopt;
    }
    for (size_t i = 0u; i < std::min(count, src.size()); ++i) {
      if (auto cv = coerce_cv(src[i])) {
        elems[i] = std::move(*cv);
      } else {
        return std::nullopt;
      }
    }
    return ClassConstArrayParam{.elems = std::move(elems),
                                .left = left,
                                .right = right,
                                .is_four_state = ert.four_state,
                                .elem_type = ert};
  }

  auto fill_rep = [&](const lang::ReplicateExpr& rep, size_t& pos) -> bool {
    const auto rcnt = rep.count ? eval_i64(*rep.count) : std::nullopt;
    if (!rcnt || *rcnt < 0 || *rcnt > static_cast<int64_t>(kMaxConstArrayElems)) {
      return false;
    }
    for (int64_t r = 0; r < *rcnt && pos < count; ++r) {
      for (const lang::ExprPtr& re : rep.elements) {
        if (!re || pos >= count) {
          break;
        }
        if (auto ev = eval_elem(*re)) {
          elems[pos++] = std::move(*ev);
        } else {
          return false;
        }
      }
    }
    return true;
  };
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&init_expr.node)) {
    bool has_default = false;
    bool any_non_default_key = false;
    for (const lang::PatternItem& item : pat->items) {
      if (item.key.has_value()) {
        if (*item.key == "default") {
          has_default = true;
          if (item.value != nullptr) {
            if (auto dv = eval_elem(*item.value)) {
              std::ranges::fill(elems, *dv);
            } else {
              ok = false;
            }
          }
        } else {
          any_non_default_key = true;
        }
      }
    }
    if (any_non_default_key) {
      const bool asc = left <= right;
      for (const lang::PatternItem& item : pat->items) {
        if (!item.key.has_value() || *item.key == "default" || item.value == nullptr) {
          continue;
        }
        int64_t key = 0;
        if (!parse_key(item, key) ||
            (asc ? (key < left || key > right) : (key > left || key < right))) {
          continue;
        }
        const auto slot = static_cast<size_t>(asc ? (key - left) : (left - key));
        if (auto ev = eval_elem(*item.value); ev && slot < elems.size()) {
          elems[slot] = std::move(*ev);
        } else {
          ok = false;
        }
      }
    } else {
      size_t pos = 0u;
      for (const lang::PatternItem& item : pat->items) {
        if (item.key.has_value() || item.value == nullptr) {
          continue;
        }
        if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
            item.is_replication && rep != nullptr) {
          if (!fill_rep(*rep, pos)) {
            ok = false;
            break;
          }
        } else if (pos < count) {
          if (auto ev = eval_elem(*item.value)) {
            elems[pos++] = std::move(*ev);
          } else {
            ok = false;
          }
        }
      }
      if (pos == 0u && !has_default && !pat->items.empty()) {
        ok = false;
      }
    }
  } else if (std::holds_alternative<lang::ConcatExpr>(init_expr.node) ||
             std::holds_alternative<lang::ReplicateExpr>(init_expr.node)) {
    std::vector<lang::ConstValue> flat;
    if (pre_flat.has_value()) {
      flat = std::move(*pre_flat);
    } else if (!flatten_concat_item(flatten_concat_item, init_expr, flat, 0u)) {
      ok = false;
    }
    if (ok) {
      if (flat.empty() && count > 0u) {
        ok = false;
      } else {
        for (size_t i = 0u; i < std::min(count, flat.size()); ++i) {
          elems[i] = std::move(flat[i]);
        }
      }
    }
  } else {
    ok = false;
  }
  if (!ok) {
    return std::nullopt;
  }
  return ClassConstArrayParam{.elems = std::move(elems),
                              .left = left,
                              .right = right,
                              .is_four_state = ert.four_state,
                              .elem_type = ert};
}

}  // namespace svpp::frontend::detail
