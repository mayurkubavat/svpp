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

void Lowerer::BuildPackageTypedefIndices() {
  for (const auto& [pname, ptds] : elab_.package_typedefs) {
    (void)pname;
    for (const auto& [tname, trt] : ptds) {
      all_package_typedefs_.try_emplace(tname, &trt);
    }
  }
  for (const auto& [pname, pdecl] : elab_.packages) {
    if (pdecl == nullptr) {
      continue;
    }
    auto& by_pkg = pkg_typedef_asts_by_pkg_[pname];
    for (const lang::ModuleItem& pitem : pdecl->items) {
      if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node); td != nullptr) {
        if (td->type.kind == lang::BaseTypeKind::kNamed && td->type.package_name.empty() &&
            td->type.type_name == td->name && td->type.class_param_args.empty()) {
          continue;
        }
        by_pkg.try_emplace(td->name, td);
        pkg_typedef_ast_by_name_.try_emplace(td->name, td);
      }
    }
  }
}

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
  if (rt.packed_dims.empty() &&
      (rt.kind == lang::BaseTypeKind::kLogic || rt.kind == lang::BaseTypeKind::kBit) &&
      (rt.width > 1u || rt.msb != 0 || rt.lsb != 0)) {
    new_packed_dims.emplace_back(rt.msb, rt.lsb);
  } else {
    for (const auto& existing : rt.packed_dims) {
      new_packed_dims.push_back(existing);
    }
  }
  rt.packed_dims = std::move(new_packed_dims);
  rt.width = static_cast<uint32_t>(std::max<uint64_t>(1u, packed_mult));
  const bool multi_packed = (rt.packed_dims.size() >= 2u) || (base_w > 1u);
  rt.msb = multi_packed ? static_cast<int32_t>(rt.width - 1u) : first_msb;
  rt.lsb = multi_packed ? 0 : first_lsb;
  if (multi_packed && first_span > 0u) {
    rt.packed_elem_width = rt.width / first_span;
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
    if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
      const auto& penv = class_param_envs_[current_class_.Index()];
      if (const auto tpit = penv.type_params.find(dt.type_name); tpit != penv.type_params.end()) {
        return finalize(tpit->second);
      }
      if (const auto tdit = penv.typedefs.find(dt.type_name); tdit != penv.typedefs.end()) {
        return finalize(tdit->second);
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
      if (current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size() &&
          !class_pkg_by_id_[current_class_.Index()].empty()) {
        if (const auto ptit = elab_.package_typedefs.find(class_pkg_by_id_[current_class_.Index()]);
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
          !design_.class_by_name.contains(dt.type_name)) {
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
          (!dt.class_param_args.empty() || design_.class_by_name.contains(dt.type_name));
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
  if (dt.kind == lang::BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
    rt.type_name = ResolveClassSpecMangledName(dt.type_name, dt.class_param_args, sidx);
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
  double val = 0.0;
  if (!num_str.empty()) {
    val = std::strtod(num_str.c_str(), nullptr);
  }
  double scaled_units = val;
  if (exp_diff > 0) {
    for (int32_t i = 0; i < exp_diff; ++i) {
      scaled_units *= 10.0;
    }
  } else if (exp_diff < 0) {
    for (int32_t i = 0; i < -exp_diff; ++i) {
      scaled_units *= 0.1;
    }
  }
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

Result<Logic4> Lowerer::EvalStaticLogic(const lang::Expr& e, size_t sidx,
                                        const LocalFrameBuilder* fb) const {
  if (const auto* il = std::get_if<lang::IntLiteralExpr>(&e.node); il != nullptr) {
    if (auto parsed = Logic4::ParseSvLiteral(il->raw); parsed.has_value()) {
      return *parsed;
    }
  }
  if (const auto* tl = std::get_if<lang::TimeLiteralExpr>(&e.node); tl != nullptr) {
    return Logic4::FromU64(64u, EvalTimeLiteralTicks(tl->raw, sidx), false);
  }
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (fb != nullptr && id->package_scope.empty() && id->scope_chain.empty() &&
        (fb->slot_by_name.contains(id->name) || fb->static_signals.contains(id->name) ||
         fb->static_arrays.contains(id->name))) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "non-constant local variable", e.loc));
    }
    if (id->package_scope.empty() && id->scope_chain.empty() && current_class_.IsValid()) {
      ClassId walk = current_class_;
      for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
        if (walk.Index() < class_param_envs_.size()) {
          const auto& vparams = class_param_envs_[walk.Index()].val_params;
          if (const auto vpit = vparams.find(id->name); vpit != vparams.end()) {
            return vpit->second;
          }
        }
        if (walk.Index() >= design_.classes.size()) {
          break;
        }
        const ir::SimClassDef& cls = design_.classes[walk.Index()];
        if (cls.field_index.contains(id->name) || cls.static_fields.contains(id->name)) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-constant class field", e.loc));
        }
        walk = cls.base_class;
      }
    }
    auto find_logic = [&](const auto& m) -> std::optional<Logic4> {
      if (const auto it = m.find(id->name); it != m.end()) {
        if (const auto* lv = std::get_if<Logic4>(&it->second))
          return *lv;
      }
      return std::nullopt;
    };
    if (id->package_scope.empty() && current_class_.IsValid() &&
        current_class_.Index() < class_owner_inst_by_id_.size()) {
      if (const lang::ElaboratedInstance* owner = class_owner_inst_by_id_[current_class_.Index()];
          owner != nullptr) {
        const auto& ob = owner->Body();
        if (auto lv = find_logic(ob.params); lv.has_value())
          return *lv;
        if (const auto eit = ob.enum_constants.find(id->name); eit != ob.enum_constants.end())
          return eit->second;
      }
    }
    auto lookup_unit = [&]() -> std::optional<Logic4> {
      if (auto lv = find_logic(unit_params_); lv.has_value())
        return *lv;
      if (elab_.unit_scope != nullptr) {
        if (auto lv = find_logic(elab_.unit_scope->params); lv.has_value())
          return *lv;
        if (const auto it = elab_.unit_scope->enum_constants.find(id->name);
            it != elab_.unit_scope->enum_constants.end())
          return it->second;
      }
      if (const auto it = elab_.unit_enums.find(id->name); it != elab_.unit_enums.end())
        return it->second;
      return std::nullopt;
    };
    std::unordered_set<std::string> visited_pkgs;
    auto lookup_pkg_with_imports = [&](auto& self, const std::string& pname, uint32_t depth,
                                       bool allow_unexported_imports) -> std::optional<Logic4> {
      if (pname.empty() || depth > 8u || !visited_pkgs.insert(pname).second)
        return std::nullopt;
      if (pname == "$unit")
        return lookup_unit();
      if (const auto pit = elab_.package_params.find(pname); pit != elab_.package_params.end()) {
        if (auto lv = find_logic(pit->second); lv.has_value())
          return *lv;
      }
      if (const auto eit = elab_.package_enums.find(pname); eit != elab_.package_enums.end()) {
        if (const auto vit = eit->second.find(id->name); vit != eit->second.end())
          return vit->second;
      }
      if (const auto pdit = elab_.packages.find(pname);
          pdit != elab_.packages.end() && pdit->second != nullptr) {
        const auto& items = pdit->second->items;
        bool follow_imports = allow_unexported_imports;
        for (const lang::ModuleItem& item : items) {
          if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
              exp != nullptr && exp->package_name == "*" &&
              (exp->symbol_name == "*" || exp->symbol_name == id->name)) {
            follow_imports = true;
          }
        }
        for (const lang::ModuleItem& item : items) {
          if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
              follow_imports && imp != nullptr &&
              (imp->symbol_name == "*" || imp->symbol_name == id->name)) {
            if (auto pv = self(self, imp->package_name, depth + 1u, false); pv.has_value())
              return pv;
          } else if (const auto* exp = std::get_if<lang::PackageExportDecl>(&item.node);
                     exp != nullptr && exp->package_name != "*" &&
                     (exp->symbol_name == "*" || exp->symbol_name == id->name)) {
            if (auto pv = self(self, exp->package_name, depth + 1u, false); pv.has_value())
              return pv;
          }
        }
      }
      return std::nullopt;
    };
    auto lookup_pkg = [&](const std::string& pname, bool allow_unexp) {
      return lookup_pkg_with_imports(lookup_pkg_with_imports, pname, 0u, allow_unexp);
    };
    if (!id->package_scope.empty()) {
      if (auto pv = lookup_pkg(id->package_scope, false); pv.has_value())
        return *pv;
    } else {
      const std::string eff_pkg =
          !current_pkg_ctx_.empty()
              ? current_pkg_ctx_
              : ((current_class_.IsValid() && current_class_.Index() < class_pkg_by_id_.size())
                     ? class_pkg_by_id_[current_class_.Index()]
                     : std::string{});
      if (auto pv = lookup_pkg(eff_pkg, true); pv.has_value())
        return *pv;
      if (current_class_.IsValid()) {
        ClassId walk = current_class_;
        for (uint32_t d = 0u; d < 32u && walk.IsValid(); ++d) {
          if (walk.Index() < class_ast_by_id_.size() && class_ast_by_id_[walk.Index()] != nullptr) {
            for (const lang::ImportDecl& imp : class_ast_by_id_[walk.Index()]->imports) {
              if (imp.symbol_name != "*" && imp.symbol_name != id->name)
                continue;
              if (auto pv = lookup_pkg(imp.package_name, false); pv.has_value())
                return *pv;
            }
          }
          if (walk.Index() < class_pkg_by_id_.size() && !class_pkg_by_id_[walk.Index()].empty()) {
            if (auto pv = lookup_pkg(class_pkg_by_id_[walk.Index()], false); pv.has_value())
              return *pv;
          }
          if (walk.Index() >= design_.classes.size())
            break;
          walk = design_.classes[walk.Index()].base_class;
        }
      }
      const bool allow_scope =
          sidx < scopes_.size() && eff_pkg.empty() &&
          (!current_class_.IsValid() ||
           (current_class_.Index() < class_owner_inst_by_id_.size() &&
            class_owner_inst_by_id_[current_class_.Index()] == scopes_[sidx].elab));
      if (allow_scope) {
        if (active_gen_ctx_ != nullptr) {
          if (auto lv = find_logic(active_gen_ctx_->params); lv.has_value())
            return *lv;
        }
        if (LookupScopeSignal(sidx, id->name).has_value() ||
            LookupScopeArray(sidx, id->name).has_value() ||
            scopes_[sidx].inout_aliases.contains(id->name)) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "non-constant signal", e.loc));
        }
        if (scopes_[sidx].elab != nullptr) {
          const auto& sb = scopes_[sidx].elab->Body();
          if (auto lv = find_logic(sb.params); lv.has_value())
            return *lv;
          if (const auto eit = sb.enum_constants.find(id->name); eit != sb.enum_constants.end())
            return eit->second;
        }
        if (scopes_[sidx].elab != nullptr && scopes_[sidx].elab->decl != nullptr) {
          for (const lang::ModuleItem& item : scopes_[sidx].elab->decl->items) {
            if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node);
                imp != nullptr && (imp->symbol_name == "*" || imp->symbol_name == id->name)) {
              if (auto pv = lookup_pkg(imp->package_name, false); pv.has_value())
                return *pv;
            }
          }
        }
      }
      if (eff_pkg.empty()) {
        if (auto uv = lookup_unit(); uv.has_value())
          return *uv;
        for (const lang::ImportDecl& imp : elab_.unit_imports) {
          if (imp.symbol_name != "*" && imp.symbol_name != id->name)
            continue;
          if (auto pv = lookup_pkg(imp.package_name, false); pv.has_value())
            return *pv;
        }
      }
    }
  }
  if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node);
      u != nullptr && u->operand != nullptr) {
    SVPP_ASSIGN_OR_RETURN(Logic4 lv, EvalStaticLogic(*u->operand, sidx, fb));
    if (const auto uv = lv.Resize(64, lv.IsSigned()).ToU64(); uv.has_value()) {
      const uint32_t out_w = std::max<uint32_t>(32u, std::min<uint32_t>(64u, lv.Width()));
      if (u->op == lang::UnaryOp::kMinus) {
        return Logic4::FromU64(out_w, 0ULL - *uv, true);
      }
      if (u->op == lang::UnaryOp::kPlus) {
        return Logic4::FromU64(out_w, *uv, lv.IsSigned());
      }
    }
  }
  if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node);
      b != nullptr && b->lhs != nullptr && b->rhs != nullptr) {
    SVPP_ASSIGN_OR_RETURN(Logic4 llv, EvalStaticLogic(*b->lhs, sidx, fb));
    SVPP_ASSIGN_OR_RETURN(Logic4 rlv, EvalStaticLogic(*b->rhs, sidx, fb));
    const auto lu = llv.Resize(64, llv.IsSigned()).ToU64();
    const auto ru = rlv.Resize(64, rlv.IsSigned()).ToU64();
    if (lu.has_value() && ru.has_value()) {
      const uint32_t out_w =
          std::max<uint32_t>(32u, std::min<uint32_t>(64u, std::max(llv.Width(), rlv.Width())));
      const auto l = static_cast<int64_t>(*lu);
      const auto r = static_cast<int64_t>(*ru);
      if (b->op == lang::BinaryOp::kAdd) {
        return Logic4::FromU64(out_w, *lu + *ru, true);
      }
      if (b->op == lang::BinaryOp::kSub) {
        return Logic4::FromU64(out_w, *lu - *ru, true);
      }
      if (b->op == lang::BinaryOp::kMul) {
        return Logic4::FromU64(out_w, *lu * *ru, true);
      }
      if (b->op == lang::BinaryOp::kDiv && r != 0) {
        const uint64_t q = (l == std::numeric_limits<int64_t>::min() && r == -1)
                               ? static_cast<uint64_t>(l)
                               : static_cast<uint64_t>(l / r);
        return Logic4::FromU64(out_w, q, true);
      }
    }
  }
  return EvalStaticLogicRealIp(e, sidx, fb);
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

}  // namespace svpp::frontend::detail
