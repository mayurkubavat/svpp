#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

void Lowerer::CollectClassesFromInstance(const lang::ElaboratedInstance& inst) {
  for (const lang::ClassDecl* cls : inst.classes) {
    class_decls_.push_back(CollectedClass{.decl = cls, .owner_inst = &inst, .pkg_name = {}});
  }
  for (const lang::ElaboratedInstance& child : inst.children) {
    CollectClassesFromInstance(child);
  }
}

std::optional<ClassId> Lowerer::LookupClassByName(std::string_view name,
                                                  std::optional<size_t> sidx) const {
  const std::string key(name);
  if (sidx.has_value() && *sidx < scopes_.size()) {
    if (const auto lit = scopes_[*sidx].local_classes.find(key);
        lit != scopes_[*sidx].local_classes.end()) {
      return lit->second;
    }
  }
  if (current_class_.IsValid() && current_class_.Index() < class_owner_inst_by_id_.size()) {
    if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
        owner != nullptr) {
      if (const auto oit = inst_local_classes_.find(owner); oit != inst_local_classes_.end()) {
        if (const auto lit = oit->second.find(key); lit != oit->second.end()) {
          return lit->second;
        }
      }
    }
  }
  if (const auto cit = design_.class_by_name.find(key); cit != design_.class_by_name.end()) {
    return cit->second;
  }
  return std::nullopt;
}

void Lowerer::RegisterAllClassDefinitions() {
  for (const auto& [cname, cls] : elab_.unit_classes) {
    (void)cname;
    class_decls_.push_back(CollectedClass{.decl = cls, .owner_inst = nullptr, .pkg_name = {}});
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
        class_decls_.push_back(
            CollectedClass{.decl = cls, .owner_inst = nullptr, .pkg_name = pname});
        class_decl_pkg_.emplace(cls, pname);
      }
    }
  }
  for (const lang::ElaboratedInstance& root : elab_.roots) {
    CollectClassesFromInstance(root);
  }

  // 1. Allocate dense ClassId for every base class and parameterized specialization.
  //    IEEE 1800-2023 §6.22 / Annex A.1.6: classes declared inside a module/interface instance
  //    get distinct per-instance identities (`<full_path>::<name>`).
  for (const CollectedClass& cc : class_decls_) {
    const lang::ClassDecl* cls = cc.decl;
    const std::string canonical =
        (cc.owner_inst != nullptr) ? (cc.owner_inst->full_path + "::" + cls->name) : cls->name;
    if (design_.class_by_name.contains(canonical)) {
      continue;
    }
    const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
    design_.classes.push_back(ir::SimClassDef{
        .id = cid,
        .name = canonical,
        .is_virtual = cls->is_virtual,
        .is_interface_class = cls->is_interface_class,
        .base_class = ClassId::Invalid(),
        .fields = {},
        .field_index = {},
        .vtable = {},
        .constructor_id = std::nullopt,
    });
    design_.class_by_name.emplace(canonical, cid);
    if (cc.owner_inst != nullptr) {
      inst_local_classes_[cc.owner_inst].emplace(cls->name, cid);
      if (!design_.class_by_name.contains(cls->name)) {
        design_.class_by_name.emplace(cls->name, cid);
      }
    }
    class_ast_by_id_.push_back(cls);
    class_pkg_by_id_.push_back(cc.pkg_name);
    class_owner_inst_by_id_.push_back(cc.owner_inst);
    class_param_envs_.emplace_back();
    BindDefaultClassParams(cid, *cls);
  }

  // 1b. Instantiate all parameterized class specializations (`Box #(int, 8)`), sorted by
  //     specialization nesting depth so inner types (`uvm_tlm_if#(T,P)`) canonicalize before
  //     outer wrappers (`uvm_port_base#(uvm_tlm_if#(T,P))`).
  std::vector<const std::pair<const std::string, lang::ClassSpecialization>*> sorted_specs;
  sorted_specs.reserve(elab_.class_specializations.size());
  for (const auto& kv : elab_.class_specializations) {
    sorted_specs.push_back(&kv);
  }
  auto spec_depth = [](std::string_view s) {
    size_t d = 0;
    for (size_t pos = 0; (pos = s.find("#(", pos)) != std::string_view::npos; pos += 2u) {
      ++d;
    }
    return d;
  };
  std::ranges::sort(sorted_specs, [&](const auto* a, const auto* b) {
    const size_t da = spec_depth(a->first);
    const size_t db = spec_depth(b->first);
    return (da != db) ? (da < db) : (a->first < b->first);
  });
  for (const auto* kv : sorted_specs) {
    InstantiateClassSpecialization(kv->first, kv->second);
  }
  DiscoverInstanceClassSpecs();

  // 1c. Populate class-local parameters and class-body typedefs (e.g. `type_id`).
  //     Run two passes so cross-class typedef chains (`typedef ref_c#(T, D) ref_t;
  //     typedef ref_t::step_res_t step_res_t;`) resolve regardless of class ordering.
  for (int pass = 0; pass < 2; ++pass) {
    for (size_t i = 0; i < design_.classes.size(); ++i) {
      PopulateClassLocalParamsAndTypedefs(design_.classes[i].id, *class_ast_by_id_[i]);
    }
  }

  // 2. Link base classes (including parameterized base classes) & flatten inherited fields.
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const lang::ClassDecl* cls = class_ast_by_id_[i];
    current_class_ = design_.classes[i].id;
    design_.classes[i].base_class = ResolveBaseClassId(design_.classes[i].id, *cls);
    for (const lang::ClassBaseRef& extra : cls->extra_bases) {
      if (const ClassId eid = ResolveClassBaseRef(extra, std::nullopt); eid.IsValid()) {
        design_.classes[i].implemented_interfaces.push_back(eid);
      }
    }
    for (const lang::ClassBaseRef& iface : cls->implements_list) {
      if (const ClassId iid = ResolveClassBaseRef(iface, std::nullopt); iid.IsValid()) {
        design_.classes[i].implemented_interfaces.push_back(iid);
      }
    }
    current_class_ = ClassId::Invalid();
  }
  // 2a. Pre-register every class's own static fields first so base-class SignalIds are
  // order-independent regardless of class registration order (IEEE 1800-2023 §8.9 / §8.14).
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    const lang::ClassDecl* cls = class_ast_by_id_[i];
    current_class_ = design_.classes[i].id;
    for (const lang::VarDecl& f : cls->fields) {
      if (f.is_static) {
        RegisterClassStaticField(design_.classes[i], f);
      }
    }
    current_class_ = ClassId::Invalid();
  }
  for (size_t i = 0; i < design_.classes.size(); ++i) {
    // Collect inheritance chain root -> derived.
    std::vector<size_t> chain;
    size_t cur = i;
    for (size_t guard = 0; guard < 32; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid()) {
        break;
      }
      cur = design_.classes[cur].base_class.Index();
    }
    // Inherit static fields nearest-base-first (derived -> parent -> grandparent) so intermediate
    // shadowing wins over distant ancestors, while derived's own static fields stay untouched.
    ir::SimClassDef& def = design_.classes[i];
    for (size_t ci : chain) {
      if (ci == i) {
        continue;
      }
      for (const auto& [sname, ssid] : design_.classes[ci].static_fields) {
        if (!def.static_fields.contains(sname)) {
          def.static_fields.emplace(sname, ssid);
          if (const auto sfait = design_.classes[ci].static_field_access.find(sname);
              sfait != design_.classes[ci].static_field_access.end()) {
            def.static_field_access.emplace(sname, sfait->second);
          }
        }
      }
    }
    std::ranges::reverse(chain);
    for (size_t ci : chain) {
      const lang::ClassDecl* cls_decl = class_ast_by_id_[ci];
      // Resolve fields in the defining class's parameter environment (handles `uvm_driver#(T)`).
      current_class_ = design_.classes[ci].id;
      for (const lang::VarDecl& f : cls_decl->fields) {
        if (f.is_static) {
          continue;
        }
        if (def.field_index.contains(f.name)) {
          continue;
        }
        lang::ResolvedType frt = ResolveAstTypeQuick(f.type, std::nullopt);
        if (frt.struct_fields.empty() && f.type.kind == lang::BaseTypeKind::kNamed &&
            ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr) {
          if (const auto tit = class_owner_inst_by_id_[ci]->typedefs.find(f.type.type_name);
              tit != class_owner_inst_by_id_[ci]->typedefs.end()) {
            frt = tit->second;
          }
        }
        if ((frt.struct_fields.empty() || !frt.is_tagged_union) &&
            (f.type.kind == lang::BaseTypeKind::kNamed ||
             f.type.kind == lang::BaseTypeKind::kUnionTagged ||
             f.type.kind == lang::BaseTypeKind::kStructPacked)) {
          const lang::ResolvedType full_rt = ResolveDataTypeFull(f.type, std::nullopt);
          if (full_rt.is_tagged_union ||
              (frt.struct_fields.empty() && !full_rt.struct_fields.empty())) {
            frt = full_rt;
          }
        }
        ir::HvlKind hk = ClassifyHvlKind(frt, {});
        bool is_array = false;
        bool is_dyn_array = false;
        bool key_is_str = false;
        ClassId key_cid = ClassId::Invalid();
        std::optional<uint32_t> key_eid;
        const bool elem_is_str = (frt.kind == lang::BaseTypeKind::kString);
        uint32_t fixed_arr_sz = 0;
        int64_t fixed_arr_lo = 0;
        bool fixed_arr_desc = false;
        const auto& f_udims = *EffectiveUnpackedDims(f.type, &f.unpacked_dims, std::nullopt);
        if (!f_udims.empty()) {
          const lang::RangeDim& ud = f_udims[0];
          if (ud.kind == lang::RangeDim::Kind::kDynamic) {
            hk = ir::HvlKind::kDynArray;
            is_array = true;
            is_dyn_array = true;
          } else if (ud.kind == lang::RangeDim::Kind::kQueue) {
            hk = ir::HvlKind::kQueue;
          } else if (const auto aki = TryResolveAssocKeyDim(ud); aki.has_value()) {
            hk = ir::HvlKind::kAssocArray;
            key_is_str = aki->is_string;
            key_cid = aki->key_class_id;
            key_eid = aki->key_enum_id;
          } else {
            hk = ir::HvlKind::kDynArray;
            is_array = true;
            is_dyn_array = false;
            if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
              fixed_arr_sz = static_cast<uint32_t>(
                  EvalStaticLogic(*ud.msb, 0).value_or(Logic4::FromU64(32, 1)).ToU64().value_or(1));
            } else if (ud.msb != nullptr && ud.lsb != nullptr) {
              const auto hi = static_cast<int64_t>(EvalStaticLogic(*ud.msb, 0)
                                                       .value_or(Logic4::Zero(32, true))
                                                       .Resize(64, true)
                                                       .ToU64()
                                                       .value_or(0));
              const auto lo = static_cast<int64_t>(EvalStaticLogic(*ud.lsb, 0)
                                                       .value_or(Logic4::Zero(32, true))
                                                       .Resize(64, true)
                                                       .ToU64()
                                                       .value_or(0));
              fixed_arr_sz = static_cast<uint32_t>(std::abs(hi - lo) + 1);
              fixed_arr_lo = std::min(hi, lo);
              fixed_arr_desc = (hi > lo);
            }
          }
        }
        ClassId fcid = ClassId::Invalid();
        if (hk == ir::HvlKind::kClassObject ||
            ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
              hk == ir::HvlKind::kAssocArray) &&
             frt.kind == lang::BaseTypeKind::kNamed)) {
          if (const auto fit = LookupClassByName(frt.type_name, std::nullopt); fit.has_value()) {
            fcid = *fit;
          }
        }
        ir::RandQualifier rqual = ir::RandQualifier::kNone;
        if (f.rand_qual == lang::AstRandQual::kRand) {
          rqual = ir::RandQualifier::kRand;
        } else if (f.rand_qual == lang::AstRandQual::kRandc) {
          rqual = ir::RandQualifier::kRandc;
        }
        Logic4 f_init = (is_array || hk != ir::HvlKind::kNone)
                            ? Logic4::Zero(64, false)
                            : ComputeStructDefaultInit(&f.type, frt, std::nullopt, f.name);
        std::string f_init_str;
        bool f_init_new = false;
        if (f.init != nullptr) {
          if (const auto* ne = std::get_if<lang::NewExpr>(&f.init->node); ne != nullptr) {
            f_init_new = true;
            if ((hk == ir::HvlKind::kSemaphore || hk == ir::HvlKind::kMailbox) &&
                !ne->args.empty() && ne->args[0] != nullptr) {
              if (auto cv = EvalStaticLogic(*ne->args[0], 0); cv.has_value()) {
                f_init = cv->Resize(64, true);
              }
            }
          } else if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&f.init->node);
                     sl != nullptr) {
            f_init_str = sl->value;
          } else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&f.init->node);
                     rl != nullptr && frt.kind == lang::BaseTypeKind::kReal) {
            f_init = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
          } else if (hk == ir::HvlKind::kNone) {
            if (auto cv = EvalStaticLogic(*f.init, 0); cv.has_value()) {
              f_init = cv->Resize(frt.width, frt.is_signed);
            }
          }
        }
        const auto fidx = static_cast<uint32_t>(def.fields.size());
        def.field_index.emplace(f.name, fidx);
        if (!frt.struct_fields.empty()) {
          if (def.id.Index() >= class_field_types_.size()) {
            class_field_types_.resize(design_.classes.size());
          }
          class_field_types_[def.id.Index()].insert_or_assign(f.name, frt);
        }
        const std::optional<uint32_t> feid =
            (!is_array && hk == ir::HvlKind::kNone) ? RegisterEnumType(frt) : std::nullopt;
        std::vector<uint32_t> embedded_offs;
        for (const lang::ResolvedStructField& sf : frt.struct_fields) {
          if (sf.width == 64u && !sf.is_real && !sf.is_void) {
            embedded_offs.push_back(sf.lsb_offset);
          }
        }
        auto elem_kind = LookupInnerElemHvlKind(f.type, f.unpacked_dims, std::nullopt);
        // Other object arrays keep their concrete class_id for typed element assignments.
        if (elem_kind == ir::HvlKind::kNone && f_udims.size() == 1u &&
            ClassifyHvlKind(frt, {}) == ir::HvlKind::kProcess) {
          elem_kind = ir::HvlKind::kProcess;
        }
        def.fields.push_back(ir::ClassFieldMeta{
            .name = f.name,
            .field_index = fidx,
            .width = (is_array || hk != ir::HvlKind::kNone) ? 64u : frt.width,
            .is_signed = (is_array || hk != ir::HvlKind::kNone) ? false : frt.is_signed,
            .four_state = frt.four_state,
            .is_real =
                (frt.kind == lang::BaseTypeKind::kReal) && !is_array && hk == ir::HvlKind::kNone,
            .hvl_kind = hk,
            .class_id = fcid,
            .enum_id = feid,
            .rand_qual = rqual,
            .is_array = is_array,
            .is_dynamic_array = is_dyn_array,
            .queue_capacity = QueueCapacity(f_udims, 0),
            .elem_queue_capacity = InnerQueueCapacity(f.type, f.unpacked_dims, std::nullopt),
            .fixed_array_size = fixed_arr_sz,
            .fixed_array_lo = fixed_arr_lo,
            .fixed_array_descending = fixed_arr_desc,
            .elem_width = frt.width,
            .elem_signed = frt.is_signed,
            .hvl_key_is_string = key_is_str,
            .hvl_key_class_id = key_cid,
            .hvl_key_enum_id = key_eid,
            .hvl_elem_is_string = elem_is_str,
            .hvl_elem_kind = elem_kind,
            .is_local = f.is_local,
            .is_protected = f.is_protected,
            .is_const = f.is_const,
            .has_const_init = f.is_const && (f.init != nullptr),
            .owner_class = design_.classes[ci].id,
            .init_val = std::move(f_init),
            .init_str = std::move(f_init_str),
            .init_new = f_init_new,
            .embedded_handle_offsets = std::move(embedded_offs),
        });
      }
    }
    current_class_ = ClassId::Invalid();
  }

  // 3. Collect out-of-block constraints (`constraint Cls::name { ... }`) & build
  // ConstraintClassIR.
  BuildAllConstraintClassIrs();
}

Logic4 Lowerer::PackStringLiteralToLogic4(std::string_view text, uint32_t width, bool is_signed) {
  const uint32_t w = std::max<uint32_t>(1u, width);
  Logic4 out = Logic4::Zero(w, is_signed);
  // IEEE 1800-2023 §5.9: String literals pack into integral vectors as MSB-first 8-bit ASCII
  // bytes, right-aligned (last character at bits [7:0]), zero-padded or truncated on the MSB.
  const size_t n = text.size();
  for (size_t idx = 0; idx < n; ++idx) {
    const auto byte_val = static_cast<uint8_t>(text[n - 1u - idx]);
    const uint32_t bit_base = static_cast<uint32_t>(idx * 8u);
    if (bit_base >= w) {
      break;
    }
    for (uint32_t b = 0; b < 8u && (bit_base + b) < w; ++b) {
      if (((byte_val >> b) & 1u) != 0u) {
        out.SetBit(bit_base + b, Bit4::kOne);
      }
    }
  }
  return out;
}

void Lowerer::BindDefaultClassParams(ClassId cid, const lang::ClassDecl& cls) {
  const ClassId saved = current_class_;
  current_class_ = cid;
  ClassParamEnv& penv = class_param_envs_[cid.Index()];
  for (const lang::ParamDecl& p : cls.params) {
    if (p.is_type_param) {
      penv.type_params.insert_or_assign(p.name, ResolveAstTypeQuick(p.type, std::nullopt));
    } else if (p.default_value != nullptr) {
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&p.default_value->node);
          sl != nullptr) {
        const bool is_explicit_integral =
            p.type.kind == lang::BaseTypeKind::kByte || p.type.kind == lang::BaseTypeKind::kBit ||
            p.type.kind == lang::BaseTypeKind::kInt ||
            p.type.kind == lang::BaseTypeKind::kInteger ||
            p.type.kind == lang::BaseTypeKind::kShortint ||
            p.type.kind == lang::BaseTypeKind::kLongint ||
            (p.type.kind == lang::BaseTypeKind::kLogic && !p.type.packed_dims.empty());
        if (is_explicit_integral) {
          const lang::ResolvedType prt = ResolveAstTypeQuick(p.type, std::nullopt);
          penv.val_params.insert_or_assign(
              p.name, PackStringLiteralToLogic4(sl->value, prt.width, prt.is_signed));
        } else {
          penv.str_params.insert_or_assign(p.name, sl->value);
        }
      } else if (auto cv = EvalStaticLogic(*p.default_value, 0); cv.has_value()) {
        penv.val_params.insert_or_assign(p.name, *cv);
      }
    }
  }
  current_class_ = saved;
}

std::optional<uint32_t> Lowerer::RegisterEnumType(const lang::ResolvedType& rt) {
  if (rt.enum_members.empty()) {
    return std::nullopt;
  }
  std::string key = rt.type_name + "|";
  for (const auto& [mname, mval] : rt.enum_members) {
    key += mname + "=" + mval.FormatCompactSv() + ";";
  }
  if (const auto it = enum_by_key_.find(key); it != enum_by_key_.end()) {
    return it->second;
  }
  const auto eid = static_cast<uint32_t>(design_.enums.size());
  design_.enums.push_back(ir::SimEnumDef{
      .id = eid,
      .name = rt.type_name,
      .width = rt.width,
      .is_signed = rt.is_signed,
      .members = rt.enum_members,
  });
  enum_by_key_.emplace(std::move(key), eid);
  return eid;
}

uint32_t Lowerer::AddLocalSlot(LocalFrameBuilder& fb, std::string name,
                               const lang::ResolvedType& rt, Logic4 init,
                               const std::vector<lang::RangeDim>& unpacked_dims,
                               std::optional<size_t> sidx) {
  ir::HvlKind hk = ClassifyHvlKind(rt, {}, sidx);
  bool key_is_str = false;
  ClassId key_cid = ClassId::Invalid();
  std::optional<uint32_t> key_eid;
  const bool elem_is_str = (rt.kind == lang::BaseTypeKind::kString);
  uint32_t fixed_arr_sz = 0;
  int64_t fixed_arr_lo = 0;
  bool fixed_arr_desc = false;
  if (!unpacked_dims.empty()) {
    const lang::RangeDim& ud = unpacked_dims[0];
    if (ud.kind == lang::RangeDim::Kind::kQueue) {
      hk = ir::HvlKind::kQueue;
    } else if (ud.kind == lang::RangeDim::Kind::kDynamic) {
      hk = ir::HvlKind::kDynArray;
    } else if (const auto aki = TryResolveAssocKeyDim(ud); aki.has_value()) {
      hk = ir::HvlKind::kAssocArray;
      key_is_str = aki->is_string;
      key_cid = aki->key_class_id;
      key_eid = aki->key_enum_id;
    } else {
      hk = ir::HvlKind::kDynArray;
      const size_t eval_sc = sidx.value_or(0);
      if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
        const auto sz = EvalStaticI64(*ud.msb, eval_sc).value_or(1);
        fixed_arr_sz = static_cast<uint32_t>(std::max<int64_t>(0, sz));
      } else if (ud.msb != nullptr && ud.lsb != nullptr) {
        const int64_t hi = EvalStaticI64(*ud.msb, eval_sc).value_or(0);
        const int64_t lo = EvalStaticI64(*ud.lsb, eval_sc).value_or(0);
        fixed_arr_sz = static_cast<uint32_t>(std::abs(hi - lo) + 1);
        fixed_arr_lo = std::min(hi, lo);
        fixed_arr_desc = (hi > lo);
      }
    }
  }
  ClassId cid = ClassId::Invalid();
  std::optional<uint32_t> cgid;
  if (hk == ir::HvlKind::kClassObject ||
      ((hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
        hk == ir::HvlKind::kAssocArray) &&
       rt.kind == lang::BaseTypeKind::kNamed)) {
    if (const auto cit = LookupClassByName(rt.type_name, sidx); cit.has_value()) {
      cid = *cit;
    }
  } else if (hk == ir::HvlKind::kCovergroup) {
    if (const auto git = design_.covergroup_by_name.find(rt.type_name);
        git != design_.covergroup_by_name.end()) {
      cgid = git->second;
    }
  }
  const std::optional<uint32_t> eid = RegisterEnumType(rt);
  const uint32_t slot = fb.AddSlot(std::move(name), rt, std::move(init), hk, cid, eid, cgid);
  ir::LocalSlotMeta& meta = (*fb.slots)[slot];
  meta.hvl_elem_width = rt.width;
  meta.hvl_elem_signed = rt.is_signed;
  meta.hvl_elem_four_state = rt.four_state;
  meta.hvl_key_is_string = key_is_str;
  meta.hvl_key_class_id = key_cid;
  meta.hvl_key_enum_id = key_eid;
  meta.hvl_elem_is_string = elem_is_str;
  meta.hvl_elem_is_real = (rt.kind == lang::BaseTypeKind::kReal) && !unpacked_dims.empty();
  meta.is_real = (rt.kind == lang::BaseTypeKind::kReal) && unpacked_dims.empty();
  meta.queue_capacity = QueueCapacity(unpacked_dims, sidx.value_or(0));
  meta.fixed_array_size = fixed_arr_sz;
  meta.fixed_array_lo = fixed_arr_lo;
  meta.fixed_array_descending = fixed_arr_desc;
  for (const lang::ResolvedStructField& sf : rt.struct_fields) {
    if (sf.width == 64u && !sf.is_real && !sf.is_void) {
      meta.embedded_handle_offsets.push_back(sf.lsb_offset);
    }
  }
  return slot;
}

ir::HvlKind Lowerer::ClassifyHvlKind(const lang::ResolvedType& rt,
                                     const std::vector<lang::ResolvedUnpackedDim>& udims,
                                     std::optional<size_t> sidx) const {
  if (!udims.empty()) {
    if (udims[0].kind == lang::RangeDim::Kind::kQueue)
      return ir::HvlKind::kQueue;
    if (udims[0].kind == lang::RangeDim::Kind::kDynamic)
      return ir::HvlKind::kDynArray;
    if (udims[0].kind == lang::RangeDim::Kind::kAssociative)
      return ir::HvlKind::kAssocArray;
  }
  if (rt.kind == lang::BaseTypeKind::kEvent)
    return ir::HvlKind::kEvent;
  if (rt.kind == lang::BaseTypeKind::kString)
    return ir::HvlKind::kString;
  if (rt.kind == lang::BaseTypeKind::kVirtualInterface)
    return ir::HvlKind::kVirtualInterface;
  if (rt.kind == lang::BaseTypeKind::kNamed) {
    if (rt.type_name == "semaphore" || rt.type_name == "std::semaphore")
      return ir::HvlKind::kSemaphore;
    if (rt.type_name == "mailbox" || rt.type_name == "std::mailbox" ||
        rt.type_name.starts_with("mailbox#(") || rt.type_name.starts_with("std::mailbox#("))
      return ir::HvlKind::kMailbox;
    if (rt.type_name == "process" || rt.type_name == "std::process")
      return ir::HvlKind::kProcess;
    if (LookupClassByName(rt.type_name, sidx).has_value())
      return ir::HvlKind::kClassObject;
    if (design_.covergroup_by_name.contains(rt.type_name))
      return ir::HvlKind::kCovergroup;
  }
  return ir::HvlKind::kNone;
}

uint64_t Lowerer::ParseClockingSkewText(std::string_view text) {
  if (text.empty()) {
    return 0;
  }
  if (!text.empty() && text.front() == '#') {
    text.remove_prefix(1);
  }
  if (text == "1step" || text == "0") {
    return 0;
  }
  return std::strtoull(std::string(text).c_str(), nullptr, 10);
}

void Lowerer::RegisterAllClockingBlocks() {
  for (const ScopeContext& ctx : scopes_) {
    const lang::ElaboratedInstance& elab = *ctx.elab;
    for (const lang::ClockingDecl* cb : elab.clockings) {
      ir::SimClockingBlock ir_cb;
      ir_cb.name = cb->name;
      ir_cb.owner_scope = ctx.scope_id;
      if (!cb->event.terms.empty()) {
        const auto& term = cb->event.terms[0];
        if (term.edge == lang::EdgeKind::kNegedge) {
          ir_cb.clock_edge = ir::IrEdge::kNegedge;
        } else if (term.edge == lang::EdgeKind::kEdge) {
          ir_cb.clock_edge = ir::IrEdge::kEdge;
        } else {
          ir_cb.clock_edge = ir::IrEdge::kPosedge;
        }
        if (const auto* cid = std::get_if<lang::IdentExpr>(&term.expr->node); cid != nullptr) {
          if (const auto sit = ctx.signals.find(cid->name); sit != ctx.signals.end()) {
            ir_cb.clock_sig = sit->second;
          }
        }
      }
      ir_cb.input_skew = ParseClockingSkewText(cb->default_input_skew);
      ir_cb.output_skew = ParseClockingSkewText(cb->default_output_skew);
      for (const lang::ClockingSignalDecl& csig : cb->signals) {
        if (const auto sit = ctx.signals.find(csig.name); sit != ctx.signals.end()) {
          ir_cb.signals.emplace(csig.name, sit->second);
          const bool has_explicit = !csig.skew_text.empty();
          if (csig.dir == lang::PortDir::kInput || csig.dir == lang::PortDir::kInout) {
            ir_cb.input_skews[csig.name] =
                has_explicit ? ParseClockingSkewText(csig.skew_text) : ir_cb.input_skew;
          }
          if (csig.dir == lang::PortDir::kOutput || csig.dir == lang::PortDir::kInout) {
            ir_cb.output_skews[csig.name] =
                has_explicit ? ParseClockingSkewText(csig.skew_text) : ir_cb.output_skew;
          }
        }
      }
      design_.clockings.push_back(std::move(ir_cb));
    }
  }
}

Status Lowerer::RegisterAllSubprogramSignatures() {
  // Index out-of-block `ClassName::method` definitions across `$unit`, packages, and modules.
  struct OutOfBlockDef {
    const lang::SubprogramDecl* decl = nullptr;
    std::optional<size_t> scope_idx;
    std::string pkg_name;
  };
  std::unordered_map<std::string, OutOfBlockDef> extern_defs;
  auto index_out_of_block = [&](const lang::SubprogramDecl* sub, std::optional<size_t> sidx,
                                const std::string& pname) {
    if (sub != nullptr && sub->name.find("::") != std::string::npos) {
      extern_defs.insert_or_assign(
          sub->name, OutOfBlockDef{.decl = sub, .scope_idx = sidx, .pkg_name = pname});
    }
  };
  for (const auto& [uname, usub] : elab_.unit_subprograms) {
    (void)uname;
    index_out_of_block(usub, std::nullopt, {});
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
        index_out_of_block(sub, std::nullopt, pname);
      }
    }
  }
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    for (const lang::SubprogramDecl* sub : scopes_[sidx].elab->subprograms) {
      index_out_of_block(sub, sidx, {});
    }
  }

  // 0. Class methods (register own methods first, then compose vtables root -> derived so
  // specialized base classes appended later in `design_.classes` inherit properly!).
  std::vector<std::unordered_map<std::string, uint32_t>> own_vtable(design_.classes.size());
  std::vector<std::unordered_map<std::string, uint32_t>> own_static(design_.classes.size());
  std::vector<std::unordered_map<std::string, ir::ClassMemberAccess>> own_method_acc(
      design_.classes.size());
  std::vector<std::unordered_map<std::string, ir::ClassMemberAccess>> own_static_acc(
      design_.classes.size());
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    ir::SimClassDef& cdef = design_.classes[ci];
    const lang::ClassDecl* cast = class_ast_by_id_[ci];
    current_class_ = cdef.id;
    for (const lang::SubprogramDecl& m : cast->methods) {
      const ir::ClassMemberAccess macc{
          .is_local = m.is_local, .is_protected = m.is_protected, .owner_class = cdef.id};
      if (m.name != "new") {
        own_method_acc[ci].insert_or_assign(m.name, macc);
        if (m.is_static) {
          own_static_acc[ci].insert_or_assign(m.name, macc);
        }
      }
      const lang::SubprogramDecl* impl_decl = &m;
      std::optional<size_t> impl_scope = std::nullopt;
      if (ci < class_owner_inst_by_id_.size() && class_owner_inst_by_id_[ci] != nullptr) {
        if (const auto sit = scope_by_elab_.find(class_owner_inst_by_id_[ci]);
            sit != scope_by_elab_.end()) {
          impl_scope = sit->second;
        }
      }
      std::string impl_pkg = (ci < class_pkg_by_id_.size()) ? class_pkg_by_id_[ci] : std::string{};
      if (m.is_extern || (cast->is_interface_class && m.body.empty())) {
        if (m.is_pure || (cast->is_interface_class && m.body.empty())) {
          const uint32_t stub_id = RegisterSubprogramStub(cdef.name + "::" + m.name, impl_scope, m);
          if (m.name != "new") {
            own_vtable[ci].insert_or_assign(m.name, stub_id);
          }
          continue;
        }
        const std::string oob_key = cast->name + "::" + m.name;
        const lang::SubprogramDecl* matched_oob = nullptr;
        if (impl_scope.has_value()) {
          for (const lang::SubprogramDecl* sub : scopes_[*impl_scope].elab->subprograms) {
            if (sub != nullptr && sub->name == oob_key) {
              matched_oob = sub;
              break;
            }
          }
        }
        if (matched_oob != nullptr) {
          impl_decl = matched_oob;
        } else {
          const auto oit = extern_defs.find(oob_key);
          if (oit == extern_defs.end()) {
            continue;
          }
          impl_decl = oit->second.decl;
          impl_scope = oit->second.scope_idx;
          impl_pkg = oit->second.pkg_name;
        }
      }
      if (m.name == "new" && m.has_default_ctor_arg && m.body.empty()) {
        continue;
      }
      const uint32_t id = RegisterSubprogramStub(cdef.name + "::" + m.name, impl_scope, *impl_decl);
      if (m.name == "new") {
        cdef.constructor_id = id;
      } else {
        own_vtable[ci].insert_or_assign(m.name, id);
        if (m.is_static) {
          own_static[ci].insert_or_assign(m.name, id);
        }
      }
      pending_subprograms_.push_back(PendingSubprogram{
          .id = id,
          .scope_idx = impl_scope,
          .pkg_name = impl_pkg,
          .owner_class = cdef.id,
          .decl = impl_decl,
      });
    }
    current_class_ = ClassId::Invalid();
  }
  for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
    std::vector<size_t> chain;
    size_t cur = ci;
    for (size_t guard = 0; guard < 32u; ++guard) {
      chain.push_back(cur);
      if (!design_.classes[cur].base_class.IsValid()) {
        break;
      }
      cur = design_.classes[cur].base_class.Index();
    }
    std::ranges::reverse(chain);
    ir::SimClassDef& cdef = design_.classes[ci];
    for (size_t ancestor : chain) {
      for (const auto& [mname, mid] : own_vtable[ancestor]) {
        cdef.vtable.insert_or_assign(mname, mid);
      }
      for (const auto& [mname, mid] : own_static[ancestor]) {
        cdef.static_methods.insert_or_assign(mname, mid);
      }
      for (const auto& [mname, macc] : own_method_acc[ancestor]) {
        cdef.method_access.insert_or_assign(mname, macc);
      }
      for (const auto& [mname, macc] : own_static_acc[ancestor]) {
        cdef.static_method_access.insert_or_assign(mname, macc);
      }
    }
    if (!cdef.constructor_id.has_value() && class_ast_by_id_[ci] != nullptr) {
      for (const lang::SubprogramDecl& m : class_ast_by_id_[ci]->methods) {
        if (m.name == "new" && m.has_default_ctor_arg && m.body.empty()) {
          for (size_t ancestor : chain) {
            if (ancestor != ci && design_.classes[ancestor].constructor_id.has_value()) {
              cdef.constructor_id = design_.classes[ancestor].constructor_id;
            }
          }
          break;
        }
      }
    }
  }
  SynthesizeDefaultConstructors();
  SVPP_RETURN_IF_ERROR(ValidateClassHierarchy());

  // 1. Package subprograms (skipping out-of-block `Class::method` already bound above).
  for (const auto& [pname, pdecl] : elab_.packages) {
    current_pkg_ctx_ = pname;
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
        if (sub->name.find("::") != std::string::npos) {
          continue;
        }
        const uint32_t id = RegisterSubprogramStub(pname + "::" + sub->name, std::nullopt, *sub);
        pkg_subprograms_[pname].emplace(sub->name, id);
        pending_subprograms_.push_back(
            PendingSubprogram{.id = id, .scope_idx = std::nullopt, .pkg_name = pname, .decl = sub});
      }
    }
  }
  current_pkg_ctx_.clear();

  // 1b. Import `$unit`-level `import pkg::*;` subprograms into `unit_subprograms_`.
  for (const lang::ImportDecl& imp : elab_.unit_imports) {
    if (const auto pit = pkg_subprograms_.find(imp.package_name); pit != pkg_subprograms_.end()) {
      if (imp.symbol_name == "*") {
        for (const auto& [fn, id] : pit->second) {
          unit_subprograms_.insert_or_assign(fn, id);
        }
      } else if (const auto fit = pit->second.find(imp.symbol_name); fit != pit->second.end()) {
        unit_subprograms_.insert_or_assign(fit->first, fit->second);
      }
    }
  }

  // 1c. Register `$unit`-level functions/tasks (skipping out-of-block `Class::method`).
  for (const auto& [uname, usub] : elab_.unit_subprograms) {
    if (usub == nullptr || uname.find("::") != std::string::npos) {
      continue;
    }
    const uint32_t id = RegisterSubprogramStub("$unit::" + uname, std::nullopt, *usub);
    unit_subprograms_.insert_or_assign(uname, id);
    pending_subprograms_.push_back(
        PendingSubprogram{.id = id, .scope_idx = std::nullopt, .pkg_name = {}, .decl = usub});
  }

  // 2. Instance subprograms & package imports into each scope.
  for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
    ScopeContext& ctx = scopes_[sidx];
    // Bind imported package functions/tasks into scope.
    for (const lang::ModuleItem& item : ctx.elab->decl->items) {
      if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node); imp != nullptr) {
        if (const auto pit = pkg_subprograms_.find(imp->package_name);
            pit != pkg_subprograms_.end()) {
          if (imp->symbol_name == "*") {
            for (const auto& [fn, id] : pit->second) {
              ctx.subprograms.insert_or_assign(fn, id);
            }
          } else if (const auto fit = pit->second.find(imp->symbol_name);
                     fit != pit->second.end()) {
            ctx.subprograms.insert_or_assign(fit->first, fit->second);
          }
        }
      }
    }
    // Register local module functions/tasks (skipping out-of-block `Class::method`).
    for (const lang::SubprogramDecl* sub : ctx.elab->subprograms) {
      if (sub->name.find("::") != std::string::npos) {
        continue;
      }
      const std::string fpath = ctx.elab->full_path + "." + sub->name;
      const uint32_t id = RegisterSubprogramStub(fpath, sidx, *sub);
      ctx.subprograms.insert_or_assign(sub->name, id);
      design_.scopes[ctx.scope_id.Index()].subprograms.insert_or_assign(sub->name, id);
      pending_subprograms_.push_back(
          PendingSubprogram{.id = id, .scope_idx = sidx, .pkg_name = {}, .decl = sub});
    }
    // Register local module DPI-C imports (`import "DPI-C" ...`).
    for (const lang::DpiImportDecl* dpi : ctx.elab->dpi_decls) {
      if (!dpi->is_export) {
        const std::string fpath = ctx.elab->full_path + "." + dpi->sv_name;
        const uint32_t id = RegisterDpiImportStub(fpath, sidx, *dpi);
        ctx.subprograms.insert_or_assign(dpi->sv_name, id);
      }
    }
  }

  // 3. `$unit` & package DPI-C imports.
  for (const auto& [pname, pdecl] : elab_.packages) {
    for (const lang::ModuleItem& item : pdecl->items) {
      if (const auto* dpi = std::get_if<lang::DpiImportDecl>(&item.node);
          dpi != nullptr && !dpi->is_export) {
        const uint32_t id = RegisterDpiImportStub(pname + "::" + dpi->sv_name, std::nullopt, *dpi);
        pkg_subprograms_[pname].insert_or_assign(dpi->sv_name, id);
      }
    }
  }
  for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls) {
    if (dpi != nullptr && !dpi->is_export) {
      const uint32_t id = RegisterDpiImportStub(sv_name, std::nullopt, *dpi);
      unit_subprograms_.insert_or_assign(sv_name, id);
    }
  }

  // 4. Resolve `export "DPI-C"` declarations to their lowered SV subprogram IDs.
  for (ScopeContext& ctx : scopes_) {
    for (const lang::DpiImportDecl* dpi : ctx.elab->dpi_decls) {
      if (dpi->is_export) {
        if (const auto fit = ctx.subprograms.find(dpi->sv_name); fit != ctx.subprograms.end()) {
          design_.dpi_exports.push_back(ir::SimDpiExport{
              .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
              .sv_name = dpi->sv_name,
              .subprogram_id = fit->second,
              .scope = ctx.scope_id,
          });
        }
      }
    }
  }
  for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls) {
    if (dpi != nullptr && dpi->is_export) {
      if (const auto fit = unit_subprograms_.find(sv_name); fit != unit_subprograms_.end()) {
        design_.dpi_exports.push_back(ir::SimDpiExport{
            .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
            .sv_name = dpi->sv_name,
            .subprogram_id = fit->second,
            .scope = ScopeId::Invalid(),
        });
      }
    }
  }
  return OkStatus();
}

ir::DpiTypeKind Lowerer::ClassifyDpiType(const lang::DataType& dt, const lang::ResolvedType& rt) {
  switch (dt.kind) {
    case lang::BaseTypeKind::kVoid:
      return ir::DpiTypeKind::kVoid;
    case lang::BaseTypeKind::kString:
      return ir::DpiTypeKind::kString;
    case lang::BaseTypeKind::kChandle:
      return ir::DpiTypeKind::kChandle;
    case lang::BaseTypeKind::kLongint:
      return ir::DpiTypeKind::kInt64;
    case lang::BaseTypeKind::kReal:
      return (dt.is_shortreal || rt.is_shortreal) ? ir::DpiTypeKind::kShortReal
                                                  : ir::DpiTypeKind::kReal;
    case lang::BaseTypeKind::kInt:
    case lang::BaseTypeKind::kShortint:
    case lang::BaseTypeKind::kByte:
      return dt.explicit_unsigned ? ir::DpiTypeKind::kUint32 : ir::DpiTypeKind::kInt32;
    case lang::BaseTypeKind::kBit:
      return dt.packed_dims.empty() ? ir::DpiTypeKind::kBitScalar : ir::DpiTypeKind::kBitVec;
    case lang::BaseTypeKind::kLogic:
      return dt.packed_dims.empty() ? ir::DpiTypeKind::kLogicScalar : ir::DpiTypeKind::kLogicVec;
    case lang::BaseTypeKind::kInteger:
    case lang::BaseTypeKind::kTime:
      return ir::DpiTypeKind::kLogicVec;
    case lang::BaseTypeKind::kStructPacked:
      return rt.four_state ? ir::DpiTypeKind::kLogicVec : ir::DpiTypeKind::kBitVec;
    default:
      if (rt.four_state) {
        return ir::DpiTypeKind::kLogicVec;
      }
      if (!rt.struct_fields.empty() || !dt.packed_dims.empty() || rt.width > 32u) {
        return ir::DpiTypeKind::kBitVec;
      }
      return ir::DpiTypeKind::kInt32;
  }
}

uint32_t Lowerer::RegisterDpiImportStub(std::string full_path, std::optional<size_t> scope_idx,
                                        const lang::DpiImportDecl& dpi) {
  const auto id = static_cast<uint32_t>(design_.subprograms.size());
  ir::SimSubprogram ir_sub;
  ir_sub.id = id;
  ir_sub.full_path = std::move(full_path);
  ir_sub.is_task = dpi.is_task;
  ir_sub.is_automatic = true;
  ir_sub.is_dpi_import = true;
  ir_sub.dpi_is_context = dpi.is_context;
  ir_sub.dpi_c_name = dpi.c_name.empty() ? dpi.sv_name : dpi.c_name;
  ir_sub.dpi_scope = scope_idx.has_value() ? scopes_[*scope_idx].scope_id : ScopeId::Invalid();
  ir_sub.owner_scope = ir_sub.dpi_scope;
  ir_sub.loc = dpi.loc;

  if (!dpi.is_task && dpi.return_type.kind != lang::BaseTypeKind::kVoid) {
    ir_sub.returns_void = false;
    const lang::ResolvedType rt = ResolveAstTypeQuick(dpi.return_type, scope_idx);
    ir_sub.return_width = rt.width;
    ir_sub.return_signed = rt.is_signed;
    ir_sub.return_four_state = rt.four_state;
    ir_sub.return_is_real = (rt.kind == lang::BaseTypeKind::kReal);
    ir_sub.return_is_shortreal = (dpi.return_type.is_shortreal || rt.is_shortreal);
    ir_sub.return_dpi_type = ClassifyDpiType(dpi.return_type, rt);
  } else {
    ir_sub.returns_void = true;
    ir_sub.return_dpi_type = ir::DpiTypeKind::kVoid;
  }

  uint32_t slot = 0;
  for (const lang::SubprogramArg& arg : dpi.args) {
    const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
    ir::ArgDir ad = ir::ArgDir::kInput;
    if (arg.dir == lang::PortDir::kOutput) {
      ad = ir::ArgDir::kOutput;
    } else if (arg.dir == lang::PortDir::kInout) {
      ad = ir::ArgDir::kInout;
    } else if (arg.dir == lang::PortDir::kRef) {
      ad = ir::ArgDir::kRef;
    }
    ir_sub.args.push_back(ir::SubprogramArgMeta{
        .name = arg.name,
        .dir = ad,
        .local_slot = slot++,
        .width = art.width,
        .is_signed = art.is_signed,
        .four_state = art.four_state,
        .is_real = (art.kind == lang::BaseTypeKind::kReal),
        .is_shortreal = (arg.type.is_shortreal || art.is_shortreal),
        .is_open_array = !arg.unpacked_dims.empty(),
        .dpi_type = ClassifyDpiType(arg.type, art),
    });
  }

  design_.subprograms.push_back(std::move(ir_sub));
  return id;
}

uint32_t Lowerer::RegisterSubprogramStub(std::string full_path, std::optional<size_t> scope_idx,
                                         const lang::SubprogramDecl& sub) {
  const auto id = static_cast<uint32_t>(design_.subprograms.size());
  ir::SimSubprogram ir_sub;
  ir_sub.id = id;
  ir_sub.full_path = std::move(full_path);
  ir_sub.is_task = sub.is_task;
  ir_sub.is_automatic = sub.is_automatic;
  ir_sub.owner_scope = scope_idx.has_value() ? scopes_[*scope_idx].scope_id : ScopeId::Invalid();
  ir_sub.loc = sub.loc;

  if (!sub.is_task && sub.return_type.kind != lang::BaseTypeKind::kVoid) {
    ir_sub.returns_void = false;
    const lang::ResolvedType rt = ResolveAstTypeQuick(sub.return_type, scope_idx);
    ir_sub.return_width = rt.width;
    ir_sub.return_signed = rt.is_signed;
    ir_sub.return_four_state = rt.four_state;
    ir_sub.return_is_real = (rt.kind == lang::BaseTypeKind::kReal);
    ir_sub.return_is_shortreal = (sub.return_type.is_shortreal || rt.is_shortreal);
    ir_sub.return_dpi_type = ClassifyDpiType(sub.return_type, rt);
  } else {
    ir_sub.returns_void = true;
  }

  // Pre-populate argument directions & widths so forward calls in `LowerAllSubprogramBodies`
  // know which arguments are `output`/`inout`/`ref` before the callee's body is lowered!
  for (const lang::SubprogramArg& arg : sub.args) {
    const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
    ir::ArgDir ad = ir::ArgDir::kInput;
    if (arg.dir == lang::PortDir::kOutput) {
      ad = ir::ArgDir::kOutput;
    } else if (arg.dir == lang::PortDir::kInout) {
      ad = ir::ArgDir::kInout;
    } else if (arg.dir == lang::PortDir::kRef) {
      ad = ir::ArgDir::kRef;
    }
    ir_sub.args.push_back(ir::SubprogramArgMeta{
        .name = arg.name,
        .dir = ad,
        .is_const = arg.is_const,
        .local_slot = 0,
        .width = art.width,
        .is_signed = art.is_signed,
        .four_state = art.four_state,
        .is_real = (arg.type.kind == lang::BaseTypeKind::kReal),
    });
  }

  design_.subprograms.push_back(std::move(ir_sub));
  return id;
}

Status Lowerer::LowerAllSubprogramBodies() {
  for (const PendingSubprogram& ps : pending_subprograms_) {
    ir::SimSubprogram& ir_sub = design_.subprograms[ps.id];
    AssignSubprogramTimescale(ir_sub, ps.scope_idx, ps.pkg_name);
    const lang::SubprogramDecl& sub = *ps.decl;
    ir_sub.args.clear();

    LocalFrameBuilder fb;
    fb.slots = &ir_sub.locals;
    fb.subprogram = &sub;
    current_class_ = ps.owner_class;
    struct ScopedPkgGuard {
      std::string& dst;
      std::string prev;
      ScopedPkgGuard(std::string& d, std::string next) : dst(d), prev(std::move(d)) {
        dst = std::move(next);
      }
      ~ScopedPkgGuard() { dst = std::move(prev); }
    };
    const ScopedPkgGuard pkg_guard(current_pkg_ctx_, ps.pkg_name);
    auto saved_typedefs = block_typedefs_;
    for (const lang::TypedefDecl& td : sub.local_typedefs) {
      if (!td.name.empty()) {
        block_typedefs_.insert_or_assign(td.name, ResolveDataTypeFull(td.type, ps.scope_idx));
      }
    }
    current_return_type_.reset();

    // Slot 0: implicit function-name return variable (IEEE 1800 §13.4.1).
    if (!ir_sub.returns_void) {
      const lang::ResolvedType ret_rt = ResolveDataTypeFull(sub.return_type, ps.scope_idx);
      current_return_type_ = ret_rt;
      const std::string ret_name = [&]() {
        const size_t pos = sub.name.rfind("::");
        return (pos != std::string::npos) ? sub.name.substr(pos + 2u) : sub.name;
      }();
      ir_sub.return_is_shortreal = (sub.return_type.is_shortreal || ret_rt.is_shortreal);
      ir_sub.return_dpi_type = ClassifyDpiType(sub.return_type, ret_rt);
      ir_sub.return_slot =
          AddLocalSlot(fb, ret_name, ret_rt, DefaultInitForType(ret_rt), {}, ps.scope_idx);
      if (ret_rt.kind == lang::BaseTypeKind::kReal) {
        (*fb.slots)[ir_sub.return_slot].is_real = true;
      }
    }

    // Arguments.
    for (const lang::SubprogramArg& arg : sub.args) {
      const lang::ResolvedType art = ResolveDataTypeFull(arg.type, ps.scope_idx);
      Logic4 arg_init = DefaultInitForType(art);
      std::string arg_init_str;
      if (arg.default_value != nullptr) {
        if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&arg.default_value->node);
            sl != nullptr) {
          if (art.kind == lang::BaseTypeKind::kString) {
            arg_init_str = sl->value;
          } else {
            // IEEE 1800-2023 §5.9 / §13.5.3: Integral default argument initialized from a string
            // literal (e.g., `byte separator = "."`) packs MSB-first ASCII bytes into `arg_init`.
            arg_init = PackStringLiteralToLogic4(sl->value, art.width, art.is_signed);
          }
        } else if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&arg.default_value->node);
                   rl != nullptr) {
          arg_init = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
        } else if (auto cv = EvalStaticLogic(*arg.default_value, ps.scope_idx.value_or(0));
                   cv.has_value()) {
          arg_init = cv->Resize(art.width, art.is_signed);
        }
      }
      const auto& eff_udims = *EffectiveUnpackedDims(arg.type, &arg.unpacked_dims, ps.scope_idx);
      const uint32_t slot =
          AddLocalSlot(fb, arg.name, art, std::move(arg_init), eff_udims, ps.scope_idx);
      (*fb.slots)[slot].hvl_elem_kind =
          LookupInnerElemHvlKind(arg.type, arg.unpacked_dims, ps.scope_idx);
      if (arg.dir == lang::PortDir::kRef && arg.is_const) {
        fb.const_ref_names.insert(arg.name);
      }
      if (arg.dir == lang::PortDir::kRef && !arg.unpacked_dims.empty() &&
          (arg.unpacked_dims[0].kind == lang::RangeDim::Kind::kRange ||
           arg.unpacked_dims[0].kind == lang::RangeDim::Kind::kSize)) {
        (*fb.slots)[slot].hvl_kind = ir::HvlKind::kFixedArrayRef;
        (*fb.slots)[slot].width = 64u;
        (*fb.slots)[slot].hvl_elem_width = art.width;
        (*fb.slots)[slot].hvl_elem_signed = art.is_signed;
      }
      if (!arg_init_str.empty()) {
        (*fb.slots)[slot].init_str = std::move(arg_init_str);
      }
      const bool is_real_arg = (art.kind == lang::BaseTypeKind::kReal) && arg.unpacked_dims.empty();
      if (is_real_arg) {
        (*fb.slots)[slot].is_real = true;
      }
      ir::ArgDir ad = ir::ArgDir::kInput;
      if (arg.dir == lang::PortDir::kOutput)
        ad = ir::ArgDir::kOutput;
      else if (arg.dir == lang::PortDir::kInout)
        ad = ir::ArgDir::kInout;
      else if (arg.dir == lang::PortDir::kRef)
        ad = ir::ArgDir::kRef;
      ir_sub.args.push_back(ir::SubprogramArgMeta{
          .name = arg.name,
          .dir = ad,
          .is_const = arg.is_const,
          .local_slot = slot,
          .width = art.width,
          .is_signed = art.is_signed,
          .four_state = art.four_state,
          .is_real = is_real_arg,
          .is_shortreal = is_real_arg && (arg.type.is_shortreal || art.is_shortreal),
          .is_open_array = !arg.unpacked_dims.empty(),
          .dpi_type = ClassifyDpiType(arg.type, art),
      });
    }

    // Local variable declarations (distinguishing `static` persistent vars from automatic).
    // IEEE 1800-2023 §6.21 & §8.6: Class methods always have automatic local lifetime by default.
    const bool method_is_automatic = sub.is_automatic || ps.owner_class.IsValid();
    for (const lang::VarDecl& lv : sub.local_vars) {
      const lang::ResolvedType lrt = ResolveAstTypeQuick(lv.type, ps.scope_idx);
      const bool has_const_init =
          (lv.init != nullptr) && EvalStaticLogic(*lv.init, ps.scope_idx.value_or(0)).has_value();
      const bool is_static_task_scalar =
          !method_is_automatic && !lv.is_automatic && sub.is_task && lv.init == nullptr &&
          lv.unpacked_dims.empty() && ClassifyHvlKind(lrt, {}, ps.scope_idx) == ir::HvlKind::kNone;
      if (lv.is_static || (!method_is_automatic && !lv.is_automatic && has_const_init) ||
          is_static_task_scalar) {
        // Persistent static variable backed by a hidden `SimSignal` in `StateBuffer`!
        const SignalId ssid = RegisterStaticLocalSignal(
            lv, lrt, sub.name + "." + lv.name, ir_sub.full_path + "." + lv.name, ps.scope_idx);
        fb.static_signals.emplace(lv.name, ssid);
        fb.static_types.emplace(lv.name, lrt);
        if (ps.owner_class.IsValid() && ps.owner_class.Index() < design_.classes.size()) {
          design_.classes[ps.owner_class.Index()].static_fields.emplace(sub.name + "." + lv.name,
                                                                        ssid);
        }
        // IEEE 1800-2023 §6.21: Static local variables with non-constant initializers
        // (e.g., `static uvm_printer_element_proxy proxy = new("proxy");`, strings, queues,
        // or expressions) execute once before any `initial` block.
        if (lv.init != nullptr) {
          const ir::SimSignal& ssig = design_.signals[ssid.Index()];
          const bool folded_const =
              (ssig.hvl_kind == ir::HvlKind::kNone) &&
              ((lrt.kind == lang::BaseTypeKind::kReal &&
                std::holds_alternative<lang::RealLiteralExpr>(lv.init->node)) ||
               (lrt.kind != lang::BaseTypeKind::kReal && has_const_init));
          bool is_unspecialized_template = false;
          if (ps.owner_class.IsValid() && ps.owner_class.Index() < class_ast_by_id_.size()) {
            const lang::ClassDecl* ocls = class_ast_by_id_[ps.owner_class.Index()];
            const ir::SimClassDef& odef = design_.classes[ps.owner_class.Index()];
            is_unspecialized_template =
                (ocls != nullptr) && !ocls->params.empty() && (odef.name == ocls->name);
          }
          if (!folded_const && !is_unspecialized_template) {
            global_inits_.push_back({.decl = &lv,
                                     .signal = ssid,
                                     .pkg_name = ps.pkg_name,
                                     .owner_class = ps.owner_class,
                                     .scope_idx = ps.scope_idx});
          }
        }
      } else {
        const uint32_t slot = AddLocalSlot(
            fb, lv.name, lrt, ComputeStructDefaultInit(&lv.type, lrt, ps.scope_idx, lv.name),
            *EffectiveUnpackedDims(lv.type, &lv.unpacked_dims, ps.scope_idx), ps.scope_idx);
        (*fb.slots)[slot].hvl_elem_kind =
            LookupInnerElemHvlKind(lv.type, lv.unpacked_dims, ps.scope_idx);
        const ir::LocalSlotMeta& lmeta = (*fb.slots)[slot];
        if (lv.init != nullptr) {
          ir::IrLvalue init_lhs{
              .target = ir::LocalLval{.slot = slot,
                                      .width = lmeta.width,
                                      .is_signed = lmeta.is_signed,
                                      .four_state = lmeta.four_state,
                                      .slice = std::nullopt},
              .width = lmeta.width,
              .is_signed = lmeta.is_signed,
              .four_state = lmeta.four_state,
              .is_real = lmeta.is_real,
              .hvl_kind = lmeta.hvl_kind,
              .class_id = lmeta.class_id,
              .enum_id = lmeta.enum_id,
          };
          Result<ir::IrExprPtr> init_res;
          if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node)) {
            init_res =
                LowerNewExpr(*ne, init_lhs, *lv.init, ps.scope_idx, &fb, ps.pkg_name, lv.loc);
          } else if (IsCollectionLiteral(*lv.init, init_lhs.hvl_kind)) {
            init_res =
                LowerCollectionLiteral(*lv.init, init_lhs, ps.scope_idx, &fb, ps.pkg_name, lv.loc);
          } else {
            init_res = LowerExpr(*lv.init, ps.scope_idx, &fb, &lrt, ps.pkg_name);
          }
          if (!init_res.has_value()) {
            if (!Recovering()) {
              return std::unexpected(std::move(init_res).error());
            }
            RecordLowerError(init_res.error());
            continue;
          }
          ir_sub.body.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::AssignIrStmt{.non_blocking = false,
                                       .lhs = std::move(init_lhs),
                                       .rhs = std::move(*init_res),
                                       .intra_delay = nullptr},
              .loc = lv.loc,
          }));
        }
      }
    }

    const bool is_class_ctor =
        ps.owner_class.IsValid() && (sub.name == "new" || sub.name.ends_with("::new"));
    if (is_class_ctor) {
      SVPP_RETURN_IF_ERROR(LowerConstructorBody(ps, fb, ir_sub));
    } else {
      for (const lang::StmtPtr& st : sub.body) {
        current_class_ = ps.owner_class;
        auto st_res = LowerStmt(*st, ps.scope_idx, &fb, ps.pkg_name);
        if (!st_res.has_value()) {
          if (!Recovering()) {
            return std::unexpected(std::move(st_res).error());
          }
          RecordLowerError(st_res.error());
          continue;
        }
        ir_sub.body.push_back(std::move(*st_res));
      }
    }
    current_class_ = ClassId::Invalid();
    current_return_type_.reset();
    block_typedefs_ = std::move(saved_typedefs);
  }
  SVPP_RETURN_IF_ERROR(LowerSynthesizedConstructors());
  return OkStatus();
}

}  // namespace svpp::frontend::detail
