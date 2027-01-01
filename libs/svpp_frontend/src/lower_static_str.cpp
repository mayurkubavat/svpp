/**
 * @file lower_static_str.cpp
 * @brief Compile-time static string constant evaluation (`EvalStaticString`,
 * `EvalStaticStringCmpOrLen`) and recursive class method/field specialization discovery
 * (`ScanClassMethodAndFieldSpecs`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

std::vector<lang::ScopeSegment> BuildDataTypeScopeChain(const lang::DataType& dt);
std::string BuildDataTypeQualifiedBase(const lang::DataType& dt);

namespace {

struct DepthGuard {
  uint32_t& ref;
  explicit DepthGuard(uint32_t& r) noexcept : ref(r) { ++ref; }
  ~DepthGuard() noexcept { --ref; }
  DepthGuard(const DepthGuard&) = delete;
  DepthGuard& operator=(const DepthGuard&) = delete;
};

std::string StripZeroPrefix(std::string s, bool zero_w) {
  if (!zero_w)
    return s;
  const size_t first = s.find_first_not_of('0');
  return (first == std::string::npos) ? "0" : s.substr(first);
}

std::string FormatStaticBin(const Logic4& lv, bool zero_w) {
  std::string s;
  s.reserve(lv.Width());
  for (uint32_t b = lv.Width(); b > 0u; --b)
    s.push_back(Bit4ToChar(lv.Bit(b - 1u)));
  return StripZeroPrefix(std::move(s), zero_w);
}

std::string FormatStaticHex(const Logic4& lv, bool zero_w, bool upper) {
  std::string s;
  const char* digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  for (uint32_t ni = (lv.Width() + 3u) / 4u; ni > 0u; --ni) {
    uint32_t val = 0u;
    bool has_x = false;
    bool has_z = false;
    bool all_z = true;
    for (uint32_t b = 0u, lo = (ni - 1u) * 4u; b < 4u && lo + b < lv.Width(); ++b) {
      const Bit4 bit = lv.Bit(lo + b);
      if (bit == Bit4::kOne)
        val |= (1u << b), all_z = false;
      else if (bit == Bit4::kZero)
        all_z = false;
      else if (bit == Bit4::kX)
        has_x = true, all_z = false;
      else
        has_z = true;
    }
    s.push_back(has_x ? (upper ? 'X' : 'x')
                      : (has_z ? (all_z ? (upper ? 'Z' : 'z') : (upper ? 'X' : 'x')) : digs[val]));
  }
  return StripZeroPrefix(std::move(s), zero_w);
}

std::optional<std::string> LookupClassArrayStrElem(const ClassConstArrayParam& ca, int64_t idx) {
  const bool asc = ca.left <= ca.right;
  if (asc ? (idx < ca.left || idx > ca.right) : (idx > ca.left || idx < ca.right))
    return std::nullopt;
  const auto slot = static_cast<size_t>(asc ? (idx - ca.left) : (ca.left - idx));
  if (slot < ca.elems.size())
    if (const auto* sv = std::get_if<std::string>(&ca.elems[slot]))
      return *sv;
  return std::nullopt;
}

void TransformAsciiCase(std::string& s, bool upper) noexcept {
  for (char& ch : s) {
    const auto uc = static_cast<unsigned char>(ch);
    ch = static_cast<char>(upper ? std::toupper(uc) : std::tolower(uc));
  }
}

}  // namespace

Result<std::string> Lowerer::EvalStaticString(const lang::Expr& e, size_t sidx,
                                              const LocalFrameBuilder* fb) const {
  static thread_local uint32_t eval_depth = 0u;
  if (eval_depth >= 64u)
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "static string recursion limit", e.loc));
  const DepthGuard depth_guard(eval_depth);
  if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&e.node))
    return sl->value;

  auto err = [&](std::string_view msg) -> Result<std::string> {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, std::string(msg), e.loc));
  };
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});

  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node)) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    if (eff_fb != nullptr && unqual) {
      if (const auto lit = eff_fb->local_str_params.find(id->name);
          lit != eff_fb->local_str_params.end())
        return lit->second;
      if (eff_fb->local_val_params.contains(id->name) ||
          eff_fb->local_real_params.contains(id->name) ||
          eff_fb->local_array_params.contains(id->name) ||
          eff_fb->slot_by_name.contains(id->name) || eff_fb->static_signals.contains(id->name) ||
          eff_fb->static_arrays.contains(id->name))
        return err("non-string local identifier");
    }
    bool non_str_hit = false;
    auto find_str = [&](const auto& m) -> std::optional<std::string> {
      if (const auto it = m.find(id->name); it != m.end()) {
        if (const auto* sv = std::get_if<std::string>(&it->second))
          return *sv;
        non_str_hit = true;
      }
      return std::nullopt;
    };
    auto check_body = [&](const auto& b) -> std::optional<Result<std::string>> {
      if (auto sv = find_str(b.params); sv.has_value())
        return Result<std::string>(std::move(*sv));
      if (non_str_hit || b.aggregate_params.contains(id->name) || b.array_params.contains(id->name))
        return err("non-string parameter");
      if constexpr (requires { b.enum_constants; })
        if (b.enum_constants.contains(id->name))
          return err("non-string parameter");
      return std::nullopt;
    };
    auto lookup_unit = [&]() -> std::optional<std::string> {
      if (const auto uit = pkg_signals_.find("$unit");
          uit != pkg_signals_.end() && uit->second.contains(id->name))
        return non_str_hit = true, std::nullopt;
      if (auto sv = find_str(unit_params_); sv.has_value() || non_str_hit)
        return sv;
      if (elab_.unit_scope != nullptr) {
        if (auto sv = find_str(elab_.unit_scope->params); sv.has_value() || non_str_hit)
          return sv;
        if (elab_.unit_scope->aggregate_params.contains(id->name) ||
            elab_.unit_scope->array_params.contains(id->name) ||
            elab_.unit_scope->enum_constants.contains(id->name))
          return non_str_hit = true, std::nullopt;
      }
      if (elab_.unit_enums.contains(id->name))
        non_str_hit = true;
      return std::nullopt;
    };
    std::unordered_set<std::string> visited_pkgs;
    auto lookup_pkg = [&](const std::string& pname,
                          bool allow_unexp) -> std::optional<std::string> {
      if (allow_unexp)
        visited_pkgs.clear();
      std::optional<std::string> found;
      (void)VisitPackageGraph(
          elab_, pname, id->name, visited_pkgs, 0u, allow_unexp, [&](const std::string& p) {
            if (p == "$unit")
              return (found = lookup_unit()).has_value() || non_str_hit;
            if (const auto sit = pkg_signals_.find(p);
                sit != pkg_signals_.end() && sit->second.contains(id->name))
              return non_str_hit = true, true;
            if (const auto pit = elab_.package_params.find(p); pit != elab_.package_params.end())
              if (auto sv = find_str(pit->second); sv.has_value() || non_str_hit)
                return found = std::move(sv), true;
            if (const auto ait = elab_.package_aggregate_params.find(p);
                ait != elab_.package_aggregate_params.end() && ait->second.contains(id->name))
              return non_str_hit = true, true;
            if (const auto eit = elab_.package_enums.find(p);
                eit != elab_.package_enums.end() && eit->second.contains(id->name))
              return non_str_hit = true, true;
            return false;
          });
      return found;
    };
    auto walk_class_str = [&](ClassId start,
                              bool check_fields) -> std::optional<Result<std::string>> {
      for (uint32_t d = 0u; d < 32u && start.IsValid(); ++d) {
        if (start.Index() < class_param_envs_.size()) {
          const auto& pe = class_param_envs_[start.Index()];
          if (const auto sit = pe.str_params.find(id->name); sit != pe.str_params.end())
            return Result<std::string>(sit->second);
          if (pe.val_params.contains(id->name) || pe.real_params.contains(id->name) ||
              pe.array_params.contains(id->name))
            return err("non-string class parameter");
        }
        if (start.Index() >= design_.classes.size())
          break;
        const ir::SimClassDef& cdef = design_.classes[start.Index()];
        if (check_fields &&
            (cdef.field_index.contains(id->name) || cdef.static_fields.contains(id->name)))
          return err("non-constant class field");
        start = cdef.base_class;
      }
      return std::nullopt;
    };

    if (!unqual) {
      if (const auto cid = ResolveScopedClassTarget(*id, opt_sidx))
        if (auto res = walk_class_str(*cid, false))
          return std::move(*res);
      if (!id->package_scope.empty())
        if (auto pv = lookup_pkg(id->package_scope, false))
          return std::move(*pv);
      return err("non-constant string identifier");
    }
    std::optional<std::string> local_pv;
    if (ForEachLocalImportPkg(
            id->name,
            [&](const std::string& p) {
              return (local_pv = lookup_pkg(p, false)).has_value() || non_str_hit;
            },
            eff_fb))
      return non_str_hit ? err("non-string parameter") : Result<std::string>(std::move(*local_pv));
    if (current_class_.IsValid()) {
      if (auto res = walk_class_str(current_class_, true))
        return std::move(*res);
      if (current_class_.Index() < class_owner_inst_by_id_.size() &&
          class_owner_inst_by_id_[current_class_.Index()])
        if (auto res = check_body(class_owner_inst_by_id_[current_class_.Index()]->Body()))
          return std::move(*res);
    }
    if (!eff_pkg.empty()) {
      if (auto pv = lookup_pkg(eff_pkg, true))
        return std::move(*pv);
      if (non_str_hit)
        return err("non-string parameter");
    }
    if (current_class_.IsValid()) {
      ClassId w = current_class_;
      for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
        if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
          for (const lang::ImportDecl& imp : class_ast_by_id_[w.Index()]->imports)
            if (imp.symbol_name == "*" || imp.symbol_name == id->name)
              if (auto pv = lookup_pkg(imp.package_name, false))
                return std::move(*pv);
        if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty())
          if (auto pv = lookup_pkg(class_pkg_by_id_[w.Index()], false))
            return std::move(*pv);
        w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                 : ClassId::Invalid();
      }
    }
    const bool allow_scope =
        sidx < scopes_.size() && eff_pkg.empty() &&
        (!current_class_.IsValid() ||
         (current_class_.Index() < class_owner_inst_by_id_.size() &&
          class_owner_inst_by_id_[current_class_.Index()] == scopes_[sidx].elab));
    if (allow_scope) {
      if (active_gen_ctx_)
        if (auto res = check_body(*active_gen_ctx_))
          return std::move(*res);
      if (LookupScopeSignal(sidx, id->name) || LookupScopeArray(sidx, id->name) ||
          scopes_[sidx].inout_aliases.contains(id->name))
        return err("non-constant signal");
      if (const auto* el = scopes_[sidx].elab) {
        if (auto res = check_body(el->Body()))
          return std::move(*res);
        if (el->decl)
          for (const lang::ModuleItem& item : el->decl->items)
            if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                imp && (imp->symbol_name == "*" || imp->symbol_name == id->name))
              if (auto pv = lookup_pkg(imp->package_name, false))
                return std::move(*pv);
      }
    }
    if (eff_pkg.empty()) {
      if (auto uv = lookup_unit())
        return std::move(*uv);
      if (non_str_hit)
        return err("non-string parameter");
      for (const lang::ImportDecl& imp : elab_.unit_imports)
        if (imp.symbol_name == "*" || imp.symbol_name == id->name)
          if (auto pv = lookup_pkg(imp.package_name, false))
            return std::move(*pv);
    }
    return err("non-constant string identifier");
  }

  auto eval_concat = [&](const std::vector<lang::ExprPtr>& elems) -> Result<std::string> {
    std::string out;
    for (const lang::ExprPtr& el : elems) {
      if (!el)
        return err("empty concat element");
      SVPP_ASSIGN_OR_RETURN(std::string part, EvalStaticString(*el, sidx, fb));
      out += part;
    }
    return out;
  };
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&e.node); cat && !cat->elements.empty())
    return eval_concat(cat->elements);
  if (const auto* rep = std::get_if<lang::ReplicateExpr>(&e.node);
      rep && rep->count && !rep->elements.empty()) {
    SVPP_ASSIGN_OR_RETURN(const int64_t cnt, EvalStaticI64(*rep->count, sidx, fb));
    if (cnt < 0 || cnt > 65536)
      return err("invalid static string replication count");
    SVPP_ASSIGN_OR_RETURN(const std::string unit, eval_concat(rep->elements));
    const auto ucnt = static_cast<size_t>(cnt);
    if (ucnt > 0u && unit.size() > (size_t{1} << 20) / ucnt)
      return err("static string replication too large");
    std::string out;
    out.reserve(unit.size() * ucnt);
    for (size_t i = 0u; i < ucnt; ++i)
      out += unit;
    return out;
  }
  if (const auto* t = std::get_if<lang::TernaryExpr>(&e.node);
      t && t->cond && t->then_expr && t->else_expr) {
    SVPP_ASSIGN_OR_RETURN(const Logic4 cond, EvalStaticLogic(*t->cond, sidx, fb));
    if (!cond.IsKnown())
      return err("unknown condition in static string ternary");
    return EvalStaticString(cond.IsTrue() ? *t->then_expr : *t->else_expr, sidx, fb);
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node); ix && ix->base && ix->index) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&ix->base->node)) {
      SVPP_ASSIGN_OR_RETURN(const int64_t idx, EvalStaticI64(*ix->index, sidx, fb));
      const bool unqual = bid->package_scope.empty() && bid->scope_chain.empty();
      if (eff_fb && unqual)
        if (const auto it = eff_fb->local_array_params.find(bid->name);
            it != eff_fb->local_array_params.end()) {
          auto sv = LookupClassArrayStrElem(it->second, idx);
          return sv ? Result<std::string>(std::move(*sv)) : err("non-string array localparam");
        }
      if (const auto* ca = LookupClassConstArrayParam(*bid, opt_sidx, eff_fb)) {
        auto sv = LookupClassArrayStrElem(*ca, idx);
        return sv ? Result<std::string>(std::move(*sv)) : err("non-string class array param");
      }
      if (unqual && opt_sidx)
        if (const auto* av = LookupScopeArrayParam(*opt_sidx, bid->name);
            av && idx >= 0 && static_cast<size_t>(idx) < av->size())
          if (const auto* sv = std::get_if<std::string>(&(*av)[static_cast<size_t>(idx)]))
            return *sv;
      auto idx_agg = [&](const auto& map) -> std::optional<std::string> {
        const auto it = map.find(bid->name);
        const auto* el =
            (it != map.end() && it->second) ? lang::IndexAggregate(*it->second, idx) : nullptr;
        return (el && el->IsString()) ? std::optional<std::string>(*el->AsString()) : std::nullopt;
      };
      auto idx_pkg_agg = [&](const std::string& p) -> std::optional<std::string> {
        if (p == "$unit")
          return elab_.unit_scope ? idx_agg(elab_.unit_scope->aggregate_params) : std::nullopt;
        const auto pit = elab_.package_aggregate_params.find(p);
        return pit != elab_.package_aggregate_params.end() ? idx_agg(pit->second) : std::nullopt;
      };
      std::unordered_set<std::string> visited_arr_pkgs;
      auto search_pkg_str_agg = [&](const std::string& p,
                                    bool unexp) -> std::optional<std::string> {
        if (unexp)
          visited_arr_pkgs.clear();
        std::optional<std::string> found;
        (void)VisitPackageGraph(
            elab_, p, bid->name, visited_arr_pkgs, 0u, unexp,
            [&](const std::string& pkg) { return (found = idx_pkg_agg(pkg)).has_value(); });
        return found;
      };
      auto search_imp_list = [&](const auto& imps) -> std::optional<std::string> {
        for (const lang::ImportDecl& imp : imps)
          if (imp.symbol_name == "*" || imp.symbol_name == bid->name)
            if (auto sv = search_pkg_str_agg(imp.package_name, false))
              return sv;
        return std::nullopt;
      };
      if (!bid->package_scope.empty() && bid->scope_chain.size() <= 1u) {
        if (auto sv = search_pkg_str_agg(bid->package_scope, false))
          return std::move(*sv);
      } else if (unqual) {
        std::optional<std::string> imp_sv;
        if (ForEachLocalImportPkg(
                bid->name,
                [&](const std::string& p) {
                  return (imp_sv = search_pkg_str_agg(p, false)).has_value();
                },
                eff_fb))
          return std::move(*imp_sv);
        if (!eff_pkg.empty())
          if (auto sv = search_pkg_str_agg(eff_pkg, true))
            return std::move(*sv);
        ClassId w = current_class_;
        for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
          if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
            if (auto sv = search_imp_list(class_ast_by_id_[w.Index()]->imports))
              return std::move(*sv);
          if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty())
            if (auto sv = search_pkg_str_agg(class_pkg_by_id_[w.Index()], false))
              return std::move(*sv);
          w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                   : ClassId::Invalid();
        }
        if (eff_pkg.empty() && active_gen_ctx_)
          if (auto sv = idx_agg(active_gen_ctx_->aggregate_params))
            return std::move(*sv);
        if (eff_pkg.empty() && opt_sidx && scopes_[*opt_sidx].elab) {
          if (const auto* ap = scopes_[*opt_sidx].elab->FindAggregateParam(bid->name); ap && *ap)
            if (const auto* el = lang::IndexAggregate(**ap, idx); el && el->IsString())
              return *el->AsString();
          if (scopes_[*opt_sidx].elab->decl)
            for (const auto& item : scopes_[*opt_sidx].elab->decl->items)
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp && (imp->symbol_name == "*" || imp->symbol_name == bid->name))
                if (auto sv = search_pkg_str_agg(imp->package_name, false))
                  return std::move(*sv);
        }
        if (auto sv = idx_pkg_agg("$unit")) return std::move(*sv);
        if (auto sv = search_imp_list(elab_.unit_imports)) return std::move(*sv);
      }
    }
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&e.node); mem != nullptr) {
    if (const auto agg = TryEvalAggregateMember(
            e, (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt, fb))
      if (const auto* sv = agg->AsString(); sv != nullptr) return *sv;
    if (mem->base && (mem->member == "toupper" || mem->member == "tolower")) {
      SVPP_ASSIGN_OR_RETURN(std::string recv, EvalStaticString(*mem->base, sidx, fb));
      return TransformAsciiCase(recv, mem->member == "toupper"), recv;
    }
  }
  if (const auto* call = std::get_if<lang::CallExpr>(&e.node); call && call->callee) {
    if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
        cid && cid->package_scope.empty() && cid->scope_chain.empty() &&
        (cid->name == "$sformatf" || cid->name == "$psprintf") && !call->args.empty() &&
        call->args[0]) {
      SVPP_ASSIGN_OR_RETURN(const std::string fmt_str, EvalStaticString(*call->args[0], sidx, fb));
      std::string out;
      size_t arg_idx = 1u;
      auto parse_num = [&](size_t& pos, uint32_t cap) {
        uint32_t v = 0u;
        while (pos < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[pos])) != 0)
          v = std::min<uint32_t>(cap, v * 10u + static_cast<uint32_t>(fmt_str[pos++] - '0'));
        return v;
      };
      for (size_t p = 0u; p < fmt_str.size();) {
        if (fmt_str[p] != '%') {
          out.push_back(fmt_str[p++]);
          continue;
        }
        if (++p < fmt_str.size() && fmt_str[p] == '%') {
          out.push_back('%'), ++p;
          continue;
        }
        const bool has_w =
            p < fmt_str.size() && std::isdigit(static_cast<unsigned char>(fmt_str[p])) != 0;
        const bool lead_zero = has_w && fmt_str[p] == '0';
        const uint32_t w = has_w ? parse_num(p, 1024u) : 0u;
        const bool has_prec = p < fmt_str.size() && fmt_str[p] == '.';
        const uint32_t prec = has_prec ? (++p, parse_num(p, 64u)) : 6u;
        if (p >= fmt_str.size() || arg_idx >= call->args.size() || !call->args[arg_idx])
          return err("invalid $sformatf constant spec");
        const char spec = fmt_str[p++];
        const lang::Expr& aexpr = *call->args[arg_idx++];
        std::string piece;
        if (spec == 's' || spec == 'S') {
          if (auto sv = EvalStaticString(aexpr, sidx, fb))
            piece = std::move(*sv);
          else if (auto lv = EvalStaticLogic(aexpr, sidx, fb))
            piece = UnpackLogicToString(*lv);
          else
            return err("non-constant $sformatf %s arg");
        } else if (spec == 'd' || spec == 'D') {
          SVPP_ASSIGN_OR_RETURN(const Logic4 lv, EvalStaticLogic(aexpr, sidx, fb));
          if (lv.Width() > 64u)
            return err("wide %d in static $sformatf");
          if (!lv.IsKnown())
            piece = "x";
          else if (lv.IsSigned())
            piece =
                fmt::format("{}", static_cast<int64_t>(lv.Resize(64u, true).ToU64().value_or(0u)));
          else
            piece = fmt::format("{}", lv.Resize(64u, false).ToU64().value_or(0u));
        } else if (spec == 'h' || spec == 'H' || spec == 'x' || spec == 'X') {
          SVPP_ASSIGN_OR_RETURN(const Logic4 lv, EvalStaticLogic(aexpr, sidx, fb));
          piece = FormatStaticHex(lv, has_w, spec == 'H' || spec == 'X');
        } else if (spec == 'b' || spec == 'B') {
          SVPP_ASSIGN_OR_RETURN(const Logic4 lv, EvalStaticLogic(aexpr, sidx, fb));
          piece = FormatStaticBin(lv, has_w);
        } else if (spec == 'f' || spec == 'F') {
          double rv = 0.0;
          if (auto r = EvalStaticReal(aexpr, sidx, fb))
            rv = *r;
          else if (auto lv = EvalStaticLogic(aexpr, sidx, fb); lv && lv->IsKnown())
            rv = lv->IsSigned() ? static_cast<double>(static_cast<int64_t>(
                                      lv->Resize(64u, true).ToU64().value_or(0u)))
                                : static_cast<double>(lv->Resize(64u, false).ToU64().value_or(0u));
          else
            return err("non-constant $sformatf %f arg");
          piece = has_prec ? fmt::format("{:.{}f}", rv, prec) : fmt::format("{:.6f}", rv);
        } else
          return err("unsupported static $sformatf specifier");
        if (has_w && w > piece.size()) {
          const bool radix_spec = (spec == 'h' || spec == 'H' || spec == 'x' || spec == 'X' ||
                                   spec == 'b' || spec == 'B');
          const bool zpad = radix_spec || (lead_zero && spec != 's' && spec != 'S');
          if (zpad && !piece.empty() && piece[0] == '-')
            piece.insert(1u, w - piece.size(), '0');
          else
            piece.insert(0u, w - piece.size(), zpad ? '0' : ' ');
        }
        out += piece;
      }
      if (arg_idx < call->args.size())
        return err("extra args in static $sformatf");
      return out;
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem && mem->base) {
      if ((mem->member == "toupper" || mem->member == "tolower") && call->args.empty()) {
        SVPP_ASSIGN_OR_RETURN(std::string recv, EvalStaticString(*mem->base, sidx, fb));
        TransformAsciiCase(recv, mem->member == "toupper");
        return recv;
      }
      if (mem->member == "substr" && call->args.size() == 2u && call->args[0] && call->args[1]) {
        SVPP_ASSIGN_OR_RETURN(const std::string recv, EvalStaticString(*mem->base, sidx, fb));
        SVPP_ASSIGN_OR_RETURN(const int64_t i, EvalStaticI64(*call->args[0], sidx, fb));
        SVPP_ASSIGN_OR_RETURN(const int64_t j, EvalStaticI64(*call->args[1], sidx, fb));
        if (i < 0 || j < i || static_cast<size_t>(j) >= recv.size())
          return std::string{};
        return recv.substr(static_cast<size_t>(i), static_cast<size_t>(j - i + 1));
      }
    }
  }
  return err("non-constant string expression");
}

void Lowerer::ScanClassMethodAndFieldSpecs(ClassId cid, const lang::ClassDecl& cls,
                                           std::optional<size_t> owner_sidx) {
  if (!cid.IsValid() || design_.classes.size() >= 32768u)
    return;
  static thread_local std::unordered_set<uint32_t> active_cids;
  const uint32_t cid_idx = static_cast<uint32_t>(cid.Index());
  if (!active_cids.insert(cid_idx).second)
    return;
  struct ActiveCidGuard {
    uint32_t id;
    ~ActiveCidGuard() { active_cids.erase(id); }
  } active_guard{cid_idx};

  const ScopedClassCtx cls_guard(current_class_, cid);
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, (cid.Index() < class_pkg_by_id_.size())
                                                     ? class_pkg_by_id_[cid.Index()]
                                                     : std::string{});

  struct Scanner {
    Lowerer& self;
    std::optional<size_t> sidx;
    bool Cap() const noexcept { return self.design_.classes.size() >= 32768u; }
    void BindTd(const lang::TypedefDecl& td) {
      Type(td.type);
      if (td.name.empty())
        return;
      auto rt = self.ResolveDataTypeFull(td.type, sidx);
      for (const lang::RangeDim& ud : td.unpacked_dims)
        if (ud.kind == lang::RangeDim::Kind::kQueue || ud.kind == lang::RangeDim::Kind::kDynamic ||
            ud.kind == lang::RangeDim::Kind::kAssociative)
          rt.unpacked_dims.push_back(
              lang::ResolvedUnpackedDim{.kind = ud.kind, .assoc_key_type = ud.assoc_key_type});
      self.block_typedefs_.insert_or_assign(td.name, std::move(rt));
    }
    void Args(const lang::CompactVector<lang::ClassParamArg>& pa) {
      for (const lang::ClassParamArg& a : pa)
        if (a.is_type && a.type_val)
          Type(*a.type_val);
        else
          Expr(a.expr_val.get());
    }
    void Chain(const lang::CompactVector<lang::ScopeSegment>& chain) {
      const bool lead_pkg =
          chain.size() > 1u && chain[0].param_args.empty() &&
          (chain[0].name == "$unit" || self.elab_.packages.contains(chain[0].name));
      std::string qual;
      for (size_t ci = lead_pkg ? 1u : 0u; ci < chain.size(); ++ci) {
        const auto& seg = chain[ci];
        qual = qual.empty() ? seg.name : (qual + "::" + seg.name);
        if (!seg.param_args.empty()) {
          Args(seg.param_args);
          self.InstantiateNestedClassSpec(lead_pkg ? (chain[0].name + "::" + qual) : qual,
                                          seg.param_args);
        } else
          self.InstantiateBareDefaultClassSpec(chain, ci, std::nullopt);
      }
    }
    void Exprs(std::span<const lang::ExprPtr> v) {
      for (const auto& e : v)
        Expr(e.get());
    }
    void Stmts(std::span<const lang::StmtPtr> v) {
      for (const auto& s : v)
        Stmt(s.get());
    }
    void Vars(std::span<const lang::VarDecl> v) {
      for (const auto& lv : v)
        Type(lv.type), Expr(lv.init.get());
    }
    void Type(const lang::DataType& dt) {
      if (Cap())
        return;
      if (!dt.scope_segments.empty())
        Chain(BuildDataTypeScopeChain(dt));
      if (!dt.class_param_args.empty())
        Args(dt.class_param_args),
            self.InstantiateNestedClassSpec(BuildDataTypeQualifiedBase(dt), dt.class_param_args);
      for (const lang::RangeDim& rd : dt.packed_dims)
        Expr(rd.msb.get()), Expr(rd.lsb.get());
      for (const lang::StructFieldDecl& sf : dt.struct_fields) {
        if (sf.type)
          Type(*sf.type);
        Expr(sf.default_init.get());
      }
      if (dt.enum_base)
        Type(*dt.enum_base);
      for (const lang::EnumMemberDecl& em : dt.enum_members)
        Expr(em.value.get());
      Expr(dt.type_op_expr.get());
    }
    void Expr(const lang::Expr* e) {
      if (!e || Cap())
        return;
      std::visit(
          [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::IdentExpr>)
              Chain(n.scope_chain);
            else if constexpr (std::is_same_v<T, lang::NewExpr>)
              Chain(n.scope_chain), Expr(n.array_size.get()), Exprs(n.args);
            else if constexpr (std::is_same_v<T, lang::CastExpr>) {
              Chain(n.scope_chain);
              if (n.target_data_type)
                Type(*n.target_data_type);
              Expr(n.width_expr.get()), Expr(n.operand.get());
            } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
              Chain(n.scope_chain);
              if (n.target_data_type)
                Type(*n.target_data_type);
              Expr(n.size_expr.get());
              for (const auto& it : n.items)
                Expr(it.key_expr.get()), Expr(it.value.get());
            } else if constexpr (std::is_same_v<T, lang::CallExpr>)
              Expr(n.callee.get()), Expr(n.array_with_expr.get()), Exprs(n.args);
            else if constexpr (std::is_same_v<T, lang::MemberExpr>)
              Expr(n.base.get());
            else if constexpr (std::is_same_v<T, lang::IndexExpr>)
              Expr(n.base.get()), Expr(n.index.get());
            else if constexpr (std::is_same_v<T, lang::SliceExpr>)
              Expr(n.base.get()), Expr(n.lhs.get()), Expr(n.rhs.get());
            else if constexpr (std::is_same_v<T, lang::UnaryExpr>)
              Expr(n.operand.get());
            else if constexpr (std::is_same_v<T, lang::BinaryExpr> ||
                               std::is_same_v<T, lang::AssignExpr>)
              Expr(n.lhs.get()), Expr(n.rhs.get());
            else if constexpr (std::is_same_v<T, lang::TernaryExpr>)
              Expr(n.cond.get()), Expr(n.then_expr.get()), Expr(n.else_expr.get());
            else if constexpr (std::is_same_v<T, lang::ConcatExpr>)
              Exprs(n.elements);
            else if constexpr (std::is_same_v<T, lang::ReplicateExpr>)
              Expr(n.count.get()), Exprs(n.elements);
            else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
              Expr(n.value.get());
              for (const auto& r : n.ranges)
                Expr(r.low.get()), Expr(r.high.get());
            } else if constexpr (std::is_same_v<T, lang::StreamExpr>) {
              if (n.slice_type)
                Type(*n.slice_type);
              Expr(n.slice_expr.get()), Exprs(n.elements);
            } else if constexpr (std::is_same_v<T, lang::TypeArgExpr>) {
              if (n.type)
                Type(*n.type);
            } else if constexpr (std::is_same_v<T, lang::TypeOpExpr>) {
              if (n.data_type)
                Type(*n.data_type);
              Expr(n.expr.get());
            } else if constexpr (std::is_same_v<T, lang::TaggedExpr>)
              Expr(n.value.get());
            else if constexpr (std::is_same_v<T, lang::MatchesExpr>)
              Expr(n.expr.get()), Expr(n.literal_pat.get());
          },
          e->node);
    }
    void Stmt(const lang::Stmt* s) {
      if (!s || Cap())
        return;
      std::visit(
          [&](const auto& n) {
            using T = std::decay_t<decltype(n)>;
            if constexpr (std::is_same_v<T, lang::BlockStmt>) {
              const ScopedScopeState td_guard(self.active_local_imports_, n.local_imports,
                                              self.block_typedefs_);
              for (const auto& td : n.local_typedefs)
                if (td)
                  BindTd(*td);
              Vars(n.local_vars), Stmts(n.stmts);
            } else if constexpr (std::is_same_v<T, lang::ForkStmt>)
              Vars(n.locals), Stmts(n.branches);
            else if constexpr (std::is_same_v<T, lang::AssignStmt>)
              Expr(n.lhs.get()), Expr(n.rhs.get()), Expr(n.intra_delay.get()),
                  Expr(n.intra_cycle_delay.get());
            else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>)
              Expr(n.lhs.get()), Expr(n.rhs.get());
            else if constexpr (std::is_same_v<T, lang::ExprStmt>)
              Expr(n.expr.get());
            else if constexpr (std::is_same_v<T, lang::IfStmt>)
              Expr(n.cond.get()), Stmt(n.then_branch.get()), Stmt(n.else_branch.get());
            else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
              Expr(n.selector.get());
              for (const auto& ci : n.items)
                Exprs(ci.patterns), Stmt(ci.body.get());
            } else if constexpr (std::is_same_v<T, lang::ForStmt>)
              Vars(n.init_vars), Stmts(n.init_stmts), Expr(n.cond.get()), Stmts(n.step_stmts),
                  Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::ForeachStmt>)
              Expr(n.array_expr.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::WhileStmt> ||
                               std::is_same_v<T, lang::WaitStmt>)
              Expr(n.cond.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::RepeatStmt>)
              Expr(n.count.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::ForeverStmt>)
              Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::DelayStmt>)
              Expr(n.delay.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
              for (const auto& term : n.control.terms)
                Expr(term.expr.get()), Expr(term.iff_expr.get());
              Stmt(n.body.get());
            } else if constexpr (std::is_same_v<T, lang::WaitOrderStmt>)
              Exprs(n.events), Stmt(n.pass_stmt.get()), Stmt(n.fail_stmt.get());
            else if constexpr (std::is_same_v<T, lang::TriggerStmt>)
              Expr(n.delay.get()), Expr(n.event_expr.get());
            else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>)
              Expr(n.cycles.get()), Stmt(n.body.get());
            else if constexpr (std::is_same_v<T, lang::ReturnStmt>)
              Expr(n.value.get());
            else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>)
              Expr(n.cond.get()), Stmt(n.pass_stmt.get()), Stmt(n.fail_stmt.get());
            else if constexpr (std::is_same_v<T, lang::ExpectStmt>)
              Stmt(n.pass_stmt.get()), Stmt(n.fail_stmt.get());
            else if constexpr (std::is_same_v<T, lang::CheckerInstStmt>)
              for (const auto& pc : n.port_conns)
                Expr(pc.second.get());
          },
          s->node);
    }
    void Sub(const lang::SubprogramDecl& sub) {
      const ScopedScopeState td_guard(self.active_local_imports_, sub.local_imports,
                                      self.block_typedefs_);
      for (const auto& td : sub.local_typedefs)
        BindTd(td);
      Type(sub.return_type);
      for (const auto& arg : sub.args)
        Type(arg.type), Expr(arg.default_value.get());
      Vars(sub.local_vars), Stmts(sub.body);
    }
  } sc{*this, owner_sidx};

  for (const lang::VarDecl& f : cls.fields)
    sc.Type(f.type), sc.Expr(f.init.get());
  for (const lang::SubprogramDecl& m : cls.methods)
    sc.Sub(m);

  const std::string oob_prefix = cls.name + "::";
  const std::string owner_pkg =
      (cid.Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[cid.Index()] : current_pkg_ctx_;
  if (!owner_pkg.empty()) {
    if (const auto pit = pkg_oob_methods_by_class_.find(owner_pkg);
        pit != pkg_oob_methods_by_class_.end()) {
      if (const auto cit = pit->second.find(cls.name); cit != pit->second.end()) {
        for (const lang::SubprogramDecl* sub : cit->second)
          sc.Sub(*sub);
      }
    }
  } else {
    for (const auto& [uname, usub] : elab_.unit_subprograms)
      if (usub && uname.starts_with(oob_prefix))
        sc.Sub(*usub);
    const lang::ElaboratedInstance* owner_inst = (cid.Index() < class_owner_inst_by_id_.size())
                                                     ? class_owner_inst_by_id_[cid.Index()]
                                                     : nullptr;
    if (!owner_inst && owner_sidx && *owner_sidx < scopes_.size())
      owner_inst = scopes_[*owner_sidx].elab;
    if (owner_inst)
      for (const lang::SubprogramDecl* sub : owner_inst->Subprograms())
        if (sub && sub->name.starts_with(oob_prefix))
          sc.Sub(*sub);
  }
}

}  // namespace svpp::frontend::detail
