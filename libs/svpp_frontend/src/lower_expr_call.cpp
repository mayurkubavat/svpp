/**
 * @file lower_expr_call.cpp
 * @brief Call expression lowering for system functions, HVL/OOP methods, and user subprograms.
 */
#include <fmt/format.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Result<ir::IrExprPtr> Lowerer::LowerExprCall(const lang::CallExpr& node, std::optional<size_t> sidx,
                                             LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                             SourceLoc loc) {
  // §7.12 `item.index(1)` inside `with (expr)` array method clause!
  if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
      mem != nullptr && mem->member == "index" && fb != nullptr &&
      !fb->array_with_index_slots.empty()) {
    if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
        bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
      if (const auto iit = fb->array_with_index_slots.find(bid->name);
          iit != fb->array_with_index_slots.end()) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node =
                ir::LocalReadExpr{
                    .slot = iit->second, .width = 32, .is_signed = true, .four_state = false},
            .loc = loc,
        });
      }
    }
  }
  if (auto query = TryLowerSystemQuery(node, sidx, fb, pkg_ctx, loc)) {
    return std::move(*query);
  }
  // `$bits(type)` / `$bits(typedef)` / `$bits(fixed_array)` & §20.7 array query functions.
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && cid->name == "$bits") {
    if (auto bits_e = TryLowerBitsCall(node, sidx, fb, pkg_ctx, loc); bits_e.has_value()) {
      return std::move(*bits_e);
    }
  }
  if (auto aq_e = TryLowerArrayQueryCall(node, sidx, fb, pkg_ctx, loc); aq_e.has_value()) {
    return std::move(*aq_e);
  }
  // §7.12 array locator / reduction method call (`arr.find(...) with (...)`, `arr.sum()`).
  if (auto am_e = TryLowerArrayMethodExpr(node, sidx, fb, pkg_ctx, loc); am_e.has_value()) {
    return std::move(*am_e);
  }
  // `process::self()` / `std::process::self()` fine-grained process handle (IEEE §9.7).
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && cid->name == "self" && IsProcessScopeIdent(*cid)) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node =
            ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kProcessSelf, .args = {}, .arg_lvals = {}},
        .loc = loc,
    });
  }
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && !cid->name.empty() && cid->name[0] == '$') {
    if (auto io_fn = TryLowerIoSysFunc(node, cid->name, sidx, fb, pkg_ctx, loc);
        io_fn.has_value()) {
      return std::move(*io_fn);
    }
    ir::SysFuncIrExpr sf;
    if (cid->name == "$signed")
      sf.kind = ir::SysFuncKind::kSigned;
    else if (cid->name == "$unsigned")
      sf.kind = ir::SysFuncKind::kUnsigned;
    else if (cid->name == "$clog2")
      sf.kind = ir::SysFuncKind::kClog2;
    else if (cid->name == "$bits")
      sf.kind = ir::SysFuncKind::kBits;
    else if (cid->name == "$onehot")
      sf.kind = ir::SysFuncKind::kOneHot;
    else if (cid->name == "$onehot0")
      sf.kind = ir::SysFuncKind::kOneHot0;
    else if (cid->name == "$countones")
      sf.kind = ir::SysFuncKind::kCountOnes;
    else if (cid->name == "$countbits")
      sf.kind = ir::SysFuncKind::kCountBits;
    else if (cid->name == "$isunknown")
      sf.kind = ir::SysFuncKind::kIsUnknown;
    else if (cid->name == "$stime")
      sf.kind = ir::SysFuncKind::kStime;
    else if (cid->name == "$sformatf" || cid->name == "$psprintf")
      sf.kind = ir::SysFuncKind::kSformatf;
    else if (cid->name == "$cast")
      sf.kind = ir::SysFuncKind::kCast;
    else if (cid->name == "$sampled")
      sf.kind = ir::SysFuncKind::kSampled;
    else if (cid->name == "$past")
      sf.kind = ir::SysFuncKind::kPast;
    else if (cid->name == "$rose")
      sf.kind = ir::SysFuncKind::kRose;
    else if (cid->name == "$fell")
      sf.kind = ir::SysFuncKind::kFell;
    else if (cid->name == "$stable")
      sf.kind = ir::SysFuncKind::kStable;
    else if (cid->name == "$changed")
      sf.kind = ir::SysFuncKind::kChanged;
    else if (cid->name == "$fopen")
      sf.kind = ir::SysFuncKind::kFopen;
    else if (cid->name == "$feof")
      sf.kind = ir::SysFuncKind::kFeof;
    else if (cid->name == "$fgets")
      sf.kind = ir::SysFuncKind::kFgets;
    else if (cid->name == "$fscanf")
      sf.kind = ir::SysFuncKind::kFscanf;
    else if (cid->name == "$get_coverage")
      sf.kind = ir::SysFuncKind::kGetCoverage;
    else if (cid->name == "$test$plusargs")
      sf.kind = ir::SysFuncKind::kTestPlusargs;
    else if (cid->name == "$value$plusargs")
      sf.kind = ir::SysFuncKind::kValuePlusargs;
    else if (cid->name == "$random")
      sf.kind = ir::SysFuncKind::kRandom;
    else if (cid->name == "$urandom")
      sf.kind = ir::SysFuncKind::kUrandom;
    else if (cid->name == "$urandom_range")
      sf.kind = ir::SysFuncKind::kUrandomRange;
    else if (cid->name == "$system")
      sf.kind = ir::SysFuncKind::kSystem;
    else if (const auto rnm_k = TryClassifyRnmSysFunc(cid->name); rnm_k.has_value())
      sf.kind = *rnm_k;
    else
      sf.kind = ir::SysFuncKind::kTime;
    if (sf.kind == ir::SysFuncKind::kPast || sf.kind == ir::SysFuncKind::kRose ||
        sf.kind == ir::SysFuncKind::kFell || sf.kind == ir::SysFuncKind::kStable ||
        sf.kind == ir::SysFuncKind::kChanged) {
      if (const auto clk = ResolveSampledFuncClock(node.clocking_arg.get(), sidx);
          clk.has_value()) {
        sf.clock_sig = clk->first;
        sf.clock_edge = clk->second;
      }
    }
    for (const lang::ExprPtr& a : node.args) {
      if (a == nullptr) {
        sf.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::FromU64(1, 1, false)},
            .loc = loc,
        }));
        continue;
      }
      ir::IrExprPtr ia;
      if (sf.kind == ir::SysFuncKind::kSformatf &&
          TryLookupUnpackedArrayArg(*a, sidx, fb).has_value()) {
        if (auto arr_fmt = TryLowerFormatArgExpr(*a, sidx, fb, pkg_ctx); arr_fmt.has_value()) {
          SVPP_ASSIGN_OR_RETURN(ia, std::move(*arr_fmt));
        } else {
          SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
          AttachFormatPrintInfo(*ia, *a, sidx, fb);
        }
      } else {
        SVPP_ASSIGN_OR_RETURN(ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
        if (sf.kind == ir::SysFuncKind::kSformatf) {
          AttachFormatPrintInfo(*ia, *a, sidx, fb);
        }
      }
      sf.args.push_back(std::move(ia));
      if (sf.kind == ir::SysFuncKind::kCast || sf.kind == ir::SysFuncKind::kFgets ||
          sf.kind == ir::SysFuncKind::kFscanf || sf.kind == ir::SysFuncKind::kValuePlusargs ||
          (sf.kind >= ir::SysFuncKind::kDistUniform && sf.kind <= ir::SysFuncKind::kDistErlang)) {
        if (auto lv = LowerLvalue(*a, sidx, fb); lv.has_value()) {
          sf.arg_lvals.emplace_back(std::move(*lv));
        } else {
          sf.arg_lvals.emplace_back(std::nullopt);
        }
      }
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = loc});
  }

  // IEEE 1800-2023 §18.14.2: built-in `get_randstate()` / `srandom()` / `set_randstate()`.
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && current_class_.IsValid() &&
      (cid->name == "get_randstate" || cid->name == "srandom" || cid->name == "set_randstate") &&
      cid->package_scope.empty() && cid->scope_chain.empty()) {
    ir::HvlMethodCallIrExpr mc;
    mc.receiver = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = loc});
    mc.method = cid->name;
    SVPP_RETURN_IF_ERROR(
        LowerHvlCallArgs(node.args, sidx, fb, pkg_ctx, nullptr, false, loc, mc.args, mc.arg_lvals));
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
  }

  // `super.method(...)` expression call (direct base-class dispatch preserving `this`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
      mem != nullptr && std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
    if (!current_class_.IsValid()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "'super' used outside of class", loc));
    }
    const ClassId base_cid = design_.classes[current_class_.Index()].base_class;
    if (!base_cid.IsValid()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "'super' used in class with no base class", loc));
    }
    const ir::SimClassDef& base_def = design_.classes[base_cid.Index()];
    const auto mit = base_def.vtable.find(mem->member);
    if (mit == base_def.vtable.end()) {
      // IEEE 1800-2023 §18.6.1: built-in empty `pre_randomize()` / `post_randomize()`.
      if ((mem->member == "pre_randomize" || mem->member == "post_randomize") &&
          node.args.empty()) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(1, false)}, .loc = loc});
      }
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member), loc));
    }
    SVPP_RETURN_IF_ERROR(CheckMethodAccess(base_def, mem->member, loc));
    ir::FuncCallIrExpr fc;
    fc.subprogram_id = mit->second;
    fc.preserve_this = true;
    SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(mit->second, node.args, node.arg_names, sidx, fb,
                                              pkg_ctx, loc, fc.args, fc.arg_lvals));
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
  }

  // `std::randomize(...) [with { ... }]` or bare class `randomize()` expression
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && cid->name == "randomize") {
    SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(node, sidx, fb, pkg_ctx));
    return std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = std::make_unique<ir::RandomizeIrExpr>(std::move(re)), .loc = loc});
  }
  // Static `cg_type::get_coverage()` query (IEEE 1800 §19.8)
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && cid->name == "get_coverage" && !cid->package_scope.empty() &&
      design_.covergroup_by_name.contains(cid->package_scope)) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::CovTypeQueryIrExpr{.covergroup_type = cid->package_scope},
        .loc = loc,
    });
  }

  // HVL method call expression (`sem.try_get()`, `q.size()`, `q.pop_front()`,
  // `map.exists()`, `s.toupper()`, `obj.compute()`).
  if (auto mode_expr = TryLowerCrvModeExpr(node, sidx, fb, pkg_ctx, loc); mode_expr.has_value()) {
    return std::move(*mode_expr);
  }
  if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node); mem != nullptr) {
    if (mem->member == "randomize") {
      SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(node, sidx, fb, pkg_ctx));
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = std::make_unique<ir::RandomizeIrExpr>(std::move(re)), .loc = loc});
    }
    if (const auto hier_sub = TryResolveHierarchicalSubprogram(*mem, sidx, fb);
        hier_sub.has_value()) {
      ir::FuncCallIrExpr fc{.subprogram_id = *hier_sub};
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*hier_sub, node.args, node.arg_names, sidx, fb,
                                                pkg_ctx, loc, fc.args, fc.arg_lvals));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
    }
    const bool is_hier_scope_call =
        ResolveHierarchicalScopeTarget(*mem->base, sidx, fb).has_value();
    if (!is_hier_scope_call) {
      if (mem->member == "pop_front" || mem->member == "pop_back") {
        SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*mem->base, fb, loc));
      }
      SVPP_ASSIGN_OR_RETURN(const std::optional<uint32_t> static_id,
                            TryResolveStaticMethodOnHandle(*mem, sidx, fb, loc));
      if (static_id.has_value()) {
        ir::FuncCallIrExpr fc;
        fc.subprogram_id = *static_id;
        SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*static_id, node.args, node.arg_names, sidx, fb,
                                                  pkg_ctx, loc, fc.args, fc.arg_lvals));
        return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
      }
      std::optional<uint32_t> method_sub_id;
      std::optional<uint32_t> static_sub_id;
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto mit = cdef->vtable.find(mem->member); mit != cdef->vtable.end()) {
          method_sub_id = mit->second;
          static_sub_id = ResolveStaticMethodTarget(*cdef, mem->member);
        }
      } else if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
                 if_sidx.has_value() && *if_sidx < scopes_.size()) {
        const ScopeId sc_id = scopes_[*if_sidx].scope_id;
        if (sc_id.IsValid() && sc_id.Index() < design_.scopes.size()) {
          const auto& subs = design_.scopes[sc_id.Index()].subprograms;
          if (const auto mit = subs.find(mem->member); mit != subs.end()) {
            method_sub_id = mit->second;
          }
        }
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv, LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::move(recv);
      mc.method = mem->member;
      mc.static_subprogram_id = static_sub_id;
      if (method_sub_id.has_value() && *method_sub_id < design_.subprograms.size()) {
        SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*method_sub_id, node.args, node.arg_names, sidx,
                                                  fb, pkg_ctx, loc, mc.args, mc.arg_lvals,
                                                  &mc.default_arg_mask));
      } else {
        SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(node.args, sidx, fb, pkg_ctx, nullptr, false, loc,
                                              mc.args, mc.arg_lvals));
      }
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
    }
  }

  // Function/task/block-local `import pkg::*;` / `import pkg::sym;` unqualified call lookup
  // precedes enclosing class/module scopes per IEEE 1800-2023 §26.3.
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty()) {
    if (const auto local_sub = TryResolveLocalImportSubprogram(cid->name, fb);
        local_sub.has_value()) {
      ir::FuncCallIrExpr fc;
      fc.subprogram_id = *local_sub;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*local_sub, node.args, node.arg_names, sidx, fb,
                                                pkg_ctx, loc, fc.args, fc.arg_lvals));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
    }
  }

  // Bare class method call inside a class (`get_name()`, `get()`, `create(...)`).
  if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
      cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
      current_class_.IsValid()) {
    const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
    if (const auto smit = cdef.static_methods.find(cid->name); smit != cdef.static_methods.end()) {
      SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, loc));
      ir::FuncCallIrExpr fc;
      fc.subprogram_id = smit->second;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(smit->second, node.args, node.arg_names, sidx, fb,
                                                pkg_ctx, loc, fc.args, fc.arg_lvals));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
    }
    if (const auto vit = cdef.vtable.find(cid->name); vit != cdef.vtable.end()) {
      SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, loc));
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = loc});
      mc.method = cid->name;
      mc.static_subprogram_id = ResolveStaticMethodTarget(cdef, cid->name);
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(vit->second, node.args, node.arg_names, sidx, fb,
                                                pkg_ctx, loc, mc.args, mc.arg_lvals,
                                                &mc.default_arg_mask));
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
    }
    if ((cid->name == "pre_randomize" || cid->name == "post_randomize") && node.args.empty()) {
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = loc});
      mc.method = cid->name;
      return std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)), .loc = loc});
    }
    if (const auto enc_sm = LookupEnclosingStaticMethod(current_class_, cid->name);
        enc_sm.has_value()) {
      SVPP_RETURN_IF_ERROR(
          CheckMethodAccess(design_.classes[enc_sm->first.Index()], cid->name, loc));
      ir::FuncCallIrExpr fc;
      fc.subprogram_id = enc_sm->second;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(enc_sm->second, node.args, node.arg_names, sidx, fb,
                                                pkg_ctx, loc, fc.args, fc.arg_lvals));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
    }
  }

  auto sub_res = ResolveCallee(*node.callee, sidx, pkg_ctx);
  if (!sub_res.has_value()) {
    // Dependent static call on an unspecialized class type parameter
    // (e.g. `BUSTYPE::type_id::create("t")` inside `uvm_reg_predictor #(type
    // BUSTYPE=int)`).
    if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
        cid != nullptr && current_class_.IsValid() &&
        current_class_.Index() < class_ast_by_id_.size() &&
        current_class_.Index() < class_param_envs_.size()) {
      const std::string& head =
          !cid->scope_chain.empty() ? cid->scope_chain[0].name : cid->package_scope;
      if (IsUnspecializedTemplate(current_class_) && !head.empty() &&
          class_param_envs_[current_class_.Index()].type_params.contains(head)) {
        return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::NullIrExpr{}, .loc = loc});
      }
    }
    return std::unexpected(std::move(sub_res).error());
  }
  const uint32_t sub_id = *sub_res;
  ir::FuncCallIrExpr fc;
  fc.subprogram_id = sub_id;
  SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(sub_id, node.args, node.arg_names, sidx, fb, pkg_ctx,
                                            loc, fc.args, fc.arg_lvals));
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = loc});
}

namespace {

void EraseLocalNameConflicts(LocalFrameBuilder& fb, const std::string& name) {
  fb.slot_by_name.erase(name);
  fb.type_by_name.erase(name);
  fb.static_signals.erase(name);
  fb.static_types.erase(name);
  fb.static_arrays.erase(name);
  fb.local_val_params.erase(name);
  fb.local_real_params.erase(name);
  fb.local_str_params.erase(name);
  fb.local_array_params.erase(name);
}

}  // namespace

bool Lowerer::TryBindLocalParam(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                LocalFrameBuilder& fb, size_t eval_sidx) const {
  if (!lv.is_localparam || lv.init == nullptr) {
    return false;
  }

  const std::optional<size_t> opt_sidx =
      (eval_sidx < scopes_.size()) ? std::optional<size_t>{eval_sidx} : std::nullopt;

  // Case 1: Unpacked array localparam (`localparam T arr [L:R] = '{...};` or typedef-carried dim).
  const auto* eff_udims = EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, opt_sidx);
  if (eff_udims != nullptr && !eff_udims->empty()) {
    auto arr = (eff_udims->size() == 1u)
                   ? EvalConstArrayLocalParam(lrt, (*eff_udims)[0], *lv.init, eval_sidx, &fb)
                   : EvalConstArrayLocalParamNd(lrt, *eff_udims, *lv.init, eval_sidx, &fb);
    if (!arr.has_value()) {
      return false;
    }
    EraseLocalNameConflicts(fb, lv.name);
    fb.local_array_params.insert_or_assign(lv.name, std::move(*arr));
    return true;
  }

  // Case 2: Scalar real localparam.
  if (lrt.kind == lang::BaseTypeKind::kReal) {
    if (auto rv = EvalStaticReal(*lv.init, eval_sidx, &fb); rv.has_value()) {
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_real_params.insert_or_assign(lv.name, *rv);
      return true;
    }
    return false;
  }

  // Case 3: String localparam or constant string expression initializer.
  if (lrt.kind == lang::BaseTypeKind::kString) {
    if (auto sv = EvalStaticString(*lv.init, eval_sidx, &fb); sv.has_value()) {
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_str_params.insert_or_assign(lv.name, std::move(*sv));
      return true;
    }
    if (auto cv = EvalStaticLogic(*lv.init, eval_sidx, &fb); cv.has_value()) {
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_str_params.insert_or_assign(lv.name, UnpackLogicToString(*cv));
      return true;
    }
    return false;
  }
  if (auto sv = EvalStaticString(*lv.init, eval_sidx, &fb); sv.has_value()) {
    EraseLocalNameConflicts(fb, lv.name);
    if (IsExplicitIntegralParamType(lv.type, opt_sidx)) {
      fb.local_val_params.insert_or_assign(
          lv.name, PackStringLiteralToLogic4(*sv, lrt.width, lrt.is_signed));
    } else {
      fb.local_str_params.insert_or_assign(lv.name, std::move(*sv));
    }
    return true;
  }

  // Case 4: Scalar integral / untyped localparam.
  const bool is_untyped =
      (lv.type.kind == lang::BaseTypeKind::kLogic && lv.type.packed_dims.empty() &&
       !lv.type.is_signed && lv.type.type_name.empty());
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&lv.init->node); pat != nullptr) {
    if (auto pr = EvalStaticAssignPattern(*pat, is_untyped ? nullptr : &lrt, eval_sidx, &fb);
        pr.has_value() && pr->has_value()) {
      Logic4 coerced = **pr;
      if (!is_untyped && lrt.width > 0u) {
        coerced = coerced.Resize(lrt.width, coerced.IsSigned());
        if (coerced.IsSigned() != lrt.is_signed) {
          coerced = coerced.Resize(lrt.width, lrt.is_signed);
        }
        if (!lrt.four_state) {
          coerced = coerced.ToTwoState();
        }
      }
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_val_params.insert_or_assign(lv.name, std::move(coerced));
      return true;
    }
  }
  if (auto cv = EvalStaticLogic(*lv.init, eval_sidx, &fb); cv.has_value()) {
    Logic4 coerced = *cv;
    if (!is_untyped && lrt.width > 0u && lrt.kind != lang::BaseTypeKind::kString &&
        lrt.kind != lang::BaseTypeKind::kReal && lrt.kind != lang::BaseTypeKind::kNamed &&
        lrt.kind != lang::BaseTypeKind::kEvent && lrt.kind != lang::BaseTypeKind::kChandle &&
        lrt.kind != lang::BaseTypeKind::kVoid &&
        lrt.kind != lang::BaseTypeKind::kVirtualInterface) {
      coerced = coerced.Resize(lrt.width, coerced.IsSigned());
      if (coerced.IsSigned() != lrt.is_signed) {
        coerced = coerced.Resize(lrt.width, lrt.is_signed);
      }
      if (!lrt.four_state) {
        coerced = coerced.ToTwoState();
      }
    }
    EraseLocalNameConflicts(fb, lv.name);
    fb.local_val_params.insert_or_assign(lv.name, std::move(coerced));
    return true;
  }
  if (is_untyped) {
    if (auto rv = EvalStaticReal(*lv.init, eval_sidx, &fb); rv.has_value()) {
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_real_params.insert_or_assign(lv.name, *rv);
      return true;
    }
  }
  return false;
}

Result<ir::IrExprPtr> Lowerer::LowerInsideExpr(const lang::InsideExpr& node,
                                               std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                               const std::string& pkg_ctx, SourceLoc loc) {
  ir::InsideIrExpr ie;
  if (node.value != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ie.value, LowerExpr(*node.value, sidx, fb, nullptr, pkg_ctx));
  }
  auto append_flattened = [&](auto&& self, ir::IrExprPtr item) -> void {
    if (item == nullptr) {
      return;
    }
    if (auto* cl = ir::GetBoxedIf<ir::CollectionLitIrExpr>(item->node); cl != nullptr) {
      for (auto& el : cl->elems) {
        self(self, std::move(el));
      }
      return;
    }
    ie.ranges.push_back(ir::InsideIrRange{.low = std::move(item)});
  };
  for (const lang::InsideRange& r : node.ranges) {
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr lo, LowerExpr(*r.low, sidx, fb, nullptr, pkg_ctx));
    if (r.high == nullptr) {
      append_flattened(append_flattened, std::move(lo));
      continue;
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr hi, LowerExpr(*r.high, sidx, fb, nullptr, pkg_ctx));
    ie.ranges.push_back(ir::InsideIrRange{
        .low = std::move(lo),
        .high = std::move(hi),
        .is_tol_plus_minus = r.is_tol_plus_minus,
        .is_tol_plus_pct = r.is_tol_plus_pct,
    });
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(ie), .loc = loc});
}

Result<ir::IrExprPtr> Lowerer::LowerStringLiteralExpr(const lang::StringLiteralExpr& node,
                                                      std::optional<size_t> sidx,
                                                      SourceLoc loc) const {
  std::string val = node.value;
  if (val.starts_with("__svpp_type__:")) {
    const std::string tname = val.substr(14u);
    if (sidx.has_value()) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(tname); td != nullptr) {
        const lang::ResolvedType& rt = *td;
        std::string canon;
        switch (rt.kind) {
          case lang::BaseTypeKind::kLogic:
            canon = "logic";
            break;
          case lang::BaseTypeKind::kBit:
            canon = "bit";
            break;
          case lang::BaseTypeKind::kInt:
            canon = "int";
            break;
          case lang::BaseTypeKind::kReal:
            canon = "real";
            break;
          case lang::BaseTypeKind::kString:
            canon = "string";
            break;
          default:
            canon = rt.type_name.empty() ? tname : rt.type_name;
            break;
        }
        if (rt.kind == lang::BaseTypeKind::kLogic || rt.kind == lang::BaseTypeKind::kBit) {
          if (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
            canon += fmt::format("[{}:{}]", rt.msb, rt.lsb);
          }
        }
        val = "__svpp_type__:" + canon;
      }
    }
  }
  return std::make_unique<ir::IrExpr>(
      ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(val)}, .loc = loc});
}

// IEEE 1800-2023 §6.12. Width alone cannot distinguish a real from a packed 64-bit value.
bool Lowerer::IsRealOperand(const ir::IrExpr& expr, const LocalFrameBuilder* fb) const {
  if (const auto* c = std::get_if<ir::ConstExpr>(&expr.node)) {
    return c->is_real;
  }
  if (const auto* sig = std::get_if<ir::SignalReadExpr>(&expr.node)) {
    return sig->signal.IsValid() && sig->signal.Index() < design_.signals.size() &&
           design_.signals[sig->signal.Index()].is_real;
  }
  if (const auto* read = std::get_if<ir::ArrayReadExpr>(&expr.node);
      read != nullptr && !read->indices.empty() && read->array.IsValid() &&
      read->array.Index() < design_.arrays.size()) {
    const auto& arr = design_.arrays[read->array.Index()];
    if (!arr.scope.IsValid() || arr.scope.Index() >= scopes_.size()) {
      return false;
    }
    const auto* elem = scopes_[arr.scope.Index()].FindDirectArrayElemType(arr.name);
    return elem != nullptr && elem->kind == lang::BaseTypeKind::kReal;
  }
  if (const auto* local = std::get_if<ir::LocalReadExpr>(&expr.node)) {
    return fb != nullptr && fb->slots != nullptr && local->slot < fb->slots->size() &&
           (*fb->slots)[local->slot].is_real;
  }
  if (const auto* slice = std::get_if<ir::SliceIrExpr>(&expr.node)) {
    return slice->is_real;
  }
  if (const auto* elem = std::get_if<ir::HvlIndexReadIrExpr>(&expr.node)) {
    return elem->elem_is_real;
  }
  if (const auto* cast = std::get_if<ir::CastIrExpr>(&expr.node)) {
    return cast->to_real;
  }
  if (const auto* call = std::get_if<ir::FuncCallIrExpr>(&expr.node)) {
    return call->subprogram_id < design_.subprograms.size() &&
           design_.subprograms[call->subprogram_id].return_is_real;
  }
  if (const auto* sys = std::get_if<ir::SysFuncIrExpr>(&expr.node)) {
    using Kind = ir::SysFuncKind;
    return sys->kind == Kind::kRealtime || sys->kind == Kind::kItor ||
           sys->kind == Kind::kBitsToReal || sys->kind == Kind::kBitsToShortReal ||
           (sys->kind >= Kind::kSin && sys->kind <= Kind::kHypot);
  }
  if (const auto* op = std::get_if<ir::UnaryIrExpr>(&expr.node)) {
    return (op->op == ir::IrUnaryOp::kPlus || op->op == ir::IrUnaryOp::kMinus) &&
           op->operand != nullptr && IsRealOperand(*op->operand, fb);
  }
  if (const auto* op = std::get_if<ir::BinaryIrExpr>(&expr.node)) {
    using Op = ir::IrBinaryOp;
    const bool arithmetic = op->op == Op::kAdd || op->op == Op::kSub || op->op == Op::kMul ||
                            op->op == Op::kDiv || op->op == Op::kPow;
    return arithmetic && ((op->lhs != nullptr && IsRealOperand(*op->lhs, fb)) ||
                          (op->rhs != nullptr && IsRealOperand(*op->rhs, fb)));
  }
  if (const auto* op = std::get_if<ir::TernaryIrExpr>(&expr.node)) {
    return (op->then_expr != nullptr && IsRealOperand(*op->then_expr, fb)) ||
           (op->else_expr != nullptr && IsRealOperand(*op->else_expr, fb));
  }
  return false;
}

const PendingSubprogram* Lowerer::FindSubprogramMeta(uint32_t sub_id) const {
  uint32_t decl_sub_id = sub_id;
  for (uint32_t g = 0u; g < 32u; ++g) {
    bool hopped = false;
    for (const SynthesizedCtor& sc : synthesized_ctors_) {
      if (sc.sub_id == decl_sub_id && sc.forward_base_ctor.has_value()) {
        decl_sub_id = *sc.forward_base_ctor;
        hopped = true;
        break;
      }
    }
    if (!hopped) {
      break;
    }
  }
  if (const auto pit = pure_subprogram_meta_.find(decl_sub_id);
      pit != pure_subprogram_meta_.end()) {
    return &pit->second;
  }
  for (const PendingSubprogram& ps : pending_subprograms_) {
    if (ps.id == decl_sub_id) {
      return &ps;
    }
  }
  return nullptr;
}

Lowerer::FormalDefaultArg Lowerer::FindFormalDefaultArg(uint32_t sub_id,
                                                        const PendingSubprogram* callee_ps,
                                                        size_t arg_idx) const {
  if (callee_ps == nullptr) {
    callee_ps = FindSubprogramMeta(sub_id);
  }
  if (callee_ps == nullptr || callee_ps->decl == nullptr) {
    return {};
  }
  auto lookup_in = [&](uint32_t sid, const PendingSubprogram* ps) -> FormalDefaultArg {
    if (ps == nullptr || ps->decl == nullptr) {
      return {};
    }
    if (arg_idx < ps->decl->args.size() && ps->decl->args[arg_idx].default_value != nullptr) {
      return {.expr = ps->decl->args[arg_idx].default_value.get(), .owner_ps = ps};
    }
    if (ps->proto_decl != nullptr && arg_idx < ps->proto_decl->args.size() &&
        ps->proto_decl->args[arg_idx].default_value != nullptr) {
      return {.expr = ps->proto_decl->args[arg_idx].default_value.get(), .owner_ps = ps};
    }
    if (const auto epit = extern_method_proto_.find(sid);
        epit != extern_method_proto_.end() && epit->second != nullptr &&
        arg_idx < epit->second->args.size() &&
        epit->second->args[arg_idx].default_value != nullptr) {
      return {.expr = epit->second->args[arg_idx].default_value.get(), .owner_ps = ps};
    }
    return {};
  };
  if (const FormalDefaultArg direct = lookup_in(callee_ps->id, callee_ps); direct.expr != nullptr) {
    return direct;
  }
  if (!callee_ps->owner_class.IsValid() ||
      callee_ps->owner_class.Index() >= design_.classes.size()) {
    return {};
  }
  const std::string& raw_name = callee_ps->decl->name;
  const size_t sep = raw_name.rfind("::");
  const std::string mname = (sep != std::string::npos) ? raw_name.substr(sep + 2u) : raw_name;
  if (mname.empty() || mname == "new") {
    return {};
  }
  const size_t expected_arity = callee_ps->decl->args.size();
  ClassId base_cid = design_.classes[callee_ps->owner_class.Index()].base_class;
  for (uint32_t guard = 0u;
       guard < 32u && base_cid.IsValid() && base_cid.Index() < design_.classes.size(); ++guard) {
    const ir::SimClassDef& bdef = design_.classes[base_cid.Index()];
    if (const auto mit = bdef.vtable.find(mname);
        mit != bdef.vtable.end() && mit->second != sub_id) {
      const PendingSubprogram* bps = FindSubprogramMeta(mit->second);
      if (bps != nullptr && bps->decl != nullptr && bps->decl->args.size() == expected_arity) {
        if (const FormalDefaultArg inherited = lookup_in(mit->second, bps);
            inherited.expr != nullptr) {
          return inherited;
        }
      }
    }
    base_cid = bdef.base_class;
  }
  return {};
}

Status Lowerer::LowerHvlCallArgs(const std::vector<lang::ExprPtr>& ast_args,
                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                 const std::string& pkg_ctx, const lang::ResolvedType* elem_hint,
                                 bool insert_shift, SourceLoc loc,
                                 std::vector<ir::IrExprPtr>& out_args,
                                 std::vector<std::optional<ir::IrLvalue>>& out_lvals,
                                 std::optional<uint32_t> callee_sub_id,
                                 const lang::CompactVector<std::string>* arg_names) {
  if (callee_sub_id.has_value() && *callee_sub_id < design_.subprograms.size()) {
    const std::vector<std::string> empty_names;
    const std::vector<std::string>& names_ref =
        (arg_names != nullptr) ? static_cast<const std::vector<std::string>&>(*arg_names)
                               : empty_names;
    return LowerOrderedCallArgs(*callee_sub_id, ast_args, names_ref, sidx, fb, pkg_ctx, loc,
                                out_args, out_lvals);
  }
  for (size_t ai = 0; ai < ast_args.size(); ++ai) {
    const lang::ExprPtr& a = ast_args[ai];
    if (a == nullptr) {
      out_args.push_back(MakeConstU32(0u, loc));
      out_lvals.emplace_back(std::nullopt);
      continue;
    }
    const lang::ResolvedType* ah = (insert_shift && ai != 1u) ? nullptr : elem_hint;
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, ah, pkg_ctx));
    out_args.push_back(std::move(ae));
    auto lv = LowerLvalue(*a, sidx, fb, false);
    out_lvals.emplace_back(lv.has_value() ? std::optional(std::move(*lv)) : std::nullopt);
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
