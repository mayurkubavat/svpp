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
    else if (cid->name == "$sformatf")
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
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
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
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(re), .loc = loc});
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
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(re), .loc = loc});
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
      if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto mit = cdef->vtable.find(mem->member); mit != cdef->vtable.end()) {
          method_sub_id = mit->second;
        }
      }
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv, LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::move(recv);
      mc.method = mem->member;
      SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(node.args, sidx, fb, pkg_ctx, nullptr, false, loc,
                                            mc.args, mc.arg_lvals, method_sub_id));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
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
      SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(node.args, sidx, fb, pkg_ctx, nullptr, false, loc,
                                            mc.args, mc.arg_lvals, vit->second));
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
    }
    if ((cid->name == "pre_randomize" || cid->name == "post_randomize") && node.args.empty()) {
      ir::HvlMethodCallIrExpr mc;
      mc.receiver = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = loc});
      mc.method = cid->name;
      return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(mc), .loc = loc});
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
      const lang::ClassDecl* cls = class_ast_by_id_[current_class_.Index()];
      const std::string& head =
          !cid->scope_chain.empty() ? cid->scope_chain[0].name : cid->package_scope;
      if (cls != nullptr && design_.classes[current_class_.Index()].name == cls->name &&
          !head.empty() && class_param_envs_[current_class_.Index()].type_params.contains(head)) {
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
    if (parts.size() == 1u)
      id.package_scope = parts[0];
    for (std::string& seg : parts)
      id.scope_chain.push_back(lang::ScopeSegment{.name = std::move(seg)});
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
  int64_t left = 0;
  int64_t right = -1;
  if (dim.kind == lang::RangeDim::Kind::kSize && dim.msb != nullptr) {
    const auto sz = eval_i64(*dim.msb);
    if (!sz || *sz <= 0 || *sz > 4096)
      return std::nullopt;
    left = 0, right = *sz - 1;
  } else if (dim.kind == lang::RangeDim::Kind::kRange && dim.msb && dim.lsb) {
    const auto hi = eval_i64(*dim.msb);
    const auto lo = eval_i64(*dim.lsb);
    if (!hi || !lo)
      return std::nullopt;
    const uint64_t dist = (*hi >= *lo) ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                       : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
    if (dist >= 4096u)
      return std::nullopt;
    left = *hi, right = *lo;
  } else {
    return std::nullopt;
  }
  const uint64_t span = (right >= left)
                            ? (static_cast<uint64_t>(right) - static_cast<uint64_t>(left))
                            : (static_cast<uint64_t>(left) - static_cast<uint64_t>(right));
  const auto count = static_cast<size_t>(span + 1u);
  const bool is_str = (ert.kind == lang::BaseTypeKind::kString);
  const bool is_real = (ert.kind == lang::BaseTypeKind::kReal);
  const uint32_t elem_w = (ert.width > 0u) ? ert.width : 32u;
  auto coerce_logic = [&](const Logic4& lv) {
    Logic4 out = lv.Resize(elem_w, lv.IsSigned());
    if (out.IsSigned() != ert.is_signed)
      out = out.Resize(elem_w, ert.is_signed);
    return ert.four_state ? out : out.ToTwoState();
  };
  auto coerce_cv = [&](const lang::ConstValue& src) -> std::optional<lang::ConstValue> {
    if (is_str) {
      if (const auto* sv = std::get_if<std::string>(&src))
        return lang::ConstValue(*sv);
      if (const auto* lv = std::get_if<Logic4>(&src))
        return lang::ConstValue(UnpackLogicToString(*lv));
      return std::nullopt;
    }
    if (is_real) {
      if (const auto* rv = std::get_if<double>(&src))
        return lang::ConstValue(*rv);
      if (const auto* lv = std::get_if<Logic4>(&src); lv && lv->IsKnown())
        if (const auto u = lv->Resize(64u, lv->IsSigned()).ToU64())
          return lang::ConstValue(lv->IsSigned() ? static_cast<double>(static_cast<int64_t>(*u))
                                                 : static_cast<double>(*u));
      return std::nullopt;
    }
    if (const auto* lv = std::get_if<Logic4>(&src))
      return lang::ConstValue(coerce_logic(*lv));
    if (const auto* sv = std::get_if<std::string>(&src))
      return lang::ConstValue(PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
    return std::nullopt;
  };
  auto eval_elem = [&](const lang::Expr& ex) -> std::optional<lang::ConstValue> {
    if (is_str) {
      if (auto sv = EvalStaticString(ex, eval_sidx, fb))
        return lang::ConstValue(std::move(*sv));
      if (auto lv = EvalStaticLogic(ex, eval_sidx, fb))
        return lang::ConstValue(UnpackLogicToString(*lv));
      return std::nullopt;
    }
    if (!is_real)
      if (const auto* sp = std::get_if<lang::AssignPatternExpr>(&ex.node))
        if (auto pr = EvalStaticAssignPattern(*sp, &ert, eval_sidx, fb); pr && pr->has_value())
          return lang::ConstValue(coerce_logic(**pr));
    if (auto sv = EvalStaticString(ex, eval_sidx, fb))
      return is_real ? std::nullopt
                     : std::optional<lang::ConstValue>(
                           PackStringLiteralToLogic4(*sv, elem_w, ert.is_signed));
    if (is_real) {
      auto rv = EvalStaticReal(ex, eval_sidx, fb);
      return rv ? std::optional<lang::ConstValue>(*rv) : std::nullopt;
    }
    if (auto cv = EvalStaticLogic(ex, eval_sidx, fb))
      return lang::ConstValue(coerce_logic(*cv));
    return std::nullopt;
  };

  const lang::ConstValue def_val =
      is_str ? lang::ConstValue(std::string{})
             : (is_real ? lang::ConstValue(0.0) : lang::ConstValue(DefaultInitForType(ert)));
  std::vector<lang::ConstValue> elems(count, def_val);
  bool ok = true;

  // (a) Copy from another constant array localparam (`A`, `pkg::A`, `C::A`).
  if (const auto* id = std::get_if<lang::IdentExpr>(&init_expr.node)) {
    const auto opt_sidx =
        (eval_sidx < scopes_.size()) ? std::optional<size_t>{eval_sidx} : std::nullopt;
    std::vector<lang::ConstValue> src;
    if (const auto* ca = LookupClassConstArrayParam(*id, opt_sidx, fb))
      src = ca->elems;
    auto copy_agg = [&](const lang::AggregateConstValue& agg) {
      if (const auto* arr = agg.AsArray())
        for (const auto& el : arr->elements)
          if (auto cv = lang::ToConstValue(el))
            src.push_back(std::move(*cv));
    };
    auto probe_pkg = [&](const std::string& p) -> bool {
      if (p == "$unit" && elab_.unit_scope) {
        if (const auto it = elab_.unit_scope->aggregate_params.find(id->name);
            it != elab_.unit_scope->aggregate_params.end() && it->second)
          return copy_agg(*it->second), !src.empty();
        if (const auto it = elab_.unit_scope->array_params.find(id->name);
            it != elab_.unit_scope->array_params.end())
          return src = it->second, !src.empty();
      } else if (const auto pit = elab_.package_aggregate_params.find(p);
                 pit != elab_.package_aggregate_params.end()) {
        if (const auto it = pit->second.find(id->name); it != pit->second.end() && it->second)
          return copy_agg(*it->second), !src.empty();
      }
      return false;
    };
    std::unordered_set<std::string> visited;
    auto search_pkg = [&](const std::string& p, bool unexp) {
      if (unexp)
        visited.clear();
      return VisitPackageGraph(elab_, p, id->name, visited, 0u, unexp, probe_pkg);
    };
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    if (src.empty() && !id->package_scope.empty() && id->scope_chain.size() <= 1u) {
      (void)search_pkg(id->package_scope, false);
    } else if (src.empty() && unqual) {
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      bool found = ForEachLocalImportPkg(
          id->name, [&](const std::string& p) { return search_pkg(p, false); }, fb);
      if (!found && !eff_pkg.empty())
        found = search_pkg(eff_pkg, true);
      if (!found && current_class_.IsValid()) {
        ClassId w = current_class_;
        for (uint32_t d = 0u; d < 32u && w.IsValid() && !found; ++d) {
          if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()])
            for (const auto& imp : class_ast_by_id_[w.Index()]->imports)
              if ((imp.symbol_name == "*" || imp.symbol_name == id->name) &&
                  (found = search_pkg(imp.package_name, false)))
                break;
          if (!found && w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty())
            found = search_pkg(class_pkg_by_id_[w.Index()], false);
          w = (w.Index() < design_.classes.size()) ? design_.classes[w.Index()].base_class
                                                   : ClassId::Invalid();
        }
      }
      if (!found && opt_sidx && eff_pkg.empty()) {
        if (const auto* av = LookupScopeArrayParam(*opt_sidx, id->name))
          src = *av, found = !src.empty();
        if (!found && active_gen_ctx_)
          if (const auto it = active_gen_ctx_->aggregate_params.find(id->name);
              it != active_gen_ctx_->aggregate_params.end() && it->second)
            copy_agg(*it->second), found = !src.empty();
        if (!found && scopes_[*opt_sidx].elab) {
          if (const auto* ap = scopes_[*opt_sidx].elab->FindAggregateParam(id->name); ap && *ap)
            copy_agg(**ap), found = !src.empty();
          if (!found && scopes_[*opt_sidx].elab->decl)
            for (const auto& item : scopes_[*opt_sidx].elab->decl->items)
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp && (imp->symbol_name == "*" || imp->symbol_name == id->name) &&
                  (found = search_pkg(imp->package_name, false)))
                break;
        }
      }
      if (!found && !probe_pkg("$unit"))
        for (const auto& imp : elab_.unit_imports)
          if ((imp.symbol_name == "*" || imp.symbol_name == id->name) &&
              search_pkg(imp.package_name, false))
            break;
    }
    if (src.empty())
      return std::nullopt;
    for (size_t i = 0u; i < std::min(count, src.size()); ++i) {
      if (auto cv = coerce_cv(src[i]))
        elems[i] = std::move(*cv);
      else
        return std::nullopt;
    }
    return ClassConstArrayParam{.elems = std::move(elems),
                                .left = left,
                                .right = right,
                                .is_four_state = ert.four_state,
                                .elem_type = ert};
  }

  // (b) & (c) Assignment pattern `'{...}`, `ReplicateExpr`, `ConcatExpr`.
  auto fill_rep = [&](const lang::ReplicateExpr& rep, size_t& pos) -> bool {
    const auto rcnt = rep.count ? eval_i64(*rep.count) : std::nullopt;
    if (!rcnt || *rcnt < 0 || *rcnt > 4096)
      return false;
    for (int64_t r = 0; r < *rcnt && pos < count; ++r)
      for (const lang::ExprPtr& re : rep.elements) {
        if (!re || pos >= count)
          break;
        if (auto ev = eval_elem(*re))
          elems[pos++] = std::move(*ev);
        else
          return false;
      }
    return true;
  };
  if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&init_expr.node)) {
    if (!pat->items.empty() && pat->items[0].key.has_value()) {
      for (const lang::PatternItem& item : pat->items)
        if (item.key && *item.key == "default" && item.value) {
          if (auto dv = eval_elem(*item.value))
            std::ranges::fill(elems, *dv);
          else
            ok = false;
        }
      const bool asc = left <= right;
      for (const lang::PatternItem& item : pat->items) {
        if (!item.key || *item.key == "default" || !item.value)
          continue;
        int64_t key = 0;
        const char* end = item.key->data() + item.key->size();
        const auto parsed = std::from_chars(item.key->data(), end, key);
        bool resolved = (parsed.ec == std::errc{} && parsed.ptr == end);
        if (!resolved && item.key_expr)
          if (auto kv = eval_i64(*item.key_expr))
            key = *kv, resolved = true;
        if (!resolved)
          if (auto lit = Logic4::ParseSvLiteral(*item.key); lit && lit->IsKnown())
            if (auto u = lit->Resize(64u, lit->IsSigned()).ToU64())
              key = static_cast<int64_t>(*u), resolved = true;
        if (!resolved)
          if (auto kv = eval_i64(MakeKeyIdentExpr(*item.key, item.value->loc)))
            key = *kv, resolved = true;
        if (!resolved || (asc ? (key < left || key > right) : (key > left || key < right)))
          continue;
        const auto slot = static_cast<size_t>(asc ? (key - left) : (left - key));
        if (auto ev = eval_elem(*item.value); ev && slot < elems.size())
          elems[slot] = std::move(*ev);
        else
          ok = false;
      }
    } else {
      size_t pos = 0u;
      for (const lang::PatternItem& item : pat->items) {
        if (!item.value)
          continue;
        if (const auto* rep = std::get_if<lang::ReplicateExpr>(&item.value->node);
            item.is_replication && rep) {
          if (!fill_rep(*rep, pos)) {
            ok = false;
            break;
          }
        } else if (pos < count) {
          if (auto ev = eval_elem(*item.value))
            elems[pos++] = std::move(*ev);
          else
            ok = false;
        }
      }
      if (pos == 0u && !pat->items.empty())
        ok = false;
    }
  } else if (const auto* rep = std::get_if<lang::ReplicateExpr>(&init_expr.node)) {
    size_t pos = 0u;
    if (!fill_rep(*rep, pos) || (pos == 0u && !rep->elements.empty()))
      ok = false;
  } else if (const auto* cat = std::get_if<lang::ConcatExpr>(&init_expr.node)) {
    size_t pos = 0u;
    for (const lang::ExprPtr& ce : cat->elements) {
      if (!ce || pos >= count)
        break;
      if (auto ev = eval_elem(*ce))
        elems[pos++] = std::move(*ev);
      else
        ok = false;
    }
  } else {
    ok = false;
  }
  if (!ok)
    return std::nullopt;
  return ClassConstArrayParam{.elems = std::move(elems),
                              .left = left,
                              .right = right,
                              .is_four_state = ert.four_state,
                              .elem_type = ert};
}

bool Lowerer::TryBindLocalParam(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                                LocalFrameBuilder& fb, size_t eval_sidx) const {
  if (!lv.is_localparam || lv.init == nullptr) {
    return false;
  }

  // Case 1: Unpacked array localparam (`localparam T arr [L:R] = '{...};`).
  if (!lv.unpacked_dims.empty()) {
    if (lv.unpacked_dims.size() != 1u) {
      return false;
    }
    auto arr = EvalConstArrayLocalParam(lrt, lv.unpacked_dims[0], *lv.init, eval_sidx, &fb);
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
  const std::optional<size_t> opt_sidx =
      (eval_sidx < scopes_.size()) ? std::optional<size_t>{eval_sidx} : std::nullopt;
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

}  // namespace svpp::frontend::detail
