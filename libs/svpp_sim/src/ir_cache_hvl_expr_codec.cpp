// =============================================================================
// svpp_sim/src/ir_cache_hvl_expr_codec.cpp — HVL/CRV IrExpr, IrLvalue & %p Codec
// =============================================================================

/// @file ir_cache_hvl_expr_codec.cpp
/// @brief Deterministic binary encoder/decoder for HVL/CRV `IrLvalue` (tags 5..7),
///        `IrExpr` (tags 17..31), `RandomizeIrExpr`, and `FormatPrintInfo`.

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

#include "ir_cache_internal.hpp"

namespace svpp::sim::ir_cache_detail {

namespace {

Status WritePrintFieldInfo(BinWriter& w, const ir::PrintFieldInfo& pf) {
  WriteDepthGuard dg(w);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "PrintFieldInfo recursion limit exceeded in IR cache"));
  }
  w.Str(pf.name);
  w.U32(pf.lsb_offset);
  w.U32(pf.width);
  w.Bool(pf.is_signed);
  w.Bool(pf.four_state);
  w.Bool(pf.is_real);
  w.Bool(pf.is_string);
  w.Bool(pf.is_void);
  WriteOptU32(w, pf.enum_id);
  w.U32(static_cast<uint32_t>(pf.sub_fields.size()));
  for (const auto& sf : pf.sub_fields) {
    SVPP_RETURN_IF_ERROR(WritePrintFieldInfo(w, sf));
  }
  return OkStatus();
}

Result<ir::PrintFieldInfo> ReadPrintFieldInfo(BinReader& r) {
  ReadDepthGuard dg(r);
  if (!dg.entered) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "PrintFieldInfo recursion limit exceeded in IR cache"));
  }
  ir::PrintFieldInfo pf;
  pf.name = r.Str();
  pf.lsb_offset = r.U32();
  pf.width = r.U32();
  pf.is_signed = r.Bool();
  pf.four_state = r.Bool();
  pf.is_real = r.Bool();
  pf.is_string = r.Bool();
  pf.is_void = r.Bool();
  pf.enum_id = ReadOptU32(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsf,
                        ReadCount(r, kMaxCacheElements, "invalid PrintFieldInfo sub_fields count"));
  pf.sub_fields.reserve(nsf);
  for (uint32_t i = 0; i < nsf && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto sf, ReadPrintFieldInfo(r));
    pf.sub_fields.push_back(std::move(sf));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated PrintFieldInfo in IR cache"));
  }
  return pf;
}

}  // namespace

Status WriteFormatPrintInfo(BinWriter& w, const ir::FormatPrintInfo* fp) {
  w.Bool(fp != nullptr);
  if (fp == nullptr) {
    return OkStatus();
  }
  w.U8(static_cast<uint8_t>(fp->kind));
  w.U32(fp->tag_lsb);
  w.U32(fp->tag_width);
  WriteOptU32(w, fp->enum_id);
  w.U32(fp->array_id.raw);
  w.U8(static_cast<uint8_t>(fp->hvl_kind));
  w.Bool(fp->elem_is_string);
  w.Bool(fp->elem_is_real);
  WriteOptU32(w, fp->elem_enum_id);
  w.U32(static_cast<uint32_t>(fp->members.size()));
  for (const auto& m : fp->members) {
    SVPP_RETURN_IF_ERROR(WritePrintFieldInfo(w, m));
  }
  return OkStatus();
}

Result<std::unique_ptr<ir::FormatPrintInfo>> ReadFormatPrintInfo(BinReader& r) {
  if (!r.Bool()) {
    return std::unique_ptr<ir::FormatPrintInfo>{};
  }
  auto fp = std::make_unique<ir::FormatPrintInfo>();
  fp->kind = ReadEnum<ir::FormatPrintInfo::Kind, ir::FormatPrintInfo::Kind::kHvlContainer>(r);
  fp->tag_lsb = r.U32();
  fp->tag_width = r.U32();
  fp->enum_id = ReadOptU32(r);
  fp->array_id = ArrayId(r.U32());
  fp->hvl_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
  fp->elem_is_string = r.Bool();
  fp->elem_is_real = r.Bool();
  fp->elem_enum_id = ReadOptU32(r);
  SVPP_ASSIGN_OR_RETURN(const uint32_t nm,
                        ReadCount(r, kMaxCacheElements, "invalid FormatPrintInfo members count"));
  fp->members.reserve(nm);
  for (uint32_t i = 0; i < nm && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto m, ReadPrintFieldInfo(r));
    fp->members.push_back(std::move(m));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated FormatPrintInfo in IR cache"));
  }
  return fp;
}

Status WriteHvlLvalue(BinWriter& w, const ir::IrLvalue& lv) {
  return std::visit(
      [&](const auto& t) -> Status {
        using T = std::decay_t<decltype(t)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlIndexLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null HvlIndexLval in IR cache"));
          }
          w.U8(5u);
          w.U32(t->handle_sig.raw);
          WriteOptU32(w, t->local_slot);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, t->handle_expr.get()));
          w.U8(static_cast<uint8_t>(t->kind));
          w.Bool(t->elem_is_real);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, t->key_expr.get()));
          return WriteSliceTarget(w, t->slice);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::ObjFieldLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null ObjFieldLval in IR cache"));
          }
          w.U8(6u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, t->obj_expr.get()));
          w.Str(t->field_name);
          w.U64(t->clocking_skew);
          w.Str(t->clocking_name);
          return WriteSliceTarget(w, t->slice);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::StreamLval>>) {
          if (t == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null StreamLval in IR cache"));
          }
          w.U8(7u);
          w.Bool(t->is_left);
          w.U32(t->slice_size);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, t->slice_size_expr.get()));
          w.U32(static_cast<uint32_t>(t->items.size()));
          for (const auto& it : t->items) {
            w.Bool(it.lval != nullptr);
            if (it.lval != nullptr) {
              SVPP_RETURN_IF_ERROR(WriteLvalue(w, *it.lval));
            }
            w.U32(it.fixed_array.raw);
            w.U8(static_cast<uint8_t>(it.hvl_kind));
            w.U32(it.elem_width);
            w.Bool(it.elem_signed);
            w.Bool(it.elem_is_string);
          }
          return OkStatus();
        } else {
          return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                             "unsupported IrLvalue kind in IR cache"));
        }
      },
      lv.target);
}

Result<ir::IrLvalue> ReadHvlLvalue(BinReader& r, ir::IrLvalue lv, uint8_t tag) {
  switch (tag) {
    case 5u: {
      ir::HvlIndexLval hi;
      hi.handle_sig = SignalId(r.U32());
      hi.local_slot = ReadOptU32(r);
      SVPP_ASSIGN_OR_RETURN(hi.handle_expr, ReadExpr(r));
      hi.kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      hi.elem_is_real = r.Bool();
      SVPP_ASSIGN_OR_RETURN(hi.key_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(hi.slice, ReadSliceTarget(r));
      if (!r.ok) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated HvlIndexLval in IR cache"));
      }
      lv.target = std::make_unique<ir::HvlIndexLval>(std::move(hi));
      return lv;
    }
    case 6u: {
      ir::ObjFieldLval of;
      SVPP_ASSIGN_OR_RETURN(of.obj_expr, ReadExpr(r));
      of.field_name = r.Str();
      of.clocking_skew = r.U64();
      of.clocking_name = r.Str();
      SVPP_ASSIGN_OR_RETURN(of.slice, ReadSliceTarget(r));
      if (!r.ok) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated ObjFieldLval in IR cache"));
      }
      lv.target = std::make_unique<ir::ObjFieldLval>(std::move(of));
      return lv;
    }
    case 7u: {
      ir::StreamLval sl;
      sl.is_left = r.Bool();
      sl.slice_size = r.U32();
      SVPP_ASSIGN_OR_RETURN(sl.slice_size_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t ni,
                            ReadCount(r, kMaxCacheElements, "invalid StreamLval item count"));
      sl.items.reserve(ni);
      for (uint32_t i = 0; i < ni && r.ok; ++i) {
        ir::StreamLvalItem it;
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(auto sub_lv, ReadLvalue(r));
          it.lval = std::make_unique<ir::IrLvalue>(std::move(sub_lv));
        }
        it.fixed_array = ArrayId(r.U32());
        it.hvl_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
        it.elem_width = r.U32();
        it.elem_signed = r.Bool();
        it.elem_is_string = r.Bool();
        sl.items.push_back(std::move(it));
      }
      if (!r.ok) {
        return std::unexpected(Error::Make(ErrorCode::kIo, "truncated StreamLval in IR cache"));
      }
      lv.target = std::make_unique<ir::StreamLval>(std::move(sl));
      return lv;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrLvalue tag in IR cache"));
  }
}

Status WriteRandomizeExprPayload(BinWriter& w, const ir::RandomizeIrExpr& n) {
  w.Bool(n.is_std_randomize);
  w.Bool(n.check_only);
  SVPP_RETURN_IF_ERROR(WriteExpr(w, n.receiver.get()));
  w.U32(static_cast<uint32_t>(n.only_fields.size()));
  for (const auto& f : n.only_fields) {
    w.Str(f);
  }
  w.U32(static_cast<uint32_t>(n.std_targets.size()));
  for (const auto& lv : n.std_targets) {
    SVPP_RETURN_IF_ERROR(WriteLvalue(w, lv));
  }
  w.U32(static_cast<uint32_t>(n.std_target_names.size()));
  for (const auto& nm : n.std_target_names) {
    w.Str(nm);
  }
  w.U32(static_cast<uint32_t>(n.std_target_decls.size()));
  for (const auto& fd : n.std_target_decls) {
    WriteRandFieldDecl(w, fd);
  }
  w.Bool(n.inline_constraint.has_value());
  if (n.inline_constraint.has_value()) {
    SVPP_RETURN_IF_ERROR(WriteConstraintBlock(w, *n.inline_constraint));
  }
  w.U32(static_cast<uint32_t>(n.captured_state.size()));
  for (const auto& [cname, cexpr] : n.captured_state) {
    w.Str(cname);
    SVPP_RETURN_IF_ERROR(WriteExpr(w, cexpr.get()));
  }
  return OkStatus();
}

Result<ir::RandomizeIrExpr> ReadRandomizeExprPayload(BinReader& r) {
  ir::RandomizeIrExpr n;
  n.is_std_randomize = r.Bool();
  n.check_only = r.Bool();
  SVPP_ASSIGN_OR_RETURN(n.receiver, ReadExpr(r));
  SVPP_ASSIGN_OR_RETURN(const uint32_t nof,
                        ReadCount(r, kMaxCacheElements, "invalid Randomize only_fields count"));
  n.only_fields.reserve(nof);
  for (uint32_t i = 0; i < nof && r.ok; ++i) {
    n.only_fields.push_back(r.Str());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nst,
                        ReadCount(r, kMaxCacheElements, "invalid Randomize std_targets count"));
  n.std_targets.reserve(nst);
  for (uint32_t i = 0; i < nst && r.ok; ++i) {
    SVPP_ASSIGN_OR_RETURN(auto lv, ReadLvalue(r));
    n.std_targets.push_back(std::move(lv));
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsn,
                        ReadCount(r, kMaxCacheElements, "invalid Randomize target_names count"));
  n.std_target_names.reserve(nsn);
  for (uint32_t i = 0; i < nsn && r.ok; ++i) {
    n.std_target_names.push_back(r.Str());
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t nsd,
                        ReadCount(r, kMaxCacheElements, "invalid Randomize target_decls count"));
  n.std_target_decls.reserve(nsd);
  for (uint32_t i = 0; i < nsd && r.ok; ++i) {
    n.std_target_decls.push_back(ReadRandFieldDecl(r));
  }
  if (r.Bool()) {
    SVPP_ASSIGN_OR_RETURN(auto cb, ReadConstraintBlock(r));
    n.inline_constraint = std::move(cb);
  }
  SVPP_ASSIGN_OR_RETURN(const uint32_t ncs,
                        ReadCount(r, kMaxCacheElements, "invalid Randomize captured_state count"));
  n.captured_state.reserve(ncs);
  for (uint32_t i = 0; i < ncs && r.ok; ++i) {
    std::string cname = r.Str();
    SVPP_ASSIGN_OR_RETURN(auto cexpr, ReadExpr(r));
    n.captured_state.emplace_back(std::move(cname), std::move(cexpr));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated RandomizeIrExpr in IR cache"));
  }
  return n;
}

Status WriteHvlExpr(BinWriter& w, const ir::IrExpr& expr) {
  return std::visit(
      [&](const auto& n) -> Status {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlNewIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null HvlNewIrExpr in IR cache"));
          }
          w.U8(17u);
          w.U8(static_cast<uint8_t>(n->kind));
          w.U32(n->class_id.raw);
          WriteOptU32(w, n->covergroup_id);
          w.Str(n->inst_name);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n->size_or_bound.get()));
          w.U32(static_cast<uint32_t>(n->args.size()));
          for (const auto& a : n->args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
          w.U32(n->elem_width);
          w.Bool(n->elem_signed);
          w.Bool(n->elem_four_state);
          w.Bool(n->elem_is_string);
          w.Bool(n->elem_is_handle);
          w.U8(static_cast<uint8_t>(n->elem_kind));
          w.U32(n->elem_max_bound);
          w.U32(static_cast<uint32_t>(n->elem_handle_offsets.size()));
          for (uint32_t off : n->elem_handle_offsets) {
            w.U32(off);
          }
          w.U32(static_cast<uint32_t>(n->elem_handle_kinds.size()));
          for (ir::HvlKind hk : n->elem_handle_kinds) {
            w.U8(static_cast<uint8_t>(hk));
          }
          w.Bool(n->elem_default_val.has_value());
          if (n->elem_default_val.has_value()) {
            w.Logic(*n->elem_default_val);
          }
          w.Bool(n->is_shallow_copy);
          w.U64(n->default_arg_mask);
          w.I32(n->fixed_index_lo);
          w.Bool(n->fixed_index_descending);
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::HvlMethodCallIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                               "null HvlMethodCallIrExpr in IR cache"));
          }
          w.U8(18u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n->receiver.get()));
          w.Str(n->method);
          w.U32(static_cast<uint32_t>(n->args.size()));
          for (const auto& a : n->args) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, a.get()));
          }
          w.U32(static_cast<uint32_t>(n->arg_lvals.size()));
          for (const auto& alv : n->arg_lvals) {
            w.Bool(alv.has_value());
            if (alv.has_value()) {
              SVPP_RETURN_IF_ERROR(WriteLvalue(w, *alv));
            }
          }
          w.U64(n->default_arg_mask);
          WriteOptU32(w, n->static_subprogram_id);
        } else if constexpr (std::is_same_v<T, ir::HvlIndexReadIrExpr>) {
          w.U8(19u);
          w.U32(n.handle_sig.raw);
          WriteOptU32(w, n.local_slot);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.handle_expr.get()));
          w.U8(static_cast<uint8_t>(n.kind));
          w.U8(static_cast<uint8_t>(n.elem_kind));
          w.Bool(n.elem_is_real);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.key_expr.get()));
        } else if constexpr (std::is_same_v<T, ir::ObjFieldReadIrExpr>) {
          w.U8(20u);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.obj_expr.get()));
          w.Str(n.field_name);
          w.Bool(n.preponed_sample);
          w.U64(n.input_skew);
          w.Str(n.clocking_name);
        } else if constexpr (std::is_same_v<T, ir::ThisIrExpr>) {
          w.U8(21u);
        } else if constexpr (std::is_same_v<T, ir::NullIrExpr>) {
          w.U8(22u);
        } else if constexpr (std::is_same_v<T, ir::DollarIrExpr>) {
          w.U8(23u);
        } else if constexpr (std::is_same_v<T, ir::ScopeHandleIrExpr>) {
          w.U8(24u);
          w.U32(n.interface_scope.raw);
        } else if constexpr (std::is_same_v<T, ir::ScopeArrayIndexIrExpr>) {
          w.U8(25u);
          w.I32(n.left);
          w.I32(n.right);
          w.U32(static_cast<uint32_t>(n.elem_scopes.size()));
          for (ScopeId sc : n.elem_scopes) {
            w.U32(sc.raw);
          }
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.index_expr.get()));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::RandomizeIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(
                Error::Make(ErrorCode::kUnsupportedConstruct, "null RandomizeIrExpr in IR cache"));
          }
          w.U8(26u);
          SVPP_RETURN_IF_ERROR(WriteRandomizeExprPayload(w, *n));
        } else if constexpr (std::is_same_v<T, ir::CrvModeIrExpr>) {
          w.U8(27u);
          w.Bool(n.is_constraint_mode);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.obj_expr.get()));
          w.Str(n.target_name);
        } else if constexpr (std::is_same_v<T, ir::CovTypeQueryIrExpr>) {
          w.U8(28u);
          w.Str(n.covergroup_type);
        } else if constexpr (std::is_same_v<T, ir::StreamIrExpr>) {
          w.U8(29u);
          w.Bool(n.is_left);
          w.U32(n.slice_size);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.slice_size_expr.get()));
          w.U32(static_cast<uint32_t>(n.items.size()));
          for (const auto& it : n.items) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, it.expr.get()));
            w.U32(it.fixed_array.raw);
            w.U8(static_cast<uint8_t>(it.hvl_kind));
            w.U32(it.elem_width);
            w.Bool(it.elem_is_string);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayMethodIrExpr>) {
          w.U8(30u);
          w.U8(static_cast<uint8_t>(n.kind));
          w.U32(n.fixed_array.raw);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.collection_expr.get()));
          w.U8(static_cast<uint8_t>(n.collection_kind));
          w.U32(n.elem_width);
          w.Bool(n.elem_signed);
          w.Bool(n.elem_is_string);
          w.Bool(n.index_is_string);
          w.U32(n.item_slot);
          w.U32(n.index_slot);
          SVPP_RETURN_IF_ERROR(WriteExpr(w, n.with_expr.get()));
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::CollectionLitIrExpr>>) {
          if (n == nullptr) {
            return std::unexpected(Error::Make(ErrorCode::kUnsupportedConstruct,
                                               "null CollectionLitIrExpr in IR cache"));
          }
          w.U8(31u);
          w.U8(static_cast<uint8_t>(n->kind));
          w.U32(n->elem_width);
          w.Bool(n->elem_signed);
          w.Bool(n->elem_four_state);
          w.Bool(n->elem_is_string);
          w.Bool(n->elem_is_handle);
          w.Bool(n->key_is_string);
          w.U32(n->key_width);
          w.Bool(n->key_signed);
          w.U8(static_cast<uint8_t>(n->elem_kind));
          w.U32(static_cast<uint32_t>(n->elem_handle_offsets.size()));
          for (uint32_t off : n->elem_handle_offsets) {
            w.U32(off);
          }
          w.U32(static_cast<uint32_t>(n->elem_handle_kinds.size()));
          for (ir::HvlKind hk : n->elem_handle_kinds) {
            w.U8(static_cast<uint8_t>(hk));
          }
          w.U32(static_cast<uint32_t>(n->assoc_keys.size()));
          for (const auto& k : n->assoc_keys) {
            WriteOptI64(w, k);
          }
          w.U32(static_cast<uint32_t>(n->assoc_str_keys.size()));
          for (const auto& sk : n->assoc_str_keys) {
            WriteOptStr(w, sk);
          }
          w.Bool(n->is_concat);
          w.U32(static_cast<uint32_t>(n->elems.size()));
          for (const auto& el : n->elems) {
            SVPP_RETURN_IF_ERROR(WriteExpr(w, el.get()));
          }
        } else {
          return std::unexpected(
              Error::Make(ErrorCode::kUnsupportedConstruct, "unsupported IrExpr kind in IR cache"));
        }
        return OkStatus();
      },
      expr.node);
}

Result<ir::IrExprPtr> ReadHvlExpr(BinReader& r, ir::IrExprPtr e, uint8_t tag) {
  switch (tag) {
    case 17u: {
      ir::HvlNewIrExpr hn;
      hn.kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      hn.class_id = ClassId(r.U32());
      hn.covergroup_id = ReadOptU32(r);
      hn.inst_name = r.Str();
      SVPP_ASSIGN_OR_RETURN(hn.size_or_bound, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid HvlNewIrExpr args"));
      hn.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        hn.args.push_back(std::move(a));
      }
      hn.elem_width = r.U32();
      hn.elem_signed = r.Bool();
      hn.elem_four_state = r.Bool();
      hn.elem_is_string = r.Bool();
      hn.elem_is_handle = r.Bool();
      hn.elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      hn.elem_max_bound = r.U32();
      SVPP_ASSIGN_OR_RETURN(const uint32_t nho,
                            ReadCount(r, kMaxCacheElements, "invalid HvlNew handle offsets"));
      hn.elem_handle_offsets.reserve(nho);
      for (uint32_t i = 0; i < nho && r.ok; ++i) {
        hn.elem_handle_offsets.push_back(r.U32());
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nhk,
                            ReadCount(r, kMaxCacheElements, "invalid HvlNew handle kinds"));
      hn.elem_handle_kinds.reserve(nhk);
      for (uint32_t i = 0; i < nhk && r.ok; ++i) {
        hn.elem_handle_kinds.push_back(ReadEnum<ir::HvlKind, kMaxHvlKind>(r));
      }
      if (r.Bool()) {
        hn.elem_default_val = r.Logic();
      }
      hn.is_shallow_copy = r.Bool();
      hn.default_arg_mask = r.U64();
      hn.fixed_index_lo = r.I32();
      hn.fixed_index_descending = r.Bool();
      e->node = std::make_unique<ir::HvlNewIrExpr>(std::move(hn));
      break;
    }
    case 18u: {
      ir::HvlMethodCallIrExpr mc;
      SVPP_ASSIGN_OR_RETURN(mc.receiver, ReadExpr(r));
      mc.method = r.Str();
      SVPP_ASSIGN_OR_RETURN(const uint32_t na,
                            ReadCount(r, kMaxCacheElements, "invalid HvlMethodCall args"));
      mc.args.reserve(na);
      for (uint32_t i = 0; i < na && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto a, ReadExpr(r));
        mc.args.push_back(std::move(a));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nl,
                            ReadCount(r, kMaxCacheElements, "invalid HvlMethodCall lvals"));
      mc.arg_lvals.resize(nl);
      for (uint32_t i = 0; i < nl && r.ok; ++i) {
        if (r.Bool()) {
          SVPP_ASSIGN_OR_RETURN(mc.arg_lvals[i], ReadLvalue(r));
        }
      }
      mc.default_arg_mask = r.U64();
      mc.static_subprogram_id = ReadOptU32(r);
      e->node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc));
      break;
    }
    case 19u: {
      ir::HvlIndexReadIrExpr hi;
      hi.handle_sig = SignalId(r.U32());
      hi.local_slot = ReadOptU32(r);
      SVPP_ASSIGN_OR_RETURN(hi.handle_expr, ReadExpr(r));
      hi.kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      hi.elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      hi.elem_is_real = r.Bool();
      SVPP_ASSIGN_OR_RETURN(hi.key_expr, ReadExpr(r));
      e->node = std::move(hi);
      break;
    }
    case 20u: {
      ir::ObjFieldReadIrExpr of;
      SVPP_ASSIGN_OR_RETURN(of.obj_expr, ReadExpr(r));
      of.field_name = r.Str();
      of.preponed_sample = r.Bool();
      of.input_skew = r.U64();
      of.clocking_name = r.Str();
      e->node = std::move(of);
      break;
    }
    case 21u:
      e->node = ir::ThisIrExpr{};
      break;
    case 22u:
      e->node = ir::NullIrExpr{};
      break;
    case 23u:
      e->node = ir::DollarIrExpr{};
      break;
    case 24u:
      e->node = ir::ScopeHandleIrExpr{.interface_scope = ScopeId(r.U32())};
      break;
    case 25u: {
      ir::ScopeArrayIndexIrExpr sa;
      sa.left = r.I32();
      sa.right = r.I32();
      SVPP_ASSIGN_OR_RETURN(const uint32_t ns,
                            ReadCount(r, kMaxCacheElements, "invalid ScopeArrayIndex count"));
      sa.elem_scopes.reserve(ns);
      for (uint32_t i = 0; i < ns && r.ok; ++i) {
        sa.elem_scopes.emplace_back(r.U32());
      }
      SVPP_ASSIGN_OR_RETURN(sa.index_expr, ReadExpr(r));
      e->node = std::move(sa);
      break;
    }
    case 26u: {
      SVPP_ASSIGN_OR_RETURN(auto rnd, ReadRandomizeExprPayload(r));
      e->node = std::make_unique<ir::RandomizeIrExpr>(std::move(rnd));
      break;
    }
    case 27u: {
      ir::CrvModeIrExpr cm;
      cm.is_constraint_mode = r.Bool();
      SVPP_ASSIGN_OR_RETURN(cm.obj_expr, ReadExpr(r));
      cm.target_name = r.Str();
      e->node = std::move(cm);
      break;
    }
    case 28u:
      e->node = ir::CovTypeQueryIrExpr{.covergroup_type = r.Str()};
      break;
    case 29u: {
      ir::StreamIrExpr se;
      se.is_left = r.Bool();
      se.slice_size = r.U32();
      SVPP_ASSIGN_OR_RETURN(se.slice_size_expr, ReadExpr(r));
      SVPP_ASSIGN_OR_RETURN(const uint32_t ni,
                            ReadCount(r, kMaxCacheElements, "invalid StreamIrExpr item count"));
      se.items.reserve(ni);
      for (uint32_t i = 0; i < ni && r.ok; ++i) {
        ir::StreamIrItem it;
        SVPP_ASSIGN_OR_RETURN(it.expr, ReadExpr(r));
        it.fixed_array = ArrayId(r.U32());
        it.hvl_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
        it.elem_width = r.U32();
        it.elem_is_string = r.Bool();
        se.items.push_back(std::move(it));
      }
      e->node = std::move(se);
      break;
    }
    case 30u: {
      ir::ArrayMethodIrExpr am;
      am.kind = ReadEnum<ir::ArrayMethodKind, ir::ArrayMethodKind::kShuffle>(r);
      am.fixed_array = ArrayId(r.U32());
      SVPP_ASSIGN_OR_RETURN(am.collection_expr, ReadExpr(r));
      am.collection_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      am.elem_width = r.U32();
      am.elem_signed = r.Bool();
      am.elem_is_string = r.Bool();
      am.index_is_string = r.Bool();
      am.item_slot = r.U32();
      am.index_slot = r.U32();
      SVPP_ASSIGN_OR_RETURN(am.with_expr, ReadExpr(r));
      e->node = std::move(am);
      break;
    }
    case 31u: {
      ir::CollectionLitIrExpr cl;
      cl.kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      cl.elem_width = r.U32();
      cl.elem_signed = r.Bool();
      cl.elem_four_state = r.Bool();
      cl.elem_is_string = r.Bool();
      cl.elem_is_handle = r.Bool();
      cl.key_is_string = r.Bool();
      cl.key_width = r.U32();
      cl.key_signed = r.Bool();
      cl.elem_kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
      SVPP_ASSIGN_OR_RETURN(const uint32_t nho, ReadCount(r, kMaxCacheElements,
                                                          "invalid CollectionLit handle offsets"));
      cl.elem_handle_offsets.reserve(nho);
      for (uint32_t i = 0; i < nho && r.ok; ++i) {
        cl.elem_handle_offsets.push_back(r.U32());
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nhk,
                            ReadCount(r, kMaxCacheElements, "invalid CollectionLit handle kinds"));
      cl.elem_handle_kinds.reserve(nhk);
      for (uint32_t i = 0; i < nhk && r.ok; ++i) {
        cl.elem_handle_kinds.push_back(ReadEnum<ir::HvlKind, kMaxHvlKind>(r));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nak,
                            ReadCount(r, kMaxCacheElements, "invalid CollectionLit assoc_keys"));
      cl.assoc_keys.reserve(nak);
      for (uint32_t i = 0; i < nak && r.ok; ++i) {
        cl.assoc_keys.push_back(ReadOptI64(r));
      }
      SVPP_ASSIGN_OR_RETURN(const uint32_t nask,
                            ReadCount(r, kMaxCacheElements, "invalid CollectionLit str_keys"));
      cl.assoc_str_keys.reserve(nask);
      for (uint32_t i = 0; i < nask && r.ok; ++i) {
        cl.assoc_str_keys.push_back(ReadOptStr(r));
      }
      cl.is_concat = r.Bool();
      SVPP_ASSIGN_OR_RETURN(const uint32_t ne,
                            ReadCount(r, kMaxCacheElements, "invalid CollectionLit elems"));
      cl.elems.reserve(ne);
      for (uint32_t i = 0; i < ne && r.ok; ++i) {
        SVPP_ASSIGN_OR_RETURN(auto el, ReadExpr(r));
        cl.elems.push_back(std::move(el));
      }
      e->node = std::make_unique<ir::CollectionLitIrExpr>(std::move(cl));
      break;
    }
    default:
      return std::unexpected(Error::Make(ErrorCode::kIo, "unknown IrExpr tag in IR cache"));
  }
  if (!r.ok) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "truncated HVL IrExpr in IR cache"));
  }
  return e;
}

}  // namespace svpp::sim::ir_cache_detail
