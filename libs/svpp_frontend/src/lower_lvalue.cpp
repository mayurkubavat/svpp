#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"
#include "sv/sema/type_format.hpp"

namespace svpp::frontend::detail {

std::optional<Lowerer::StructFieldChain> Lowerer::TryResolveStructMemberChain(
    const lang::Expr& expr, std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  std::vector<const lang::Expr*> nodes;
  std::vector<std::string_view> chain;
  const lang::Expr* cur = &expr;
  while (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node)) {
    nodes.push_back(cur);
    chain.push_back(mem->member);
    cur = mem->base.get();
  }
  if (chain.empty()) {
    return std::nullopt;
  }
  std::ranges::reverse(nodes);
  std::ranges::reverse(chain);

  const lang::Expr* root_expr = cur;
  size_t chain_start = 0u;
  const lang::ResolvedType* root_rt = InferBaseStructType(*cur, sidx, fb);
  if (root_rt == nullptr || root_rt->struct_fields.empty()) {
    // Also support struct fields inside class objects (`obj.cfg.a` or `this.cfg.a`).
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*cur, sidx, fb);
        cdef != nullptr && cdef->id.Index() < class_field_types_.size() && chain.size() >= 2u) {
      if (const auto cfit = class_field_types_[cdef->id.Index()].find(std::string(chain[0]));
          cfit != class_field_types_[cdef->id.Index()].end() &&
          !cfit->second.struct_fields.empty()) {
        root_expr = nodes[0];
        root_rt = &cfit->second;
        chain_start = 1u;
      }
    }
  }
  if ((root_rt == nullptr || root_rt->struct_fields.empty()) && chain.size() >= 2u) {
    // IEEE 1800-2023 §7.2.1/§25.9: Struct signal inside child interface (`u_if.bus.hi`),
    // virtual interface (`vif.rx_pkt.data0`), or hierarchical XMR (`dut.sub.pkt.tag`).
    if (const auto if_sidx = FindInterfaceScopeForExpr(*cur, sidx, fb); if_sidx.has_value()) {
      const auto& stypes = scopes_[*if_sidx].signal_types;
      if (const auto sit = stypes.find(std::string(chain[0]));
          sit != stypes.end() && !sit->second.struct_fields.empty()) {
        root_expr = nodes[0];
        root_rt = &sit->second;
        chain_start = 1u;
      }
    }
    if (root_rt == nullptr || root_rt->struct_fields.empty()) {
      for (size_t split = 0u; split + 1u < chain.size(); ++split) {
        const lang::Expr* scope_e = (split == 0u) ? cur : nodes[split - 1u];
        const auto target_sidx = ResolveHierarchicalScopeTarget(*scope_e, sidx, fb);
        if (!target_sidx.has_value() || *target_sidx >= scopes_.size()) {
          continue;
        }
        const auto& stypes = scopes_[*target_sidx].signal_types;
        if (const auto sit = stypes.find(std::string(chain[split]));
            sit != stypes.end() && !sit->second.struct_fields.empty()) {
          root_expr = nodes[split];
          root_rt = &sit->second;
          chain_start = split + 1u;
          break;
        }
      }
    }
  }
  if (root_rt == nullptr || root_rt->struct_fields.empty()) {
    return std::nullopt;
  }

  const std::vector<lang::ResolvedStructField>* fields = &root_rt->struct_fields;
  uint32_t acc_lsb = 0;
  const lang::ResolvedStructField* found = nullptr;
  std::unique_ptr<ir::TaggedMemberCheck> tag_check;
  for (size_t ci = chain_start; ci < chain.size(); ++ci) {
    const std::string_view fname = chain[ci];
    found = nullptr;
    for (const lang::ResolvedStructField& f : *fields) {
      if (f.name == fname) {
        found = &f;
        break;
      }
    }
    if (found == nullptr) {
      return std::nullopt;
    }
    // Preserve the selected union member even when the final field is
    // deeper in its payload (e.g. instruction.Add.reg1).
    if (ci == chain_start && root_rt->is_tagged_union) {
      tag_check = std::make_unique<ir::TaggedMemberCheck>(ir::TaggedMemberCheck{
          .tag_lsb = root_rt->tag_lsb,
          .tag_width = root_rt->tag_width,
          .expected = found->tag_index,
          .member = found->name,
      });
    }
    acc_lsb += found->lsb_offset;
    fields = &found->sub_fields;
  }
  if (found == nullptr) {
    return std::nullopt;
  }
  return StructFieldChain{
      .root_expr = root_expr,
      .lsb_offset = acc_lsb,
      .width = found->width,
      .is_signed = found->is_signed,
      .four_state = found->four_state,
      .leaf_field = found,
      .tag_check = std::move(tag_check),
  };
}

void Lowerer::AttachTaggedPrint(ir::IrExpr& arg, const lang::Expr& source,
                                std::optional<size_t> sidx, const LocalFrameBuilder* fb) const {
  const auto* rt = InferBaseStructType(source, sidx, fb);
  if (rt == nullptr || !rt->is_tagged_union) {
    return;
  }
  auto info = std::make_unique<ir::TaggedPrintInfo>();
  info->tag_lsb = rt->tag_lsb;
  info->tag_width = rt->tag_width;
  info->members.resize(rt->struct_fields.size());
  for (const auto& f : rt->struct_fields) {
    if (f.tag_index >= info->members.size()) {
      return;
    }
    info->members[f.tag_index] = ir::StructFieldInfo{.name = f.name,
                                                     .lsb_offset = f.lsb_offset,
                                                     .width = f.is_void ? 0u : f.width,
                                                     .is_signed = f.is_signed,
                                                     .four_state = f.four_state,
                                                     .is_real = f.is_real};
  }
  arg.tagged_print = std::move(info);
}

const lang::ResolvedType* Lowerer::InferBaseStructType(const lang::Expr& expr,
                                                       std::optional<size_t> sidx,
                                                       const LocalFrameBuilder* fb) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (fb != nullptr) {
      if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
        return &tit->second;
      }
      if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end()) {
        return &stit->second;
      }
    }
    if (current_class_.IsValid() && current_class_.Index() < class_field_types_.size()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      const auto fit = cdef.field_index.find(id->name);
      const bool is_scalar_struct = fit == cdef.field_index.end() ||
                                    (!cdef.fields[fit->second].is_array &&
                                     cdef.fields[fit->second].hvl_kind == ir::HvlKind::kNone);
      if (is_scalar_struct) {
        if (const auto cfit = class_field_types_[current_class_.Index()].find(id->name);
            cfit != class_field_types_[current_class_.Index()].end()) {
          return &cfit->second;
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto sit = scopes_[*sidx].signal_types.find(id->name);
          sit != scopes_[*sidx].signal_types.end()) {
        return &sit->second;
      }
      if (scopes_[*sidx].elab != nullptr) {
        const auto& ptypes = scopes_[*sidx].elab->param_types;
        if (const auto pit = ptypes.find(id->name); pit != ptypes.end()) {
          return &pit->second;
        }
      }
    }
  }
  // Array element of packed struct: `tbl[2]` -> element type `elem_t`!
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    const lang::Expr* base = ix->base.get();
    while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
      base = inner->base.get();
    }
    if (const auto* aid = std::get_if<lang::IdentExpr>(&base->node); aid != nullptr) {
      if (fb != nullptr) {
        if (const auto tit = fb->type_by_name.find(aid->name);
            tit != fb->type_by_name.end() && !tit->second.struct_fields.empty()) {
          return &tit->second;
        }
        if (const auto stit = fb->static_types.find(aid->name);
            stit != fb->static_types.end() && !stit->second.struct_fields.empty()) {
          return &stit->second;
        }
      }
      if (current_class_.IsValid() && current_class_.Index() < class_field_types_.size()) {
        if (const auto cfit = class_field_types_[current_class_.Index()].find(aid->name);
            cfit != class_field_types_[current_class_.Index()].end() &&
            !cfit->second.struct_fields.empty()) {
          return &cfit->second;
        }
      }
      if (sidx.has_value()) {
        if (const auto ait = scopes_[*sidx].array_elem_types.find(aid->name);
            ait != scopes_[*sidx].array_elem_types.end()) {
          return &ait->second;
        }
        if (const auto sit = scopes_[*sidx].signal_types.find(aid->name);
            sit != scopes_[*sidx].signal_types.end() && !sit->second.struct_fields.empty()) {
          return &sit->second;
        }
        if (scopes_[*sidx].elab != nullptr) {
          const auto& ptypes = scopes_[*sidx].elab->param_types;
          if (const auto pit = ptypes.find(aid->name);
              pit != ptypes.end() && !pit->second.struct_fields.empty()) {
            return &pit->second;
          }
        }
      }
    }
  }
  // Hierarchical packed struct signal (`u_dut.u_sub.pkt`).
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node);
      mem != nullptr && mem->base != nullptr) {
    if (const auto target_sidx = ResolveHierarchicalScopeTarget(*mem->base, sidx, fb);
        target_sidx.has_value() && *target_sidx < scopes_.size()) {
      const auto& stypes = scopes_[*target_sidx].signal_types;
      if (const auto sit = stypes.find(mem->member); sit != stypes.end()) {
        return &sit->second;
      }
    }
  }
  return nullptr;
}

const lang::ResolvedType* Lowerer::InferLhsStructType(const lang::Expr& lhs,
                                                      std::optional<size_t> sidx,
                                                      const LocalFrameBuilder* fb) const {
  return InferBaseStructType(lhs, sidx, fb);
}

const lang::ResolvedType* Lowerer::LookupSubprogramArgType(uint32_t sub_id, size_t arg_idx) const {
  for (const PendingSubprogram& ps : pending_subprograms_) {
    if (ps.id == sub_id && arg_idx < ps.decl->args.size()) {
      const lang::DataType& dt = ps.decl->args[arg_idx].type;
      if (dt.kind == lang::BaseTypeKind::kNamed && ps.scope_idx.has_value()) {
        const auto& tds = scopes_[*ps.scope_idx].elab->typedefs;
        if (const auto it = tds.find(dt.type_name); it != tds.end()) {
          return &it->second;
        }
      }
    }
  }
  return nullptr;
}

Result<ir::IrLvalue> Lowerer::LowerLvalue(const lang::Expr& expr, std::optional<size_t> sidx,
                                          LocalFrameBuilder* fb) {
  SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(expr, fb, expr.loc));

  // 0. Streaming unpack LHS `{>>{...}}` / `{<<8{...}}` (IEEE 1800-2023 §11.4.14).
  if (const auto* se = std::get_if<lang::StreamExpr>(&expr.node); se != nullptr) {
    return LowerStreamLvalue(*se, sidx, fb, expr.loc);
  }

  // 1. Concatenation LHS `{a, b}`
  if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
    ir::ConcatLval cl;
    uint32_t total_w = 0;
    for (const lang::ExprPtr& el : cat->elements) {
      SVPP_ASSIGN_OR_RETURN(ir::IrLvalue part, LowerLvalue(*el, sidx, fb));
      total_w += part.width;
      cl.parts.push_back(std::move(part));
    }
    return ir::IrLvalue{
        .target = std::move(cl), .width = total_w, .is_signed = false, .four_state = true};
  }

  // Like LowerPackedSlice, map the declared indices to the stored bit
  // offset. An existing slice (e.g. a struct member) is already normalized.
  const auto select_constant = [&](ir::IrLvalue& base, int64_t low, uint32_t width) {
    int64_t offset = low;
    if (const auto* sig = std::get_if<ir::SignalLval>(&base.target); sig && !sig->slice) {
      const auto& meta = design_.signals[sig->signal.Index()];
      offset = meta.msb >= meta.lsb ? low - meta.lsb
                                    : meta.lsb - low - (static_cast<int64_t>(width) - 1);
    }
    if (offset < 0) {
      // Keep a signed offset for partial out-of-range writes.
      auto lsb = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromI64(64, offset, true)}, .loc = expr.loc});
      ComposeSliceOntoLval(base, 0, width, std::move(lsb));
    } else {
      ComposeSliceOntoLval(base, static_cast<uint32_t>(std::min<int64_t>(offset, base.width)),
                           width, nullptr);
    }
  };

  // 2. Slice or bit-select on packed struct field or signal/local/array!
  if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue base_lv, LowerLvalue(*sl->base, sidx, fb));
    if (base_lv.is_real) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc));
    }
    if (sl->kind == lang::SliceKind::kConstRange) {
      SVPP_ASSIGN_OR_RETURN(const int64_t b, EvalStaticI64(*sl->rhs, sidx.value_or(0)));
      SVPP_ASSIGN_OR_RETURN(const int64_t a, EvalStaticI64(*sl->lhs, sidx.value_or(0)));
      const auto w = static_cast<uint32_t>(std::abs(a - b) + 1);
      select_constant(base_lv, std::min(a, b), w);
      return base_lv;
    }
    SVPP_ASSIGN_OR_RETURN(const uint32_t w, IndexedPartWidth(*sl->rhs, sidx.value_or(0)));
    if (auto a = EvalStaticI64(*sl->lhs, sidx.value_or(0)); a.has_value()) {
      const int64_t low =
          sl->kind == lang::SliceKind::kIndexedPlus ? *a : *a - static_cast<int64_t>(w) + 1;
      select_constant(base_lv, low, w);
      return base_lv;
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_idx, LowerExpr(*sl->lhs, sidx, fb, nullptr, ""));
    if (IsRealOperand(*base_idx, fb)) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "real index is illegal in a packed select", sl->lhs->loc));
    }
    if (sl->kind == lang::SliceKind::kIndexedMinus && w > 1u) {
      base_idx = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub,
                                   .lhs = std::move(base_idx),
                                   .rhs = MakeConstU32(w - 1u, expr.loc)},
          .loc = expr.loc,
      });
    }
    ComposeSliceOntoLval(base_lv, 0, w, std::move(base_idx));
    return base_lv;
  }

  // 3. Packed struct member access `p1.u8` / `o2.inner.tag` / `tbl[2].data`!
  if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb); chain.has_value()) {
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue root_lv, LowerLvalue(*chain->root_expr, sidx, fb));
    ComposeSliceOntoLval(root_lv, chain->lsb_offset, chain->width, nullptr);
    root_lv.is_signed = chain->is_signed;
    root_lv.four_state = chain->four_state;
    root_lv.is_real = (chain->leaf_field != nullptr && chain->leaf_field->is_real);
    if (chain->leaf_field != nullptr && chain->leaf_field->is_string) {
      root_lv.hvl_kind = ir::HvlKind::kString;
    }
    return root_lv;
  }

  // 3b. Interface / virtual-interface / clocking / class object field lvalue (`this.x`, `obj.x`,
  // `vif.data`, `u_if.data`, `cb.data`, `ifs[i].data`)!
  if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
    if (auto cb_or_arr = TryLowerClockingOrArrayLvalue(expr, sidx, fb); cb_or_arr.has_value()) {
      return std::move(*cb_or_arr);
    }
    // Hierarchical / interface signal lvalue (downward, upward §23.8, `$root`, generate `[i]`).
    if (auto xmr_lv = TryLowerHierarchicalXmrLvalue(*mem, sidx, fb, expr.loc); xmr_lv.has_value()) {
      return std::move(*xmr_lv);
    }
    if (auto hier_lv = TryLowerHierarchicalSignalLvalue(*mem, sidx, fb); hier_lv.has_value()) {
      return std::move(*hier_lv);
    }
    const std::string eff_pkg =
        !current_pkg_ctx_.empty()
            ? current_pkg_ctx_
            : (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size()
                   ? class_pkg_by_id_[current_class_.Index()]
                   : std::string{});
    if (current_class_.IsValid()) {
      if (const auto* mid = std::get_if<lang::IdentExpr>(&mem->base->node);
          mid != nullptr && mid->scope_chain.empty() && mid->package_scope.empty()) {
        const std::string key = mid->name + "." + mem->member;
        ClassId walk = current_class_;
        for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
          const ir::SimClassDef& wc = design_.classes[walk.Index()];
          if (const auto sfit = wc.static_fields.find(key); sfit != wc.static_fields.end()) {
            const ir::SimSignal& s = design_.signals[sfit->second.Index()];
            return ir::IrLvalue{
                .target = ir::SignalLval{.signal = sfit->second, .slice = std::nullopt},
                .width = s.width,
                .is_signed = s.is_signed,
                .four_state = s.four_state,
                .is_real = s.is_real,
                .hvl_kind = s.hvl_kind,
                .class_id = s.class_id,
                .enum_id = s.enum_id,
            };
          }
          walk = wc.base_class;
        }
      }
    }
    SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr obj_e, LowerExpr(*mem->base, sidx, fb, nullptr, eff_pkg));
    uint32_t fw = 64u;
    bool fsg = true;
    bool f4 = false;
    bool fis_real = false;
    ir::HvlKind fhk = ir::HvlKind::kNone;
    ClassId fcid = ClassId::Invalid();
    std::optional<uint32_t> fcgid;
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      SVPP_RETURN_IF_ERROR(CheckFieldAccess(*cdef, mem->member, expr.loc));
      // IEEE 1800-2023 §8.9: Static property written via an object handle (`obj.static_prop = v`).
      if (const auto sfit = cdef->static_fields.find(mem->member);
          sfit != cdef->static_fields.end()) {
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        return ir::IrLvalue{
            .target = ir::SignalLval{.signal = sfit->second, .slice = std::nullopt},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .is_real = s.is_real,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id,
        };
      }
      if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
        fw = fm.width;
        fsg = fm.is_signed;
        f4 = fm.four_state;
        fis_real = fm.is_real;
        fhk = fm.hvl_kind;
        fcid = fm.class_id;
        fcgid = fm.covergroup_id;
      }
    } else if (const auto if_sidx = FindInterfaceScopeForExpr(*mem->base, sidx, fb);
               if_sidx.has_value()) {
      // Preserve full signal width (including >64-bit packed structs) on virtual-interface writes.
      if (const auto sit = scopes_[*if_sidx].signals.find(mem->member);
          sit != scopes_[*if_sidx].signals.end()) {
        const ir::SimSignal& s = design_.signals[sit->second.Index()];
        fw = s.width;
        fsg = s.is_signed;
        f4 = s.four_state;
        fis_real = s.is_real;
        fhk = s.hvl_kind;
        fcid = s.class_id;
      }
    }
    if (!fis_real) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member); fit != cdef->field_index.end()) {
          fis_real = cdef->fields[fit->second].is_real;
        }
      }
    }
    return ir::IrLvalue{
        .target =
            ir::ObjFieldLval{
                .obj_expr = std::move(obj_e), .field_name = mem->member, .clocking_skew = 0},
        .width = fw,
        .is_signed = fsg,
        .four_state = f4,
        .is_real = fis_real,
        .hvl_kind = fhk,
        .class_id = fcid,
        .covergroup_id = fcgid,
    };
  }

  // 4. Index expression: unpacked array `arr[i]`, HVL collection `q[i]`/`dyn[i]`/`map[k]`,
  // class array field `obj.arr[i]`, OR vector bit-select `p1.u8[7]`!
  if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
    auto is_hvl_coll = [](ir::HvlKind hk) {
      return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
             hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef ||
             hk == ir::HvlKind::kString;
    };
    // 2D packed array field lvalue (`u.bytes[i] = 8'hAB;`).
    if (const auto chain = TryResolveStructMemberChain(*ix->base, sidx, fb);
        chain.has_value() && chain->leaf_field != nullptr &&
        chain->leaf_field->packed_elem_width > 0u) {
      const uint32_t ew = chain->leaf_field->packed_elem_width;
      SVPP_ASSIGN_OR_RETURN(ir::IrLvalue root_lv, LowerLvalue(*chain->root_expr, sidx, fb));
      if (auto cidx = EvalStaticI64(*ix->index, sidx.value_or(0)); cidx.has_value()) {
        const int64_t base = FieldIndexBase(*chain->leaf_field);
        if (!chain->leaf_field->unpacked_dims.empty() &&
            (*cidx < base || *cidx >= base + chain->leaf_field->unpacked_dims.front().count)) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "array member index out of range", expr.loc));
        }
        const uint32_t off =
            chain->lsb_offset + static_cast<uint32_t>(std::max<int64_t>(0, *cidx - base)) * ew;
        ComposeSliceOntoLval(root_lv, off, ew, nullptr);
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr idx_e, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
        idx_e = NormalizeFieldIndex(*chain->leaf_field, std::move(idx_e), expr.loc);
        ir::IrExprPtr scaled = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                     .lhs = std::move(idx_e),
                                     .rhs = MakeConstU32(ew, expr.loc)},
            .loc = expr.loc,
        });
        if (chain->lsb_offset > 0u) {
          scaled = std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                       .lhs = std::move(scaled),
                                       .rhs = MakeConstU32(chain->lsb_offset, expr.loc)},
              .loc = expr.loc,
          });
        }
        ComposeSliceOntoLval(root_lv, 0, ew, std::move(scaled));
      }
      return root_lv;
    }
    // Check for class collection field `obj.arr[i]` / `obj.q[i]` / `obj.map[k]`.
    if (const auto* mem = std::get_if<lang::MemberExpr>(&ix->base->node); mem != nullptr) {
      if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
          cdef != nullptr) {
        if (const auto fit = cdef->field_index.find(mem->member);
            fit != cdef->field_index.end() && (cdef->fields[fit->second].is_array ||
                                               is_hvl_coll(cdef->fields[fit->second].hvl_kind))) {
          const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
          const ir::HvlKind hk = is_hvl_coll(fm.hvl_kind) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*ix->base, sidx, fb, nullptr, ""));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return ir::IrLvalue{
              .target = ir::HvlIndexLval{.handle_sig = SignalId::Invalid(),
                                         .local_slot = std::nullopt,
                                         .handle_expr = std::move(he),
                                         .kind = hk,
                                         .key_expr = std::move(ke)},
              .width = fm.class_id.IsValid() ? 64u : fm.elem_width,
              .is_signed = fm.class_id.IsValid() ? false : fm.elem_signed,
              .four_state = fm.class_id.IsValid() ? false : fm.four_state,
              .hvl_kind = fm.hvl_elem_is_string ? ir::HvlKind::kString
                                                : (fm.class_id.IsValid() ? ir::HvlKind::kClassObject
                                                                         : ir::HvlKind::kNone),
              .class_id = fm.class_id,
          };
        }
      }
    }
    // Check for HVL collection index lvalue (`q[i] = v`, `dyn[i] = v`, `map[k] = v`, static/field).
    if (const auto* hid = std::get_if<lang::IdentExpr>(&ix->base->node); hid != nullptr) {
      if (!hid->scope_chain.empty() || !hid->package_scope.empty()) {
        SVPP_RETURN_IF_ERROR(CheckClassScope(*hid, sidx, ix->base->loc));
        if (auto slv = TryLowerScopedStaticLval(*hid, sidx); slv.has_value()) {
          if (const auto* sl = std::get_if<ir::SignalLval>(&slv->target);
              sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
            const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return ir::IrLvalue{
                .target = ir::HvlIndexLval{.handle_sig = sl->signal,
                                           .local_slot = std::nullopt,
                                           .kind = sig.hvl_kind,
                                           .key_expr = std::move(ke)},
                .width = sig.class_id.IsValid() ? 64u : sig.hvl_elem_width,
                .is_signed = sig.class_id.IsValid() ? false : sig.hvl_elem_signed,
                .four_state = false,
                .hvl_kind =
                    sig.hvl_elem_is_string
                        ? ir::HvlKind::kString
                        : (sig.class_id.IsValid() ? ir::HvlKind::kClassObject : ir::HvlKind::kNone),
                .class_id = sig.class_id,
            };
          }
        }
      }
      auto make_idx_lv = [](ir::HvlIndexLval tgt, uint32_t ew, bool esg, bool e4, bool estr,
                            ClassId cid) -> ir::IrLvalue {
        const bool is_str = (tgt.kind == ir::HvlKind::kString);
        return ir::IrLvalue{
            .target = std::move(tgt),
            .width = is_str ? 8u : (cid.IsValid() ? 64u : ew),
            .is_signed = is_str ? false : (cid.IsValid() ? false : esg),
            .four_state = is_str ? false : (cid.IsValid() ? false : e4),
            .hvl_kind =
                is_str ? ir::HvlKind::kNone
                       : (estr ? ir::HvlKind::kString
                               : (cid.IsValid() ? ir::HvlKind::kClassObject : ir::HvlKind::kNone)),
            .class_id = is_str ? ClassId::Invalid() : cid,
        };
      };
      if (fb != nullptr && hid->scope_chain.empty() && hid->package_scope.empty()) {
        if (const auto lit = fb->slot_by_name.find(hid->name); lit != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& lm = (*fb->slots)[lit->second];
          if (is_hvl_coll(lm.hvl_kind)) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return make_idx_lv(
                ir::HvlIndexLval{
                    .local_slot = lit->second, .kind = lm.hvl_kind, .key_expr = std::move(ke)},
                lm.hvl_elem_width, lm.hvl_elem_signed, lm.hvl_elem_four_state,
                lm.hvl_elem_is_string, lm.class_id);
          }
        }
        if (const auto stit = fb->static_signals.find(hid->name);
            stit != fb->static_signals.end() &&
            is_hvl_coll(design_.signals[stit->second.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[stit->second.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = stit->second, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id);
        }
      }
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto sfit = cdef.static_fields.find(hid->name);
            sfit != cdef.static_fields.end() &&
            is_hvl_coll(design_.signals[sfit->second.Index()].hvl_kind)) {
          const ir::SimSignal& sig = design_.signals[sfit->second.Index()];
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{
                  .handle_sig = sfit->second, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
              sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string, sig.class_id);
        }
        if (const auto fit = cdef.field_index.find(hid->name);
            fit != cdef.field_index.end() &&
            (cdef.fields[fit->second].is_array || is_hvl_coll(cdef.fields[fit->second].hvl_kind))) {
          const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
          const ir::HvlKind hk = is_hvl_coll(fm.hvl_kind) ? fm.hvl_kind : ir::HvlKind::kDynArray;
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*ix->base, sidx, fb, nullptr, ""));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
          return make_idx_lv(
              ir::HvlIndexLval{.handle_expr = std::move(he), .kind = hk, .key_expr = std::move(ke)},
              fm.elem_width, fm.elem_signed, fm.four_state, fm.hvl_elem_is_string, fm.class_id);
        }
      }
      if (sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signals.find(hid->name);
            sit != scopes_[*sidx].signals.end()) {
          const ir::SimSignal& sig = design_.signals[sit->second.Index()];
          if (is_hvl_coll(sig.hvl_kind)) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return make_idx_lv(
                ir::HvlIndexLval{
                    .handle_sig = sit->second, .kind = sig.hvl_kind, .key_expr = std::move(ke)},
                sig.hvl_elem_width, sig.hvl_elem_signed, false, sig.hvl_elem_is_string,
                sig.class_id);
          }
        }
      }
    }
    // Collect chained indices `grid[r][c]`.
    std::vector<const lang::Expr*> idx_exprs;
    const lang::Expr* base = &expr;
    while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
      idx_exprs.push_back(inner->index.get());
      base = inner->base.get();
    }
    std::ranges::reverse(idx_exprs);

    // Check if `base` is an unpacked array!
    if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node);
        bid != nullptr && sidx.has_value()) {
      if (const auto arr_id = LookupFrameArray(*sidx, bid->name, fb); arr_id.has_value()) {
        const ir::SimArray& arr = design_.arrays[arr_id->Index()];
        const size_t ndims = arr.dims.size();
        if (idx_exprs.size() >= ndims) {
          std::vector<ir::IrExprPtr> ir_indices;
          for (size_t d = 0; d < ndims; ++d) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                  LowerExpr(*idx_exprs[d], sidx, fb, nullptr, ""));
            ir_indices.push_back(std::move(ie));
          }
          const auto& types = scopes_[arr.scope.Index()].array_elem_types;
          const auto elem = types.find(arr.name);
          ir::IrLvalue lv{
              .target =
                  ir::ArrayLval{
                      .array = *arr_id, .indices = std::move(ir_indices), .slice = std::nullopt},
              .width = arr.elem_width,
              .is_signed = arr.elem_signed,
              .four_state = arr.elem_four_state,
              .is_real = elem != types.end() && elem->second.kind == lang::BaseTypeKind::kReal,
          };
          if (idx_exprs.size() > ndims) {
            if (lv.is_real) {
              return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                 "packed select on a real is illegal", expr.loc));
            }
            // Extra trailing bit-select on array element `arr[i][bit]`.
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e,
                                  LowerExpr(*idx_exprs[ndims], sidx, fb, nullptr, ""));
            if (IsRealOperand(*bit_e, fb)) {
              return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                 "real index is illegal in a packed select",
                                                 idx_exprs[ndims]->loc));
            }
            ComposeSliceOntoLval(lv, 0, 1, std::move(bit_e));
          }
          return lv;
        }
      }
    }

    // 2D packed array signal/port/local lvalue (`mem_n[wr_ptr] = data_i`, `index_lut[j] = ...`).
    if (auto p2d = TryLower2dPackedIndexLval(*ix, sidx, fb, expr.loc); p2d.has_value()) {
      return std::move(*p2d);
    }

    // Otherwise it is a single-bit select on a vector/struct field (`p1.u8[7]`, `out_v[2]`).
    SVPP_ASSIGN_OR_RETURN(ir::IrLvalue base_lv, LowerLvalue(*ix->base, sidx, fb));
    if (base_lv.is_real) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "packed select on a real is illegal", expr.loc));
    }
    if (auto cidx = EvalStaticI64(*ix->index, sidx.value_or(0)); cidx.has_value()) {
      select_constant(base_lv, *cidx, 1);
    } else {
      SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr dyn_idx, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
      if (IsRealOperand(*dyn_idx, fb)) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "real index is illegal in a packed select", ix->index->loc));
      }
      ComposeSliceOntoLval(base_lv, 0, 1, std::move(dyn_idx));
    }
    return base_lv;
  }

  // 5. Simple identifier (scoped static field, local slot, static local, scope signal, or class
  // field).
  if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
    if (!id->scope_chain.empty() || !id->package_scope.empty()) {
      SVPP_RETURN_IF_ERROR(CheckClassScope(*id, sidx, expr.loc));
      if (auto slv = TryLowerScopedStaticLval(*id, sidx); slv.has_value()) {
        if (const auto cid = ResolveScopedClassTarget(*id, sidx); cid.has_value()) {
          SVPP_RETURN_IF_ERROR(CheckFieldAccess(design_.classes[cid->Index()], id->name, expr.loc));
        }
        return std::move(*slv);
      }
    }
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        const ir::LocalSlotMeta& meta = (*fb->slots)[lit->second];
        return ir::IrLvalue{
            .target = ir::LocalLval{.slot = lit->second,
                                    .width = meta.width,
                                    .is_signed = meta.is_signed,
                                    .four_state = meta.four_state,
                                    .slice = std::nullopt},
            .width = meta.width,
            .is_signed = meta.is_signed,
            .four_state = meta.four_state,
            .is_real = meta.is_real,
            .hvl_kind = meta.hvl_kind,
            .class_id = meta.class_id,
            .enum_id = meta.enum_id,
        };
      }
      if (const auto stit = fb->static_signals.find(id->name); stit != fb->static_signals.end()) {
        const ir::SimSignal& s = design_.signals[stit->second.Index()];
        return ir::IrLvalue{
            .target = ir::SignalLval{.signal = stit->second, .slice = std::nullopt},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .is_real = s.is_real,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id,
        };
      }
    }
    // Bare static field or instance field inside a class method (`x = 5;` -> `this.x = 5;`).
    // IEEE 1800-2023 §8.14 / §23.9: Class properties shadow enclosing module/interface signals.
    if (current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto sfit = cdef.static_fields.find(id->name); sfit != cdef.static_fields.end()) {
        SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, id->name, expr.loc));
        const ir::SimSignal& s = design_.signals[sfit->second.Index()];
        return ir::IrLvalue{
            .target = ir::SignalLval{.signal = sfit->second, .slice = std::nullopt},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .is_real = s.is_real,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id,
        };
      }
      if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
        SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, id->name, expr.loc));
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        return ir::IrLvalue{
            .target = ir::ObjFieldLval{.obj_expr = std::make_unique<ir::IrExpr>(
                                           ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc}),
                                       .field_name = id->name,
                                       .clocking_skew = 0},
            .width = fm.width,
            .is_signed = fm.is_signed,
            .four_state = fm.four_state,
            .is_real = fm.is_real,
            .hvl_kind = fm.hvl_kind,
            .class_id = fm.class_id,
            .covergroup_id = fm.covergroup_id,
        };
      }
    }
    if (sidx.has_value()) {
      if (const auto sig = LookupScopeSignal(*sidx, id->name);
          sig.has_value() && (!fb || !fb->static_arrays.contains(id->name))) {
        const ir::SimSignal& s = design_.signals[sig->Index()];
        return ir::IrLvalue{
            .target = ir::SignalLval{.signal = *sig, .slice = std::nullopt},
            .width = s.width,
            .is_signed = s.is_signed,
            .four_state = s.four_state,
            .is_real = s.is_real,
            .hvl_kind = s.hvl_kind,
            .class_id = s.class_id,
            .enum_id = s.enum_id,
        };
      }
      // Whole unpacked array lvalue (e.g., whole-array assign or DPI-C open array actual).
      if (const auto aid = LookupFrameArray(*sidx, id->name, fb); aid.has_value()) {
        const ir::SimArray& arr = design_.arrays[aid->Index()];
        return ir::IrLvalue{
            .target = ir::ArrayLval{.array = *aid, .indices = {}},
            .width = arr.elem_width,
            .is_signed = arr.elem_signed,
            .four_state = arr.elem_four_state,
        };
      }
    }
    if (auto plv = TryLowerPackageVarLval(*id, sidx, expr.loc); plv.has_value()) {
      return std::move(*plv);
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       fmt::format("unknown lvalue identifier '{}'", id->name),
                                       expr.loc)
                               .WithSuggestions(SuggestIdentifier(id->name, sidx, fb)));
  }

  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported assignment target", expr.loc));
}

void Lowerer::ComposeSliceOntoLval(ir::IrLvalue& lv, uint32_t add_lsb, uint32_t new_width,
                                   ir::IrExprPtr dyn_lsb) const {
  auto apply = [&](std::optional<ir::BitSliceTarget>& sl, int32_t base_lsb, bool desc) {
    if (!sl.has_value()) {
      sl = ir::BitSliceTarget{
          .lsb_expr = std::move(dyn_lsb),
          .const_lsb = add_lsb,
          .width = new_width,
          .base_lsb = base_lsb,
          .base_descending = desc,
          .raw_zero_based = true,
      };
    } else {
      if (dyn_lsb == nullptr && sl->lsb_expr == nullptr) {
        sl->const_lsb += add_lsb;
      } else if (dyn_lsb != nullptr) {
        sl->lsb_expr = std::move(dyn_lsb);
      }
      sl->width = new_width;
    }
  };

  if (auto* s = std::get_if<ir::SignalLval>(&lv.target)) {
    const ir::SimSignal& sig = design_.signals[s->signal.Index()];
    apply(s->slice, std::min(sig.msb, sig.lsb), sig.msb >= sig.lsb);
  } else if (auto* a = std::get_if<ir::ArrayLval>(&lv.target)) {
    apply(a->slice, 0, true);
  } else if (auto* l = std::get_if<ir::LocalLval>(&lv.target)) {
    apply(l->slice, 0, true);
  } else if (auto* o = std::get_if<ir::ObjFieldLval>(&lv.target)) {
    apply(o->slice, 0, true);
  } else if (auto* h = std::get_if<ir::HvlIndexLval>(&lv.target)) {
    apply(h->slice, 0, true);
  }
  lv.width = new_width;
  lv.is_signed = false;
}

Result<ir::IrExprPtr> Lowerer::LowerNewExpr(const lang::NewExpr& ne, const ir::IrLvalue& lhs,
                                            const lang::Expr& lhs_ast, std::optional<size_t> sidx,
                                            LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                            SourceLoc loc) {
  ir::HvlNewIrExpr hn;
  hn.kind = lhs.hvl_kind;
  if (ne.array_size != nullptr) {
    hn.kind = ir::HvlKind::kDynArray;
    SVPP_ASSIGN_OR_RETURN(hn.size_or_bound, LowerExpr(*ne.array_size, sidx, fb, nullptr, pkg_ctx));
  }
  if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
    const ir::SimSignal& s = design_.signals[sl->signal.Index()];
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : s.hvl_kind;
    hn.class_id = s.class_id;
    hn.covergroup_id = s.covergroup_id;
    hn.inst_name = s.full_path;
  } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
             ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : (*fb->slots)[ll->slot].hvl_kind;
    hn.class_id = (*fb->slots)[ll->slot].class_id;
    hn.covergroup_id = (*fb->slots)[ll->slot].covergroup_id;
    hn.inst_name = (*fb->slots)[ll->slot].name;
  } else if (const auto* ofl = std::get_if<ir::ObjFieldLval>(&lhs.target); ofl != nullptr) {
    if (lhs.class_id.IsValid() || lhs.hvl_kind != ir::HvlKind::kNone) {
      hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lhs.hvl_kind;
      hn.class_id = lhs.class_id;
      hn.covergroup_id = lhs.covergroup_id;
      hn.inst_name = ofl->field_name;
    } else if (current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(ofl->field_name); fit != cdef.field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : fm.hvl_kind;
        hn.class_id = fm.class_id;
        hn.covergroup_id = fm.covergroup_id;
        hn.inst_name = cdef.name + "." + fm.name;
      }
    }
  } else if (lhs.class_id.IsValid()) {
    hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : lhs.hvl_kind;
    hn.class_id = lhs.class_id;
  }
  (void)lhs_ast;
  // IEEE 1800-2023 §8.8: Typed constructor call `Base b = Derived::new(args);` /
  // `Base b = pkg::Derived#(T)::new(args);`.
  if (ne.array_size == nullptr && (!ne.class_scope.empty() || !ne.scope_chain.empty())) {
    const auto scoped_cid = ResolveScopedClassChain(ne.scope_chain, ne.class_scope, sidx);
    if (!scoped_cid.has_value()) {
      const std::string target_label =
          !ne.class_scope.empty() ? ne.class_scope : sv::sema::FormatScopeChain(ne.scope_chain);
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unknown class '{}' in typed constructor call '{}::new(...)' "
                                  "(IEEE 1800-2023 §8.8)",
                                  target_label, target_label),
                      loc));
    }
    if (hn.class_id.IsValid() && hn.class_id.Index() < design_.classes.size() &&
        !IsSubclassOrSame(*scoped_cid, hn.class_id)) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("typed constructor '{}::new(...)' is not assignment-compatible "
                                  "with target handle class '{}' (IEEE 1800-2023 §8.8)",
                                  design_.classes[scoped_cid->Index()].name,
                                  design_.classes[hn.class_id.Index()].name),
                      loc));
    }
    hn.kind = ir::HvlKind::kClassObject;
    hn.class_id = *scoped_cid;
  }

  // Defense-in-depth (SVPP-BUG-02): fail loudly instead of silently allocating a null/empty
  // handle if an unresolved class specialization reaches `new(...)`.
  if (ne.array_size == nullptr &&
      (hn.kind == ir::HvlKind::kNone ||
       (hn.kind == ir::HvlKind::kClassObject && !hn.class_id.IsValid()))) {
    std::string lhs_type_name;
    if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
        ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
      const std::string& lname = (*fb->slots)[ll->slot].name;
      if (const auto tit = fb->type_by_name.find(lname); tit != fb->type_by_name.end()) {
        lhs_type_name = tit->second.type_name;
      }
    } else if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target);
               sl != nullptr && sidx.has_value() && *sidx < scopes_.size()) {
      const std::string& sname = design_.signals[sl->signal.Index()].name;
      if (const auto tit = scopes_[*sidx].signal_types.find(sname);
          tit != scopes_[*sidx].signal_types.end()) {
        lhs_type_name = tit->second.type_name;
      }
    }
    const bool is_unresolved_spec =
        (hn.kind == ir::HvlKind::kClassObject) || (lhs_type_name.find("#(") != std::string::npos);
    bool is_unspecialized_template = false;
    if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size()) {
      const lang::ClassDecl* cur_cls = class_ast_by_id_[current_class_.Index()];
      if (cur_cls != nullptr && !cur_cls->params.empty() &&
          design_.classes[current_class_.Index()].name == cur_cls->name) {
        is_unspecialized_template = true;
      }
    }
    if (is_unresolved_spec && !is_unspecialized_template) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      fmt::format("unresolved class specialization '{}' in 'new(...)'",
                                  lhs_type_name.empty() ? hn.inst_name : lhs_type_name),
                      loc));
    }
  }

  if (hn.kind == ir::HvlKind::kClassObject && hn.class_id.IsValid() &&
      hn.class_id.Index() < design_.classes.size()) {
    const ir::SimClassDef& cdef = design_.classes[hn.class_id.Index()];
    bool is_template_type_param_default = false;
    if (cdef.is_virtual && current_class_.IsValid() &&
        current_class_.Index() < class_ast_by_id_.size() &&
        current_class_.Index() < class_param_envs_.size()) {
      const lang::ClassDecl* cur_cls = class_ast_by_id_[current_class_.Index()];
      if (cur_cls != nullptr && !cur_cls->params.empty() &&
          design_.classes[current_class_.Index()].name == cur_cls->name) {
        ClassId walk = current_class_;
        for (uint32_t g = 0; g < 16u && walk.IsValid() && !is_template_type_param_default; ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            for (const auto& [_, tp_rt] : class_param_envs_[walk.Index()].type_params) {
              if (tp_rt.type_name == cdef.name) {
                is_template_type_param_default = true;
                break;
              }
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    if (cdef.is_virtual && !is_template_type_param_default) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("cannot directly instantiate abstract (virtual) class '{}'", cdef.name),
          loc));
    }
  }
  if (hn.kind == ir::HvlKind::kClassObject && hn.class_id.IsValid() &&
      hn.class_id.Index() < design_.classes.size() && !ne.arg_names.empty()) {
    if (const auto& ctor_id = design_.classes[hn.class_id.Index()].constructor_id;
        ctor_id.has_value()) {
      std::vector<std::optional<ir::IrLvalue>> unused_lvals;
      SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*ctor_id, ne.args, ne.arg_names, sidx, fb, pkg_ctx,
                                                loc, hn.args, unused_lvals));
    } else {
      for (const lang::ExprPtr& a : ne.args) {
        if (a == nullptr) {
          hn.args.push_back(std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32, true)}, .loc = loc}));
        } else {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
          hn.args.push_back(std::move(ae));
        }
      }
    }
  } else {
    for (const lang::ExprPtr& a : ne.args) {
      if (a == nullptr) {
        hn.args.push_back(std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32, true)}, .loc = loc}));
      } else {
        SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
        hn.args.push_back(std::move(ae));
      }
    }
  }
  if ((hn.kind == ir::HvlKind::kSemaphore || hn.kind == ir::HvlKind::kMailbox) &&
      !hn.args.empty()) {
    hn.size_or_bound = std::move(hn.args[0]);
    hn.args.clear();
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(hn), .loc = loc});
}

Result<ir::IrExprPtr> Lowerer::LowerStructAssignPattern(const lang::AssignPatternExpr& pat,
                                                        const lang::ResolvedType& struct_type,
                                                        std::optional<size_t> sidx,
                                                        LocalFrameBuilder* fb,
                                                        const std::string& pkg_ctx, SourceLoc loc) {
  const auto& fields = struct_type.struct_fields;
  std::vector<const lang::Expr*> assigned(fields.size(), nullptr);
  const lang::Expr* default_expr = nullptr;

  if (pat.items.empty() || !pat.items[0].key.has_value()) {
    SVPP_ASSIGN_OR_RETURN(
        assigned,
        BindPositionalPattern(pat, fields.size(), "structure", loc, [&](const lang::Expr& e) {
          return EvalStaticI64(e, sidx.value_or(0));
        }));
  } else {
    for (const lang::PatternItem& item : pat.items) {
      if (!item.key) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "assignment pattern mixes positional and keyed items", loc));
      }
      const std::string& key = *item.key;
      if (key == "default") {
        default_expr = item.value.get();
      } else {
        for (size_t fi = 0; fi < fields.size(); ++fi) {
          if (fields[fi].name == key) {
            assigned[fi] = item.value.get();
            break;
          }
        }
      }
    }
  }

  ir::ConcatIrExpr cat;
  for (size_t fi = 0; fi < fields.size(); ++fi) {
    const lang::ResolvedStructField& f = fields[fi];
    const lang::Expr* fexpr = assigned[fi] != nullptr ? assigned[fi] : default_expr;
    ir::IrExprPtr lowered;
    if (fexpr == nullptr) {
      lowered = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::Zero(f.width, f.is_signed)},
          .loc = loc,
      });
    } else {
      if (!f.unpacked_dims.empty() && f.packed_elem_width != 0) {
        if (const auto* pattern = std::get_if<lang::AssignPatternExpr>(&fexpr->node)) {
          SVPP_ASSIGN_OR_RETURN(auto element, LowerArrayField(*pattern, f, sidx, fb, pkg_ctx, loc));
          cat.parts.push_back(std::move(element));
          continue;
        }
      }
      lang::ResolvedType sub_hint;
      sub_hint.width = f.width;
      sub_hint.is_signed = f.is_signed;
      sub_hint.four_state = f.four_state;
      sub_hint.struct_fields = f.sub_fields;
      SVPP_ASSIGN_OR_RETURN(
          lowered,
          LowerExpr(*fexpr, sidx, fb, f.sub_fields.empty() ? nullptr : &sub_hint, pkg_ctx));
      // Explicitly convert real struct fields or resize integer fields to exact bit width!
      if (f.is_real) {
        lowered = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::CastIrExpr{.to_real = true, .operand = std::move(lowered)},
            .loc = loc,
        });
      } else if (f.is_string) {
        lowered = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node =
                ir::CastIrExpr{
                    .target_width = 64u, .to_string_id = true, .operand = std::move(lowered)},
            .loc = loc,
        });
      } else {
        lowered = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::CastIrExpr{.target_width = f.width,
                                   .target_signed = f.is_signed,
                                   .operand = std::move(lowered)},
            .loc = loc,
        });
      }
    }
    cat.parts.push_back(std::move(lowered));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

ir::IrExprPtr Lowerer::BuildInoutReadExpr(const std::vector<InoutSlice>& slices,
                                          SourceLoc loc) const {
  if (slices.size() == 1) {
    const InoutSlice& sl = slices[0];
    const ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
    auto rd = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::SignalReadExpr{.signal = sl.phys_sig}, .loc = loc});
    if (sl.phys_lsb == 0 && sl.width == psig.width) {
      return rd;
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::SliceIrExpr{.base = std::move(rd),
                                .lsb_expr = MakeConstU32(sl.phys_lsb, loc),
                                .width = sl.width,
                                .result_signed = false,
                                .base_lsb = 0,
                                .base_descending = true,
                                .raw_zero_based = true},
        .loc = loc,
    });
  }
  // Sort MSB-first by `child_lsb` descending for `ConcatIrExpr`.
  std::vector<InoutSlice> sorted = slices;
  std::ranges::sort(
      sorted, [](const InoutSlice& a, const InoutSlice& b) { return a.child_lsb > b.child_lsb; });
  ir::ConcatIrExpr cat;
  for (const InoutSlice& sl : sorted) {
    auto rd = std::make_unique<ir::IrExpr>(
        ir::IrExpr{.node = ir::SignalReadExpr{.signal = sl.phys_sig}, .loc = loc});
    const ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
    if (sl.phys_lsb != 0 || sl.width != psig.width) {
      rd = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(rd),
                                  .lsb_expr = MakeConstU32(sl.phys_lsb, loc),
                                  .width = sl.width,
                                  .result_signed = false,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true},
          .loc = loc,
      });
    }
    cat.parts.push_back(std::move(rd));
  }
  return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
}

}  // namespace svpp::frontend::detail
