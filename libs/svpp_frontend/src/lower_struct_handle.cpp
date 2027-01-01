/**
 * @file lower_struct_handle.cpp
 * @brief Package-global variable/array registration, struct leaf HVL-handle resolution,
 *        `virtual interface`-excluding embedded handle offset collection, and indexed class-def
 *        resolution.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

namespace {

const lang::DataType* FindTypedefInItems(std::span<const lang::ModuleItem> items,
                                         std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* td = std::get_if<lang::TypedefDecl>(&it.node);
        td != nullptr && td->name == name) {
      return &td->type;
    }
  }
  return nullptr;
}

const lang::DataType* FindVarInItems(std::span<const lang::ModuleItem> items,
                                     std::string_view name) {
  for (const lang::ModuleItem& it : items) {
    if (const auto* vd = std::get_if<lang::VarDecl>(&it.node); vd != nullptr && vd->name == name) {
      return &vd->type;
    }
  }
  return nullptr;
}

}  // namespace

const lang::ResolvedType* Lowerer::FindPkgSignalType(SignalId sid) const {
  if (!sid.IsValid()) {
    return nullptr;
  }
  if (const auto it = pkg_signal_types_.find(sid.raw); it != pkg_signal_types_.end()) {
    return it->second;
  }
  return FindSignalType(sid);
}

std::optional<SignalId> Lowerer::LookupPackageGlobalSignal(const lang::IdentExpr& id,
                                                           std::optional<size_t> sidx,
                                                           const LocalFrameBuilder* fb,
                                                           SourceLoc loc) const {
  if (id.package_scope.empty() && id.scope_chain.empty()) {
    std::optional<SignalId> imp_sid;
    if (ForEachLocalImportPkg(
            id.name,
            [&](const std::string& p) {
              if (const auto pit = pkg_signals_.find(p); pit != pkg_signals_.end()) {
                if (const auto sit = pit->second.find(id.name); sit != pit->second.end()) {
                  imp_sid = sit->second;
                  return true;
                }
              }
              return false;
            },
            fb)) {
      return imp_sid;
    }
  }
  if (const auto plv = TryLowerPackageVarLval(id, sidx, loc); plv.has_value()) {
    if (const auto* sl = std::get_if<ir::SignalLval>(&plv->target); sl != nullptr) {
      return sl->signal;
    }
  }
  return std::nullopt;
}

void Lowerer::BindFixedScalarHandleSignal(ir::SimSignal& signal, const lang::RangeDim& dim,
                                          size_t sidx) {
  if (!IsScalarHandleHvlKind(signal.hvl_elem_kind) ||
      (signal.hvl_kind != signal.hvl_elem_kind && signal.hvl_kind != ir::HvlKind::kNone)) {
    return;
  }
  if (dim.kind != lang::RangeDim::Kind::kSize && dim.kind != lang::RangeDim::Kind::kRange) {
    return;
  }
  auto bounds = FixedArrayBounds(dim, sidx, signal.loc);
  if (!bounds) {
    RecordLowerError(bounds.error());
    return;
  }
  signal.fixed_array_size = bounds->count;
  signal.fixed_array_lo = std::min(bounds->left, bounds->right);
  signal.fixed_array_descending = bounds->left > bounds->right;
  signal.hvl_kind = ir::HvlKind::kDynArray;
  signal.width = signal.hvl_elem_width = 64u;
  signal.is_signed = signal.hvl_elem_signed = false;
  signal.four_state = false;
  signal.init_val = Logic4::Zero(64, false);
}

void Lowerer::RegisterPackageVarItems(const std::string& pname,
                                      std::span<const lang::ModuleItem> items, ScopeId root_scope) {
  const bool is_unit = (pname == "$unit");
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, is_unit ? std::string{} : pname);
  auto& pmap = pkg_signals_[pname];
  for (const lang::ModuleItem& item : items) {
    const auto* vd = std::get_if<lang::VarDecl>(&item.node);
    if (vd == nullptr) {
      continue;
    }
    if (pmap.contains(vd->name) ||
        (pkg_arrays_.contains(pname) && pkg_arrays_[pname].contains(vd->name))) {
      if (is_unit) {
        RecordLowerError(Error::Make(
            ErrorCode::kElaboration,
            fmt::format("duplicate compilation-unit variable '{}'", vd->name), vd->loc));
      }
      continue;
    }
    const lang::ResolvedType rt = ResolveDataTypeFull(vd->type, std::nullopt);
    const ir::HvlKind leaf_hk = ClassifyHvlKind(rt, {});
    ir::HvlKind hk = leaf_hk;
    ClassId cid = ClassId::Invalid();
    std::optional<uint32_t> cgid;
    if (leaf_hk == ir::HvlKind::kClassObject) {
      if (const auto cit = LookupClassByName(rt.type_name, std::nullopt); cit.has_value()) {
        cid = *cit;
      }
    } else if (leaf_hk == ir::HvlKind::kCovergroup) {
      if (const auto git = design_.covergroup_by_name.find(rt.type_name);
          git != design_.covergroup_by_name.end()) {
        cgid = git->second;
      }
    }
    bool key_is_str = false;
    uint32_t key_w = 0u;
    bool key_sg = true;
    ClassId key_cid = ClassId::Invalid();
    std::optional<uint32_t> key_eid;
    uint32_t fixed_arr_sz = 0u;
    int64_t fixed_arr_lo = 0;
    bool fixed_arr_desc = false;
    const auto* td_ud = EffectiveUnpackedDims(vd->type, nullptr, std::nullopt);
    const auto& eff_udims = *EffectiveUnpackedDims(vd->type, &vd->unpacked_dims, std::nullopt);
    const size_t td_n = !rt.unpacked_dims.empty() ? rt.unpacked_dims.size()
                                                  : (td_ud != nullptr ? td_ud->size() : 0u);
    const size_t total_udims = vd->unpacked_dims.size() + td_n;
    const bool use_rt_udim = vd->unpacked_dims.empty() && !rt.unpacked_dims.empty();

    std::vector<uint32_t> emb_offs;
    CollectStructHandleOffsets(&vd->type, rt, std::nullopt, vd->name, emb_offs);
    const lang::ResolvedType* rt_ptr = InternScopeType(rt, /*is_borrowed=*/false);

    // Multi-dimensional fixed-size unpacked arrays in a package (e.g. `my_cls mat[2][2]`,
    // `virtual if_t vmat[2][2]`, `int mat[2][2]`): allocate a `SimArray` so N-D bounds,
    // indexing, `foreach`, and GC roots work identically to module-level fixed arrays.
    if (!is_unit && total_udims >= 2u &&
        (leaf_hk == ir::HvlKind::kNone || IsScalarHandleHvlKind(leaf_hk))) {
      std::vector<ir::ArrayDimInfo> arr_dims;
      bool all_fixed = true;
      auto push_range_dim = [&](const lang::RangeDim& d) {
        if (d.kind != lang::RangeDim::Kind::kSize && d.kind != lang::RangeDim::Kind::kRange) {
          all_fixed = false;
          return;
        }
        if (auto b = FixedArrayBounds(d, scopes_.size(), vd->loc); b.has_value()) {
          arr_dims.push_back(*b);
        } else {
          all_fixed = false;
        }
      };
      for (const lang::RangeDim& d : vd->unpacked_dims) {
        push_range_dim(d);
      }
      if (all_fixed && !rt.unpacked_dims.empty()) {
        for (const lang::ResolvedUnpackedDim& rd : rt.unpacked_dims) {
          if ((rd.kind != lang::RangeDim::Kind::kSize && rd.kind != lang::RangeDim::Kind::kRange) ||
              rd.count == 0u) {
            all_fixed = false;
            break;
          }
          arr_dims.push_back(
              ir::ArrayDimInfo{.left = rd.left, .right = rd.right, .count = rd.count});
        }
      } else if (all_fixed && td_ud != nullptr) {
        for (const lang::RangeDim& d : *td_ud) {
          push_range_dim(d);
        }
      }
      if (all_fixed && arr_dims.size() >= 2u) {
        uint32_t total = 1u;
        bool overflow = false;
        for (const ir::ArrayDimInfo& d : arr_dims) {
          const uint32_t cnt = std::max<uint32_t>(1u, d.count);
          if (cnt > std::numeric_limits<uint32_t>::max() / total) {
            overflow = true;
            break;
          }
          total *= cnt;
        }
        if (overflow) {
          RecordLowerError(
              Error::Make(ErrorCode::kElaboration, "unpacked array bounds overflow", vd->loc));
          continue;
        }
        const bool is_sh = IsScalarHandleHvlKind(leaf_hk);
        const ArrayId aid(static_cast<uint32_t>(design_.arrays.size()));
        const std::string qname = pname + "::" + vd->name;
        design_.arrays.push_back(ir::SimArray{
            .id = aid,
            .scope = root_scope,
            .name = qname,
            .full_path = qname,
            .elem_width = is_sh ? 64u : rt.width,
            .elem_signed = !is_sh && rt.is_signed,
            .elem_four_state = !is_sh && rt.four_state,
            .net_kind = NetKind::kVar,
            .elem_is_real = !is_sh && rt.kind == lang::BaseTypeKind::kReal,
            .hvl_elem_kind = leaf_hk,
            .dims = std::move(arr_dims),
            .total_elems = total,
            .elem_init = is_sh ? Logic4::Zero(64, false)
                               : ComputeStructDefaultInit(&vd->type, rt, std::nullopt, vd->name),
            .loc = vd->loc,
            .embedded_handle_offsets = std::move(emb_offs),
        });
        if (root_scope.IsValid() && root_scope.Index() < scopes_.size()) {
          scopes_[root_scope.Index()].array_elem_types.emplace(qname, rt_ptr);
        }
        pkg_arrays_[pname].emplace(vd->name, aid);
        pkg_array_elem_types_.emplace(aid.raw, rt_ptr);
        pkg_array_ast_types_.emplace(aid.raw, std::make_pair(&vd->type, pname));
        if (vd->init != nullptr) {
          global_inits_.push_back({.decl = vd, .array = aid, .pkg_name = is_unit ? "" : pname});
        }
        continue;
      }
    }

    if (use_rt_udim || !eff_udims.empty()) {
      const auto dkind = use_rt_udim ? rt.unpacked_dims[0].kind : eff_udims[0].kind;
      lang::RangeDim assoc_ud;
      if (use_rt_udim && dkind == lang::RangeDim::Kind::kAssociative) {
        assoc_ud.kind = dkind;
        assoc_ud.assoc_key_type = rt.unpacked_dims[0].assoc_key_type;
      }
      if (dkind == lang::RangeDim::Kind::kQueue) {
        hk = ir::HvlKind::kQueue;
      } else if (dkind == lang::RangeDim::Kind::kDynamic) {
        hk = ir::HvlKind::kDynArray;
      } else if (const auto aki = TryResolveAssocKeyDim(use_rt_udim ? assoc_ud : eff_udims[0]);
                 aki.has_value()) {
        hk = ir::HvlKind::kAssocArray;
        key_is_str = aki->is_string;
        key_w = aki->key_width;
        key_sg = aki->key_signed;
        key_cid = aki->key_class_id;
        key_eid = aki->key_enum_id;
      } else if (!is_unit && use_rt_udim &&
                 (dkind == lang::RangeDim::Kind::kSize || dkind == lang::RangeDim::Kind::kRange)) {
        const auto& d0 = rt.unpacked_dims[0];
        hk = ir::HvlKind::kDynArray;
        fixed_arr_sz = std::min<uint32_t>(d0.count, 67'108'864u);
        fixed_arr_lo = std::min(d0.left, d0.right);
        fixed_arr_desc = (d0.left > d0.right);
      } else if (!is_unit && !use_rt_udim && dkind == lang::RangeDim::Kind::kSize &&
                 eff_udims[0].msb != nullptr) {
        hk = ir::HvlKind::kDynArray;
        const auto n = EvalStaticI64(*eff_udims[0].msb, scopes_.size()).value_or(0);
        fixed_arr_sz = static_cast<uint32_t>(std::clamp<int64_t>(n, 0, 67'108'864));
      } else if (!is_unit && !use_rt_udim && dkind == lang::RangeDim::Kind::kRange &&
                 eff_udims[0].msb != nullptr && eff_udims[0].lsb != nullptr) {
        hk = ir::HvlKind::kDynArray;
        const int64_t l = EvalStaticI64(*eff_udims[0].msb, scopes_.size()).value_or(0);
        const int64_t r = EvalStaticI64(*eff_udims[0].lsb, scopes_.size()).value_or(0);
        const uint64_t diff = (l >= r) ? (static_cast<uint64_t>(l) - static_cast<uint64_t>(r))
                                       : (static_cast<uint64_t>(r) - static_cast<uint64_t>(l));
        fixed_arr_sz = static_cast<uint32_t>(std::min<uint64_t>(diff, 67'108'863u) + 1u);
        fixed_arr_lo = std::min(l, r);
        fixed_arr_desc = (l > r);
      }
      if (is_unit &&
          (total_udims != 1u || (hk != ir::HvlKind::kQueue && hk != ir::HvlKind::kDynArray &&
                                 hk != ir::HvlKind::kAssocArray))) {
        RecordLowerError(Error::Make(ErrorCode::kUnsupportedConstruct,
                                     fmt::format("fixed or multidimensional compilation-unit "
                                                 "array '{}' is unsupported",
                                                 vd->name),
                                     vd->loc),
                         DiagnosticCode::kParseUnsupportedConstruct);
        continue;
      }
    }
    const bool is_real = (rt.kind == lang::BaseTypeKind::kReal);
    Logic4 init_val = (hk != ir::HvlKind::kNone)
                          ? Logic4::Zero(64, false)
                          : ComputeStructDefaultInit(&vd->type, rt, std::nullopt, vd->name);
    bool needs_init = vd->init != nullptr;
    if (needs_init && hk == ir::HvlKind::kNone && !is_real) {
      const size_t eval_scope = is_unit ? scopes_.size() : 0;
      if (auto cv = EvalStaticLogic(*vd->init, eval_scope); cv.has_value()) {
        init_val = cv->Resize(rt.width, rt.is_signed);
        needs_init = false;
      }
    }
    ir::HvlKind elem_hk = LookupInnerElemHvlKind(vd->type, vd->unpacked_dims, std::nullopt);
    if (elem_hk == ir::HvlKind::kNone && hk == ir::HvlKind::kAssocArray) {
      if (!use_rt_udim && eff_udims.size() >= 2u &&
          TryExtractFixedRangeDim(eff_udims[1], scopes_.size(), fixed_arr_sz, fixed_arr_lo,
                                  fixed_arr_desc)) {
        elem_hk = ir::HvlKind::kDynArray;
      } else if (use_rt_udim && rt.unpacked_dims.size() >= 2u &&
                 (rt.unpacked_dims[1].kind == lang::RangeDim::Kind::kSize ||
                  rt.unpacked_dims[1].kind == lang::RangeDim::Kind::kRange)) {
        const auto& d1 = rt.unpacked_dims[1];
        elem_hk = ir::HvlKind::kDynArray;
        fixed_arr_sz = std::min<uint32_t>(d1.count, 67'108'864u);
        fixed_arr_lo = std::min(d1.left, d1.right), fixed_arr_desc = (d1.left > d1.right);
      }
    }
    if (elem_hk == ir::HvlKind::kNone && total_udims == 1u && IsScalarHandleHvlKind(leaf_hk)) {
      elem_hk = leaf_hk;
    }
    const bool sh_elem = (total_udims == 1u && IsScalarHandleHvlKind(leaf_hk));
    std::vector<ir::HvlKind> emb_kinds;
    if (!emb_offs.empty() && !rt.struct_fields.empty()) {
      std::vector<uint32_t> raw_offs;
      std::vector<ir::HvlKind> raw_kinds;
      CollectEmbeddedStructHandles(rt.struct_fields, 0u, raw_offs, raw_kinds);
      emb_kinds.assign(emb_offs.size(), ir::HvlKind::kNone);
      for (size_t i = 0u; i < emb_offs.size(); ++i) {
        for (size_t j = 0u; j < raw_offs.size() && j < raw_kinds.size(); ++j) {
          if (raw_offs[j] == emb_offs[i]) {
            emb_kinds[i] = raw_kinds[j];
            break;
          }
        }
      }
    }
    const SignalId sid(static_cast<uint32_t>(design_.signals.size()));
    design_.signals.push_back(ir::SimSignal{
        .id = sid,
        .scope = root_scope,
        .name = pname + "::" + vd->name,
        .full_path = pname + "::" + vd->name,
        .width = (hk != ir::HvlKind::kNone) ? 64u : rt.width,
        .msb = rt.msb,
        .lsb = rt.lsb,
        .is_signed = (hk != ir::HvlKind::kNone) ? false : rt.is_signed,
        .four_state = (hk != ir::HvlKind::kNone) ? false : rt.four_state,
        .net_kind = NetKind::kVar,
        .hvl_kind = hk,
        .class_id = cid,
        .covergroup_id = cgid,
        .enum_id = (hk == ir::HvlKind::kNone) ? RegisterEnumType(rt) : std::nullopt,
        .hvl_key_is_string = key_is_str,
        .hvl_key_width = key_w,
        .hvl_key_signed = key_sg,
        .hvl_key_class_id = key_cid,
        .hvl_key_enum_id = key_eid,
        .hvl_elem_is_string = (rt.kind == lang::BaseTypeKind::kString),
        .hvl_elem_is_real = is_real && hk != ir::HvlKind::kNone,
        .hvl_elem_kind = elem_hk,
        .hvl_elem_width = sh_elem ? 64u : rt.width,
        .hvl_elem_signed = !sh_elem && rt.is_signed,
        .hvl_elem_four_state = !sh_elem && rt.four_state,
        .queue_capacity = OuterQueueCapacity(vd->type, vd->unpacked_dims, std::nullopt),
        .elem_queue_capacity = InnerQueueCapacity(vd->type, vd->unpacked_dims, std::nullopt),
        .fixed_array_size = fixed_arr_sz,
        .fixed_array_lo = fixed_arr_lo,
        .fixed_array_descending = fixed_arr_desc,
        .is_port = false,
        .is_inout = false,
        .has_explicit_init = (vd->init != nullptr),
        .init_val = std::move(init_val),
        .backing_net = NetId::Invalid(),
        .embedded_handle_offsets = std::move(emb_offs),
        .embedded_handle_kinds = std::move(emb_kinds),
        .loc = vd->loc,
        .is_real = is_real && hk == ir::HvlKind::kNone,
        .is_shortreal = rt.is_shortreal,
    });
    if (hk == ir::HvlKind::kNone && rt.packed_dims.size() >= 2u) {
      design_.signal_packed_dims.emplace(sid.raw, rt.packed_dims);
    }
    if (total_udims == 1u && eff_udims.size() == 1u) {
      BindFixedScalarHandleSignal(design_.signals.back(), eff_udims[0], scopes_.size());
    }
    if (total_udims > 0u) {
      sig_unpacked_dim_count_[sid.raw] = static_cast<uint32_t>(total_udims);
      if (total_udims >= 2u) {
        if (auto pu = BuildUnpackedDimsMeta(
                &vd->type, std::span(vd->unpacked_dims.data(), vd->unpacked_dims.size()), rt,
                std::nullopt, scopes_.size());
            pu.size() >= 2u)
          design_.signal_unpacked_dims.emplace(sid.raw, std::move(pu));
      }
    }
    pkg_signal_types_.emplace(sid.raw, rt_ptr);
    pkg_var_ast_types_.emplace(sid.raw, std::make_pair(&vd->type, is_unit ? std::string{} : pname));
    if (root_scope.IsValid() && root_scope.Index() < scopes_.size()) {
      scopes_[root_scope.Index()].signal_types.emplace(pname + "::" + vd->name, rt_ptr);
    }
    pmap.emplace(vd->name, sid);
    if (needs_init) {
      global_inits_.push_back({.decl = vd, .signal = sid, .pkg_name = is_unit ? "" : pname});
    }
  }
}

const lang::DataType* Lowerer::ChaseTypedefAst(const lang::DataType* dt, std::string& cur_pkg,
                                               std::optional<size_t>& eff_sidx,
                                               const LocalFrameBuilder* fb,
                                               ClassId* active_cls_io) const {
  const lang::DataType* cur = dt;
  ClassId active_cls = (active_cls_io != nullptr) ? *active_cls_io : current_class_;
  if (active_cls.IsValid()) {
    const std::string_view cls_pkg = (active_cls.Index() < class_pkg_by_id_.size())
                                         ? std::string_view(class_pkg_by_id_[active_cls.Index()])
                                         : std::string_view{};
    if (!cur_pkg.empty() && cur_pkg != cls_pkg) {
      active_cls = ClassId::Invalid();
    }
  }
  auto finish = [&](const lang::DataType* res) {
    if (active_cls_io != nullptr) {
      *active_cls_io = active_cls;
    }
    return res;
  };
  for (uint32_t g = 0u; g < 16u && cur != nullptr; ++g) {
    if (!cur->struct_fields.empty() || cur->kind != lang::BaseTypeKind::kNamed ||
        !cur->scope_segments.empty()) {
      return finish(cur);
    }
    std::string_view tname = cur->type_name;
    std::string_view epkg = cur->package_name;
    if (epkg.empty()) {
      if (const size_t sep = tname.find("::"); sep != std::string_view::npos) {
        epkg = tname.substr(0u, sep);
        tname = tname.substr(sep + 2u);
      }
    }
    const std::string tkey(tname);
    const lang::DataType* next = nullptr;
    std::string next_pkg = cur_pkg;
    std::optional<size_t> next_sidx = eff_sidx;
    ClassId next_cls = ClassId::Invalid();
    auto visit_pkg_td = [&](const std::string& sp, bool allow_unexp) -> const lang::DataType* {
      const lang::DataType* hit = nullptr;
      std::unordered_set<std::string> visited;
      (void)VisitPackageGraph(elab_, sp, tkey, visited, 0u, allow_unexp, [&](const std::string& p) {
        if (const auto pit = pkg_typedef_asts_by_pkg_.find(p);
            pit != pkg_typedef_asts_by_pkg_.end()) {
          if (const auto it = pit->second.find(tkey);
              it != pit->second.end() && it->second != nullptr) {
            hit = &it->second->type;
            next_pkg = (p == "$unit") ? std::string{} : p;
            next_sidx = std::nullopt;
            next_cls = ClassId::Invalid();
            return true;
          }
        }
        return false;
      });
      return hit;
    };
    auto lookup_unit_td = [&]() -> const lang::DataType* {
      if (const auto pit = pkg_typedef_asts_by_pkg_.find("$unit");
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto it = pit->second.find(tkey);
            it != pit->second.end() && it->second != nullptr) {
          next_pkg.clear();
          next_sidx = std::nullopt;
          next_cls = ClassId::Invalid();
          return &it->second->type;
        }
      }
      return nullptr;
    };
    auto lookup_class_td = [&]() -> const lang::DataType* {
      if (!active_cls.IsValid()) {
        return nullptr;
      }
      for (ClassId enc = active_cls; enc.IsValid() && enc.Index() < design_.classes.size();
           enc = (enc.Index() < enclosing_class_by_id_.size())
                     ? enclosing_class_by_id_[enc.Index()]
                     : ClassId::Invalid()) {
        uint32_t cg = 0u;
        for (ClassId w = enc; cg < 32u && w.IsValid() && w.Index() < design_.classes.size();
             w = design_.classes[w.Index()].base_class, ++cg) {
          if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr) {
            for (const lang::TypedefDecl& td : class_ast_by_id_[w.Index()]->typedefs) {
              if (td.name == tname &&
                  !(td.type.kind == lang::BaseTypeKind::kNamed && td.type.package_name.empty() &&
                    td.type.scope_segments.empty() && td.type.class_param_args.empty() &&
                    td.type.type_name == td.name)) {
                next_cls = w;
                if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty()) {
                  next_pkg = class_pkg_by_id_[w.Index()];
                  next_sidx = std::nullopt;
                }
                return &td.type;
              }
            }
          }
        }
      }
      return nullptr;
    };

    if (!epkg.empty()) {
      next = (epkg == "$unit") ? lookup_unit_td() : visit_pkg_td(std::string(epkg), false);
    } else {
      // IEEE 1800-2023 §8.22 / §26.3: local block/method imports shadow class scope, and
      // class-local/base-class typedefs shadow enclosing package, module, and $unit scopes.
      if (g == 0u) {
        (void)ForEachLocalImportPkg(
            tname,
            [&](const std::string& p) {
              next = visit_pkg_td(p, false);
              return next != nullptr;
            },
            fb);
      }
      if (next == nullptr) {
        next = lookup_class_td();
      }
      if (next == nullptr && !cur_pkg.empty()) {
        next = visit_pkg_td(cur_pkg, true);
        if (next == nullptr) next = lookup_unit_td();
      } else if (next == nullptr) {
        if (eff_sidx.has_value() && *eff_sidx < scopes_.size() &&
            scopes_[*eff_sidx].elab != nullptr && scopes_[*eff_sidx].elab->decl != nullptr) {
          next = FindTypedefInItems(scopes_[*eff_sidx].elab->decl->items, tname);
          if (next == nullptr) {
            for (const lang::ModuleItem& item : scopes_[*eff_sidx].elab->decl->items) {
              if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                  imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == tname)) {
                if (next = visit_pkg_td(imp->package_name, false); next != nullptr) break;
              }
            }
          }
        }
        if (next == nullptr) {
          for (const lang::ImportDecl& imp : elab_.unit_imports) {
            if (imp.symbol_name == "*" || imp.symbol_name == tname) {
              if (next = visit_pkg_td(imp.package_name, false); next != nullptr) break;
            }
          }
        }
        if (next == nullptr) next = lookup_unit_td();
        if (next == nullptr) {
          if (const auto it = pkg_typedef_ast_by_name_.find(tkey);
              it != pkg_typedef_ast_by_name_.end() && it->second != nullptr) {
            next = &it->second->type;
            next_sidx = std::nullopt;
            next_cls = ClassId::Invalid();
            for (const auto& [pn, pmap] : pkg_typedef_asts_by_pkg_) {
              if (const auto fit = pmap.find(tkey);
                  fit != pmap.end() && fit->second == it->second) {
                next_pkg = (pn == "$unit") ? std::string{} : pn;
                break;
              }
            }
          }
        }
      }
    }
    if (next == nullptr || next == cur) {
      return finish(cur);
    }
    cur = next;
    cur_pkg = std::move(next_pkg);
    eff_sidx = next_sidx;
    active_cls = next_cls;
  }
  return finish(cur);
}

StructLeafHandleInfo Lowerer::ResolveStructChainLeafHandle(const lang::Expr& expr,
                                                           const StructFieldChain& chain,
                                                           std::optional<size_t> sidx,
                                                           const LocalFrameBuilder* fb) const {
  if (chain.leaf_field == nullptr || chain.root_expr == nullptr) return {};
  if (!chain.leaf_field->unpacked_dims.empty()) {
    const auto d0k = chain.leaf_field->unpacked_dims[0].kind;
    if (d0k == lang::RangeDim::Kind::kQueue)
      return StructLeafHandleInfo{.hvl_kind = ir::HvlKind::kQueue};
    if (d0k == lang::RangeDim::Kind::kDynamic)
      return StructLeafHandleInfo{.hvl_kind = ir::HvlKind::kDynArray};
    if (d0k == lang::RangeDim::Kind::kAssociative)
      return StructLeafHandleInfo{.hvl_kind = ir::HvlKind::kAssocArray};
    if (chain.index_hops.empty() || chain.index_hops.back().field != chain.leaf_field ||
        chain.index_hops.back().indices.size() < chain.leaf_field->unpacked_dims.size())
      return {};
  }
  if (!chain.leaf_field->sub_fields.empty() || chain.leaf_field->is_real ||
      chain.leaf_field->is_void || chain.leaf_field->is_string || chain.leaf_field->is_signed ||
      chain.leaf_field->four_state || !chain.leaf_field->packed_dims.empty() ||
      chain.width != 64u) {
    return {};
  }

  std::vector<std::string_view> field_names;
  for (const lang::Expr* cur = &expr; cur != nullptr && cur != chain.root_expr;) {
    if (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node); mem != nullptr) {
      field_names.push_back(mem->member);
      cur = mem->base.get();
    } else if (const auto* ix = std::get_if<lang::IndexExpr>(&cur->node); ix != nullptr) {
      cur = ix->base.get();
    } else {
      break;
    }
  }
  if (field_names.empty()) {
    return {};
  }
  std::ranges::reverse(field_names);

  const lang::Expr* base_e = chain.root_expr;
  while (const auto* ix = std::get_if<lang::IndexExpr>(&base_e->node)) {
    if (!ix->base) break;
    base_e = ix->base.get();
  }
  UnwindChainedStructLeafRoot(base_e, field_names, sidx, fb);
  const lang::DataType* root_dt = nullptr;
  lang::DataType root_probe;
  std::string cur_pkg = current_pkg_ctx_;
  std::optional<size_t> eff_sidx = sidx;
  ClassId field_owner_cls = current_class_;
  auto probe_from_rt = [&](const lang::ResolvedType& rt) -> const lang::DataType* {
    if (rt.type_name.empty()) {
      return nullptr;
    }
    std::string_view tn = rt.type_name;
    root_probe.kind = lang::BaseTypeKind::kNamed;
    if (const size_t sep = tn.find("::"); sep != std::string_view::npos) {
      root_probe.package_name = std::string(tn.substr(0u, sep));
      root_probe.type_name = std::string(tn.substr(sep + 2u));
    } else {
      root_probe.package_name.clear();
      root_probe.type_name = std::string(tn);
    }
    return &root_probe;
  };
  auto find_class_field_ast = [&](ClassId cid, std::string_view fname) -> const lang::DataType* {
    for (ClassId w = cid; w.IsValid() && w.Index() < design_.classes.size();
         w = design_.classes[w.Index()].base_class) {
      if (w.Index() < class_ast_by_id_.size() && class_ast_by_id_[w.Index()] != nullptr) {
        for (const lang::VarDecl& f : class_ast_by_id_[w.Index()]->fields) {
          if (f.name == fname) {
            field_owner_cls = w;
            if (w.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[w.Index()].empty()) {
              cur_pkg = class_pkg_by_id_[w.Index()];
              eff_sidx = std::nullopt;
            }
            return &f.type;
          }
        }
      }
    }
    return nullptr;
  };

  if (const auto* id = std::get_if<lang::IdentExpr>(&base_e->node); id != nullptr) {
    const bool unqual = id->package_scope.empty() && id->scope_chain.empty();
    if (unqual && fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        if (const auto sit = fb->slot_ast_types.find(lit->second); sit != fb->slot_ast_types.end())
          root_dt = sit->second;
        if (root_dt == nullptr) {
          if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end())
            root_dt = probe_from_rt(tit->second);
        }
      } else if (const auto stit = fb->static_types.find(id->name);
                 stit != fb->static_types.end()) {
        root_dt = probe_from_rt(stit->second);
      }
    }
    if (root_dt == nullptr && unqual && current_class_.IsValid()) {
      root_dt = find_class_field_ast(current_class_, id->name);
    }
    if (root_dt == nullptr && unqual && sidx.has_value() && *sidx < scopes_.size() &&
        scopes_[*sidx].elab != nullptr && scopes_[*sidx].elab->decl != nullptr) {
      root_dt = FindVarInItems(scopes_[*sidx].elab->decl->items, id->name);
      if (root_dt == nullptr) {
        if (const auto* rt = LookupScopeSignalType(*sidx, id->name); rt != nullptr) {
          root_dt = probe_from_rt(*rt);
        } else if (const auto* art = LookupScopeArrayElemType(*sidx, id->name); art != nullptr) {
          root_dt = probe_from_rt(*art);
        }
      }
      if (root_dt != nullptr) {
        field_owner_cls = ClassId::Invalid();
        cur_pkg.clear();
      }
    }
    if (root_dt == nullptr && !HasInnerNonPackageBinding(*id, sidx, fb)) {
      if (const auto psid = LookupPackageGlobalSignal(*id, sidx, fb, base_e->loc);
          psid.has_value()) {
        if (const auto pit = pkg_var_ast_types_.find(psid->raw); pit != pkg_var_ast_types_.end()) {
          root_dt = pit->second.first;
          cur_pkg = pit->second.second;
          eff_sidx = std::nullopt;
          field_owner_cls = ClassId::Invalid();
        }
      } else if (const auto paid = LookupPackageArray(*id, sidx, fb); paid.has_value()) {
        if (const auto pit = pkg_array_ast_types_.find(paid->raw);
            pit != pkg_array_ast_types_.end()) {
          root_dt = pit->second.first;
          cur_pkg = pit->second.second;
          eff_sidx = std::nullopt;
          field_owner_cls = ClassId::Invalid();
        }
      }
    }
  } else if (const auto* mem = std::get_if<lang::MemberExpr>(&base_e->node);
             mem != nullptr && mem->base != nullptr) {
    if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb); cdef != nullptr) {
      root_dt = find_class_field_ast(cdef->id, mem->member);
    }
    if (root_dt == nullptr) {
      const ScopeBinding b = ResolveHierOrIfaceMemberBinding(*mem->base, mem->member, sidx, fb);
      if (b.type != nullptr) {
        root_dt = probe_from_rt(*b.type);
        field_owner_cls = ClassId::Invalid();
        cur_pkg.clear();
      }
    }
  }

  if (root_dt == nullptr) {
    return {};
  }

  ClassId cur_cls = field_owner_cls;
  const LocalFrameBuilder* hop_fb = fb;
  const lang::DataType* cur_dt = root_dt;
  for (std::string_view fname : field_names) {
    cur_dt = ChaseTypedefAst(cur_dt, cur_pkg, eff_sidx, hop_fb, &cur_cls);
    hop_fb = nullptr;
    if (cur_dt == nullptr || cur_dt->struct_fields.empty()) {
      return {};
    }
    const lang::DataType* next_dt = nullptr;
    for (const lang::StructFieldDecl& af : cur_dt->struct_fields) {
      if (af.name == fname && af.type != nullptr) {
        next_dt = af.type.get();
        break;
      }
    }
    if (next_dt == nullptr) {
      return {};
    }
    cur_dt = next_dt;
  }

  cur_dt = ChaseTypedefAst(cur_dt, cur_pkg, eff_sidx, hop_fb, &cur_cls);
  if (cur_dt == nullptr) return {};
  const ScopedPkgCtx pkg_guard(current_pkg_ctx_, cur_pkg);
  const ScopedClassCtx cls_guard(current_class_, cur_cls);
  const auto* saved_imp = active_local_imports_;
  if (!cur_pkg.empty()) {
    active_local_imports_ = nullptr;
    eff_sidx = std::nullopt;
  }
  const lang::ResolvedType leaf_rt = ResolveAstTypeQuick(*cur_dt, eff_sidx);
  const ir::HvlKind leaf_hk = ClassifyHvlKind(leaf_rt, {}, eff_sidx);
  StructLeafHandleInfo out;
  if (IsScalarHandleHvlKind(leaf_hk)) {
    out.hvl_kind = leaf_hk;
    if (leaf_hk == ir::HvlKind::kClassObject) {
      if (const auto cit = LookupClassByName(leaf_rt.type_name, eff_sidx); cit.has_value())
        out.class_id = *cit;
    } else if (leaf_hk == ir::HvlKind::kCovergroup) {
      if (const auto git = design_.covergroup_by_name.find(leaf_rt.type_name);
          git != design_.covergroup_by_name.end())
        out.covergroup_id = git->second;
    } else if (leaf_hk == ir::HvlKind::kVirtualInterface) {
      out.vif_type_name = leaf_rt.type_name;
    }
  }
  active_local_imports_ = saved_imp;
  return out;
}

}  // namespace svpp::frontend::detail
