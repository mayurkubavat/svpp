/**
 * @file lower_const_func_eval.cpp
 * @brief Bounded pure constant-function evaluation for class/package/local `localparam` folding.
 */
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

const LocalFrameBuilder* SetActiveLocalFrame(const LocalFrameBuilder* fb) noexcept;

namespace {

constexpr uint32_t kMaxConstFnDepth = 16u;
constexpr uint32_t kMaxConstFnSteps = 4096u;

struct DepthGuard {
  uint32_t& slot;
  explicit DepthGuard(uint32_t& s) noexcept : slot(s) { ++slot; }
  ~DepthGuard() noexcept { --slot; }
};

struct ScopedFramePtr {
  const LocalFrameBuilder* prev;
  explicit ScopedFramePtr(const LocalFrameBuilder* next) noexcept
      : prev(SetActiveLocalFrame(next)) {}
  ~ScopedFramePtr() noexcept { SetActiveLocalFrame(prev); }
  ScopedFramePtr(const ScopedFramePtr&) = delete;
  ScopedFramePtr& operator=(const ScopedFramePtr&) = delete;
};

Logic4 CoerceToField(const Logic4& v, uint32_t w, bool sg, bool fs) {
  const uint32_t eff_w = std::max<uint32_t>(1u, w);
  Logic4 out = v.Resize(eff_w, v.IsSigned());
  if (out.IsSigned() != sg) {
    out = out.Resize(eff_w, sg);
  }
  return fs ? out : out.ToTwoState();
}

bool IsIntegralConstFnType(const lang::ResolvedType& rt) noexcept {
  if (rt.kind == lang::BaseTypeKind::kVoid || rt.kind == lang::BaseTypeKind::kReal ||
      rt.kind == lang::BaseTypeKind::kString || rt.kind == lang::BaseTypeKind::kEvent ||
      rt.kind == lang::BaseTypeKind::kChandle || rt.kind == lang::BaseTypeKind::kVirtualInterface ||
      rt.kind == lang::BaseTypeKind::kNamed) {
    return false;
  }
  if (!rt.unpacked_dims.empty()) {
    return false;
  }
  if (!rt.struct_fields.empty() && !rt.is_packed) {
    return false;
  }
  return rt.width > 0u;
}

}  // namespace

std::optional<Result<Logic4>> Lowerer::EvalPureConstFuncCall(const lang::CallExpr& call,
                                                             const lang::IdentExpr& cid,
                                                             size_t sidx,
                                                             const LocalFrameBuilder* fb) const {
  if (cid.name.empty() || cid.name[0] == '$' || cid.name == "new") {
    return std::nullopt;
  }
  static thread_local uint32_t const_fn_depth = 0u;
  if (const_fn_depth >= kMaxConstFnDepth) {
    return std::nullopt;
  }
  const std::optional<size_t> opt_sidx =
      (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  const std::string eff_pkg =
      !current_pkg_ctx_.empty()
          ? current_pkg_ctx_
          : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                 ? class_pkg_by_id_[current_class_.Index()]
                 : std::string{});

  const lang::SubprogramDecl* fn_decl = nullptr;
  std::string fn_pkg;
  ClassId fn_cls = ClassId::Invalid();
  bool fn_is_inst_local = false;

  auto find_cls_fn = [&](ClassId start) -> bool {
    ClassId w = start;
    for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
      if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()]) {
        for (const lang::SubprogramDecl& m : class_ast_by_id_[w.Index()]->methods) {
          if (!m.is_task && !m.is_pure && !m.body.empty() && m.name == cid.name) {
            fn_decl = &m;
            fn_cls = w;
            fn_pkg =
                (w.Index() < class_pkg_by_id_.size()) ? class_pkg_by_id_[w.Index()] : std::string{};
            fn_is_inst_local = (w.Index() < class_owner_inst_by_id_.size() &&
                                class_owner_inst_by_id_[w.Index()] != nullptr);
            return true;
          }
        }
      }
      w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                               : ClassId::Invalid();
    }
    return false;
  };

  auto probe_pkg_fn = [&](const std::string& p) -> bool {
    if (p == "$unit") {
      if (const auto it = elab_.unit_subprograms.find(cid.name);
          it != elab_.unit_subprograms.end() && it->second && !it->second->is_task &&
          !it->second->body.empty()) {
        fn_decl = it->second;
        fn_pkg.clear();
        return true;
      }
      return false;
    }
    if (const auto pit = elab_.packages.find(p); pit != elab_.packages.end() && pit->second) {
      for (const auto& item : pit->second->items) {
        if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node);
            sub && !sub->is_task && !sub->body.empty() && sub->name == cid.name) {
          fn_decl = sub;
          fn_pkg = p;
          return true;
        }
      }
    }
    return false;
  };

  auto search_pkgs = [&](std::string_view explicit_pkg) -> bool {
    std::unordered_set<std::string> seen;
    auto visit = [&](const std::string& p, bool follow_imports) -> bool {
      if (p.empty() || !seen.insert(p).second) {
        return false;
      }
      if (probe_pkg_fn(p)) {
        return true;
      }
      if (follow_imports) {
        if (const auto pit = elab_.packages.find(p); pit != elab_.packages.end() && pit->second) {
          for (const auto& item : pit->second->items) {
            if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                imp && (imp->symbol_name == "*" || imp->symbol_name == cid.name) &&
                seen.insert(imp->package_name).second && probe_pkg_fn(imp->package_name)) {
              return true;
            }
          }
        }
      }
      return false;
    };
    if (!explicit_pkg.empty()) {
      return visit(std::string(explicit_pkg), false);
    }
    if (ForEachLocalImportPkg(
            cid.name, [&](const std::string& p) { return visit(p, false); }, eff_fb)) {
      return true;
    }
    if (!eff_pkg.empty() && visit(eff_pkg, true)) {
      return true;
    }
    ClassId w = current_class_;
    for (uint32_t d = 0u; d < 32u && w.IsValid(); ++d) {
      if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()]) {
        for (const auto& imp : class_ast_by_id_[w.Index()]->imports) {
          if ((imp.symbol_name == "*" || imp.symbol_name == cid.name) &&
              visit(imp.package_name, false)) {
            return true;
          }
        }
      }
      if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty() &&
          visit(class_pkg_by_id_[w.Index()], false)) {
        return true;
      }
      w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                               : ClassId::Invalid();
    }
    if (opt_sidx && eff_pkg.empty() && scopes_[*opt_sidx].elab && scopes_[*opt_sidx].elab->decl) {
      for (const auto& item : scopes_[*opt_sidx].elab->decl->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
            imp && (imp->symbol_name == "*" || imp->symbol_name == cid.name) &&
            visit(imp->package_name, false)) {
          return true;
        }
      }
    }
    if (eff_pkg.empty() && probe_pkg_fn("$unit")) {
      return true;
    }
    if (eff_pkg.empty()) {
      for (const auto& imp : elab_.unit_imports) {
        if ((imp.symbol_name == "*" || imp.symbol_name == cid.name) &&
            visit(imp.package_name, false)) {
          return true;
        }
      }
    }
    return false;
  };

  if (!cid.package_scope.empty() || !cid.scope_chain.empty()) {
    if (const auto scid = ResolveScopedClassTarget(cid, opt_sidx)) {
      (void)find_cls_fn(*scid);
    }
    if (!fn_decl && !cid.package_scope.empty()) {
      (void)search_pkgs(cid.package_scope);
    }
  } else {
    bool ok_fn = ForEachLocalImportPkg(
        cid.name, [&](const std::string& p) { return search_pkgs(p); }, eff_fb);
    if (!ok_fn && current_class_.IsValid()) {
      ok_fn = find_cls_fn(current_class_);
    }
    if (!ok_fn && opt_sidx && eff_pkg.empty() && scopes_[*opt_sidx].elab) {
      for (const lang::SubprogramDecl* sub : scopes_[*opt_sidx].elab->Subprograms()) {
        if (sub && !sub->is_task && !sub->body.empty() && sub->name == cid.name) {
          fn_decl = sub;
          fn_is_inst_local = true;
          ok_fn = true;
          break;
        }
      }
    }
    if (!ok_fn) {
      (void)search_pkgs({});
    }
  }
  if (!fn_decl || fn_decl->return_type.kind == lang::BaseTypeKind::kVoid) {
    return std::nullopt;
  }

  const DepthGuard fn_depth_guard(const_fn_depth);
  std::vector<const lang::Expr*> ordered(fn_decl->args.size(), nullptr);
  for (size_t ai = 0u; ai < call.args.size(); ++ai) {
    size_t slot = ai;
    if (ai < call.arg_names.size() && !call.arg_names[ai].empty()) {
      slot = fn_decl->args.size();
      for (size_t fi = 0u; fi < fn_decl->args.size(); ++fi) {
        if (fn_decl->args[fi].name == call.arg_names[ai]) {
          slot = fi;
          break;
        }
      }
    }
    if (slot >= fn_decl->args.size()) {
      return std::nullopt;
    }
    ordered[slot] = call.args[ai].get();
  }
  std::vector<std::optional<Logic4>> eval_args(fn_decl->args.size());
  for (size_t fi = 0u; fi < fn_decl->args.size(); ++fi) {
    if (fn_decl->args[fi].dir != lang::PortDir::kInput ||
        !fn_decl->args[fi].unpacked_dims.empty()) {
      return std::nullopt;
    }
    if (ordered[fi]) {
      auto av = EvalStaticLogic(*ordered[fi], sidx, fb);
      if (!av) {
        return std::nullopt;
      }
      eval_args[fi] = std::move(*av);
    }
  }

  // Isolate lexical scope: clear caller `block_typedefs_`, `active_local_imports_`, and (for
  // non-instance-local functions) `active_gen_ctx_` / `fn_sidx` so caller module symbols never
  // leak into package, `$unit`, or package-class constant functions.
  const size_t fn_sidx = fn_is_inst_local ? sidx : scopes_.size();
  const std::optional<size_t> fn_opt_sidx = fn_is_inst_local ? opt_sidx : std::nullopt;
  const ScopedClassCtx fn_cls_guard(current_class_, fn_cls);
  const ScopedPkgCtx fn_pkg_guard(current_pkg_ctx_, fn_pkg);
  LocalFrameBuilder fn_fb;
  struct FnCtxRestore {
    const std::vector<lang::ImportDecl>*& imp_s;
    const std::vector<lang::ImportDecl>* prev_i;
    std::unordered_map<std::string, lang::ResolvedType>& td_s;
    std::unordered_map<std::string, lang::ResolvedType> prev_t;
    const lang::GenerateContext*& gen_s;
    const lang::GenerateContext* prev_g;
    ~FnCtxRestore() {
      imp_s = prev_i;
      td_s = std::move(prev_t);
      gen_s = prev_g;
    }
  } fn_restore{active_local_imports_, active_local_imports_, block_typedefs_,
               block_typedefs_,       active_gen_ctx_,       active_gen_ctx_};
  block_typedefs_.clear();
  if (!fn_is_inst_local) {
    active_gen_ctx_ = nullptr;
  }

  fn_fb.local_imports.assign(fn_decl->local_imports.begin(), fn_decl->local_imports.end());
  active_local_imports_ = fn_fb.local_imports.empty() ? nullptr : &fn_fb.local_imports;
  const ScopedFramePtr fp_guard(&fn_fb);
  for (const auto& td : fn_decl->local_typedefs) {
    if (!td.name.empty()) {
      lang::ResolvedType trt = ResolveDataTypeFull(td.type, fn_opt_sidx);
      for (size_t di = 0u; di < td.unpacked_dims.size(); ++di) {
        trt.unpacked_dims.push_back(lang::ResolvedUnpackedDim{});
      }
      block_typedefs_.insert_or_assign(td.name, std::move(trt));
    }
  }

  std::unordered_map<std::string, lang::ResolvedType> var_rts;
  const lang::ResolvedType ret_rt = ResolveDataTypeFull(fn_decl->return_type, fn_opt_sidx);
  if (!IsIntegralConstFnType(ret_rt) || !ret_rt.unpacked_dims.empty()) {
    return std::nullopt;
  }
  const size_t sep = fn_decl->name.rfind("::");
  const std::string ret_name =
      (sep != std::string::npos) ? fn_decl->name.substr(sep + 2u) : fn_decl->name;
  var_rts.insert_or_assign(ret_name, ret_rt);
  fn_fb.local_val_params.insert_or_assign(ret_name, DefaultInitForType(ret_rt));
  for (size_t fi = 0u; fi < fn_decl->args.size(); ++fi) {
    const auto& fa = fn_decl->args[fi];
    const lang::ResolvedType fart = ResolveDataTypeFull(fa.type, fn_opt_sidx);
    if (!IsIntegralConstFnType(fart)) {
      return std::nullopt;
    }
    if (eval_args[fi]) {
      fn_fb.local_val_params.insert_or_assign(
          fa.name, CoerceToField(*eval_args[fi], fart.width, fart.is_signed, fart.four_state));
    } else if (fa.default_value) {
      auto dv = EvalStaticLogic(*fa.default_value, fn_sidx, &fn_fb);
      if (!dv) {
        return std::nullopt;
      }
      fn_fb.local_val_params.insert_or_assign(
          fa.name, CoerceToField(*dv, fart.width, fart.is_signed, fart.four_state));
    } else {
      return std::nullopt;
    }
    var_rts.insert_or_assign(fa.name, fart);
  }

  auto bind_fn_var = [&](const lang::VarDecl& lv) -> bool {
    const lang::ResolvedType lrt = ResolveDataTypeFull(lv.type, fn_opt_sidx);
    if (lv.is_localparam && lv.init) {
      return TryBindLocalParam(lv, lrt, fn_fb, fn_sidx);
    }
    if (lv.is_static || !lv.unpacked_dims.empty() || !IsIntegralConstFnType(lrt)) {
      return false;
    }
    Logic4 iv = DefaultInitForType(lrt);
    if (lv.init) {
      auto r = EvalStaticLogic(*lv.init, fn_sidx, &fn_fb);
      if (!r) {
        return false;
      }
      iv = CoerceToField(*r, lrt.width, lrt.is_signed, lrt.four_state);
    }
    fn_fb.local_val_params.insert_or_assign(lv.name, std::move(iv));
    var_rts.insert_or_assign(lv.name, lrt);
    return true;
  };
  for (const auto& lv : fn_decl->local_vars) {
    if (!bind_fn_var(lv)) {
      return std::nullopt;
    }
  }

  uint32_t steps = 0u;
  bool returned = false;
  bool broke = false;
  bool continued = false;
  bool exec_ok = true;
  auto apply_assign = [&](const lang::Expr& lhs_e, const lang::Expr& rhs_e,
                          std::optional<lang::BinaryOp> comp_op) {
    auto rhs_v = EvalStaticLogic(rhs_e, fn_sidx, &fn_fb);
    if (!rhs_v) {
      exec_ok = false;
      return;
    }
    if (const auto* lid = std::get_if<lang::IdentExpr>(&lhs_e.node);
        lid && lid->package_scope.empty() && lid->scope_chain.empty()) {
      const auto vrt_it = var_rts.find(lid->name);
      if (vrt_it == var_rts.end()) {
        exec_ok = false;
        return;
      }
      Logic4 next_v = *rhs_v;
      if (comp_op) {
        std::string raw = rhs_v->FormatCompactSv();
        if (rhs_v->IsSigned()) {
          if (const size_t q = raw.find('\''); q != std::string::npos) {
            raw.insert(q + 1u, "s");
          }
        }
        lang::Expr bin_e{
            .node =
                lang::BinaryExpr{
                    .op = *comp_op,
                    .lhs = std::make_unique<lang::Expr>(
                        lang::Expr{.node = lang::IdentExpr{.name = lid->name}, .loc = lhs_e.loc}),
                    .rhs = std::make_unique<lang::Expr>(lang::Expr{
                        .node = lang::IntLiteralExpr{.raw = std::move(raw)}, .loc = rhs_e.loc})},
            .loc = lhs_e.loc};
        auto cv = EvalStaticLogic(bin_e, fn_sidx, &fn_fb);
        if (!cv) {
          exec_ok = false;
          return;
        }
        next_v = std::move(*cv);
      }
      const auto& vrt = vrt_it->second;
      fn_fb.local_val_params.insert_or_assign(
          lid->name, CoerceToField(next_v, vrt.width, vrt.is_signed, vrt.four_state));
      return;
    }
    if (const auto* lix = std::get_if<lang::IndexExpr>(&lhs_e.node);
        lix && lix->base && lix->index && !comp_op) {
      if (const auto* lid = std::get_if<lang::IdentExpr>(&lix->base->node);
          lid && lid->package_scope.empty() && lid->scope_chain.empty()) {
        const auto vit = fn_fb.local_val_params.find(lid->name);
        const auto vrt_it = var_rts.find(lid->name);
        if (vit != fn_fb.local_val_params.end() && vrt_it != var_rts.end()) {
          const auto& vrt = vrt_it->second;
          if (vrt.packed_dims.size() > 1u || vrt.packed_elem_width > 1u) {
            exec_ok = false;
            return;
          }
          if (auto idx_r = EvalStaticI64(*lix->index, fn_sidx, &fn_fb)) {
            const int32_t lsb = vrt.lsb;
            const bool desc = (vrt.msb >= vrt.lsb);
            const int64_t pos = desc ? (*idx_r - lsb) : (lsb - *idx_r);
            if (pos >= 0 && static_cast<uint64_t>(pos) < vit->second.Width()) {
              Bit4 b = rhs_v->Bit(0u);
              if (!vrt.four_state && (b == Bit4::kX || b == Bit4::kZ)) {
                b = Bit4::kZero;
              }
              vit->second.SetBit(static_cast<uint32_t>(pos), b);
            }
            return;
          }
        }
      }
    }
    exec_ok = false;
  };
  auto commit_scope = [&](auto& sv_vals, auto& sv_rts,
                          const std::unordered_set<std::string>& shadowed) {
    for (auto& [k, v] : sv_vals) {
      if (shadowed.contains(k)) {
        continue;
      }
      if (const auto it = fn_fb.local_val_params.find(k); it != fn_fb.local_val_params.end()) {
        v = it->second;
      }
    }
    fn_fb.local_val_params = std::move(sv_vals);
    var_rts = std::move(sv_rts);
  };

  auto exec_stmt = [&](auto&& self, const lang::Stmt* st) -> void {
    if (!exec_ok || returned || broke || continued || !st) {
      return;
    }
    if (++steps > kMaxConstFnSteps) {
      exec_ok = false;
      return;
    }
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::BlockStmt>) {
            auto sv_vals = fn_fb.local_val_params;
            auto sv_rts = var_rts;
            std::unordered_set<std::string> shadowed;
            for (const auto& lv : node.local_vars) {
              shadowed.insert(lv.name);
              if (!bind_fn_var(lv)) {
                exec_ok = false;
                break;
              }
            }
            for (const auto& s : node.stmts) {
              self(self, s.get());
              if (!exec_ok || returned || broke || continued) {
                break;
              }
            }
            commit_scope(sv_vals, sv_rts, shadowed);
          } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
            if (node.value) {
              if (auto rv = EvalStaticLogic(*node.value, fn_sidx, &fn_fb)) {
                fn_fb.local_val_params.insert_or_assign(
                    ret_name,
                    CoerceToField(*rv, ret_rt.width, ret_rt.is_signed, ret_rt.four_state));
              } else {
                exec_ok = false;
              }
            }
            returned = true;
          } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
            if (node.kind == lang::AssignKind::kBlocking && node.lhs && node.rhs) {
              apply_assign(*node.lhs, *node.rhs, node.compound_op);
            } else {
              exec_ok = false;
            }
          } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
            if (!node.expr) {
              return;
            }
            if (const auto* ae = std::get_if<lang::AssignExpr>(&node.expr->node);
                ae && ae->lhs && ae->rhs) {
              apply_assign(*ae->lhs, *ae->rhs, ae->compound_op);
            } else if (const auto* ue = std::get_if<lang::UnaryExpr>(&node.expr->node);
                       ue && ue->operand && ue->op >= lang::UnaryOp::kPreInc) {
              const lang::Expr one{.node = lang::IntLiteralExpr{.raw = "1"},
                                   .loc = ue->operand->loc};
              const auto op =
                  (ue->op == lang::UnaryOp::kPreInc || ue->op == lang::UnaryOp::kPostInc)
                      ? lang::BinaryOp::kAdd
                      : lang::BinaryOp::kSub;
              apply_assign(*ue->operand, one, op);
            } else {
              exec_ok = false;
            }
          } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
            if (!node.cond) {
              exec_ok = false;
            } else if (auto cv = EvalStaticLogic(*node.cond, fn_sidx, &fn_fb)) {
              self(self, cv->IsTrue() ? node.then_branch.get() : node.else_branch.get());
            } else {
              exec_ok = false;
            }
          } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
            if (!node.selector || node.kind != lang::CaseKind::kCase) {
              exec_ok = false;
              return;
            }
            auto sel = EvalStaticLogic(*node.selector, fn_sidx, &fn_fb);
            if (!sel || !sel->IsKnown()) {
              exec_ok = false;
              return;
            }
            const lang::Stmt* def_b = nullptr;
            bool matched = false;
            for (const auto& ci : node.items) {
              if (ci.is_default) {
                def_b = ci.body.get();
                continue;
              }
              for (const auto& pe : ci.patterns) {
                if (!pe) {
                  continue;
                }
                auto pv = EvalStaticLogic(*pe, fn_sidx, &fn_fb);
                if (!pv || !pv->IsKnown()) {
                  exec_ok = false;
                  return;
                }
                const uint32_t cmp_w = std::max(sel->Width(), pv->Width());
                const bool both_sgn = sel->IsSigned() && pv->IsSigned();
                const Logic4 sl = sel->Resize(cmp_w, both_sgn);
                const Logic4 pl = pv->Resize(cmp_w, both_sgn);
                if (sl == pl) {
                  self(self, ci.body.get());
                  matched = true;
                  break;
                }
              }
              if (matched) {
                break;
              }
            }
            if (!matched && def_b) {
              self(self, def_b);
            }
          } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
            auto sv_vals = fn_fb.local_val_params;
            auto sv_rts = var_rts;
            std::unordered_set<std::string> shadowed;
            for (const auto& iv : node.init_vars) {
              shadowed.insert(iv.name);
              if (!bind_fn_var(iv)) {
                exec_ok = false;
                break;
              }
            }
            for (const auto& is : node.init_stmts) {
              self(self, is.get());
            }
            while (exec_ok && !returned && !broke) {
              if (++steps > kMaxConstFnSteps) {
                exec_ok = false;
                break;
              }
              if (node.cond) {
                auto cv = EvalStaticLogic(*node.cond, fn_sidx, &fn_fb);
                if (!cv || !cv->IsTrue()) {
                  exec_ok = exec_ok && cv.has_value();
                  break;
                }
              }
              self(self, node.body.get());
              continued = false;
              if (!exec_ok || returned || broke) {
                break;
              }
              for (const auto& ss : node.step_stmts) {
                self(self, ss.get());
              }
            }
            broke = false;
            commit_scope(sv_vals, sv_rts, shadowed);
          } else if constexpr (std::is_same_v<T, lang::WhileStmt>) {
            auto check_cond = [&]() {
              if (!node.cond) {
                return true;
              }
              auto cv = EvalStaticLogic(*node.cond, fn_sidx, &fn_fb);
              exec_ok = exec_ok && cv.has_value();
              return cv && cv->IsTrue();
            };
            while (exec_ok && !returned && !broke) {
              if (++steps > kMaxConstFnSteps) {
                exec_ok = false;
                break;
              }
              if (!node.is_do_while && !check_cond()) {
                break;
              }
              self(self, node.body.get());
              continued = false;
              if (!exec_ok || returned || broke || (node.is_do_while && !check_cond())) {
                break;
              }
            }
            broke = false;
          } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
            auto cnt_r = node.count
                             ? EvalStaticI64(*node.count, fn_sidx, &fn_fb)
                             : Result<int64_t>(std::unexpected(Error::Make(
                                   ErrorCode::kElaboration, "bad repeat", SourceLoc::Unknown())));
            if (!cnt_r || *cnt_r < 0 || *cnt_r > 4096) {
              exec_ok = false;
              return;
            }
            for (int64_t r = 0; r < *cnt_r && exec_ok && !returned && !broke; ++r) {
              self(self, node.body.get());
              continued = false;
            }
            broke = false;
          } else if constexpr (std::is_same_v<T, lang::BreakStmt>) {
            broke = true;
          } else if constexpr (std::is_same_v<T, lang::ContinueStmt>) {
            continued = true;
          } else {
            exec_ok = false;
          }
        },
        st->node);
  };
  for (const auto& st : fn_decl->body) {
    exec_stmt(exec_stmt, st.get());
    if (!exec_ok || returned) {
      break;
    }
  }
  if (const auto rit = fn_fb.local_val_params.find(ret_name);
      exec_ok && rit != fn_fb.local_val_params.end()) {
    return CoerceToField(rit->second, ret_rt.width, ret_rt.is_signed, ret_rt.four_state);
  }
  return std::nullopt;
}

}  // namespace svpp::frontend::detail
