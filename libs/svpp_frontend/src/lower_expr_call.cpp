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

}  // namespace

bool TryBindLocalParam(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                       LocalFrameBuilder& fb, const void* ctx,
                       Result<Logic4> (*eval_logic)(const void*, const lang::Expr&),
                       Result<double> (*eval_real)(const void*, const lang::Expr&),
                       Logic4 (*pack_str)(std::string_view, uint32_t, bool));

bool TryBindLocalParam(const lang::VarDecl& lv, const lang::ResolvedType& lrt,
                       LocalFrameBuilder& fb, const void* ctx,
                       Result<Logic4> (*eval_logic)(const void*, const lang::Expr&),
                       Result<double> (*eval_real)(const void*, const lang::Expr&),
                       Logic4 (*pack_str)(std::string_view, uint32_t, bool)) {
  if (!lv.is_localparam || lv.init == nullptr) {
    return false;
  }
  auto eval_i64 = [&](const lang::Expr& ex) -> std::optional<int64_t> {
    auto r = eval_logic(ctx, ex);
    if (!r.has_value()) {
      return std::nullopt;
    }
    const auto u = r->Resize(64, r->IsSigned()).ToU64();
    return u.has_value() ? std::optional<int64_t>{static_cast<int64_t>(*u)} : std::nullopt;
  };

  // Case 1: Unpacked array localparam (`localparam T arr [L:R] = '{...};`).
  if (!lv.unpacked_dims.empty()) {
    if (lv.unpacked_dims.size() != 1u) {
      return false;
    }
    const lang::RangeDim& dim = lv.unpacked_dims[0];
    int64_t left = 0;
    int64_t right = 0;
    if (dim.kind == lang::RangeDim::Kind::kSize && dim.msb != nullptr) {
      const auto sz = eval_i64(*dim.msb);
      if (!sz.has_value() || *sz <= 0 || *sz > 4096) {
        return false;
      }
      left = 0;
      right = *sz - 1;
    } else if (dim.kind == lang::RangeDim::Kind::kRange && dim.msb != nullptr &&
               dim.lsb != nullptr) {
      const auto hi = eval_i64(*dim.msb);
      const auto lo = eval_i64(*dim.lsb);
      if (!hi.has_value() || !lo.has_value()) {
        return false;
      }
      const uint64_t dist = (*hi >= *lo)
                                ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
      if (dist >= 4096u) {
        return false;
      }
      left = *hi;
      right = *lo;
    } else {
      return false;
    }
    const uint64_t span = (right >= left)
                              ? (static_cast<uint64_t>(right) - static_cast<uint64_t>(left))
                              : (static_cast<uint64_t>(left) - static_cast<uint64_t>(right));
    const auto count = static_cast<size_t>(span + 1u);
    const bool is_str = (lrt.kind == lang::BaseTypeKind::kString);
    const bool is_real = (lrt.kind == lang::BaseTypeKind::kReal);
    const uint32_t elem_w = (lrt.width > 0u) ? lrt.width : 32u;
    auto eval_elem = [&](const lang::Expr& ex) -> std::optional<lang::ConstValue> {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&ex.node); sl != nullptr) {
        if (is_str) {
          return lang::ConstValue(sl->value);
        }
        return is_real
                   ? std::nullopt
                   : std::optional<lang::ConstValue>(pack_str(sl->value, elem_w, lrt.is_signed));
      }
      if (is_str) {
        return std::nullopt;
      }
      if (is_real) {
        auto rv = eval_real(ctx, ex);
        return rv.has_value() ? std::optional<lang::ConstValue>(*rv) : std::nullopt;
      }
      if (auto cv = eval_logic(ctx, ex); cv.has_value()) {
        Logic4 elem = cv->Resize(elem_w, cv->IsSigned());
        if (elem.IsSigned() != lrt.is_signed) {
          elem = elem.Resize(elem_w, lrt.is_signed);
        }
        if (!lrt.four_state) {
          elem = elem.ToTwoState();
        }
        return lang::ConstValue(std::move(elem));
      }
      return std::nullopt;
    };
    const lang::ConstValue def_val =
        is_str ? lang::ConstValue(std::string{})
               : (is_real ? lang::ConstValue(0.0) : lang::ConstValue(DefaultInitForType(lrt)));
    std::vector<lang::ConstValue> elems(count, def_val);
    bool ok = true;
    if (const auto* pat = std::get_if<lang::AssignPatternExpr>(&lv.init->node); pat != nullptr) {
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
            if (auto kv = eval_i64(*item.key_expr); kv.has_value()) {
              key = *kv;
              resolved_key = true;
            }
          }
          if (!resolved_key || (asc ? (key < left || key > right) : (key > left || key < right))) {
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
            const auto rcnt = eval_i64(*rep->count);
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
    } else if (const auto* cat = std::get_if<lang::ConcatExpr>(&lv.init->node); cat != nullptr) {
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
    if (!ok) {
      return false;
    }
    EraseLocalNameConflicts(fb, lv.name);
    fb.local_array_params.insert_or_assign(lv.name,
                                           ClassConstArrayParam{.elems = std::move(elems),
                                                                .left = left,
                                                                .right = right,
                                                                .is_four_state = lrt.four_state,
                                                                .elem_type = lrt});
    return true;
  }

  // Case 2: Scalar real localparam.
  if (lrt.kind == lang::BaseTypeKind::kReal) {
    if (auto rv = eval_real(ctx, *lv.init); rv.has_value()) {
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_real_params.insert_or_assign(lv.name, *rv);
      return true;
    }
    return false;
  }

  // Case 3: String literal initializer (or string localparam referencing another string param).
  if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&lv.init->node); sl != nullptr) {
    const bool is_explicit_integral =
        lv.type.kind == lang::BaseTypeKind::kByte || lv.type.kind == lang::BaseTypeKind::kBit ||
        lv.type.kind == lang::BaseTypeKind::kInt || lv.type.kind == lang::BaseTypeKind::kInteger ||
        lv.type.kind == lang::BaseTypeKind::kShortint ||
        lv.type.kind == lang::BaseTypeKind::kLongint ||
        (lv.type.kind == lang::BaseTypeKind::kLogic && !lv.type.packed_dims.empty()) ||
        (lv.type.kind == lang::BaseTypeKind::kNamed && lrt.kind != lang::BaseTypeKind::kString &&
         lrt.kind != lang::BaseTypeKind::kReal && lrt.kind != lang::BaseTypeKind::kNamed &&
         lrt.width > 0u);
    EraseLocalNameConflicts(fb, lv.name);
    if (is_explicit_integral) {
      fb.local_val_params.insert_or_assign(lv.name, pack_str(sl->value, lrt.width, lrt.is_signed));
    } else {
      fb.local_str_params.insert_or_assign(lv.name, sl->value);
    }
    return true;
  }
  if (lrt.kind == lang::BaseTypeKind::kString) {
    if (const auto* id = std::get_if<lang::IdentExpr>(&lv.init->node);
        id != nullptr && id->package_scope.empty() && id->scope_chain.empty()) {
      if (const auto sit = fb.local_str_params.find(id->name); sit != fb.local_str_params.end()) {
        std::string s = sit->second;
        EraseLocalNameConflicts(fb, lv.name);
        fb.local_str_params.insert_or_assign(lv.name, std::move(s));
        return true;
      }
    }
    return false;
  }

  // Case 4: Scalar integral / untyped localparam.
  const bool is_untyped =
      (lv.type.kind == lang::BaseTypeKind::kLogic && lv.type.packed_dims.empty() &&
       !lv.type.is_signed && lv.type.type_name.empty());
  if (auto cv = eval_logic(ctx, *lv.init); cv.has_value()) {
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
    if (auto rv = eval_real(ctx, *lv.init); rv.has_value()) {
      EraseLocalNameConflicts(fb, lv.name);
      fb.local_real_params.insert_or_assign(lv.name, *rv);
      return true;
    }
  }
  return false;
}

}  // namespace svpp::frontend::detail
