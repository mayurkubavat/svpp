/**
 * @file lower_const_array_param.cpp
 * @brief Evaluation and lowering of constant unpacked-array `parameter`/`localparam` declarations
 * (fixed-size, typedef-carried dims, unsized `[]`/`[$]`, and mixed positional+`default:` patterns).
 */
#include <algorithm>
#include <bit>
#include <charconv>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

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
      if (p == "$unit" && elab_.unit_scope != nullptr) {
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
      } else if (const auto pit = elab_.package_aggregate_params.find(p);
                 pit != elab_.package_aggregate_params.end()) {
        if (const auto it = pit->second.find(id.name); it != pit->second.end() && it->second) {
          copy_agg(*it->second);
          return !src.empty();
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
        if (const auto* av = LookupScopeArrayParam(*opt_sidx, id.name)) {
          src = *av;
          found = !src.empty();
        }
        if (!found && active_gen_ctx_ != nullptr) {
          if (const auto it = active_gen_ctx_->aggregate_params.find(id.name);
              it != active_gen_ctx_->aggregate_params.end() && it->second != nullptr) {
            copy_agg(*it->second);
            found = !src.empty();
          }
        }
        if (!found && scopes_[*opt_sidx].elab != nullptr) {
          if (const auto* ap = scopes_[*opt_sidx].elab->FindAggregateParam(id.name);
              ap != nullptr && *ap != nullptr) {
            copy_agg(**ap);
            found = !src.empty();
          }
          if (!found && scopes_[*opt_sidx].elab->decl != nullptr) {
            for (const auto& item : scopes_[*opt_sidx].elab->decl->items) {
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id.name) &&
                  (found = search_pkg(imp->package_name, false))) {
                break;
              }
            }
          }
        }
      }
      if (!found && !probe_pkg("$unit")) {
        for (const auto& imp : elab_.unit_imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == id.name) &&
              search_pkg(imp.package_name, false)) {
            break;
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

  int64_t left = 0;
  int64_t right = -1;
  size_t count = 0u;
  if (dim.kind == lang::RangeDim::Kind::kSize && dim.msb != nullptr) {
    const auto sz = eval_i64(*dim.msb);
    if (!sz || *sz <= 0 || *sz > 4096) {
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
    if (dist >= 4096u) {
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
            if (*rcnt > 4096) {
              return std::nullopt;
            }
            pos_cnt += static_cast<size_t>(*rcnt) * rep->elements.size();
          }
        } else {
          ++pos_cnt;
        }
      }
      count = any_named ? ((max_key >= 0) ? static_cast<size_t>(max_key + 1) : 0u) : pos_cnt;
    } else if (const auto* cat = std::get_if<lang::ConcatExpr>(&init_expr.node)) {
      count = cat->elements.size();
    } else if (const auto* rep = std::get_if<lang::ReplicateExpr>(&init_expr.node);
               rep != nullptr && rep->count != nullptr) {
      if (const auto rcnt = eval_i64(*rep->count); rcnt.has_value() && *rcnt >= 0) {
        if (*rcnt > 4096) {
          return std::nullopt;
        }
        count = static_cast<size_t>(*rcnt) * rep->elements.size();
      }
    } else {
      return std::nullopt;
    }
    if (count > 4096u) {
      return std::nullopt;
    }
    left = 0;
    right = (count > 0u) ? static_cast<int64_t>(count - 1u) : -1;
  } else {
    return std::nullopt;
  }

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
    if (!rcnt || *rcnt < 0 || *rcnt > 4096) {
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
  } else if (const auto* rep = std::get_if<lang::ReplicateExpr>(&init_expr.node)) {
    size_t pos = 0u;
    if (!fill_rep(*rep, pos) || (pos == 0u && !rep->elements.empty())) {
      ok = false;
    }
  } else if (const auto* cat = std::get_if<lang::ConcatExpr>(&init_expr.node)) {
    size_t pos = 0u;
    for (const lang::ExprPtr& ce : cat->elements) {
      if (!ce || pos >= count) {
        break;
      }
      if (auto ev = eval_elem(*ce)) {
        elems[pos++] = std::move(*ev);
      } else {
        ok = false;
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

ir::IrExprPtr Lowerer::LowerClassConstArrayToCollection(const ClassConstArrayParam& arr,
                                                        SourceLoc loc) const {
  ir::CollectionLitIrExpr clit;
  clit.kind = ir::HvlKind::kDynArray;
  const bool is_str = (arr.elem_type.kind == lang::BaseTypeKind::kString) ||
                      (arr.elem_type.width == 0u && !arr.elems.empty() &&
                       std::holds_alternative<std::string>(arr.elems[0]));
  if (is_str) {
    clit.elem_width = 64u;
    clit.elem_is_string = true;
  } else if (arr.elem_type.kind == lang::BaseTypeKind::kReal) {
    clit.elem_width = 64u;
  } else if (arr.elem_type.width > 0u) {
    clit.elem_width = arr.elem_type.width;
    clit.elem_signed = arr.elem_type.is_signed;
  } else if (!arr.elems.empty()) {
    if (const auto* lv = std::get_if<Logic4>(&arr.elems[0])) {
      clit.elem_width = lv->Width();
      clit.elem_signed = lv->IsSigned();
    } else if (std::holds_alternative<double>(arr.elems[0])) {
      clit.elem_width = 64u;
    }
  }
  clit.elems.reserve(arr.elems.size());
  for (const lang::ConstValue& el : arr.elems) {
    if (const auto* lv = std::get_if<Logic4>(&el)) {
      clit.elems.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc}));
    } else if (const auto* sv = std::get_if<std::string>(&el)) {
      clit.elems.push_back(std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc}));
    } else if (const auto* rv = std::get_if<double>(&el)) {
      clit.elems.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc}));
    }
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(clit), .loc = loc});
}

Result<ir::BlockIrStmt> Lowerer::LowerFixedArrayFromConstParam(ArrayId aid,
                                                               const ClassConstArrayParam& ca,
                                                               bool non_blocking,
                                                               SourceLoc loc) const {
  const ir::SimArray& arr = design_.arrays[aid.Index()];
  if (arr.dims.size() != 1u) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration,
                    "constant array parameter assignment requires 1-D fixed unpacked array", loc));
  }
  const ir::ArrayDimInfo& dim = arr.dims[0];
  const bool asc = dim.left <= dim.right;
  const size_t n = std::min<size_t>(dim.count, ca.elems.size());
  ir::BlockIrStmt blk;
  blk.stmts.reserve(n);
  for (size_t i = 0u; i < n; ++i) {
    const int64_t sv_idx =
        asc ? (dim.left + static_cast<int64_t>(i)) : (dim.left - static_cast<int64_t>(i));
    ir::ArrayLval alv;
    alv.array = aid;
    alv.indices.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromI64(32u, sv_idx, true)}, .loc = loc}));
    ir::IrExprPtr val;
    if (const auto* lv = std::get_if<Logic4>(&ca.elems[i])) {
      val =
          std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = loc});
    } else if (const auto* rv = std::get_if<double>(&ca.elems[i])) {
      val = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(64u, std::bit_cast<uint64_t>(*rv), false),
                                .is_real = true},
          .loc = loc});
    } else if (const auto* sv = std::get_if<std::string>(&ca.elems[i])) {
      val = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = loc});
    } else {
      continue;
    }
    blk.stmts.push_back(std::make_unique<ir::IrStmt>(
        ir::IrStmt{.node = ir::AssignIrStmt{.non_blocking = non_blocking,
                                            .lhs = ir::IrLvalue{.target = std::move(alv),
                                                                .width = arr.elem_width,
                                                                .is_signed = arr.elem_signed,
                                                                .four_state = arr.elem_four_state},
                                            .rhs = std::move(val)},
                   .loc = loc}));
  }
  return blk;
}

std::shared_ptr<const lang::AggregateConstValue> ClassConstArrayToAggregate(
    const ClassConstArrayParam& ca) {
  lang::ArrayValue av;
  av.left_bound = static_cast<int32_t>(ca.left);
  av.right_bound = static_cast<int32_t>(ca.right);
  av.elements.reserve(ca.elems.size());
  for (const lang::ConstValue& el : ca.elems) {
    av.elements.push_back(lang::FromConstValue(el));
  }
  return std::make_shared<const lang::AggregateConstValue>(
      lang::AggregateConstValue::MakeArray(std::move(av)));
}

void Lowerer::PopulateClassArrayParamFromAggregate(ClassParamEnv& penv, const std::string& name,
                                                   const lang::ResolvedType& elem_rt,
                                                   const lang::AggregateConstValue& agg) const {
  const auto* av = agg.AsArray();
  if (av == nullptr) {
    return;
  }
  ClassConstArrayParam ca;
  ca.left = av->left_bound;
  ca.right = av->EffectiveRightBound();
  ca.is_four_state = elem_rt.four_state;
  ca.elem_type = elem_rt;
  ca.elems.reserve(av->elements.size());
  for (const auto& el : av->elements) {
    if (auto cv = lang::ToConstValue(el); cv.has_value()) {
      ca.elems.push_back(std::move(*cv));
    }
  }
  if (!ca.elems.empty() || av->elements.empty()) {
    penv.array_params.insert_or_assign(name, std::move(ca));
  }
}

std::optional<ClassConstArrayParam> Lowerer::LookupConstArrayParamForExpr(
    const lang::Expr& rhs, std::optional<size_t> sidx, const LocalFrameBuilder* fb,
    const std::string& pkg_ctx) const {
  if (const auto* mem = std::get_if<lang::MemberExpr>(&rhs.node);
      mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      ClassId walk = cdef->id;
      for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
        if (walk.Index() < class_param_envs_.size()) {
          const auto& aparams = class_param_envs_[walk.Index()].array_params;
          if (const auto it = aparams.find(mem->member); it != aparams.end()) {
            return it->second;
          }
        }
        if (walk.Index() >= design_.classes.size()) {
          break;
        }
        const ir::SimClassDef& cls = design_.classes[walk.Index()];
        if (cls.field_index.contains(mem->member) || cls.static_fields.contains(mem->member)) {
          return std::nullopt;
        }
        walk = cls.base_class;
      }
    }
    return std::nullopt;
  }
  const auto* rid = std::get_if<lang::IdentExpr>(&rhs.node);
  if (rid == nullptr) {
    return std::nullopt;
  }
  if (const auto* ca = LookupClassConstArrayParam(*rid, sidx, fb); ca != nullptr) {
    return *ca;
  }
  auto from_agg = [&](const lang::AggregateConstValue& agg,
                      const lang::ResolvedType* ert) -> std::optional<ClassConstArrayParam> {
    const auto* av = agg.AsArray();
    if (av == nullptr) {
      return std::nullopt;
    }
    ClassConstArrayParam out;
    out.left = av->left_bound;
    out.right = av->EffectiveRightBound();
    if (ert != nullptr) {
      out.is_four_state = ert->four_state;
      out.elem_type = *ert;
    }
    out.elems.reserve(av->elements.size());
    for (const auto& el : av->elements) {
      if (auto cv = lang::ToConstValue(el); cv.has_value()) {
        out.elems.push_back(std::move(*cv));
      }
    }
    return out;
  };
  std::optional<ClassConstArrayParam> found;
  auto probe_pkg = [&](const std::string& p) -> bool {
    if (p == "$unit" && elab_.unit_scope != nullptr) {
      if (const auto it = elab_.unit_scope->aggregate_params.find(rid->name);
          it != elab_.unit_scope->aggregate_params.end() && it->second != nullptr) {
        const auto tit = elab_.unit_scope->param_types.find(rid->name);
        const lang::ResolvedType* ert =
            (tit != elab_.unit_scope->param_types.end()) ? &tit->second : nullptr;
        found = from_agg(*it->second, ert);
        return found.has_value();
      }
      if (const auto it = elab_.unit_scope->array_params.find(rid->name);
          it != elab_.unit_scope->array_params.end() && !it->second.empty()) {
        found = ClassConstArrayParam{
            .elems = it->second, .left = 0, .right = static_cast<int64_t>(it->second.size()) - 1};
        return true;
      }
      return false;
    }
    if (const auto pit = elab_.package_aggregate_params.find(p);
        pit != elab_.package_aggregate_params.end()) {
      if (const auto it = pit->second.find(rid->name);
          it != pit->second.end() && it->second != nullptr) {
        const lang::ResolvedType* ert = nullptr;
        if (const auto ptit = elab_.package_param_types.find(p);
            ptit != elab_.package_param_types.end()) {
          if (const auto tit = ptit->second.find(rid->name); tit != ptit->second.end()) {
            ert = &tit->second;
          }
        }
        found = from_agg(*it->second, ert);
        return found.has_value();
      }
    }
    if (const auto pdit = elab_.packages.find(p);
        pdit != elab_.packages.end() && pdit->second != nullptr) {
      for (const lang::ModuleItem& item : pdit->second->items) {
        const auto* pd = std::get_if<lang::ParamDecl>(&item.node);
        if (pd == nullptr || pd->is_type_param || pd->name != rid->name ||
            pd->default_value == nullptr) {
          continue;
        }
        const ScopedActiveLocalFrame clear_fb(nullptr);
        const ScopedPkgCtx pg(current_pkg_ctx_, p);
        const auto* udims = EffectiveUnpackedDims(pd->type, &pd->unpacked_dims, sidx);
        if (udims == nullptr || udims->size() != 1u) {
          continue;
        }
        const lang::ResolvedType ert = ResolveDataTypeFull(pd->type, sidx);
        if (found = EvalConstArrayLocalParam(ert, (*udims)[0], *pd->default_value,
                                             sidx.value_or(scopes_.size()), nullptr);
            found.has_value()) {
          return true;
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
    return VisitPackageGraph(elab_, p, rid->name, visited, 0u, unexp, probe_pkg);
  };
  if (!rid->package_scope.empty() && rid->scope_chain.size() <= 1u) {
    (void)search_pkg(rid->package_scope, false);
    return found;
  }
  if (!rid->package_scope.empty() || !rid->scope_chain.empty()) {
    return std::nullopt;
  }
  const std::string eff_pkg =
      !pkg_ctx.empty()
          ? pkg_ctx
          : (!current_pkg_ctx_.empty()
                 ? current_pkg_ctx_
                 : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                        ? class_pkg_by_id_[current_class_.Index()]
                        : std::string{}));
  if (ForEachLocalImportPkg(
          rid->name, [&](const std::string& p) { return search_pkg(p, false); }, fb)) {
    return found;
  }
  if (!eff_pkg.empty() && search_pkg(eff_pkg, true)) {
    return found;
  }
  if (sidx.has_value() && *sidx < scopes_.size() && scopes_[*sidx].elab != nullptr &&
      scopes_[*sidx].elab->decl != nullptr) {
    for (const lang::ModuleItem& item : scopes_[*sidx].elab->decl->items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
          imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == rid->name) &&
          search_pkg(imp->package_name, false)) {
        return found;
      }
    }
  }
  if (probe_pkg("$unit")) {
    return found;
  }
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if ((imp.symbol_name == "*" || imp.symbol_name == rid->name) &&
        search_pkg(imp.package_name, false)) {
      return found;
    }
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
