/**
 * @file lower_io_format.cpp
 * @brief System display/file-I/O task lowering, format-argument metadata attachment, and timescale
 * query helpers.
 */
#include <fmt/format.h>

#include <algorithm>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

ir::PrintFieldInfo ConvertPrintField(const lang::ResolvedStructField& f,
                                     const std::optional<uint32_t>& enum_id) {
  ir::PrintFieldInfo out;
  out.name = f.name;
  out.lsb_offset = f.lsb_offset;
  out.width = f.is_void ? 0u : f.width;
  out.is_signed = f.is_signed;
  out.four_state = f.four_state;
  out.is_real = f.is_real;
  out.is_string = f.is_string;
  out.is_void = f.is_void;
  out.enum_id = enum_id;
  out.sub_fields.reserve(f.sub_fields.size());
  for (const auto& sf : f.sub_fields) {
    out.sub_fields.push_back(ConvertPrintField(sf, std::nullopt));
  }
  return out;
}

}  // namespace

ir::IrUnaryOp ConvertUnaryOp(lang::UnaryOp op) noexcept {
  switch (op) {
    case lang::UnaryOp::kPlus:
      return ir::IrUnaryOp::kPlus;
    case lang::UnaryOp::kMinus:
      return ir::IrUnaryOp::kMinus;
    case lang::UnaryOp::kBitNot:
      return ir::IrUnaryOp::kBitNot;
    case lang::UnaryOp::kLogNot:
      return ir::IrUnaryOp::kLogNot;
    case lang::UnaryOp::kRedAnd:
      return ir::IrUnaryOp::kRedAnd;
    case lang::UnaryOp::kRedNand:
      return ir::IrUnaryOp::kRedNand;
    case lang::UnaryOp::kRedOr:
      return ir::IrUnaryOp::kRedOr;
    case lang::UnaryOp::kRedNor:
      return ir::IrUnaryOp::kRedNor;
    case lang::UnaryOp::kRedXor:
      return ir::IrUnaryOp::kRedXor;
    case lang::UnaryOp::kRedXnor:
      return ir::IrUnaryOp::kRedXnor;
    case lang::UnaryOp::kPostInc:
      return ir::IrUnaryOp::kPostInc;
    case lang::UnaryOp::kPreInc:
      return ir::IrUnaryOp::kPreInc;
    case lang::UnaryOp::kPostDec:
      return ir::IrUnaryOp::kPostDec;
    case lang::UnaryOp::kPreDec:
      return ir::IrUnaryOp::kPreDec;
    default:
      return ir::IrUnaryOp::kPlus;
  }
}

ir::IrBinaryOp ConvertBinaryOp(lang::BinaryOp op) noexcept {
  switch (op) {
    case lang::BinaryOp::kAdd:
      return ir::IrBinaryOp::kAdd;
    case lang::BinaryOp::kSub:
      return ir::IrBinaryOp::kSub;
    case lang::BinaryOp::kMul:
      return ir::IrBinaryOp::kMul;
    case lang::BinaryOp::kDiv:
      return ir::IrBinaryOp::kDiv;
    case lang::BinaryOp::kMod:
      return ir::IrBinaryOp::kMod;
    case lang::BinaryOp::kPow:
      return ir::IrBinaryOp::kPow;
    case lang::BinaryOp::kBitAnd:
      return ir::IrBinaryOp::kBitAnd;
    case lang::BinaryOp::kBitOr:
      return ir::IrBinaryOp::kBitOr;
    case lang::BinaryOp::kBitXor:
      return ir::IrBinaryOp::kBitXor;
    case lang::BinaryOp::kBitXnor:
      return ir::IrBinaryOp::kBitXnor;
    case lang::BinaryOp::kLogAnd:
      return ir::IrBinaryOp::kLogAnd;
    case lang::BinaryOp::kLogOr:
      return ir::IrBinaryOp::kLogOr;
    case lang::BinaryOp::kEq:
      return ir::IrBinaryOp::kEq;
    case lang::BinaryOp::kNeq:
      return ir::IrBinaryOp::kNeq;
    case lang::BinaryOp::kCaseEq:
      return ir::IrBinaryOp::kCaseEq;
    case lang::BinaryOp::kCaseNeq:
      return ir::IrBinaryOp::kCaseNeq;
    case lang::BinaryOp::kWildEq:
      return ir::IrBinaryOp::kWildEq;
    case lang::BinaryOp::kWildNeq:
      return ir::IrBinaryOp::kWildNeq;
    case lang::BinaryOp::kLt:
      return ir::IrBinaryOp::kLt;
    case lang::BinaryOp::kLe:
      return ir::IrBinaryOp::kLe;
    case lang::BinaryOp::kGt:
      return ir::IrBinaryOp::kGt;
    case lang::BinaryOp::kGe:
      return ir::IrBinaryOp::kGe;
    case lang::BinaryOp::kShl:
      return ir::IrBinaryOp::kShl;
    case lang::BinaryOp::kShr:
      return ir::IrBinaryOp::kShr;
    case lang::BinaryOp::kAShl:
      return ir::IrBinaryOp::kAShl;
    case lang::BinaryOp::kAShr:
      return ir::IrBinaryOp::kAShr;
    case lang::BinaryOp::kImplies:
      return ir::IrBinaryOp::kImplies;
    case lang::BinaryOp::kIff:
      return ir::IrBinaryOp::kIff;
  }
  return ir::IrBinaryOp::kAdd;
}

ir::TimescaleInfo Lowerer::ActiveScopeTimescale(std::optional<size_t> sidx) const noexcept {
  if (sidx.has_value() && *sidx < scopes_.size()) {
    const ScopeId sid = scopes_[*sidx].scope_id;
    if (sid.IsValid() && sid.Index() < design_.scopes.size() &&
        design_.scopes[sid.Index()].has_timescale) {
      return design_.scopes[sid.Index()].timescale;
    }
  }
  return design_.timescale;
}

void Lowerer::AssignSubprogramTimescale(ir::SimSubprogram& ir_sub, std::optional<size_t> scope_idx,
                                        const std::string& pkg_name) const noexcept {
  if (forced_override_timescale_.has_value()) {
    ir_sub.timescale = *forced_override_timescale_;
    ir_sub.has_timescale = true;
    return;
  }
  if (scope_idx.has_value()) {
    ir_sub.timescale = ActiveScopeTimescale(scope_idx);
    ir_sub.has_timescale = true;
    return;
  }
  if (!pkg_name.empty()) {
    if (const auto it = element_timescales_.find(pkg_name); it != element_timescales_.end()) {
      ir_sub.timescale = it->second;
      ir_sub.has_timescale = true;
      return;
    }
  }
  if (unit_timescale_.has_value()) {
    ir_sub.timescale = *unit_timescale_;
    ir_sub.has_timescale = true;
  }
}

std::optional<ArrayId> Lowerer::TryLookupUnpackedArrayArg(const lang::Expr& expr,
                                                          std::optional<size_t> sidx,
                                                          const LocalFrameBuilder* fb) const {
  const auto* id = std::get_if<lang::IdentExpr>(&expr.node);
  if (id == nullptr || !id->package_scope.empty() || !id->scope_chain.empty()) {
    return std::nullopt;
  }
  if (fb != nullptr) {
    if (const auto sit = fb->static_arrays.find(id->name); sit != fb->static_arrays.end()) {
      return sit->second;
    }
    if (fb->slot_by_name.contains(id->name) || fb->static_signals.contains(id->name)) {
      return std::nullopt;
    }
  }
  if (sidx.has_value() && *sidx < scopes_.size()) {
    if (const auto aid = LookupScopeArray(*sidx, id->name); aid.has_value()) {
      return *aid;
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerFormatArgExpr(const lang::Expr& expr,
                                                                    std::optional<size_t> sidx,
                                                                    LocalFrameBuilder* fb,
                                                                    const std::string& pkg_ctx) {
  if (const auto aid = TryLookupUnpackedArrayArg(expr, sidx, fb); aid.has_value()) {
    auto dummy = std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::Zero(1, false)},
        .loc = expr.loc,
    });
    AttachFormatPrintInfo(*dummy, expr, sidx, fb);
    return dummy;
  }
  (void)pkg_ctx;
  return std::nullopt;
}

void Lowerer::AttachFormatPrintInfo(ir::IrExpr& arg, const lang::Expr& source,
                                    std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  // 1. Fixed-size unpacked array passed directly (`$display("%p", arr)`).
  if (const auto aid = TryLookupUnpackedArrayArg(source, sidx, fb); aid.has_value()) {
    auto info = std::make_unique<ir::FormatPrintInfo>();
    info->kind = ir::FormatPrintInfo::Kind::kFixedArray;
    info->array_id = *aid;
    if (const auto* et = FindArrayElemType(*aid); et != nullptr) {
      info->elem_is_string = (et->kind == lang::BaseTypeKind::kString);
      info->elem_is_real = (et->kind == lang::BaseTypeKind::kReal);
      if (!et->enum_members.empty()) {
        info->elem_enum_id = LookupEnumIdByMembers(et->enum_members);
      }
      if (!et->struct_fields.empty() && !et->is_tagged_union) {
        info->members.reserve(et->struct_fields.size());
        for (const auto& f : et->struct_fields) {
          info->members.push_back(ConvertPrintField(f, std::nullopt));
        }
      }
    }
    arg.format_print = std::move(info);
    return;
  }

  // 2. HVL containers (queue, dynamic array, associative array) from SignalReadExpr or
  // LocalReadExpr.
  if (const auto* sr = std::get_if<ir::SignalReadExpr>(&arg.node);
      sr != nullptr && sr->signal.IsValid() && sr->signal.Index() < design_.signals.size()) {
    const ir::SimSignal& sig = design_.signals[sr->signal.Index()];
    if (sig.hvl_kind == ir::HvlKind::kQueue || sig.hvl_kind == ir::HvlKind::kDynArray ||
        sig.hvl_kind == ir::HvlKind::kAssocArray) {
      auto info = std::make_unique<ir::FormatPrintInfo>();
      info->kind = ir::FormatPrintInfo::Kind::kHvlContainer;
      info->hvl_kind = sig.hvl_kind;
      info->elem_is_string = sig.hvl_elem_is_string;
      info->elem_is_real = sig.hvl_elem_is_real;
      info->elem_enum_id = sig.enum_id;
      arg.format_print = std::move(info);
      return;
    }
    if (sig.enum_id.has_value()) {
      auto info = std::make_unique<ir::FormatPrintInfo>();
      info->kind = ir::FormatPrintInfo::Kind::kEnum;
      info->enum_id = sig.enum_id;
      arg.format_print = std::move(info);
      return;
    }
  }
  if (const auto* lr = std::get_if<ir::LocalReadExpr>(&arg.node);
      lr != nullptr && fb != nullptr && fb->slots != nullptr && lr->slot < fb->slots->size()) {
    const ir::LocalSlotMeta& lm = (*fb->slots)[lr->slot];
    if (lm.hvl_kind == ir::HvlKind::kQueue || lm.hvl_kind == ir::HvlKind::kDynArray ||
        lm.hvl_kind == ir::HvlKind::kAssocArray) {
      auto info = std::make_unique<ir::FormatPrintInfo>();
      info->kind = ir::FormatPrintInfo::Kind::kHvlContainer;
      info->hvl_kind = lm.hvl_kind;
      info->elem_is_string = lm.hvl_elem_is_string;
      info->elem_is_real = lm.hvl_elem_is_real;
      info->elem_enum_id = lm.enum_id;
      arg.format_print = std::move(info);
      return;
    }
    if (lm.enum_id.has_value()) {
      auto info = std::make_unique<ir::FormatPrintInfo>();
      info->kind = ir::FormatPrintInfo::Kind::kEnum;
      info->enum_id = lm.enum_id;
      arg.format_print = std::move(info);
      return;
    }
  }

  // 3. Tagged unions, packed/unpacked structs (including nested structs), and enum expressions.
  const auto* rt = InferBaseStructType(source, sidx, fb);
  if (rt == nullptr) {
    return;
  }
  if (rt->is_tagged_union) {
    auto info = std::make_unique<ir::FormatPrintInfo>();
    info->kind = ir::FormatPrintInfo::Kind::kTaggedUnion;
    info->tag_lsb = rt->tag_lsb;
    info->tag_width = rt->tag_width;
    info->members.resize(rt->struct_fields.size());
    for (const auto& f : rt->struct_fields) {
      if (f.tag_index >= info->members.size()) {
        return;
      }
      info->members[f.tag_index] = ConvertPrintField(f, std::nullopt);
    }
    arg.format_print = std::move(info);
    return;
  }
  if (!rt->struct_fields.empty()) {
    auto info = std::make_unique<ir::FormatPrintInfo>();
    info->kind = ir::FormatPrintInfo::Kind::kStruct;
    info->members.reserve(rt->struct_fields.size());
    for (const auto& f : rt->struct_fields) {
      info->members.push_back(ConvertPrintField(f, std::nullopt));
    }
    arg.format_print = std::move(info);
    return;
  }
  if (!rt->enum_members.empty()) {
    if (const auto eid = LookupEnumIdByMembers(rt->enum_members); eid.has_value()) {
      auto info = std::make_unique<ir::FormatPrintInfo>();
      info->kind = ir::FormatPrintInfo::Kind::kEnum;
      info->enum_id = eid;
      arg.format_print = std::move(info);
    }
  }
}

std::optional<uint32_t> Lowerer::LookupEnumIdByMembers(
    const std::vector<std::pair<std::string, Logic4>>& members) const noexcept {
  for (const auto& ed : design_.enums) {
    if (ed.members.size() != members.size()) {
      continue;
    }
    bool same = true;
    for (size_t i = 0; i < members.size(); ++i) {
      if (ed.members[i].first != members[i].first) {
        same = false;
        break;
      }
    }
    if (same) {
      return ed.id;
    }
  }
  return std::nullopt;
}

std::optional<Result<ir::IrStmtPtr>> Lowerer::TryLowerIoAndTimeStmt(
    const lang::CallExpr& call, std::string_view name, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  if (name == "$writememh" || name == "$writememb") {
    if (call.args.size() < 2u || call.args[0] == nullptr || call.args[1] == nullptr) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, fmt::format("{} requires at least 2 arguments", name), loc));
    }
    auto fname = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
    if (!fname.has_value()) {
      return std::unexpected(std::move(fname).error());
    }
    const auto aid = TryLookupUnpackedArrayArg(*call.args[1], sidx, fb);
    if (!aid.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, fmt::format("{} target must be an unpacked array", name), loc));
    }
    ir::ReadMemIrStmt wm;
    wm.is_hex = (name == "$writememh");
    wm.is_write = true;
    wm.filename_expr = std::move(*fname);
    wm.array = *aid;
    if (call.args.size() >= 3u && call.args[2] != nullptr) {
      auto se = LowerExpr(*call.args[2], sidx, fb, nullptr, pkg_ctx);
      if (!se.has_value()) {
        return std::unexpected(std::move(se).error());
      }
      wm.start_expr = std::move(*se);
    }
    if (call.args.size() >= 4u && call.args[3] != nullptr) {
      auto fe = LowerExpr(*call.args[3], sidx, fb, nullptr, pkg_ctx);
      if (!fe.has_value()) {
        return std::unexpected(std::move(fe).error());
      }
      wm.finish_expr = std::move(*fe);
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(wm), .loc = loc});
  }

  if (name == "$fstrobe" || name == "$fflush") {
    ir::FileIoIrStmt fio;
    fio.kind =
        (name == "$fstrobe") ? ir::FileIoIrStmt::Kind::kFstrobe : ir::FileIoIrStmt::Kind::kFflush;
    if (!call.args.empty() && call.args[0] != nullptr) {
      auto fde = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
      if (!fde.has_value()) {
        return std::unexpected(std::move(fde).error());
      }
      fio.fd_expr = std::move(*fde);
    }
    if (name == "$fstrobe") {
      for (size_t i = 1u; i < call.args.size(); ++i) {
        if (call.args[i] == nullptr) {
          fio.args.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{.value = " "}, .loc = loc}));
          fio.arg_lvals.emplace_back(std::nullopt);
          continue;
        }
        ir::IrExprPtr ia;
        if (auto arr_fmt = TryLowerFormatArgExpr(*call.args[i], sidx, fb, pkg_ctx);
            arr_fmt.has_value()) {
          if (!arr_fmt->has_value()) {
            return std::unexpected(std::move(*arr_fmt).error());
          }
          ia = std::move(**arr_fmt);
        } else {
          auto e = LowerExpr(*call.args[i], sidx, fb, nullptr, pkg_ctx);
          if (!e.has_value()) {
            return std::unexpected(std::move(e).error());
          }
          ia = std::move(*e);
          AttachFormatPrintInfo(*ia, *call.args[i], sidx, fb);
        }
        fio.args.push_back(std::move(ia));
        fio.arg_lvals.emplace_back(std::nullopt);
      }
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fio), .loc = loc});
  }

  if (name == "$fread" || name == "$ferror") {
    auto expr_res = TryLowerIoSysFunc(call, name, sidx, fb, pkg_ctx, loc);
    if (!expr_res.has_value()) {
      return std::nullopt;
    }
    if (!expr_res->has_value()) {
      return std::unexpected(std::move(*expr_res).error());
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::IfIrStmt{.cond = std::move(**expr_res),
                             .cond_text = {},
                             .then_branch = std::make_unique<ir::IrStmt>(
                                 ir::IrStmt{.node = ir::NopStmt{}, .loc = SourceLoc::Unknown()}),
                             .else_branch = nullptr},
        .loc = loc,
    });
  }

  if (name == "$printtimescale") {
    ir::TimeSysTaskIrStmt ts;
    ts.kind = ir::TimeSysTaskIrStmt::Kind::kPrintTimescale;
    if (!call.args.empty() && call.args[0] != nullptr) {
      if (const auto target_idx = ResolveHierarchicalScopeTarget(*call.args[0], sidx, fb);
          target_idx.has_value() && *target_idx < scopes_.size()) {
        ts.target_scope = scopes_[*target_idx].scope_id;
      } else if (const auto* id = std::get_if<lang::IdentExpr>(&call.args[0]->node);
                 id != nullptr) {
        if (const auto sid = design_.FindScope(id->name); sid.has_value()) {
          ts.target_scope = *sid;
        }
      }
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ts), .loc = loc});
  }

  if (name == "$timeformat") {
    ir::TimeSysTaskIrStmt ts;
    ts.kind = ir::TimeSysTaskIrStmt::Kind::kTimeFormat;
    for (const lang::ExprPtr& a : call.args) {
      if (a == nullptr) {
        ts.args.push_back(nullptr);
        continue;
      }
      auto e = LowerExpr(*a, sidx, fb, nullptr, pkg_ctx);
      if (!e.has_value()) {
        return std::unexpected(std::move(e).error());
      }
      ts.args.push_back(std::move(*e));
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ts), .loc = loc});
  }

  if (name == "$sdf_annotate") {
    ir::TimeSysTaskIrStmt ts;
    ts.kind = ir::TimeSysTaskIrStmt::Kind::kSdfAnnotate;
    if (sidx.has_value() && *sidx < scopes_.size()) {
      ts.target_scope = scopes_[*sidx].scope_id;
    }
    for (size_t i = 0; i < call.args.size(); ++i) {
      const lang::ExprPtr& a = call.args[i];
      if (a == nullptr) {
        ts.args.push_back(nullptr);
        continue;
      }
      if (i == 1u) {
        if (const auto target_idx = ResolveHierarchicalScopeTarget(*a, sidx, fb);
            target_idx.has_value() && *target_idx < scopes_.size()) {
          ts.target_scope = scopes_[*target_idx].scope_id;
          ts.args.push_back(nullptr);
          continue;
        }
        if (const auto* id = std::get_if<lang::IdentExpr>(&a->node); id != nullptr) {
          if (const auto sid = design_.FindScope(id->name); sid.has_value()) {
            ts.target_scope = *sid;
            ts.args.push_back(nullptr);
            continue;
          }
        }
      }
      auto e = LowerExpr(*a, sidx, fb, nullptr, pkg_ctx);
      if (!e.has_value()) {
        return std::unexpected(std::move(e).error());
      }
      ts.args.push_back(std::move(*e));
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ts), .loc = loc});
  }

  // Route waveform dump system-task aliases to standard `DumpControlIrStmt` kinds.
  std::string_view dump_name = name;
  if (name == "$fsdbDumpfile") {
    dump_name = "$dumpfile";
  } else if (name == "$fsdbDumpvars") {
    dump_name = "$dumpvars";
  } else if (name == "$fsdbDumpoff") {
    dump_name = "$dumpoff";
  } else if (name == "$fsdbDumpon") {
    dump_name = "$dumpon";
  } else if (name == "$fsdbDumpflush") {
    dump_name = "$dumpflush";
  }

  if (dump_name == "$dumpfile" || dump_name == "$dumpvars" || dump_name == "$dumpoff" ||
      dump_name == "$dumpon" || dump_name == "$dumplimit" || dump_name == "$dumpflush" ||
      dump_name == "$dumpall" || dump_name == "$svpp_tr_begin" || dump_name == "$begin_tr" ||
      dump_name == "$svpp_tr_end" || dump_name == "$end_tr") {
    ir::DumpControlIrStmt dc;
    if (dump_name == "$dumpfile") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpFile;
      if (!call.args.empty() && call.args[0] != nullptr) {
        auto e = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
        if (!e.has_value()) {
          return std::unexpected(std::move(e).error());
        }
        dc.path_or_stream_expr = std::move(*e);
      }
    } else if (dump_name == "$dumpvars") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpVars;
      size_t target_start = 1u;
      if (!call.args.empty() && call.args[0] != nullptr) {
        if (ResolveHierarchicalScopeTarget(*call.args[0], sidx, fb).has_value()) {
          target_start = 0u;
        } else {
          auto e = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
          if (!e.has_value()) {
            return std::unexpected(std::move(e).error());
          }
          dc.level_or_limit_or_id_expr = std::move(*e);
        }
      }
      auto extract_dotted_path = [](const lang::Expr& ex) -> std::string {
        std::vector<std::string> parts;
        const lang::Expr* cur = &ex;
        while (cur != nullptr) {
          if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
            parts.push_back(mem->member);
            cur = mem->base.get();
          } else if (const auto* id = std::get_if<lang::IdentExpr>(&cur->node); id != nullptr) {
            parts.push_back(id->name);
            break;
          } else {
            return {};
          }
        }
        std::string full;
        for (size_t k = parts.size(); k-- > 0u;) {
          if (!full.empty()) {
            full.push_back('.');
          }
          full += parts[k];
        }
        return full;
      };
      for (size_t i = target_start; i < call.args.size(); ++i) {
        if (call.args[i] == nullptr) {
          continue;
        }
        if (const auto target_idx = ResolveHierarchicalScopeTarget(*call.args[i], sidx, fb);
            target_idx.has_value() && *target_idx < scopes_.size()) {
          dc.target_paths.push_back(
              design_.scopes[scopes_[*target_idx].scope_id.Index()].full_path);
          continue;
        }
        const std::string raw_path = extract_dotted_path(*call.args[i]);
        if (raw_path.empty()) {
          continue;
        }
        if (design_.FindScope(raw_path).has_value() || design_.FindSignal(raw_path).has_value() ||
            design_.FindArray(raw_path).has_value()) {
          dc.target_paths.push_back(raw_path);
        } else if (sidx.has_value() && *sidx < scopes_.size()) {
          const std::string qualified =
              design_.scopes[scopes_[*sidx].scope_id.Index()].full_path + "." + raw_path;
          dc.target_paths.push_back(qualified);
        } else {
          dc.target_paths.push_back(raw_path);
        }
      }
    } else if (dump_name == "$dumpoff") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpOff;
    } else if (dump_name == "$dumpon") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpOn;
    } else if (dump_name == "$dumplimit") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpLimit;
      if (!call.args.empty() && call.args[0] != nullptr) {
        auto e = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
        if (!e.has_value()) {
          return std::unexpected(std::move(e).error());
        }
        dc.level_or_limit_or_id_expr = std::move(*e);
      }
    } else if (dump_name == "$dumpflush") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpFlush;
    } else if (dump_name == "$dumpall") {
      dc.kind = ir::DumpControlIrStmt::Kind::kDumpAll;
    } else if (dump_name == "$svpp_tr_begin" || dump_name == "$begin_tr") {
      dc.kind = ir::DumpControlIrStmt::Kind::kTrBegin;
      if (!call.args.empty() && call.args[0] != nullptr) {
        auto e = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
        if (!e.has_value()) {
          return std::unexpected(std::move(e).error());
        }
        dc.path_or_stream_expr = std::move(*e);
      }
      if (call.args.size() >= 2u && call.args[1] != nullptr) {
        auto e = LowerExpr(*call.args[1], sidx, fb, nullptr, pkg_ctx);
        if (!e.has_value()) {
          return std::unexpected(std::move(e).error());
        }
        dc.label_or_status_expr = std::move(*e);
      }
    } else {
      dc.kind = ir::DumpControlIrStmt::Kind::kTrEnd;
      if (!call.args.empty() && call.args[0] != nullptr) {
        auto e = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
        if (!e.has_value()) {
          return std::unexpected(std::move(e).error());
        }
        dc.level_or_limit_or_id_expr = std::move(*e);
      }
      if (call.args.size() >= 2u && call.args[1] != nullptr) {
        auto e = LowerExpr(*call.args[1], sidx, fb, nullptr, pkg_ctx);
        if (!e.has_value()) {
          return std::unexpected(std::move(e).error());
        }
        dc.label_or_status_expr = std::move(*e);
      }
    }
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(dc), .loc = loc});
  }

  if (name == "$deposit") {
    if (call.args.size() != 2u || call.args[0] == nullptr || call.args[1] == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "$deposit requires 2 arguments", loc));
    }
    auto lhs = LowerLvalue(*call.args[0], sidx, fb);
    if (!lhs.has_value()) {
      return std::unexpected(std::move(lhs).error());
    }
    auto has_whole_unpacked_array = [](auto&& self, const ir::IrLvalue& lv) noexcept -> bool {
      if (const auto* arr = ir::GetBoxedIf<ir::ArrayLval>(lv.target);
          arr != nullptr && arr->indices.empty()) {
        return true;
      }
      if (const auto* cat = std::get_if<ir::ConcatLval>(&lv.target); cat != nullptr) {
        for (const ir::IrLvalue& p : cat->parts) {
          if (self(self, p)) {
            return true;
          }
        }
      }
      return false;
    };
    if (has_whole_unpacked_array(has_whole_unpacked_array, *lhs)) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "$deposit target cannot be a whole unpacked array",
                                         call.args[0]->loc));
    }
    const lang::ResolvedType* hint = InferLhsStructType(*call.args[0], sidx, fb);
    auto rhs = LowerExpr(*call.args[1], sidx, fb, hint, pkg_ctx);
    if (!rhs.has_value()) {
      return std::unexpected(std::move(rhs).error());
    }
    ir::AssignIrStmt asgn{.non_blocking = false,
                          .is_deposit = true,
                          .lhs = std::move(*lhs),
                          .rhs = std::move(*rhs)};
    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(asgn), .loc = loc});
  }

  return std::nullopt;
}

std::optional<Result<ir::IrExprPtr>> Lowerer::TryLowerIoSysFunc(
    const lang::CallExpr& call, std::string_view name, std::optional<size_t> sidx,
    LocalFrameBuilder* fb, const std::string& pkg_ctx, SourceLoc loc) {
  if (name == "$fread") {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kFread;
    if (call.args.size() >= 2u && call.args[0] != nullptr && call.args[1] != nullptr) {
      if (const auto aid = TryLookupUnpackedArrayArg(*call.args[0], sidx, fb); aid.has_value()) {
        sf.array_target = *aid;
        sf.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(1, false)}, .loc = loc}));
        sf.arg_lvals.emplace_back(std::nullopt);
      } else {
        auto a0 = LowerExpr(*call.args[0], sidx, fb, nullptr, pkg_ctx);
        if (!a0.has_value()) {
          return std::unexpected(std::move(a0).error());
        }
        sf.args.push_back(std::move(*a0));
        if (auto lv = LowerLvalue(*call.args[0], sidx, fb); lv.has_value()) {
          sf.arg_lvals.emplace_back(std::move(*lv));
        } else {
          sf.arg_lvals.emplace_back(std::nullopt);
        }
      }
      for (size_t i = 1u; i < call.args.size(); ++i) {
        if (call.args[i] == nullptr) {
          sf.args.push_back(nullptr);
          sf.arg_lvals.emplace_back(std::nullopt);
          continue;
        }
        auto ai = LowerExpr(*call.args[i], sidx, fb, nullptr, pkg_ctx);
        if (!ai.has_value()) {
          return std::unexpected(std::move(ai).error());
        }
        sf.args.push_back(std::move(*ai));
        sf.arg_lvals.emplace_back(std::nullopt);
      }
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = loc});
  }

  if (name == "$ferror") {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kFerror;
    for (size_t i = 0; i < call.args.size(); ++i) {
      if (call.args[i] == nullptr) {
        sf.args.push_back(nullptr);
        sf.arg_lvals.emplace_back(std::nullopt);
        continue;
      }
      auto ai = LowerExpr(*call.args[i], sidx, fb, nullptr, pkg_ctx);
      if (!ai.has_value()) {
        return std::unexpected(std::move(ai).error());
      }
      sf.args.push_back(std::move(*ai));
      if (i == 1u) {
        if (auto lv = LowerLvalue(*call.args[i], sidx, fb); lv.has_value()) {
          sf.arg_lvals.emplace_back(std::move(*lv));
        } else {
          sf.arg_lvals.emplace_back(std::nullopt);
        }
      } else {
        sf.arg_lvals.emplace_back(std::nullopt);
      }
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = loc});
  }

  if (name == "$svpp_tr_begin" || name == "$begin_tr") {
    ir::SysFuncIrExpr sf;
    sf.kind = ir::SysFuncKind::kTrBegin;
    for (const lang::ExprPtr& a : call.args) {
      if (a == nullptr) {
        sf.args.push_back(nullptr);
        sf.arg_lvals.emplace_back(std::nullopt);
        continue;
      }
      auto ai = LowerExpr(*a, sidx, fb, nullptr, pkg_ctx);
      if (!ai.has_value()) {
        return std::unexpected(std::move(ai).error());
      }
      sf.args.push_back(std::move(*ai));
      sf.arg_lvals.emplace_back(std::nullopt);
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = loc});
  }

  return std::nullopt;
}

}  // namespace svpp::frontend::detail
