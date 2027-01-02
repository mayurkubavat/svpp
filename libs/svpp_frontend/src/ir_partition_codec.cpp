/// @file ir_partition_codec.cpp
/// @brief Deterministic 256-bit BLAKE3 partition keying, FlatBuffers manifest
///        encoding/decoding, and strict manifest validation for IR partitions.

#include <flatbuffers/flatbuffers.h>
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/ir_partition.hpp"
#include "svpp/ir/codec.hpp"

namespace svpp::frontend {

namespace {

[[nodiscard]] constexpr bool IsAlnum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

[[nodiscard]] bool IsValidSvIdent(std::string_view s) noexcept {
  return !s.empty() &&
         ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z') || s[0] == '_') &&
         std::ranges::all_of(s.substr(1u),
                             [](char c) noexcept { return IsAlnum(c) || c == '_' || c == '$'; });
}

[[nodiscard]] bool IsValidDotPath(std::string_view path) noexcept {
  if (path.empty()) return false;
  for (size_t pos = 0u;;) {
    const size_t dot = path.find('.', pos);
    const std::string_view seg =
        (dot == std::string_view::npos) ? path.substr(pos) : path.substr(pos, dot - pos);
    if (!IsValidSvIdent(seg)) return false;
    if (dot == std::string_view::npos) return true;
    pos = dot + 1u;
  }
}

[[nodiscard]] bool IsSafeParamValueText(std::string_view val) noexcept {
  if (val.empty() || val.find("//") != std::string_view::npos ||
      val.find("/*") != std::string_view::npos) {
    return false;
  }
  return std::ranges::all_of(val, [](char c) noexcept {
    return IsAlnum(c) || c == '_' || c == '\'' || c == '.' || c == '+' || c == '-' || c == ':' ||
           c == '$' || c == '[' || c == ']' || c == ' ';
  });
}

[[nodiscard]] std::string FbStr(const flatbuffers::String* s) {
  return s != nullptr ? s->str() : std::string{};
}

template <typename VecT, typename Fn>
void ForEachFb(const VecT* vec, Fn&& fn) {
  if (vec == nullptr) return;
  for (const auto* item : *vec) {
    if (item != nullptr) fn(*item);
  }
}

}  // namespace

cache::Blake3Digest ComputeIrPartitionKey(const IrPartitionManifestData& manifest,
                                          const CompileOptions& comp_opts) {
  cache::Blake3Stream h;
  h.UpdateLenPrefixed(manifest.schema_tag.empty() ? kIrPartitionSchemaTag
                                                  : std::string_view(manifest.schema_tag));
  h.UpdateU32(ir::kIrCacheSchemaVersion);
  h.UpdateU64(ir::kIrCacheLayoutFingerprint);
  h.UpdateLenPrefixed(manifest.library);
  h.UpdateLenPrefixed(manifest.module_name);
  h.UpdateLenPrefixed(manifest.module_source_hash);

  std::vector<const PrimaryParamMeta*> params;
  params.reserve(manifest.resolved_params.size());
  for (const auto& p : manifest.resolved_params) params.push_back(&p);
  std::ranges::sort(params, [](const auto* a, const auto* b) {
    if (a->name != b->name) return a->name < b->name;
    if (a->value_text != b->value_text) return a->value_text < b->value_text;
    return a->is_type < b->is_type;
  });
  h.UpdateU64(params.size());
  for (const PrimaryParamMeta* p : params) {
    h.UpdateLenPrefixed(p->name);
    h.UpdateLenPrefixed(p->value_text);
    h.UpdateU8(p->is_type ? 1u : 0u);
  }

  std::vector<const IrPartitionPkgImport*> pkgs;
  pkgs.reserve(manifest.imports.pkg_imports.size());
  for (const auto& pk : manifest.imports.pkg_imports) pkgs.push_back(&pk);
  std::ranges::sort(pkgs, [](const auto* a, const auto* b) {
    return a->package_name < b->package_name;
  });
  h.UpdateU64(pkgs.size());
  for (const IrPartitionPkgImport* pk : pkgs) {
    h.UpdateLenPrefixed(pk->package_name);
    h.UpdateU64(pk->interface_hash_lo);
    h.UpdateU64(pk->interface_hash_hi);
    h.UpdateU8(pk->used_in_const_eval ? 1u : 0u);
    if (pk->used_in_const_eval) h.UpdateLenPrefixed(pk->source_hash);
  }

  std::vector<const IrPartitionChildDep*> children;
  children.reserve(manifest.imports.child_deps.size());
  for (const auto& ch : manifest.imports.child_deps) children.push_back(&ch);
  std::ranges::sort(children, [](const auto* a, const auto* b) {
    if (a->unit_name != b->unit_name) return a->unit_name < b->unit_name;
    return a->library < b->library;
  });
  h.UpdateU64(children.size());
  for (const IrPartitionChildDep* ch : children) {
    h.UpdateLenPrefixed(ch->unit_name);
    h.UpdateLenPrefixed(ch->library);
    h.UpdateU8(ch->is_nested_partition_stub ? 1u : 0u);
    h.UpdateU64(ch->interface_hash_lo);
    h.UpdateU64(ch->interface_hash_hi);
    if (!ch->is_nested_partition_stub) h.UpdateLenPrefixed(ch->source_hash);
  }

  std::vector<const HrefRule*> hrefs;
  hrefs.reserve(manifest.href_rules.size());
  for (const auto& r : manifest.href_rules) hrefs.push_back(&r);
  std::ranges::sort(hrefs, [](const auto* a, const auto* b) {
    if (a->path_pattern != b->path_pattern) return a->path_pattern < b->path_pattern;
    return a->permissions < b->permissions;
  });
  h.UpdateU64(hrefs.size());
  for (const HrefRule* r : hrefs) {
    h.UpdateLenPrefixed(r->path_pattern);
    h.UpdateU8(r->permissions);
  }

  std::vector<std::pair<std::string_view, std::string_view>> defs;
  defs.reserve(comp_opts.defines.size());
  for (const auto& [k, v] : comp_opts.defines) defs.emplace_back(k, v);
  std::ranges::sort(defs);
  h.UpdateU64(defs.size());
  for (const auto& [k, v] : defs) {
    h.UpdateLenPrefixed(k);
    h.UpdateLenPrefixed(v);
  }
  h.UpdateU32(static_cast<uint32_t>(comp_opts.lrm_edition));
  h.UpdateU32(comp_opts.edition_policy.enabled_editions);
  h.UpdateU64(comp_opts.edition_policy.disabled_features);
  h.UpdateU8(static_cast<uint8_t>(comp_opts.cu_mode));
  h.UpdateU8(comp_opts.vcs_compat_ops ? 1u : 0u);
  h.UpdateU8(comp_opts.preserve_port_signals ? 1u : 0u);
  h.UpdateU8(comp_opts.force_single_instance_templates ? 1u : 0u);
  h.UpdateU8(comp_opts.features.enable_crv ? 1u : 0u);
  h.UpdateU8(comp_opts.features.enable_coverage ? 1u : 0u);
  h.UpdateU8(comp_opts.timescale_override.has_value() ? 1u : 0u);
  if (comp_opts.timescale_override.has_value()) {
    h.UpdateU32(static_cast<uint32_t>(comp_opts.timescale_override->unit_exp));
    h.UpdateU32(static_cast<uint32_t>(comp_opts.timescale_override->precision_exp));
  }
  h.UpdateU8(comp_opts.override_timescale.has_value() ? 1u : 0u);
  if (comp_opts.override_timescale.has_value()) {
    h.UpdateU32(static_cast<uint32_t>(comp_opts.override_timescale->unit_exp));
    h.UpdateU32(static_cast<uint32_t>(comp_opts.override_timescale->precision_exp));
  }
  return h.Finalize();
}

std::vector<uint8_t> EncodeIrPartitionManifest(const IrPartitionManifestData& manifest) {
  flatbuffers::FlatBufferBuilder fbb(1024u);
  auto map_vec = [](const auto& src, auto&& fn) {
    std::vector<decltype(fn(src[0]))> out;
    out.reserve(src.size());
    for (const auto& x : src) out.push_back(fn(x));
    return out;
  };
  auto params_fb = map_vec(manifest.resolved_params, [&](const auto& p) {
    return cache::CreatePartitionParamFbDirect(fbb, p.name.c_str(), p.value_text.c_str(),
                                               p.is_type);
  });
  auto ports_fb = map_vec(manifest.ports, [&](const auto& pt) {
    return cache::CreatePartitionPortFbDirect(
        fbb, pt.name.c_str(), static_cast<uint8_t>(pt.dir), pt.width, pt.is_signed, pt.four_state,
        pt.is_net, static_cast<uint8_t>(pt.net_kind), pt.packed_msb, pt.packed_lsb,
        pt.unpacked_dims.empty() ? nullptr : &pt.unpacked_dims);
  });
  auto pkgs_fb = map_vec(manifest.imports.pkg_imports, [&](const auto& pk) {
    return cache::CreatePartitionPkgImportFbDirect(fbb, pk.package_name.c_str(),
                                                   pk.interface_hash_lo, pk.interface_hash_hi,
                                                   pk.source_hash.c_str(), pk.used_in_const_eval);
  });
  auto children_fb = map_vec(manifest.imports.child_deps, [&](const auto& ch) {
    return cache::CreatePartitionChildDepFbDirect(
        fbb, ch.unit_name.c_str(), ch.library.c_str(), ch.source_hash.c_str(),
        ch.interface_hash_lo, ch.interface_hash_hi, ch.is_nested_partition_stub);
  });
  auto href_fb = map_vec(manifest.href_rules, [&](const auto& r) {
    return cache::CreatePartitionHrefRuleFbDirect(fbb, r.path_pattern.c_str(), r.permissions);
  });
  auto sigs_fb = map_vec(manifest.export_signals, [&](const auto& s) {
    return cache::CreatePartitionExportSignalFbDirect(
        fbb, s.rel_path.c_str(), s.width, s.is_signed, s.four_state, s.is_net,
        static_cast<uint8_t>(s.net_kind), s.is_array, s.array_elem_count, s.array_low, s.array_high,
        s.array_dims.empty() ? nullptr : &s.array_dims);
  });
  auto scopes_fb = map_vec(manifest.export_scopes, [&](const auto& sc) {
    return cache::CreatePartitionExportScopeFbDirect(fbb, sc.rel_path.c_str(),
                                                     sc.module_name.c_str(), sc.is_interface);
  });
  const std::string tag =
      manifest.schema_tag.empty() ? std::string(kIrPartitionSchemaTag) : manifest.schema_tag;
  cache::FinishIrPartitionManifestBuffer(
      fbb, cache::CreateIrPartitionManifestDirect(
               fbb, tag.c_str(), manifest.module_name.c_str(), manifest.library.c_str(),
               manifest.partition_key_hex.c_str(), manifest.ir_blob_key_hex.c_str(),
               manifest.module_source_hash.c_str(), manifest.ir_layout_fingerprint,
               manifest.ir_schema_version, manifest.unit_exp, manifest.precision_exp,
               manifest.has_non_delay_one_step, manifest.has_process_templates,
               manifest.eligibility_flags, &params_fb, &ports_fb, &pkgs_fb, &children_fb, &href_fb,
               &sigs_fb, &scopes_fb));
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

IrPartitionManifestData DecodeIrPartitionManifest(const cache::IrPartitionManifest& fb) {
  auto to_nk = [](uint8_t b) noexcept {
    return b <= static_cast<uint8_t>(NetKind::kTrireg) ? static_cast<NetKind>(b) : NetKind::kVar;
  };
  auto to_dir = [](uint8_t b) noexcept {
    return b <= static_cast<uint8_t>(PrimaryPortDir::kRef) ? static_cast<PrimaryPortDir>(b)
                                                           : PrimaryPortDir::kInput;
  };
  IrPartitionManifestData m{
      .schema_tag = FbStr(fb.schema_tag()),
      .module_name = FbStr(fb.module_name()),
      .library = FbStr(fb.library()),
      .partition_key_hex = FbStr(fb.partition_key_hex()),
      .ir_blob_key_hex = FbStr(fb.ir_blob_key_hex()),
      .module_source_hash = FbStr(fb.module_source_hash()),
      .ir_layout_fingerprint = fb.ir_layout_fingerprint(),
      .ir_schema_version = fb.ir_schema_version(),
      .unit_exp = fb.unit_exp(),
      .precision_exp = fb.precision_exp(),
      .has_non_delay_one_step = fb.has_non_delay_one_step(),
      .has_process_templates = fb.has_process_templates(),
      .eligibility_flags = fb.eligibility_flags(),
  };
  ForEachFb(fb.resolved_params(), [&](const auto& p) {
    m.resolved_params.push_back({FbStr(p.name()), FbStr(p.value_text()), p.is_type()});
  });
  ForEachFb(fb.ports(), [&](const auto& pt) {
    std::vector<int32_t> udims;
    if (const auto* ud = pt.unpacked_dims(); ud != nullptr) udims.assign(ud->begin(), ud->end());
    m.ports.push_back({FbStr(pt.name()), to_dir(pt.dir()), pt.width(), pt.is_signed(),
                       pt.four_state(), pt.is_net(), to_nk(pt.net_kind()), pt.packed_msb(),
                       pt.packed_lsb(), std::move(udims)});
  });
  ForEachFb(fb.pkg_imports(), [&](const auto& pk) {
    m.imports.pkg_imports.push_back({FbStr(pk.package_name()), pk.interface_hash_lo(),
                                     pk.interface_hash_hi(), FbStr(pk.source_hash()),
                                     pk.used_in_const_eval()});
  });
  ForEachFb(fb.child_deps(), [&](const auto& ch) {
    m.imports.child_deps.push_back({FbStr(ch.unit_name()), FbStr(ch.library()),
                                    FbStr(ch.source_hash()), ch.interface_hash_lo(),
                                    ch.interface_hash_hi(), ch.is_nested_partition_stub()});
  });
  ForEachFb(fb.href_rules(),
            [&](const auto& r) { m.href_rules.push_back({FbStr(r.path_pattern()), r.perms()}); });
  ForEachFb(fb.export_signals(), [&](const auto& s) {
    std::vector<int32_t> adims;
    if (const auto* ad = s.array_dims(); ad != nullptr) adims.assign(ad->begin(), ad->end());
    m.export_signals.push_back({FbStr(s.rel_path()), s.width(), s.is_signed(), s.four_state(),
                                s.is_net(), to_nk(s.net_kind()), s.is_array(),
                                s.array_elem_count(), s.array_low(), s.array_high(),
                                std::move(adims)});
  });
  ForEachFb(fb.export_scopes(), [&](const auto& sc) {
    m.export_scopes.push_back({FbStr(sc.rel_path()), FbStr(sc.module_name()), sc.is_interface()});
  });
  return m;
}

Status ValidateIrPartitionManifest(const IrPartitionManifestData& manifest) {
  if (manifest.schema_tag != kIrPartitionSchemaTag) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid IR partition schema_tag '{}' (expected '{}')",
                                    manifest.schema_tag, kIrPartitionSchemaTag)));
  }
  if (!IsValidSvIdent(manifest.module_name)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("invalid IR partition module_name '{}'", manifest.module_name)));
  }
  if (!manifest.library.empty() && !IsValidSvIdent(manifest.library)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("invalid IR partition library '{}'", manifest.library)));
  }
  if (!cache::Blake3Digest::FromHex(manifest.partition_key_hex).has_value() ||
      !cache::Blake3Digest::FromHex(manifest.ir_blob_key_hex).has_value() ||
      manifest.module_source_hash.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, "invalid IR partition digest or source hash field"));
  }
  for (const auto& p : manifest.resolved_params) {
    if (!IsValidSvIdent(p.name) || !IsSafeParamValueText(p.value_text)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("invalid IR partition param '{}'", p.name)));
    }
  }
  for (const auto& pt : manifest.ports) {
    if (!IsValidSvIdent(pt.name) || (pt.unpacked_dims.size() % 2u) != 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("invalid IR partition port '{}'", pt.name)));
    }
  }
  for (const auto& pk : manifest.imports.pkg_imports) {
    if (!IsValidSvIdent(pk.package_name)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("invalid IR partition pkg import '{}'", pk.package_name)));
    }
  }
  for (const auto& ch : manifest.imports.child_deps) {
    if (!IsValidSvIdent(ch.unit_name)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("invalid IR partition child dep '{}'", ch.unit_name)));
    }
  }
  for (const auto& sc : manifest.export_scopes) {
    if (!IsValidDotPath(sc.rel_path)) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("invalid IR partition export scope '{}'", sc.rel_path)));
    }
  }
  for (const auto& sig : manifest.export_signals) {
    if (!IsValidDotPath(sig.rel_path) || (sig.array_dims.size() % 2u) != 0u) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("invalid IR partition export signal '{}'", sig.rel_path)));
    }
  }
  return OkStatus();
}

}  // namespace svpp::frontend
