// =============================================================================
// kernel_state_lval.cpp — Blocking & Non-Blocking Lvalue Assignment Execution
// =============================================================================

/// @file kernel_state_lval.cpp
/// @brief Implements IEEE 1800-2023 blocking (`CommitBlockingLvalue`) and
///        non-blocking (`ScheduleNbaLvalue`) lvalue commit dispatch across
///        signals, slices, unpacked arrays, locals, concatenations, HVL
///        containers, object/VIF fields, and streaming targets.

#include <limits>

#include "kernel_internal.hpp"

namespace svpp::sim {

using namespace detail;

void Kernel::Impl::CommitBlockingLvalue(const ir::SimDesign& design, StateBuffer& state,
                                        const ir::IrLvalue& lv, const Logic4& rhs,
                                        std::vector<Logic4>& locals, uint64_t now, ProcessId driver,
                                        std::optional<std::string_view> rhs_str,
                                        ir::HvlKind rhs_hvl_kind) {
  auto make_slice_rhs = [&]() -> Logic4 {
    return (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
               ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
               : rhs;
  };
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          if (rhs_str.has_value() && target.signal.Index() < design.signals.size() &&
              design.signals[target.signal.Index()].hvl_kind == ir::HvlKind::kString) {
            if (target.signal.Index() >= string_signals.size()) {
              string_signals.resize(design.signals.size());
            }
            string_signals[target.signal.Index()] = std::string(*rhs_str);
            return;
          }
          if (!target.slice.has_value()) {
            const bool valid_sig = target.signal.Index() < design.signals.size();
            const ir::HvlKind shk =
                valid_sig ? design.signals[target.signal.Index()].hvl_kind : ir::HvlKind::kNone;
            const auto s_bounds = valid_sig
                                      ? FixedArrayBoundsOf(design.signals[target.signal.Index()])
                                      : std::nullopt;
            const Logic4 val_to_write = CloneContainerIfNeeded(
                shk, rhs_hvl_kind, rhs,
                shk == ir::HvlKind::kQueue ? design.signals[target.signal.Index()].queue_capacity
                                           : 0u,
                s_bounds);
            if (target.clocking_skew > 0) {
              ScheduleClockingSkewWrite(design, state, target.signal, val_to_write,
                                        target.clocking_skew, now, driver);
            } else {
              CommitSignalWrite(design, state, target.signal, val_to_write, driver);
            }
          } else {
            const auto cur = state.ReadDriven(target.signal);
            if (!cur.has_value())
              return;
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*target.slice, cur->Width(), [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locals, now, 0).logic;
                });
            if (r.unknown) {
              if (IsXPropEnabled(driver)) {
                const auto tw = static_cast<int64_t>(cur->Width());
                ApplyXPropUnknownSliceWrite(
                    design, state, target.signal, r.unknown_idx, make_slice_rhs(), r.width, false,
                    driver, static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
                    static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
              }
              return;
            }
            const Logic4 slice_rhs = make_slice_rhs();
            const auto cl =
                ClipSliceWrite(r.lsb, r.width, r.clip_lo,
                               std::min<int64_t>(r.clip_hi, static_cast<int64_t>(cur->Width())));
            if (!cl.has_value()) {
              return;
            }
            if (xprop_overlay_ != nullptr) {
              const Logic4 clipped_rhs =
                  (cl->src_bit_offset > 0u || cl->write_width < r.width)
                      ? ExtractSlice(slice_rhs.Resize(r.width, false), cl->src_bit_offset,
                                     cl->write_width, false)
                      : slice_rhs;
              RecordXPropOverlaySigWrite(design, state, target.signal, clipped_rhs,
                                         static_cast<int64_t>(cl->dst_bit_offset), cl->write_width,
                                         false);
              return;
            }
            const Logic4 updated =
                ApplySliceWrite(*cur, slice_rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
            CommitSignalWrite(design, state, target.signal, updated, driver);
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          const ir::SimArray& arr = design.arrays[target.array.Index()];
          const auto lin = EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
          if (!lin.has_value()) {
            if (IsXPropEnabled(driver)) {
              std::optional<int64_t> slice_lsb;
              uint32_t slice_w = 0;
              std::optional<Logic4> unk_slice;
              uint32_t clip_lo = 0u;
              uint32_t clip_hi = arr.elem_width;
              int64_t slice_base = 0;
              Logic4 write_rhs = make_slice_rhs();
              if (target.slice.has_value()) {
                const ResolvedBitSlice r =
                    ResolveBitSliceChain(*target.slice, arr.elem_width, [&](const ir::IrExpr& e) {
                      return EvalExpr(design, state, e, locals, now, 0).logic;
                    });
                const auto ew = static_cast<int64_t>(arr.elem_width);
                clip_lo = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew));
                clip_hi = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew));
                if (clip_lo >= clip_hi) {
                  return;
                }
                if (r.unknown) {
                  unk_slice = r.unknown_idx;
                  slice_w = r.width;
                  slice_base = r.lsb;
                } else {
                  const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
                  if (!cl.has_value()) {
                    return;
                  }
                  if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
                    write_rhs = ExtractSlice(write_rhs.Resize(r.width, false), cl->src_bit_offset,
                                             cl->write_width, false);
                  }
                  slice_lsb = static_cast<int64_t>(cl->dst_bit_offset);
                  slice_w = cl->write_width;
                }
              }
              ApplyXPropUnknownArrayWrite(design, state, target, write_rhs, slice_lsb, slice_w,
                                          unk_slice, locals, now, false, driver, clip_lo, clip_hi,
                                          slice_base);
            }
            return;  // IEEE 1800 §7.4.6: OOB / X-index array writes are ignored!
          }
          if (!target.slice.has_value()) {
            CommitArrayWrite(state, target.array, *lin, rhs);
          } else {
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*target.slice, arr.elem_width, [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locals, now, 0).logic;
                });
            if (r.unknown) {
              if (IsXPropEnabled(driver)) {
                const auto ew = static_cast<int64_t>(arr.elem_width);
                ApplyXPropUnknownArrayWrite(
                    design, state, target, make_slice_rhs(), std::nullopt, r.width, r.unknown_idx,
                    locals, now, false, driver,
                    static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew)),
                    static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew)), r.lsb);
              }
              return;
            }
            const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
            if (!cl.has_value()) {
              return;
            }
            Logic4 write_rhs = make_slice_rhs();
            if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
              write_rhs = ExtractSlice(write_rhs.Resize(r.width, false), cl->src_bit_offset,
                                       cl->write_width, false);
            }
            CommitArrayWrite(state, target.array, *lin, write_rhs,
                             static_cast<int64_t>(cl->dst_bit_offset), cl->write_width);
          }
        } else if constexpr (std::is_same_v<T, ir::LocalLval>) {
          if (active_ref_bindings_ != nullptr && target.slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[target.slot].has_value()) {
            WriteRefBinding(design, state, *(*active_ref_bindings_)[target.slot], target.slice, rhs,
                            rhs_str, locals, now, driver, rhs_hvl_kind);
            return;
          }
          if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
            const uint64_t sid = InternLocalString(*rhs_str);
            WriteLocalLval(target, Logic4::FromU64(64, sid, false), locals, design, state, now, 0);
          } else {
            ir::HvlKind lhk = lv.hvl_kind;
            if (lhk == ir::HvlKind::kNone && current_local_metas_ != nullptr &&
                target.slot < current_local_metas_->size()) {
              lhk = (*current_local_metas_)[target.slot].hvl_kind;
            }
            const bool has_meta =
                current_local_metas_ != nullptr && target.slot < current_local_metas_->size();
            const auto capacity =
                has_meta ? (*current_local_metas_)[target.slot].queue_capacity : 0u;
            const auto l_bounds =
                has_meta ? FixedArrayBoundsOf((*current_local_metas_)[target.slot]) : std::nullopt;
            WriteLocalLval(target,
                           CloneContainerIfNeeded(lhk, rhs_hvl_kind, rhs, capacity, l_bounds),
                           locals, design, state, now, 0);
          }
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          const Logic4 sized = rhs.Resize(lv.width, false);
          uint32_t cursor = lv.width;
          for (const ir::IrLvalue& part : target.parts) {
            cursor -= part.width;
            const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
            CommitBlockingLvalue(design, state, part, slice, locals, now, driver);
          }
        } else if constexpr (std::is_same_v<T, ir::HvlIndexLval>) {
          if (target.kind == ir::HvlKind::kFixedArrayRef && target.local_slot.has_value() &&
              active_ref_bindings_ != nullptr &&
              *target.local_slot < active_ref_bindings_->size() &&
              (*active_ref_bindings_)[*target.local_slot].has_value() &&
              (*active_ref_bindings_)[*target.local_slot]->fixed_array.IsValid()) {
            const ArrayId aid = (*active_ref_bindings_)[*target.local_slot]->fixed_array;
            const ir::SimArray& arr = design.arrays[aid.Index()];
            const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
            if (kv.logic.IsKnown()) {
              const auto idx_i64 = static_cast<int64_t>(
                  kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
              if (const auto norm = arr.NormalizeIndex(0, idx_i64); norm.has_value()) {
                CommitArrayWrite(state, aid, *norm, rhs);
              }
            }
            return;
          }
          if (target.kind == ir::HvlKind::kString) {
            // IEEE 1800-2023 §6.16: string character write `s[i] = byte_val` (zero or OOB ignored).
            const EvalVal kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
            if (!kv.logic.IsKnown()) {
              return;
            }
            const auto idx =
                static_cast<int64_t>(kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
            const unsigned char ch =
                (rhs_str.has_value() && !rhs_str->empty())
                    ? static_cast<unsigned char>((*rhs_str)[0])
                    : static_cast<unsigned char>(rhs.ToU64().value_or(0) & 0xFFu);
            if (idx < 0 || ch == 0u) {
              return;
            }
            const auto pos = static_cast<size_t>(idx);
            if (target.local_slot.has_value()) {
              const uint32_t slot = *target.local_slot;
              if (active_ref_bindings_ != nullptr && slot < active_ref_bindings_->size() &&
                  (*active_ref_bindings_)[slot].has_value()) {
                const EvalVal cur_v =
                    ReadRefBinding(design, state, *(*active_ref_bindings_)[slot], now, 0);
                std::string s = cur_v.str;
                if (pos < s.size()) {
                  s[pos] = static_cast<char>(ch);
                  WriteRefBinding(design, state, *(*active_ref_bindings_)[slot], std::nullopt,
                                  Logic4::Zero(1), s, locals, now, driver);
                }
              } else if (slot < locals.size()) {
                std::string s = LookupLocalString(locals[slot].ToU64().value_or(0));
                if (pos < s.size()) {
                  s[pos] = static_cast<char>(ch);
                  locals[slot] = Logic4::FromU64(64, InternLocalString(s), false);
                }
              }
            } else if (target.handle_sig.IsValid()) {
              if (target.handle_sig.Index() < string_signals.size() &&
                  pos < string_signals[target.handle_sig.Index()].size()) {
                string_signals[target.handle_sig.Index()][pos] = static_cast<char>(ch);
              }
            } else if (target.handle_expr != nullptr) {
              if (const auto* of = std::get_if<ir::ObjFieldReadIrExpr>(&target.handle_expr->node);
                  of != nullptr) {
                const EvalVal base = EvalExpr(design, state, *of->obj_expr, locals, now, 0);
                const auto oh = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
                if (auto* obj = hvl_heap.GetObject(ObjectId(oh)); obj != nullptr) {
                  const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
                  if (const auto fit = cdef.field_index.find(of->field_name);
                      fit != cdef.field_index.end() && pos < obj->fields[fit->second].str.size()) {
                    obj->fields[fit->second].str[pos] = static_cast<char>(ch);
                  }
                }
              }
            }
            return;
          }
          uint32_t h = 0u;
          std::optional<EvalVal> pre_kv;
          if (target.handle_expr != nullptr) {
            if (const auto* rd = std::get_if<ir::HvlIndexReadIrExpr>(&target.handle_expr->node);
                rd != nullptr && (rd->elem_kind == ir::HvlKind::kQueue ||
                                  rd->elem_kind == ir::HvlKind::kAssocArray)) {
              bool assoc_key_str = false;
              if (rd->elem_kind == ir::HvlKind::kAssocArray) {
                pre_kv = EvalExpr(design, state, *target.key_expr, locals, now, 0);
                if (!pre_kv->is_string && !pre_kv->logic.IsKnown()) {
                  return;
                }
                assoc_key_str = pre_kv->is_string;
              }
              const EvalVal hv =
                  EvalHvlIndexRead(design, state, *rd, locals, now, 0, true, assoc_key_str);
              h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
            } else {
              const EvalVal hv = EvalExpr(design, state, *target.handle_expr, locals, now, 0);
              h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
            }
          } else if (target.handle_sig.IsValid()) {
            h = static_cast<uint32_t>(state.ReadEffective(target.handle_sig)
                                          .value_or(Logic4::Zero(64))
                                          .ToU64()
                                          .value_or(0));
          } else if (target.local_slot.has_value() && active_ref_bindings_ != nullptr &&
                     *target.local_slot < active_ref_bindings_->size() &&
                     (*active_ref_bindings_)[*target.local_slot].has_value()) {
            const EvalVal hv =
                ReadRefBinding(design, state, *(*active_ref_bindings_)[*target.local_slot], now, 0);
            h = static_cast<uint32_t>(hv.logic.ToU64().value_or(0));
          } else if (target.local_slot.has_value() && *target.local_slot < locals.size()) {
            h = static_cast<uint32_t>(locals[*target.local_slot].ToU64().value_or(0));
          }
          const EvalVal kv =
              pre_kv.has_value()
                  ? std::move(*pre_kv)
                  : (target.kind == ir::HvlKind::kQueue
                         ? EvalQueueIndex(design, state, h, *target.key_expr, locals, now, 0)
                         : EvalExpr(design, state, *target.key_expr, locals, now, 0));
          std::optional<int64_t> slice_lsb;
          std::pair<int64_t, int64_t> slice_clip{0, -1};
          Logic4 slice_rhs = rhs;
          if (target.slice.has_value()) {
            const ResolvedBitSlice r = ResolveBitSliceChain(
                *target.slice, std::numeric_limits<uint32_t>::max(), [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locals, now, 0).logic;
                });
            if (r.unknown) {
              return;
            }
            slice_clip = {r.clip_lo, r.clip_hi};
            slice_lsb = r.lsb;
            if (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString) {
              slice_rhs = Logic4::FromU64(64, InternLocalString(*rhs_str), false);
            }
          }
          HvlValue hv = (rhs_str.has_value() && !target.slice.has_value())
                            ? HvlValue::FromString(std::string(*rhs_str))
                            : HvlValue::FromLogic(rhs);
          if (target.kind == ir::HvlKind::kQueue) {
            if (auto* q = hvl_heap.GetQueue(h)) {
              const auto pos = kv.logic.ToU64();
              if (!pos || *pos > q->elems.size()) {
                EmitStdout("Warning: invalid queue write index\n");
              } else if (*pos < q->elems.size()) {
                if (slice_lsb.has_value()) {
                  const Logic4 cur = q->elems[*pos].bits.Resize(q->elem_width, q->elem_signed);
                  q->elems[*pos] = HvlValue::FromLogic(
                      ApplySliceWrite(cur, slice_rhs, *slice_lsb, target.slice->width,
                                      slice_clip.first, slice_clip.second));
                  return;
                }
                if (!hv.is_string) {
                  hv.bits = ResizeForAssign(rhs, q->elem_width, q->elem_signed);
                }
                const auto old_size = HvlHeap::EstimateValueBytes(q->elems[*pos]);
                const auto new_size = HvlHeap::EstimateValueBytes(hv);
                if (new_size > old_size && !CheckHeapBudget(new_size - old_size)) {
                  return;
                }
                if (old_size > new_size) {
                  hvl_heap.ReleaseBytes(old_size - new_size);
                }
                q->elems[*pos] = std::move(hv);
              } else if (q->max_bound && *pos >= q->max_bound) {
                EmitStdout(
                    "Warning: bounded queue overflow, excess elements discarded (IEEE 1800 "
                    "§7.10.5)\n");
              } else if (CheckHeapBudget(HvlHeap::EstimateValueBytes(hv))) {
                if (!hv.is_string) {
                  hv.bits = ResizeForAssign(rhs, q->elem_width, q->elem_signed);
                }
                q->elems.push_back(std::move(hv));
              }
            }
          } else if (target.kind == ir::HvlKind::kDynArray) {
            if (auto* da = hvl_heap.GetDynArray(h); da != nullptr) {
              if (!kv.logic.IsKnown()) {
                return;
              }
              const auto raw_idx = static_cast<int64_t>(
                  kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
              if (const auto pos = da->ResolveIndex(raw_idx); pos.has_value()) {
                if (slice_lsb.has_value()) {
                  const Logic4 cur = da->elems[*pos].bits.Resize(da->elem_width, da->elem_signed);
                  da->elems[*pos] = HvlValue::FromLogic(
                      ApplySliceWrite(cur, slice_rhs, *slice_lsb, target.slice->width,
                                      slice_clip.first, slice_clip.second));
                } else {
                  da->elems[*pos] = hv;
                }
              }
            }
          } else if (target.kind == ir::HvlKind::kAssocArray) {
            if (auto* aa = hvl_heap.GetAssocArray(h); aa != nullptr) {
              if (aa->key_is_string) {
                const auto it = aa->str_map.find(kv.str);
                if (slice_lsb.has_value()) {
                  const Logic4 cur = (it != aa->str_map.end())
                                         ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                         : Logic4::Zero(aa->elem_width, aa->elem_signed);
                  hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, *slice_lsb,
                                                           target.slice->width, slice_clip.first,
                                                           slice_clip.second));
                }
                if (it == aa->str_map.end() &&
                    !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + kv.str.size() + 64u)) {
                  return;
                }
                aa->str_map.insert_or_assign(kv.str, hv);
              } else {
                if (!kv.logic.IsKnown()) {
                  return;
                }
                const auto key = static_cast<int64_t>(
                    kv.logic.Resize(64, kv.logic.IsSigned()).ToU64().value_or(0));
                const auto it = aa->int_map.find(key);
                if (slice_lsb.has_value()) {
                  const Logic4 cur = (it != aa->int_map.end())
                                         ? it->second.bits.Resize(aa->elem_width, aa->elem_signed)
                                         : Logic4::Zero(aa->elem_width, aa->elem_signed);
                  hv = HvlValue::FromLogic(ApplySliceWrite(cur, slice_rhs, *slice_lsb,
                                                           target.slice->width, slice_clip.first,
                                                           slice_clip.second));
                }
                if (it == aa->int_map.end() &&
                    !CheckHeapBudget(HvlHeap::EstimateValueBytes(hv) + 64u)) {
                  return;
                }
                aa->int_map.insert_or_assign(key, hv);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
          if (CommitClockingObjFieldWrite(design, state, target, rhs, locals, now, driver,
                                          /*is_nba=*/false, rhs_str)) {
            return;
          }
          const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          const ir::HvlKind rkind =
              base.runtime_hvl_kind.value_or(InferReceiverHvlKind(design, *target.obj_expr));
          if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
              rkind == ir::HvlKind::kVirtualInterface) {
            if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
              const ir::SimScope& sc = design.scopes[raw_h - 1u];
              for (SignalId sid : sc.signals) {
                if (design.signals[sid.Index()].name == target.field_name) {
                  if (target.slice.has_value()) {
                    const auto cur = state.ReadDriven(sid);
                    if (!cur.has_value()) {
                      break;
                    }
                    const ResolvedBitSlice r =
                        ResolveBitSliceChain(*target.slice, cur->Width(), [&](const ir::IrExpr& e) {
                          return EvalExpr(design, state, e, locals, now, 0).logic;
                        });
                    if (r.unknown) {
                      break;
                    }
                    const Logic4 updated =
                        ApplySliceWrite(*cur, rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
                    CommitSignalWrite(design, state, sid, updated, driver);
                  } else {
                    const ir::SimSignal& ssig = design.signals[sid.Index()];
                    if (rhs_str.has_value() && ssig.hvl_kind == ir::HvlKind::kString) {
                      if (sid.Index() >= string_signals.size()) {
                        string_signals.resize(sid.Index() + 1u);
                      }
                      string_signals[sid.Index()] = std::string(*rhs_str);
                      break;
                    }
                    const Logic4 val_to_write =
                        CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs,
                                               ssig.queue_capacity, FixedArrayBoundsOf(ssig));
                    if (target.clocking_skew > 0) {
                      ScheduleClockingSkewWrite(design, state, sid, val_to_write,
                                                target.clocking_skew, now, driver);
                    } else {
                      CommitSignalWrite(design, state, sid, val_to_write, driver);
                    }
                  }
                  break;
                }
              }
            }
          } else if (auto* obj = hvl_heap.GetObject(ObjectId(raw_h)); obj != nullptr) {
            const ir::SimClassDef& cdef = design.classes[obj->class_id.Index()];
            if (const auto fit = cdef.field_index.find(target.field_name);
                fit != cdef.field_index.end()) {
              const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
              const ir::HvlKind fhk = (fm.hvl_kind == ir::HvlKind::kNone && fm.is_array)
                                          ? ir::HvlKind::kDynArray
                                          : fm.hvl_kind;
              if (target.slice.has_value()) {
                const ResolvedBitSlice r =
                    ResolveBitSliceChain(*target.slice, fm.width, [&](const ir::IrExpr& e) {
                      return EvalExpr(design, state, e, locals, now, 0).logic;
                    });
                if (r.unknown) {
                  return;
                }
                const Logic4 slice_rhs =
                    (rhs_str.has_value() && lv.hvl_kind == ir::HvlKind::kString)
                        ? Logic4::FromU64(64, InternLocalString(*rhs_str), false)
                        : rhs;
                if (auto* obj2 = hvl_heap.GetObject(ObjectId(raw_h)); obj2 != nullptr) {
                  const Logic4 cur = obj2->fields[fit->second].bits.Resize(fm.width, fm.is_signed);
                  Logic4 updated =
                      ApplySliceWrite(cur, slice_rhs, r.lsb, r.width, r.clip_lo, r.clip_hi);
                  if (!fm.four_state) {
                    updated = updated.ToTwoState();
                  }
                  obj2->fields[fit->second] = HvlValue::FromLogic(updated);
                }
              } else {
                const Logic4 fval =
                    rhs_str.has_value()
                        ? rhs
                        : (fhk == ir::HvlKind::kNone
                               ? (fm.four_state ? rhs.Resize(fm.width, fm.is_signed)
                                                : rhs.Resize(fm.width, fm.is_signed).ToTwoState())
                               : CloneContainerIfNeeded(fhk, rhs_hvl_kind, rhs, fm.queue_capacity,
                                                        FixedArrayBoundsOf(fm)));
                // Re-fetch obj after CloneContainerIfNeeded (safe: only touches container arenas).
                if (auto* obj2 = hvl_heap.GetObject(ObjectId(raw_h)); obj2 != nullptr) {
                  obj2->fields[fit->second] = rhs_str.has_value()
                                                  ? HvlValue::FromString(std::string(*rhs_str))
                                                  : HvlValue::FromLogic(fval);
                }
              }
            } else if (const auto sfit = cdef.static_fields.find(target.field_name);
                       sfit != cdef.static_fields.end()) {
              const SignalId ssid = sfit->second;
              if (rhs_str.has_value() &&
                  design.signals[ssid.Index()].hvl_kind == ir::HvlKind::kString) {
                if (ssid.Index() >= string_signals.size()) {
                  string_signals.resize(ssid.Index() + 1u);
                }
                string_signals[ssid.Index()] = std::string(*rhs_str);
              } else {
                const ir::SimSignal& ssig = design.signals[ssid.Index()];
                CommitSignalWrite(
                    design, state, ssid,
                    CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs, ssig.queue_capacity,
                                           FixedArrayBoundsOf(ssig)),
                    driver);
              }
            }
          } else if (raw_h == 0u && rkind == ir::HvlKind::kClassObject) {
            ReportNullHandleDeref("writing member", target.field_name, target.obj_expr->loc);
          }
        } else if constexpr (std::is_same_v<T, ir::StreamLval>) {
          CommitStreamLval(design, state, target, rhs, locals, now, driver);
        } else if constexpr (std::is_same_v<T, ir::ArrayRefLval>) {
          // Non-writable whole-array reference marker (only used as `ref` arg binding).
        }
      },
      lv.target);
}

void Kernel::Impl::ScheduleNbaLvalue(const ir::SimDesign& design, const StateBuffer& state,
                                     const ir::IrLvalue& lv, const Logic4& rhs,
                                     const std::vector<Logic4>& locals, uint64_t now,
                                     ProcessId driver, uint64_t delay_ticks,
                                     ir::HvlKind rhs_hvl_kind) {
  const bool is_reactive_driver =
      driver.IsValid() && driver.Index() < procs.size() && procs[driver.Index()].is_reactive;
  auto* sig_q_ptr = is_reactive_driver ? &re_nba_signal_queue : &nba_signal_queue;
  auto* arr_q_ptr = is_reactive_driver ? &re_nba_array_queue : &nba_array_queue;
  if (delay_ticks > 0u) {
    const uint64_t target_time = (delay_ticks > std::numeric_limits<uint64_t>::max() - now)
                                     ? std::numeric_limits<uint64_t>::max()
                                     : (now + delay_ticks);
    TimeSlotExtras& ex = time_wheel[target_time].EnsureExtras();
    sig_q_ptr = is_reactive_driver ? &ex.delayed_re_nba_signals : &ex.delayed_nba_signals;
    arr_q_ptr = is_reactive_driver ? &ex.delayed_re_nba_arrays : &ex.delayed_nba_arrays;
  }
  auto& sig_q = *sig_q_ptr;
  auto& arr_q = *arr_q_ptr;
  auto clip_resolved_nba = [&](const ResolvedBitSlice& r, std::optional<int64_t>& out_lsb,
                               uint32_t& out_w, Logic4& out_val) -> bool {
    const auto cl = ClipSliceWrite(r.lsb, r.width, r.clip_lo, r.clip_hi);
    if (!cl.has_value()) {
      return false;
    }
    if (cl->src_bit_offset > 0u || cl->write_width < r.width) {
      out_val =
          ExtractSlice(rhs.Resize(r.width, false), cl->src_bit_offset, cl->write_width, false);
    }
    out_lsb = static_cast<int64_t>(cl->dst_bit_offset);
    out_w = cl->write_width;
    return true;
  };
  std::visit(
      [&](const auto& target) {
        using T = std::decay_t<decltype(target)>;
        if constexpr (std::is_same_v<T, ir::SignalLval>) {
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          Logic4 write_val = rhs;
          if (!target.slice.has_value() && target.signal.Index() < design.signals.size()) {
            const ir::SimSignal& ssig = design.signals[target.signal.Index()];
            write_val = CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs,
                                               ssig.queue_capacity, FixedArrayBoundsOf(ssig));
          } else if (target.slice.has_value()) {
            const uint32_t sig_w = design.signals[target.signal.Index()].width;
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*target.slice, sig_w, [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locals, now, 0).logic;
                });
            if (r.unknown) {
              if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
                const auto tw = static_cast<int64_t>(sig_w);
                ApplyXPropUnknownSliceWrite(
                    design, *mut_state_for_calls_, target.signal, r.unknown_idx, rhs, r.width, true,
                    driver, static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, tw)),
                    static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, tw)), r.lsb);
              }
              return;
            }
            if (!clip_resolved_nba(r, slice_lsb, slice_w, write_val)) {
              return;
            }
          }
          if (xprop_overlay_ != nullptr) {
            RecordXPropOverlaySigWrite(design, state, target.signal, write_val, slice_lsb, slice_w,
                                       true);
            return;
          }
          if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
            ScheduleClockingSkewWrite(design, *mut_state_for_calls_, target.signal, write_val,
                                      target.clocking_skew, now, driver);
            return;
          }
          sig_q.push_back(NbaSignalWrite{
              .sig = target.signal,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = std::move(write_val),
              .driver = driver,
          });
        } else if constexpr (std::is_same_v<T, ir::ObjFieldLval>) {
          if (mut_state_for_calls_ != nullptr &&
              CommitClockingObjFieldWrite(design, *mut_state_for_calls_, target, rhs, locals, now,
                                          driver, /*is_nba=*/true)) {
            return;
          }
          const EvalVal base = EvalExpr(design, state, *target.obj_expr, locals, now, 0);
          const auto raw_h = static_cast<uint32_t>(base.logic.ToU64().value_or(0));
          const ir::HvlKind rkind =
              base.runtime_hvl_kind.value_or(InferReceiverHvlKind(design, *target.obj_expr));
          if (std::holds_alternative<ir::ScopeHandleIrExpr>(target.obj_expr->node) ||
              rkind == ir::HvlKind::kVirtualInterface) {
            if (raw_h > 0u && (raw_h - 1u) < design.scopes.size()) {
              const ir::SimScope& sc = design.scopes[raw_h - 1u];
              for (SignalId sid : sc.signals) {
                if (design.signals[sid.Index()].name == target.field_name) {
                  const ir::SimSignal& ssig = design.signals[sid.Index()];
                  const Logic4 base_val =
                      target.slice.has_value()
                          ? rhs
                          : CloneContainerIfNeeded(ssig.hvl_kind, rhs_hvl_kind, rhs,
                                                   ssig.queue_capacity, FixedArrayBoundsOf(ssig));
                  if (target.clocking_skew > 0 && mut_state_for_calls_ != nullptr) {
                    ScheduleClockingSkewWrite(design, *mut_state_for_calls_, sid, base_val,
                                              target.clocking_skew, now, driver);
                  } else {
                    std::optional<int64_t> slice_lsb;
                    uint32_t slice_w = 0;
                    Logic4 write_val = base_val;
                    if (target.slice.has_value()) {
                      const uint32_t sig_w = ssig.width;
                      const ResolvedBitSlice r =
                          ResolveBitSliceChain(*target.slice, sig_w, [&](const ir::IrExpr& e) {
                            return EvalExpr(design, state, e, locals, now, 0).logic;
                          });
                      if (r.unknown || !clip_resolved_nba(r, slice_lsb, slice_w, write_val)) {
                        break;
                      }
                    }
                    sig_q.push_back(NbaSignalWrite{
                        .sig = sid,
                        .slice_lsb = slice_lsb,
                        .slice_width = slice_w,
                        .value = std::move(write_val),
                        .driver = driver,
                    });
                  }
                  break;
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ir::ArrayLval>) {
          const ir::SimArray& arr = design.arrays[target.array.Index()];
          const auto lin = EvalArrayLinearIndex(design, state, arr, target.indices, locals, now, 0);
          if (!lin.has_value()) {
            if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
              std::optional<int64_t> slice_lsb;
              uint32_t slice_w = 0;
              std::optional<Logic4> unk_slice;
              uint32_t clip_lo = 0u;
              uint32_t clip_hi = arr.elem_width;
              int64_t slice_base = 0;
              Logic4 write_val = rhs;
              if (target.slice.has_value()) {
                const ResolvedBitSlice r =
                    ResolveBitSliceChain(*target.slice, arr.elem_width, [&](const ir::IrExpr& e) {
                      return EvalExpr(design, state, e, locals, now, 0).logic;
                    });
                const auto ew = static_cast<int64_t>(arr.elem_width);
                clip_lo = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew));
                clip_hi = static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew));
                if (clip_lo >= clip_hi) {
                  return;
                }
                if (r.unknown) {
                  unk_slice = r.unknown_idx;
                  slice_w = r.width;
                  slice_base = r.lsb;
                } else if (!clip_resolved_nba(r, slice_lsb, slice_w, write_val)) {
                  return;
                }
              }
              ApplyXPropUnknownArrayWrite(design, *mut_state_for_calls_, target, write_val,
                                          slice_lsb, slice_w, unk_slice, locals, now, true, driver,
                                          clip_lo, clip_hi, slice_base);
            }
            return;
          }
          std::optional<int64_t> slice_lsb;
          uint32_t slice_w = 0;
          Logic4 write_val = rhs;
          if (target.slice.has_value()) {
            const ResolvedBitSlice r =
                ResolveBitSliceChain(*target.slice, arr.elem_width, [&](const ir::IrExpr& e) {
                  return EvalExpr(design, state, e, locals, now, 0).logic;
                });
            if (r.unknown) {
              if (IsXPropEnabled(driver) && mut_state_for_calls_ != nullptr) {
                const auto ew = static_cast<int64_t>(arr.elem_width);
                ApplyXPropUnknownArrayWrite(
                    design, *mut_state_for_calls_, target, rhs, std::nullopt, r.width,
                    r.unknown_idx, locals, now, true, driver,
                    static_cast<uint32_t>(std::clamp<int64_t>(r.clip_lo, 0, ew)),
                    static_cast<uint32_t>(std::clamp<int64_t>(r.clip_hi, 0, ew)), r.lsb);
              }
              return;
            }
            if (!clip_resolved_nba(r, slice_lsb, slice_w, write_val)) {
              return;
            }
          }
          if (xprop_overlay_ != nullptr) {
            RecordXPropOverlayArrWrite(design, state, target.array, *lin, write_val, slice_lsb,
                                       slice_w, true);
            return;
          }
          arr_q.push_back(NbaArrayWrite{
              .arr = target.array,
              .linear_idx = *lin,
              .slice_lsb = slice_lsb,
              .slice_width = slice_w,
              .value = std::move(write_val),
          });
        } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
          const Logic4 sized = rhs.Resize(lv.width, false);
          uint32_t cursor = lv.width;
          for (const ir::IrLvalue& part : target.parts) {
            cursor -= part.width;
            const Logic4 slice = ExtractSlice(sized, cursor, part.width, part.is_signed);
            ScheduleNbaLvalue(design, state, part, slice, locals, now, driver, delay_ticks);
          }
        }
      },
      lv.target);
}

}  // namespace svpp::sim
