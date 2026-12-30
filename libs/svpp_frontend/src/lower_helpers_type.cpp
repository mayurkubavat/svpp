/**
 * @file lower_helpers_type.cpp
 * @brief Quick AST type resolution, time-literal scaling, static constant evaluation, and AST width
 * inference.
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::frontend::detail {

void Lowerer::BuildPostPass1Indices() {
  std::unordered_set<const lang::CanonicalInstanceBody*> seen_bodies;
  std::unordered_set<const lang::UnitScopeTables*> seen_units;
  for (const ScopeContext& sc : scopes_) {
    if (sc.elab == nullptr) {
      continue;
    }
    const lang::CanonicalInstanceBody* body = &sc.elab->Body();
    if (seen_bodies.insert(body).second) {
      for (const auto& [tname, trt] : body->typedefs) {
        fallback_scope_typedefs_.try_emplace(tname, &trt);
      }
      if (body->unit_scope != nullptr && seen_units.insert(body->unit_scope.get()).second) {
        for (const auto& [tname, trt] : body->unit_scope->typedefs) {
          fallback_scope_typedefs_.try_emplace(tname, &trt);
        }
      }
    }
  }
}

void Lowerer::ApplyPackedDims(lang::ResolvedType& rt, const lang::DataType& dt,
                              std::optional<size_t> sidx) const {
  if (dt.packed_dims.empty()) {
    return;
  }
  const size_t eval_sidx = sidx.value_or(scopes_.size());
  const uint32_t base_w =
      (dt.kind == lang::BaseTypeKind::kLogic || dt.kind == lang::BaseTypeKind::kBit) ? 1u
                                                                                     : rt.width;
  uint64_t packed_mult = base_w;
  int32_t first_msb = 0;
  int32_t first_lsb = 0;
  uint32_t first_span = 1u;
  std::vector<std::pair<int32_t, int32_t>> new_packed_dims;
  new_packed_dims.reserve(dt.packed_dims.size() + rt.packed_dims.size());
  for (size_t i = 0; i < dt.packed_dims.size(); ++i) {
    const lang::RangeDim& d = dt.packed_dims[i];
    if (d.kind == lang::RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
      const auto hi = EvalStaticI64(*d.msb, eval_sidx);
      const auto lo = EvalStaticI64(*d.lsb, eval_sidx);
      if (hi.has_value() && lo.has_value()) {
        const uint64_t diff = (*hi >= *lo)
                                  ? (static_cast<uint64_t>(*hi) - static_cast<uint64_t>(*lo))
                                  : (static_cast<uint64_t>(*lo) - static_cast<uint64_t>(*hi));
        const uint32_t span = (diff == std::numeric_limits<uint64_t>::max())
                                  ? std::numeric_limits<uint32_t>::max()
                                  : static_cast<uint32_t>(std::min<uint64_t>(
                                        diff + 1u, std::numeric_limits<uint32_t>::max()));
        packed_mult = std::min<uint64_t>(packed_mult * span, std::numeric_limits<uint32_t>::max());
        new_packed_dims.emplace_back(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo));
        if (i == 0u) {
          first_msb = static_cast<int32_t>(*hi);
          first_lsb = static_cast<int32_t>(*lo);
          first_span = span;
        }
      }
    } else if (d.kind == lang::RangeDim::Kind::kSize && d.msb != nullptr) {
      if (const auto sz = EvalStaticI64(*d.msb, eval_sidx); sz.has_value()) {
        const auto span = static_cast<uint32_t>(std::max<int64_t>(1, *sz));
        packed_mult = std::min<uint64_t>(packed_mult * span, std::numeric_limits<uint32_t>::max());
        new_packed_dims.emplace_back(static_cast<int32_t>(span - 1u), 0);
        if (i == 0u) {
          first_msb = static_cast<int32_t>(span - 1u);
          first_lsb = 0;
          first_span = span;
        }
      }
    }
  }
  if (new_packed_dims.empty()) {
    return;
  }
  const size_t added_dims = new_packed_dims.size();
  if (rt.packed_dims.empty() &&
      (rt.kind == lang::BaseTypeKind::kLogic || rt.kind == lang::BaseTypeKind::kBit) &&
      (rt.width > 1u || rt.msb != 0 || rt.lsb != 0)) {
    new_packed_dims.emplace_back(rt.msb, rt.lsb);
  } else {
    new_packed_dims.insert(new_packed_dims.end(), rt.packed_dims.begin(), rt.packed_dims.end());
  }
  rt.packed_dims = std::move(new_packed_dims);
  rt.width = static_cast<uint32_t>(std::max<uint64_t>(1u, packed_mult));
  const bool multi_packed = (rt.packed_dims.size() >= 2u) || (base_w > 1u);
  rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1u) : first_msb;
  rt.lsb = multi_packed ? 0 : first_lsb;
  if (multi_packed && first_span > 0u) {
    rt.packed_elem_width = rt.width / first_span;
  }
  if (dt.kind == lang::BaseTypeKind::kLogic || dt.kind == lang::BaseTypeKind::kBit) {
    rt.packed_elem_signed_mask = 0;
  } else {
    const bool elem_was_signed = rt.is_signed;
    uint64_t next_mask = (added_dims < 64u) ? (rt.packed_elem_signed_mask << added_dims) : 0u;
    if (elem_was_signed && added_dims <= 64u)
      next_mask |= (uint64_t{1} << (added_dims - 1u));
    rt.packed_elem_signed_mask = next_mask;
    rt.is_signed = (dt.kind == lang::BaseTypeKind::kNamed) ? dt.is_signed : false;
  }
  if (rt.kind == lang::BaseTypeKind::kEnum) {
    rt.kind = rt.four_state ? lang::BaseTypeKind::kLogic : lang::BaseTypeKind::kBit;
    rt.enum_members.clear();
  }
}

lang::ResolvedType Lowerer::ResolveAstTypeQuick(const lang::DataType& dt,
                                                std::optional<size_t> sidx) const {
  if (dt.kind == lang::BaseTypeKind::kStructPacked || dt.kind == lang::BaseTypeKind::kUnionPacked ||
      dt.kind == lang::BaseTypeKind::kUnionTagged) {
    return ResolveDataTypeFull(dt, sidx);
  }
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    auto finalize = [&](lang::ResolvedType resolved) -> lang::ResolvedType {
      ApplyPackedDims(resolved, dt, sidx);
      NormalizeUnpackedStructLayout(resolved);
      return resolved;
    };
    // IEEE 1800-2023 §8.23: Class-scoped typedef (`uvm_resource_types::rsrc_q_t`, `C::my_t`).
    if (!dt.package_name.empty()) {
      if (const auto ptit = elab_.package_typedefs.find(dt.package_name);
          ptit != elab_.package_typedefs.end()) {
        if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end()) {
          return finalize(tit->second);
        }
      }
      if (const auto pit = pkg_typedef_asts_by_pkg_.find(dt.package_name);
          pit != pkg_typedef_asts_by_pkg_.end()) {
        if (const auto tdit = pit->second.find(dt.type_name); tdit != pit->second.end()) {
          const lang::TypedefDecl* td = tdit->second;
          if (td != nullptr &&
              (td->type.kind != lang::BaseTypeKind::kNamed || td->type.type_name != dt.type_name)) {
            return finalize(ResolveDataTypeFull(td->type, sidx));
          }
        }
      }
      // IEEE 1800-2023 §8.25: Inside a specialized class method (`function codec::ham_t
      // codec::mask_ham(...)`), resolve `codec::ham_t` in the active specialization first.
      // Also dereference class-local typedefs/type params (e.g. `typedef ref_c#(T, D) ref_t;
      // typedef ref_t::step_res_t step_res_t;`) and block/scope typedefs.
      std::optional<ClassId> scoped_cid;
      if (current_class_.IsValid() && current_class_.Index() < class_ast_by_id_.size() &&
          class_ast_by_id_[current_class_.Index()] != nullptr &&
          class_ast_by_id_[current_class_.Index()]->name == dt.package_name) {
        scoped_cid = current_class_;
      } else {
        scoped_cid = LookupClassByName(dt.package_name, sidx);
      }
      if (!scoped_cid.has_value() && current_class_.IsValid()) {
        ClassId walk = current_class_;
        for (uint32_t g = 0; g < 32u && walk.IsValid() && !scoped_cid.has_value(); ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            const auto& penv = class_param_envs_[walk.Index()];
            if (const auto tdit = penv.typedefs.find(dt.package_name);
                tdit != penv.typedefs.end() && tdit->second.kind == lang::BaseTypeKind::kNamed &&
                !tdit->second.type_name.empty()) {
              scoped_cid = LookupClassByName(tdit->second.type_name, sidx);
            } else if (const auto tpit = penv.type_params.find(dt.package_name);
                       tpit != penv.type_params.end() &&
                       tpit->second.kind == lang::BaseTypeKind::kNamed &&
                       !tpit->second.type_name.empty()) {
              scoped_cid = LookupClassByName(tpit->second.type_name, sidx);
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      if (!scoped_cid.has_value() && current_class_.IsValid()) {
        if (auto enc_rt = LookupEnclosingClassType(current_class_, dt.package_name);
            enc_rt.has_value() && enc_rt->kind == lang::BaseTypeKind::kNamed &&
            !enc_rt->type_name.empty()) {
          scoped_cid = LookupClassByName(enc_rt->type_name, sidx);
        }
      }
      if (!scoped_cid.has_value()) {
        if (const auto bit = block_typedefs_.find(dt.package_name);
            bit != block_typedefs_.end() && bit->second.kind == lang::BaseTypeKind::kNamed &&
            !bit->second.type_name.empty()) {
          scoped_cid = LookupClassByName(bit->second.type_name, sidx);
        }
      }
      if (!scoped_cid.has_value() && sidx.has_value() && *sidx < scopes_.size() &&
          scopes_[*sidx].elab != nullptr) {
        if (const auto* st = scopes_[*sidx].elab->FindTypedef(dt.package_name);
            st != nullptr && st->kind == lang::BaseTypeKind::kNamed && !st->type_name.empty()) {
          scoped_cid = LookupClassByName(st->type_name, sidx);
        }
      }
      if (scoped_cid.has_value()) {
        ClassId walk = *scoped_cid;
        for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
          if (walk.Index() < class_param_envs_.size()) {
            const auto& penv = class_param_envs_[walk.Index()];
            if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
              return finalize(tdit->second);
            }
            if (const auto tpit = penv.type_params.find(dt.type_name);
                tpit != penv.type_params.end()) {
              return finalize(tpit->second);
            }
          }
          walk = design_.classes[walk.Index()].base_class;
        }
      }
    }
    if (const auto bit = block_typedefs_.find(dt.type_name); bit != block_typedefs_.end()) {
      return finalize(bit->second);
    }
    if (dt.package_name.empty() && active_local_imports_ != nullptr &&
        !active_local_imports_->empty()) {
      auto lookup_local_imp_td = [&](bool wildcard) -> std::optional<lang::ResolvedType> {
        for (auto it = active_local_imports_->rbegin(); it != active_local_imports_->rend(); ++it) {
          const lang::ImportDecl& imp = *it;
          if (wildcard ? (imp.symbol_name != "*") : (imp.symbol_name != dt.type_name)) {
            continue;
          }
          if (const auto ptit = elab_.package_typedefs.find(imp.package_name);
              ptit != elab_.package_typedefs.end()) {
            if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end()) {
              return tit->second;
            }
          }
          if (const auto pit = pkg_typedef_asts_by_pkg_.find(imp.package_name);
              pit != pkg_typedef_asts_by_pkg_.end()) {
            if (const auto tdit = pit->second.find(dt.type_name); tdit != pit->second.end()) {
              const lang::TypedefDecl* td = tdit->second;
              if (td != nullptr && (td->type.kind != lang::BaseTypeKind::kNamed ||
                                    td->type.type_name != dt.type_name)) {
                return ResolveDataTypeFull(td->type, sidx);
              }
            }
          }
        }
        return std::nullopt;
      };
      if (auto r = lookup_local_imp_td(false); r.has_value()) {
        return finalize(std::move(*r));
      }
      if (auto r = lookup_local_imp_td(true); r.has_value()) {
        return finalize(std::move(*r));
      }
    }
    if (current_class_.IsValid()) {
      ClassId walk = current_class_;
      for (uint32_t g = 0u; g < 32u && walk.IsValid(); ++g) {
        if (walk.Index() < class_param_envs_.size()) {
          const auto& penv = class_param_envs_[walk.Index()];
          if (const auto tpit = penv.type_params.find(dt.type_name);
              tpit != penv.type_params.end()) {
            return finalize(tpit->second);
          }
          if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
            return finalize(tdit->second);
          }
        }
        if (walk.Index() >= design_.classes.size()) {
          break;
        }
        walk = design_.classes[walk.Index()].base_class;
      }
      if (auto enc_rt = LookupEnclosingClassType(current_class_, dt.type_name);
          enc_rt.has_value()) {
        return finalize(std::move(*enc_rt));
      }
    }
    if (dt.package_name.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_ast_by_id_.size() &&
        class_ast_by_id_[current_class_.Index()] != nullptr) {
      for (const lang::ImportDecl& imp : class_ast_by_id_[current_class_.Index()]->imports) {
        if (imp.symbol_name != "*" && imp.symbol_name != dt.type_name) {
          continue;
        }
        if (const auto pit = pkg_typedef_asts_by_pkg_.find(imp.package_name);
            pit != pkg_typedef_asts_by_pkg_.end()) {
          if (const auto tdit = pit->second.find(dt.type_name); tdit != pit->second.end()) {
            const lang::TypedefDecl* td = tdit->second;
            if (td != nullptr && (td->type.kind != lang::BaseTypeKind::kNamed ||
                                  td->type.type_name != dt.type_name)) {
              return finalize(ResolveDataTypeFull(td->type, sidx));
            }
          }
        }
      }
    }
    auto lookup_owning_pkg_typedef = [&]() -> const lang::ResolvedType* {
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      if (!eff_pkg.empty()) {
        if (const auto ptit = elab_.package_typedefs.find(eff_pkg);
            ptit != elab_.package_typedefs.end()) {
          if (const auto tit = ptit->second.find(dt.type_name); tit != ptit->second.end()) {
            return &tit->second;
          }
        }
      }
      return nullptr;
    };
    if (sidx.has_value()) {
      if (const auto* td = scopes_[*sidx].elab->FindTypedef(dt.type_name); td != nullptr) {
        return finalize(*td);
      }
      if (dt.package_name.empty() && dt.class_param_args.empty() &&
          !LookupClassByName(dt.type_name, sidx).has_value()) {
        if (const auto* own_td = lookup_owning_pkg_typedef(); own_td != nullptr) {
          return finalize(*own_td);
        }
        if (const auto tit = all_package_typedefs_.find(dt.type_name);
            tit != all_package_typedefs_.end()) {
          return finalize(*tit->second);
        }
      }
    } else {
      if (current_class_.IsValid() && current_class_.Index() < class_owner_inst_by_id_.size()) {
        if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
            owner != nullptr) {
          if (const auto* td = owner->FindTypedef(dt.type_name); td != nullptr) {
            return finalize(*td);
          }
        }
      }
      if (elab_.unit_scope != nullptr) {
        if (const auto tit = elab_.unit_scope->typedefs.find(dt.type_name);
            tit != elab_.unit_scope->typedefs.end()) {
          return finalize(tit->second);
        }
      }
      const bool is_known_class_or_spec =
          dt.package_name.empty() &&
          (!dt.class_param_args.empty() || LookupClassByName(dt.type_name, sidx).has_value());
      if (!is_known_class_or_spec) {
        if (dt.package_name.empty()) {
          if (const auto* own_td = lookup_owning_pkg_typedef(); own_td != nullptr) {
            return finalize(*own_td);
          }
        }
        if (const auto ftit = fallback_scope_typedefs_.find(dt.type_name);
            ftit != fallback_scope_typedefs_.end()) {
          return finalize(*ftit->second);
        }
        if (scopes_.empty()) {
          for (const lang::ElaboratedInstance& root : elab_.roots) {
            if (const auto* td = root.FindTypedef(dt.type_name); td != nullptr) {
              return finalize(*td);
            }
          }
        }
        if (dt.package_name.empty()) {
          if (const auto tit = all_package_typedefs_.find(dt.type_name);
              tit != all_package_typedefs_.end()) {
            return finalize(*tit->second);
          }
        }
      }
    }
  }
  lang::ResolvedType rt;
  rt.kind = dt.kind;
  rt.is_signed = dt.is_signed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;
  if (dt.kind == lang::BaseTypeKind::kNamed) {
    if (!dt.package_name.empty() && dt.package_name != "$unit" &&
        !elab_.packages.contains(dt.package_name)) {
      const std::string qual = dt.package_name + "::" + dt.type_name;
      if (const auto qcid = LookupClassByName(qual, sidx); qcid.has_value()) {
        rt.type_name = design_.classes[qcid->Index()].name;
      } else {
        rt.type_name = qual;
      }
    } else if (const auto cid = LookupClassByName(dt.type_name, sidx, dt.package_name);
               cid.has_value()) {
      rt.type_name = design_.classes[cid->Index()].name;
    } else if (!dt.package_name.empty()) {
      rt.type_name = dt.package_name + "::" + dt.type_name;
    }
    if (!dt.class_param_args.empty()) {
      rt.type_name = ResolveClassSpecMangledName(rt.type_name, dt.class_param_args, sidx);
    }
  } else if (dt.kind == lang::BaseTypeKind::kVirtualInterface && !dt.class_param_args.empty()) {
    rt.type_name = FormatVirtualInterfaceTypeQuick(dt, sidx);
  }
  auto set_int = [&](uint32_t w, bool fs) {
    rt.width = w;
    rt.msb = static_cast<int32_t>(w - 1u);
    rt.lsb = 0;
    rt.is_signed = !dt.explicit_unsigned;
    rt.four_state = fs;
  };
  switch (dt.kind) {
    case lang::BaseTypeKind::kInt:
      set_int(32, false);
      break;
    case lang::BaseTypeKind::kInteger:
      set_int(32, true);
      break;
    case lang::BaseTypeKind::kShortint:
      set_int(16, false);
      break;
    case lang::BaseTypeKind::kLongint:
      set_int(64, false);
      break;
    case lang::BaseTypeKind::kByte:
      set_int(8, false);
      break;
    case lang::BaseTypeKind::kTime:
      rt.width = 64;
      rt.msb = 63;
      rt.lsb = 0;
      rt.four_state = true;
      break;
    case lang::BaseTypeKind::kBit:
      rt.width = 1;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kReal:
      rt.width = 64;
      rt.is_signed = true;
      rt.is_packed = false;
      rt.four_state = false;
      rt.is_shortreal = dt.is_shortreal;
      break;
    case lang::BaseTypeKind::kString:
    case lang::BaseTypeKind::kEvent:
    case lang::BaseTypeKind::kChandle:
    case lang::BaseTypeKind::kVoid:
    case lang::BaseTypeKind::kVirtualInterface:
    case lang::BaseTypeKind::kNamed:
      rt.width = 64;
      rt.is_packed = false;
      rt.four_state = false;
      break;
    case lang::BaseTypeKind::kEnum: {
      rt.width = 32;
      rt.msb = 31;
      rt.lsb = 0;
      rt.is_signed = true;
      rt.four_state = false;
      if (dt.enum_base != nullptr) {
        const lang::ResolvedType brt = ResolveAstTypeQuick(*dt.enum_base, sidx);
        rt.width = brt.width;
        rt.is_signed = brt.is_signed;
        rt.four_state = brt.four_state;
        rt.msb = brt.msb;
        rt.lsb = brt.lsb;
        rt.packed_dims = brt.packed_dims;
      }
      int64_t next_val = 0;
      const size_t enum_eval_sidx = sidx.value_or(scopes_.size());
      for (const lang::EnumMemberDecl& m : dt.enum_members) {
        Logic4 mv = Logic4::FromI64(rt.width, next_val, rt.is_signed);
        if (m.value != nullptr) {
          if (auto cv = EvalStaticLogic(*m.value, enum_eval_sidx); cv.has_value()) {
            mv = cv->Resize(rt.width, rt.is_signed);
            next_val = static_cast<int64_t>(mv.Resize(64, rt.is_signed).ToU64().value_or(0));
          }
        }
        rt.enum_members.emplace_back(m.name, mv);
        ++next_val;
      }
      break;
    }
    default:
      rt.width = 1;
      rt.four_state = true;
      break;
  }
  ApplyPackedDims(rt, dt, sidx);
  return rt;
}

Lowerer::ParsedTimeLiteral Lowerer::EvalTimeLiteral(std::string_view raw,
                                                    std::optional<size_t> sidx) const noexcept {
  // IEEE 1800-2023 §5.8: Parse `<number><unit>` (`s`, `ms`, `us`, `ns`, `ps`, `fs`, `step`),
  // scale to active scope's `timeunit`, and round to active scope's `timeprecision`.
  const ir::TimescaleInfo ts = ActiveScopeTimescale(sidx);
  std::string num_str;
  num_str.reserve(raw.size());
  bool has_dot = false;
  size_t pos = 0;
  while (pos < raw.size()) {
    const char c = raw[pos];
    if (c >= '0' && c <= '9') {
      num_str.push_back(c);
      ++pos;
    } else if (c == '.') {
      has_dot = true;
      num_str.push_back(c);
      ++pos;
    } else if (c == '_') {
      ++pos;
    } else {
      break;
    }
  }
  const std::string_view unit = raw.substr(pos);
  const uint64_t ticks_per_unit = ts.TicksPerUnit();
  if (unit == "step") {
    const uint64_t global_ticks_per_unit = ts.GlobalTicksPerUnit(design_.timescale.precision_exp);
    return ParsedTimeLiteral{
        .int_units = (global_ticks_per_unit <= 1u) ? 1u : 0u,
        .real_units = 1.0 / static_cast<double>(global_ticks_per_unit),
        .is_real = (global_ticks_per_unit > 1u),
        .is_step = true,
    };
  }
  int32_t lit_exp = ts.unit_exp;
  if (unit == "s")
    lit_exp = 0;
  else if (unit == "ms")
    lit_exp = -3;
  else if (unit == "us")
    lit_exp = -6;
  else if (unit == "ns")
    lit_exp = -9;
  else if (unit == "ps")
    lit_exp = -12;
  else if (unit == "fs")
    lit_exp = -15;
  const int32_t exp_diff = lit_exp - ts.unit_exp;
  // Exact integer fast path when the literal has no decimal point and unit >= module timeunit.
  if (!has_dot && exp_diff >= 0 && !num_str.empty()) {
    uint64_t v = std::strtoull(num_str.c_str(), nullptr, 10);
    bool overflow = false;
    for (int32_t i = 0; i < exp_diff; ++i) {
      if (v > std::numeric_limits<uint64_t>::max() / 10u) {
        overflow = true;
        break;
      }
      v *= 10u;
    }
    if (!overflow) {
      return ParsedTimeLiteral{
          .int_units = v,
          .real_units = static_cast<double>(v),
          .is_real = false,
          .is_step = false,
      };
    }
  }
  double val = !num_str.empty() ? std::strtod(num_str.c_str(), nullptr) : 0.0;
  double scaled_units = val * std::pow(10.0, static_cast<double>(exp_diff));
  if (scaled_units <= 0.0 || !std::isfinite(scaled_units)) {
    return ParsedTimeLiteral{};
  }
  // Round to design precision (`10^{precision_exp}` s), clamping before `llround` to prevent UB.
  constexpr double kMaxSafeLlround = 9223372036854774784.0;
  double raw_ticks = scaled_units * static_cast<double>(ticks_per_unit);
  if (!std::isfinite(raw_ticks) || raw_ticks <= 0.0) {
    return ParsedTimeLiteral{};
  }
  if (raw_ticks > kMaxSafeLlround) {
    raw_ticks = kMaxSafeLlround;
  }
  const auto rounded_ticks = static_cast<uint64_t>(std::llround(raw_ticks));
  if (ticks_per_unit <= 1u || (rounded_ticks % ticks_per_unit) == 0u) {
    const uint64_t int_u = rounded_ticks / ticks_per_unit;
    return ParsedTimeLiteral{
        .int_units = int_u,
        .real_units = static_cast<double>(int_u),
        .is_real = false,
        .is_step = false,
    };
  }
  const double quantized_units =
      static_cast<double>(rounded_ticks) / static_cast<double>(ticks_per_unit);
  const double clamped_q = std::clamp(quantized_units, 0.0, kMaxSafeLlround);
  return ParsedTimeLiteral{
      .int_units = static_cast<uint64_t>(std::llround(clamped_q)),
      .real_units = quantized_units,
      .is_real = true,
      .is_step = false,
  };
}

uint64_t Lowerer::EvalTimeLiteralTicks(std::string_view raw,
                                       std::optional<size_t> sidx) const noexcept {
  const ParsedTimeLiteral tl = EvalTimeLiteral(raw, sidx);
  return tl.int_units;
}

namespace {

thread_local const LocalFrameBuilder* g_active_local_frame = nullptr;

struct SavedBlockFrameState {
  LocalFrameBuilder* fb = nullptr;
  const std::vector<lang::ImportDecl>** imp_slot = nullptr;
  const std::vector<lang::ImportDecl>* prev_imp = nullptr;
  const LocalFrameBuilder* prev_fb = nullptr;
  std::unordered_map<std::string, lang::ResolvedType>* td_slot = nullptr;
  std::unordered_map<std::string, lang::ResolvedType> saved_typedefs;
  std::unordered_map<std::string, uint32_t> saved_slots;
  std::unordered_map<std::string, lang::ResolvedType> saved_types;
  std::unordered_map<std::string, SignalId> saved_statics;
  std::unordered_map<std::string, lang::ResolvedType> saved_static_types;
  std::unordered_map<std::string, ArrayId> saved_arrays;
  std::unordered_map<std::string, Logic4> saved_val_params;
  std::unordered_map<std::string, double> saved_real_params;
  std::unordered_map<std::string, std::string> saved_str_params;
  std::unordered_map<std::string, ClassConstArrayParam> saved_array_params;
  size_t saved_import_count = 0;
  std::vector<lang::ImportDecl> fallback_imports;
};

}  // namespace

const LocalFrameBuilder* GetActiveLocalFrame() noexcept;
const LocalFrameBuilder* SetActiveLocalFrame(const LocalFrameBuilder* fb) noexcept;
void* PushBlockFrameGuard(LocalFrameBuilder* fb, const lang::CompactVector<lang::ImportDecl>& imps,
                          const std::vector<lang::ImportDecl>*& active_imps,
                          std::unordered_map<std::string, lang::ResolvedType>* block_tds);
void PopBlockFrameGuard(void* state) noexcept;
std::optional<Result<Logic4>> TryEvalLocalArrayParamElem(
    const LocalFrameBuilder* fb, const lang::IdentExpr& bid, const lang::Expr& idx_expr,
    const void* ctx, Result<int64_t> (*eval_i64)(const void*, const lang::Expr&));

const LocalFrameBuilder* GetActiveLocalFrame() noexcept {
  return g_active_local_frame;
}

const LocalFrameBuilder* SetActiveLocalFrame(const LocalFrameBuilder* fb) noexcept {
  const LocalFrameBuilder* prev = g_active_local_frame;
  g_active_local_frame = fb;
  return prev;
}

void* PushBlockFrameGuard(LocalFrameBuilder* fb, const lang::CompactVector<lang::ImportDecl>& imps,
                          const std::vector<lang::ImportDecl>*& active_imps,
                          std::unordered_map<std::string, lang::ResolvedType>* block_tds) {
  auto* st = new SavedBlockFrameState();
  st->fb = fb;
  st->imp_slot = &active_imps;
  st->prev_imp = active_imps;
  st->td_slot = block_tds;
  if (block_tds != nullptr) {
    st->saved_typedefs = *block_tds;
  }
  if (fb != nullptr) {
    st->prev_fb = SetActiveLocalFrame(fb);
    st->saved_slots = fb->slot_by_name;
    st->saved_types = fb->type_by_name;
    st->saved_statics = fb->static_signals;
    st->saved_static_types = fb->static_types;
    st->saved_arrays = fb->static_arrays;
    st->saved_val_params = fb->local_val_params;
    st->saved_real_params = fb->local_real_params;
    st->saved_str_params = fb->local_str_params;
    st->saved_array_params = fb->local_array_params;
    st->saved_import_count = fb->local_imports.size();
    fb->local_imports.insert(fb->local_imports.end(), imps.begin(), imps.end());
    active_imps = &fb->local_imports;
  } else if (!imps.empty()) {
    if (st->prev_imp != nullptr) {
      st->fallback_imports = *st->prev_imp;
    }
    st->fallback_imports.insert(st->fallback_imports.end(), imps.begin(), imps.end());
    active_imps = &st->fallback_imports;
  }
  return st;
}

void PopBlockFrameGuard(void* raw) noexcept {
  auto* st = static_cast<SavedBlockFrameState*>(raw);
  if (st == nullptr) {
    return;
  }
  if (st->fb != nullptr) {
    SetActiveLocalFrame(st->prev_fb);
    st->fb->local_imports.resize(st->saved_import_count);
    st->fb->slot_by_name = std::move(st->saved_slots);
    st->fb->type_by_name = std::move(st->saved_types);
    st->fb->static_signals = std::move(st->saved_statics);
    st->fb->static_types = std::move(st->saved_static_types);
    st->fb->static_arrays = std::move(st->saved_arrays);
    st->fb->local_val_params = std::move(st->saved_val_params);
    st->fb->local_real_params = std::move(st->saved_real_params);
    st->fb->local_str_params = std::move(st->saved_str_params);
    st->fb->local_array_params = std::move(st->saved_array_params);
  }
  if (st->imp_slot != nullptr) {
    *st->imp_slot = st->prev_imp;
  }
  if (st->td_slot != nullptr) {
    *st->td_slot = std::move(st->saved_typedefs);
  }
  delete st;
}

std::optional<Result<Logic4>> TryEvalLocalArrayParamElem(
    const LocalFrameBuilder* fb, const lang::IdentExpr& bid, const lang::Expr& idx_expr,
    const void* ctx, Result<int64_t> (*eval_i64)(const void*, const lang::Expr&)) {
  const LocalFrameBuilder* eff_fb = (fb != nullptr) ? fb : GetActiveLocalFrame();
  if (eff_fb == nullptr || !bid.package_scope.empty() || !bid.scope_chain.empty()) {
    return std::nullopt;
  }
  const auto ait = eff_fb->local_array_params.find(bid.name);
  if (ait == eff_fb->local_array_params.end()) {
    return std::nullopt;
  }
  auto idx_res = eval_i64(ctx, idx_expr);
  if (!idx_res.has_value()) {
    return Result<Logic4>(std::unexpected(std::move(idx_res).error()));
  }
  const ClassConstArrayParam& ca = ait->second;
  const bool asc = ca.left <= ca.right;
  if (asc ? (*idx_res >= ca.left && *idx_res <= ca.right)
          : (*idx_res <= ca.left && *idx_res >= ca.right)) {
    const auto sl = static_cast<size_t>(asc ? (*idx_res - ca.left) : (ca.left - *idx_res));
    if (sl < ca.elems.size()) {
      if (const auto* lv = std::get_if<Logic4>(&ca.elems[sl]); lv != nullptr) {
        return Result<Logic4>(*lv);
      }
    }
    return std::nullopt;
  }
  if (!ca.elems.empty()) {
    if (const auto* lv0 = std::get_if<Logic4>(&ca.elems[0]); lv0 != nullptr) {
      return Result<Logic4>(ca.is_four_state ? Logic4::AllX(lv0->Width(), lv0->IsSigned())
                                             : Logic4::Zero(lv0->Width(), lv0->IsSigned()));
    }
  }
  return std::nullopt;
}

Result<int64_t> Lowerer::EvalStaticI64(const lang::Expr& e, size_t sidx,
                                       const LocalFrameBuilder* fb) const {
  SVPP_ASSIGN_OR_RETURN(Logic4 lv, EvalStaticLogic(e, sidx, fb));
  const auto u = lv.Resize(64, lv.IsSigned()).ToU64();
  if (!u.has_value()) {
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "constant has X/Z", e.loc));
  }
  return static_cast<int64_t>(*u);
}

std::shared_ptr<const std::vector<ir::StructFieldInfo>> Lowerer::InternStructFields(
    const std::vector<lang::ResolvedStructField>& fields) {
  if (fields.empty()) {
    return nullptr;
  }
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) noexcept { h = (h ^ v) * 1099511628211ULL; };
  mix(fields.size());
  for (const lang::ResolvedStructField& f : fields) {
    mix(std::hash<std::string_view>{}(f.name));
    mix((static_cast<uint64_t>(f.lsb_offset) << 32u) | f.width);
    mix((uint64_t{f.is_signed} << 2u) | (uint64_t{f.four_state} << 1u) | uint64_t{f.is_real});
  }
  auto& bucket = struct_field_intern_buckets_[h];
  for (const auto& existing : bucket) {
    if (existing->size() == fields.size() &&
        std::ranges::equal(*existing, fields,
                           [](const ir::StructFieldInfo& a, const lang::ResolvedStructField& b) {
                             return a.name == b.name && a.lsb_offset == b.lsb_offset &&
                                    a.width == b.width && a.is_signed == b.is_signed &&
                                    a.four_state == b.four_state && a.is_real == b.is_real;
                           })) {
      return existing;
    }
  }
  auto vec = std::make_shared<std::vector<ir::StructFieldInfo>>();
  vec->reserve(fields.size());
  for (const lang::ResolvedStructField& f : fields) {
    vec->push_back({f.name, f.lsb_offset, f.width, f.is_signed, f.four_state, f.is_real});
  }
  std::shared_ptr<const std::vector<ir::StructFieldInfo>> canonical = std::move(vec);
  bucket.push_back(canonical);
  return canonical;
}

}  // namespace svpp::frontend::detail
