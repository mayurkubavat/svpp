/// @file cli_msie.cpp
/// @brief MSIE-Lite primary snapshot elaboration, HREF auto-discovery, CAS storage,
///        and secondary overlay linking CLI driver (`apps/svpp`).

#include "cli_msie.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "cli_build_stages.hpp"
#include "cli_compat.hpp"
#include "cli_ir_cache.hpp"
#include "cli_log.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/msie_split.hpp"
#include "svpp/ir/relocate.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::cli {

namespace {

constexpr std::string_view kPrimarySnapshotRefSchema = "svpp.primary_snapshot_ref/1";
std::atomic<uint64_t> g_atomic_tmp_seq{0u};

uint64_t CurrentPidU64() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(::_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

std::filesystem::path ResolveAbsPath(const std::filesystem::path& p) {
  std::error_code ec;
  const auto abs = std::filesystem::absolute(p, ec);
  return ec ? p : abs.lexically_normal();
}

std::string GetJsonStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) return {};
  yyjson_val* v = yyjson_obj_get(obj, key);
  return (v != nullptr && yyjson_is_str(v)) ? std::string(yyjson_get_str(v)) : std::string{};
}

svpp::Result<std::string> ReadTextFile(const std::filesystem::path& path, std::string_view label) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed to open {} '{}'", label, path.string())));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  if (ifs.bad()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed reading {} '{}'", label, path.string())));
  }
  return ss.str();
}

svpp::Status AtomicWriteTextFile(const std::filesystem::path& target, std::string_view content) {
  SVPP_RETURN_IF_ERROR(svpp::base::EnsureParentDir(target));
  const uint64_t seq = g_atomic_tmp_seq.fetch_add(1u, std::memory_order_relaxed);
  std::filesystem::path tmp = target;
  tmp += fmt::format(".tmp.{}.{}", CurrentPidU64(), seq);
  {
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo, fmt::format("failed creating temp file '{}'", tmp.string())));
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    if (!ofs.good()) {
      std::error_code rm_ec;
      (void)std::filesystem::remove(tmp, rm_ec);
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo, fmt::format("failed writing temp file '{}'", tmp.string())));
    }
  }
  std::error_code ren_ec;
  std::filesystem::rename(tmp, target, ren_ec);
  if (ren_ec) {
    std::error_code rm_ec;
    (void)std::filesystem::remove(tmp, rm_ec);
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo,
        fmt::format("failed publishing '{}': {}", target.string(), ren_ec.message())));
  }
  return svpp::OkStatus();
}

std::filesystem::path ResolveMsieCasDir(
    const svpp::frontend::ElaborateSnapshotOptions& eopts,
    const std::optional<std::filesystem::path>& requested_snap_out) {
  if (eopts.cache_dir.has_value() && !eopts.cache_dir->empty()) {
    return ResolveAbsPath(*eopts.cache_dir);
  }
  const auto def = svpp::cache::ResolveDefaultCacheDir();
  if (!def.disabled && !def.dir.empty()) return ResolveAbsPath(def.dir);
  const std::filesystem::path base =
      (requested_snap_out.has_value() && requested_snap_out->has_parent_path() &&
       !requested_snap_out->parent_path().empty())
          ? requested_snap_out->parent_path()
          : eopts.lib_root_dir;
  return ResolveAbsPath(base / ".svpp_cache");
}

svpp::cache::Blake3Digest ComputePrimarySnapshotKey(
    const svpp::frontend::PrimarySnapshotMetadata& meta) {
  svpp::cache::Blake3Stream h;
  h.UpdateLenPrefixed(svpp::frontend::kPrimarySnapshotSchemaTag);
  h.UpdateLenPrefixed(meta.top_module);
  h.UpdateLenPrefixed(meta.ir_blob_key_hex);
  h.UpdateU32(meta.ir_schema_version);
  h.UpdateU64(meta.ir_layout_fingerprint);
  h.UpdateU32(static_cast<uint32_t>(meta.unit_exp));
  h.UpdateU32(static_cast<uint32_t>(meta.precision_exp));
  h.UpdateU8(meta.has_non_delay_one_step ? 1u : 0u);

  h.UpdateU64(meta.href_rules.size());
  for (const auto& r : meta.href_rules) {
    h.UpdateLenPrefixed(r.path_pattern);
    h.UpdateU8(r.permissions);
  }
  h.UpdateU64(meta.params.size());
  for (const auto& p : meta.params) {
    h.UpdateLenPrefixed(p.name);
    h.UpdateLenPrefixed(p.value_text);
    h.UpdateU8(p.is_type ? 1u : 0u);
  }
  h.UpdateU64(meta.ports.size());
  for (const auto& pt : meta.ports) {
    h.UpdateLenPrefixed(pt.name);
    h.UpdateU8(static_cast<uint8_t>(pt.dir));
    h.UpdateU32(pt.width);
    h.UpdateU8(pt.is_signed ? 1u : 0u);
    h.UpdateU8(pt.four_state ? 1u : 0u);
    h.UpdateU8(pt.is_net ? 1u : 0u);
    h.UpdateU8(static_cast<uint8_t>(pt.net_kind));
    h.UpdateU32(static_cast<uint32_t>(pt.packed_msb));
    h.UpdateU32(static_cast<uint32_t>(pt.packed_lsb));
    h.UpdateU64(pt.unpacked_dims.size());
    for (int32_t d : pt.unpacked_dims) h.UpdateU32(static_cast<uint32_t>(d));
  }
  h.UpdateU64(meta.export_signals.size());
  for (const auto& s : meta.export_signals) {
    h.UpdateLenPrefixed(s.rel_path);
    h.UpdateU32(s.width);
    h.UpdateU8(s.is_signed ? 1u : 0u);
    h.UpdateU8(s.four_state ? 1u : 0u);
    h.UpdateU8(s.is_net ? 1u : 0u);
    h.UpdateU8(static_cast<uint8_t>(s.net_kind));
    h.UpdateU8(s.is_array ? 1u : 0u);
    h.UpdateU32(s.array_elem_count);
    h.UpdateU32(static_cast<uint32_t>(s.array_low));
    h.UpdateU32(static_cast<uint32_t>(s.array_high));
    h.UpdateU64(s.array_dims.size());
    for (int32_t d : s.array_dims) h.UpdateU32(static_cast<uint32_t>(d));
  }
  h.UpdateU64(meta.export_scopes.size());
  for (const auto& sc : meta.export_scopes) {
    h.UpdateLenPrefixed(sc.rel_path);
    h.UpdateLenPrefixed(sc.module_name);
    h.UpdateU8(sc.is_interface ? 1u : 0u);
  }
  return h.Finalize();
}

svpp::Result<svpp::frontend::LogicalLibrary> LoadLogicalLibForMsie(
    const svpp::frontend::ElaborateSnapshotOptions& eopts, std::string_view lib_name) {
  if (const auto pit = eopts.library_paths.find(std::string(lib_name));
      pit != eopts.library_paths.end() && !pit->second.empty()) {
    const std::filesystem::path norm = pit->second.lexically_normal();
    return svpp::frontend::LoadLogicalLibrary(norm.parent_path(), norm.filename().string());
  }
  return svpp::frontend::LoadLogicalLibrary(eopts.lib_root_dir, lib_name);
}

bool HasUnitInConfiguredLibraries(const svpp::frontend::ElaborateSnapshotOptions& eopts,
                                  std::string_view unit_name) {
  std::vector<std::string> libs = eopts.library_search_order;
  if (libs.empty()) libs.emplace_back("work");
  for (const std::string& lib_name : libs) {
    auto lib = LoadLogicalLibForMsie(eopts, lib_name);
    if (lib.has_value() && lib->FindUnit(unit_name) != nullptr) return true;
  }
  return false;
}

svpp::Result<svpp::frontend::HrefManifest> RunGenHrefDiscovery(
    const ParsedInputs& in, const svpp::frontend::ElaborateSnapshotOptions& eopts,
    std::string_view primary_top, const std::filesystem::path& out_path) {
  std::vector<std::filesystem::path> tb_files;
  std::unordered_set<std::string> seen;
  auto push_file = [&](const std::filesystem::path& p) {
    if (p.empty()) return;
    const std::filesystem::path abs = ResolveAbsPath(p);
    if (seen.insert(abs.string()).second) tb_files.push_back(abs);
  };

  std::vector<std::string> search_libs = eopts.library_search_order;
  if (search_libs.empty() && in.files.empty()) search_libs.emplace_back("work");
  for (const std::string& lib_name : search_libs) {
    SVPP_ASSIGN_OR_RETURN(auto lib, LoadLogicalLibForMsie(eopts, lib_name));
    for (const auto& u : lib.units) {
      if (u.name == primary_top) continue;
      std::error_code ec;
      const std::filesystem::path cached =
          u.cached_source_relpath.empty() ? std::filesystem::path{}
                                          : (lib.library_dir / u.cached_source_relpath);
      if (!cached.empty() && std::filesystem::is_regular_file(cached, ec) && !ec) {
        push_file(cached);
      } else if (!u.source_path.empty()) {
        push_file(std::filesystem::path(u.source_path));
      }
    }
  }
  for (const auto& f : in.files) push_file(f);
  if (tb_files.empty()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        "--gen-href found no testbench source files in -L libraries or input files"));
  }
  SVPP_ASSIGN_OR_RETURN(auto manifest,
                        svpp::frontend::AutoExtractHrefManifestFromTb(
                            tb_files, primary_top, in.comp_opts.include_dirs, in.comp_opts.defines));
  SVPP_RETURN_IF_ERROR(AtomicWriteTextFile(out_path, svpp::frontend::FormatHrefManifest(manifest)));
  return manifest;
}

struct ResolvedPrimaryRef {
  svpp::cache::Blake3Digest primary_key{};
  std::filesystem::path cas_dir;
  std::optional<std::filesystem::path> fallback_cas_dir;
};

svpp::Result<ResolvedPrimaryRef> ResolvePrimaryRefArg(
    std::string_view raw_ref, const ParsedInputs& in,
    const svpp::frontend::ElaborateSnapshotOptions& eopts,
    const std::optional<std::filesystem::path>& requested_snap_out) {
  const std::filesystem::path cand = ResolveCliPath(in.cli_cwd, raw_ref);
  std::error_code ec;
  if (std::filesystem::is_regular_file(cand, ec) && !ec) {
    SVPP_ASSIGN_OR_RETURN(const std::string raw, ReadTextFile(cand, "primary snapshot descriptor"));
    yyjson_doc* doc = yyjson_read(raw.data(), raw.size(), 0);
    if (doc == nullptr) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kIo,
          fmt::format("corrupt primary snapshot descriptor '{}'", cand.string())));
    }
    yyjson_val* root = yyjson_doc_get_root(doc);
    const std::string schema = GetJsonStr(root, "schema");
    const std::string key_hex = GetJsonStr(root, "primary_key");
    const std::string cas_dir_str = GetJsonStr(root, "cas_dir");
    yyjson_doc_free(doc);
    if (schema != kPrimarySnapshotRefSchema) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("invalid primary snapshot descriptor schema '{}' in '{}'", schema,
                      cand.string())));
    }
    SVPP_ASSIGN_OR_RETURN(const auto digest, svpp::cache::Blake3Digest::FromHex(key_hex));
    ResolvedPrimaryRef out{.primary_key = digest};
    const std::filesystem::path default_cas = ResolveMsieCasDir(eopts, requested_snap_out);
    const bool explicit_cache_dir = eopts.cache_dir.has_value() && !eopts.cache_dir->empty();
    if (!cas_dir_str.empty()) {
      std::filesystem::path desc_cas(cas_dir_str);
      if (desc_cas.is_relative() && cand.has_parent_path() && !cand.parent_path().empty()) {
        desc_cas = (cand.parent_path() / desc_cas).lexically_normal();
      }
      desc_cas = ResolveAbsPath(desc_cas);
      if (explicit_cache_dir) {
        out.cas_dir = default_cas;
        if (desc_cas != default_cas) out.fallback_cas_dir = std::move(desc_cas);
      } else {
        out.cas_dir = std::move(desc_cas);
        if (out.cas_dir != default_cas) out.fallback_cas_dir = default_cas;
      }
    } else {
      out.cas_dir = default_cas;
    }
    return out;
  }

  auto digest = svpp::cache::Blake3Digest::FromHex(raw_ref);
  if (!digest.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("--primary '{}' is neither an existing primary descriptor file nor a "
                    "64-hex BLAKE3 key",
                    raw_ref)));
  }
  return ResolvedPrimaryRef{
      .primary_key = *digest,
      .cas_dir = ResolveMsieCasDir(eopts, requested_snap_out),
      .fallback_cas_dir = std::nullopt,
  };
}

int FailCli(const svpp::Error& err, const ParsedInputs& in, bool json_mode) {
  PrintCliError(err, in.diag_opts, json_mode);
  return static_cast<int>(err.CliExitCode());
}

int ReportElabFailure(const svpp::Error& err, const svpp::DiagnosticBag& diags,
                      const svpp::lang::SourceManager* sources, const ParsedInputs& in,
                      bool json_mode) {
  if (diags.HasErrors()) {
    PrintDiagnostics(diags, sources, in.diag_opts, json_mode, true);
    PrintWaiverReportIfRequested(diags, in.diag_opts);
    return static_cast<int>(diags.DetermineExitCode());
  }
  if (!diags.Empty()) PrintDiagnostics(diags, sources, in.diag_opts, false, false);
  PrintWaiverReportIfRequested(diags, in.diag_opts);
  return FailCli(err, in, json_mode);
}

int RunPrimaryMode(const ParsedInputs& in, svpp::frontend::ElaborateSnapshotOptions& eopts,
                   const MsieElaborateOptions& msie_opts,
                   const std::optional<svpp::frontend::HrefManifest>& discovered_href,
                   const std::optional<std::filesystem::path>& requested_snap_out,
                   bool json_mode) {
  svpp::frontend::HrefManifest active_href;
  if (discovered_href.has_value()) {
    active_href = *discovered_href;
  } else if (msie_opts.href_path.has_value()) {
    auto parsed = svpp::frontend::ParseHrefFile(*msie_opts.href_path);
    if (!parsed.has_value()) return FailCli(parsed.error(), in, json_mode);
    active_href = std::move(*parsed);
  }
  if (!active_href.Empty()) eopts.compile_opts.href_manifest = active_href;
  eopts.top_module = *msie_opts.primary_top;
  eopts.top_modules = {*msie_opts.primary_top};

  svpp::DiagnosticBag elab_diags;
  std::shared_ptr<svpp::lang::SourceManager> elab_sources;
  eopts.diagnostics_out = &elab_diags;
  eopts.sources_out = &elab_sources;

  auto snap = svpp::frontend::ElaborateFromLibraries(eopts);
  if (!snap.has_value()) {
    return ReportElabFailure(snap.error(), elab_diags, elab_sources.get(), in, json_mode);
  }
  if (!snap->diagnostics.Empty()) {
    PrintDiagnostics(snap->diagnostics, snap->sources.get(), in.diag_opts, false, false);
  }
  PrintWaiverReportIfRequested(snap->diagnostics, in.diag_opts);

  if (!CanUseBinaryIrCache(snap->design)) {
    const std::string_view reason = BinaryIrCacheIneligibilityReason(snap->design);
    return FailCli(svpp::Error::Make(
                       svpp::ErrorCode::kUnsupportedConstruct,
                       fmt::format("primary snapshot '{}' is ineligible for binary IR caching: {}",
                                   *msie_opts.primary_top,
                                   reason.empty() ? "unsupported construct" : reason)),
                   in, json_mode);
  }

  std::vector<std::string> dep_files;
  std::unordered_set<std::string> seen_deps;
  auto add_dep = [&](const std::string& p) {
    if (!p.empty() && seen_deps.insert(p).second) dep_files.push_back(p);
  };
  for (const auto& se : snap->resolved_sources) add_dep(se.virtual_path);
  for (const auto& sf : snap->design.files) add_dep(sf.path);

  auto meta_res = svpp::frontend::ExtractPrimarySnapshotMetadata(snap->design, active_href,
                                                                 dep_files);
  if (!meta_res.has_value()) return FailCli(meta_res.error(), in, json_mode);
  svpp::frontend::PrimarySnapshotMetadata meta = std::move(*meta_res);

  auto ir_buf_res = svpp::sim::SerializeSimDesignToBuffer(snap->design);
  if (!ir_buf_res.has_value()) return FailCli(ir_buf_res.error(), in, json_mode);
  const svpp::cache::Blake3Digest ir_blob_digest =
      svpp::cache::Blake3Stream::HashBytes(*ir_buf_res);
  meta.ir_blob_key_hex = ir_blob_digest.ToHex();
  meta.ir_schema_version = svpp::sim::kIrCacheSchemaVersion;
  meta.ir_layout_fingerprint = svpp::sim::kIrCacheLayoutFingerprint;

  const svpp::cache::Blake3Digest primary_digest = ComputePrimarySnapshotKey(meta);
  meta.primary_key_hex = primary_digest.ToHex();

  const std::filesystem::path cas_dir = ResolveMsieCasDir(eopts, requested_snap_out);
  const svpp::cache::CasStore cas(cas_dir);
  if (auto st = cas.PutPrimarySnapshotIrBlob(ir_blob_digest, *ir_buf_res); !st.has_value()) {
    return FailCli(st.error(), in, json_mode);
  }
  const std::vector<uint8_t> fb_bytes = svpp::frontend::EncodePrimarySnapshotManifest(meta);
  if (auto st = cas.PutPrimarySnapshotManifest(primary_digest, fb_bytes); !st.has_value()) {
    return FailCli(st.error(), in, json_mode);
  }

  if (requested_snap_out.has_value()) {
    yyjson_mut_doc* ref_doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* ref_root = yyjson_mut_obj(ref_doc);
    yyjson_mut_doc_set_root(ref_doc, ref_root);
    yyjson_mut_obj_add_strncpy(ref_doc, ref_root, "schema", kPrimarySnapshotRefSchema.data(),
                               kPrimarySnapshotRefSchema.size());
    yyjson_mut_obj_add_strcpy(ref_doc, ref_root, "primary_key", meta.primary_key_hex.c_str());
    yyjson_mut_obj_add_strcpy(ref_doc, ref_root, "ir_blob_key", meta.ir_blob_key_hex.c_str());
    yyjson_mut_obj_add_strcpy(ref_doc, ref_root, "top_module", meta.top_module.c_str());
    yyjson_mut_obj_add_strcpy(ref_doc, ref_root, "cas_dir", cas_dir.string().c_str());
    if (auto wst = AtomicWriteTextFile(*requested_snap_out, WriteMut(ref_doc) + "\n");
        !wst.has_value()) {
      return FailCli(wst.error(), in, json_mode);
    }
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.elaborate/1");
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_str(doc, root, "msie_mode", "primary");
    yyjson_mut_obj_add_strcpy(doc, root, "top_module", meta.top_module.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "primary_key", meta.primary_key_hex.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "ir_blob_key", meta.ir_blob_key_hex.c_str());
    yyjson_mut_obj_add_strcpy(doc, root, "cas_dir", cas_dir.string().c_str());
    yyjson_mut_obj_add_uint(doc, root, "export_signals", meta.export_signals.size());
    yyjson_mut_obj_add_uint(doc, root, "export_scopes", meta.export_scopes.size());
    if (requested_snap_out.has_value()) {
      yyjson_mut_obj_add_strcpy(doc, root, "snapshot", requested_snap_out->string().c_str());
    }
    CliPrintStdout(WriteMut(doc) + "\n");
  }
  return 0;
}

int RunSecondaryMode(const ParsedInputs& in, svpp::frontend::ElaborateSnapshotOptions& eopts,
                     const MsieElaborateOptions& msie_opts,
                     const std::optional<std::filesystem::path>& requested_snap_out,
                     const std::optional<std::filesystem::path>& emit_native_dir, bool json_mode) {
  auto ref_res = ResolvePrimaryRefArg(*msie_opts.primary_ref, in, eopts, requested_snap_out);
  if (!ref_res.has_value()) return FailCli(ref_res.error(), in, json_mode);

  std::filesystem::path active_cas_dir = ref_res->cas_dir;
  auto load_manifest = [&](const std::filesystem::path& dir)
      -> svpp::Result<std::optional<svpp::cache::MappedPrimarySnapshot>> {
    return svpp::cache::CasStore(dir).LoadPrimarySnapshotManifest(ref_res->primary_key);
  };
  auto mapped_res = load_manifest(active_cas_dir);
  if ((!mapped_res.has_value() || !mapped_res->has_value()) &&
      ref_res->fallback_cas_dir.has_value()) {
    auto fb_res = load_manifest(*ref_res->fallback_cas_dir);
    if (fb_res.has_value() && fb_res->has_value()) {
      active_cas_dir = *ref_res->fallback_cas_dir;
      mapped_res = std::move(fb_res);
    }
  }
  if (!mapped_res.has_value()) return FailCli(mapped_res.error(), in, json_mode);
  if (!mapped_res->has_value() || (*mapped_res)->Root() == nullptr) {
    return FailCli(svpp::Error::Make(
                       svpp::ErrorCode::kIo,
                       fmt::format("primary snapshot manifest '{}' not found or corrupt in CAS '{}'",
                                   ref_res->primary_key.ToHex(), active_cas_dir.string())),
                   in, json_mode);
  }

  const svpp::frontend::PrimarySnapshotMetadata meta =
      svpp::frontend::DecodePrimarySnapshotManifest(*(*mapped_res)->Root());
  if (meta.schema_tag != svpp::frontend::kPrimarySnapshotSchemaTag) {
    return FailCli(
        svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("primary snapshot manifest schema_tag mismatch (found '{}', expected '{}')",
                        meta.schema_tag, svpp::frontend::kPrimarySnapshotSchemaTag)),
        in, json_mode);
  }
  const std::string expected_primary_key = ref_res->primary_key.ToHex();
  if (meta.primary_key_hex != expected_primary_key) {
    return FailCli(
        svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("primary snapshot manifest key mismatch (found '{}', expected '{}')",
                        meta.primary_key_hex, expected_primary_key)),
        in, json_mode);
  }
  if (auto vst = svpp::frontend::ValidatePrimarySnapshotMetadata(meta); !vst.has_value()) {
    return FailCli(vst.error(), in, json_mode);
  }
  if (ComputePrimarySnapshotKey(meta) != ref_res->primary_key) {
    return FailCli(
        svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("primary snapshot manifest content hash mismatch for key '{}' in CAS '{}'",
                        expected_primary_key, active_cas_dir.string())),
        in, json_mode);
  }
  if (meta.ir_schema_version != svpp::sim::kIrCacheSchemaVersion ||
      meta.ir_layout_fingerprint != svpp::sim::kIrCacheLayoutFingerprint) {
    return FailCli(
        svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("primary snapshot '{}' IR schema/layout mismatch (found v{}/{:016x}, "
                        "expected v{}/{:016x}); rebuild primary snapshot",
                        meta.top_module, meta.ir_schema_version, meta.ir_layout_fingerprint,
                        svpp::sim::kIrCacheSchemaVersion, svpp::sim::kIrCacheLayoutFingerprint)),
        in, json_mode);
  }
  auto ir_digest = svpp::cache::Blake3Digest::FromHex(meta.ir_blob_key_hex);
  if (!ir_digest.has_value()) return FailCli(ir_digest.error(), in, json_mode);
  auto ir_blob_res = svpp::cache::CasStore(active_cas_dir).LoadPrimarySnapshotIrBlob(*ir_digest);
  if (!ir_blob_res.has_value()) return FailCli(ir_blob_res.error(), in, json_mode);
  if (!ir_blob_res->has_value()) {
    return FailCli(svpp::Error::Make(
                       svpp::ErrorCode::kIo,
                       fmt::format("primary snapshot IR blob '{}' not found or corrupt in CAS '{}'",
                                   meta.ir_blob_key_hex, active_cas_dir.string())),
                   in, json_mode);
  }
  if (svpp::cache::Blake3Stream::HashBytes(**ir_blob_res) != *ir_digest) {
    return FailCli(
        svpp::Error::Make(
            svpp::ErrorCode::kIo,
            fmt::format("primary snapshot IR blob '{}' failed BLAKE3 integrity verification",
                        meta.ir_blob_key_hex)),
        in, json_mode);
  }
  auto primary_design_res = svpp::sim::DeserializeSimDesignFromBuffer(**ir_blob_res);
  if (!primary_design_res.has_value()) return FailCli(primary_design_res.error(), in, json_mode);

  eopts.unit_stub_overrides.insert_or_assign(meta.top_module,
                                             svpp::frontend::GeneratePrimaryBlackboxStub(meta));

  svpp::DiagnosticBag elab_diags;
  std::shared_ptr<svpp::lang::SourceManager> elab_sources;
  eopts.diagnostics_out = &elab_diags;
  eopts.sources_out = &elab_sources;

  auto snap = svpp::frontend::ElaborateFromLibraries(eopts);
  if (!snap.has_value()) {
    return ReportElabFailure(snap.error(), elab_diags, elab_sources.get(), in, json_mode);
  }

  std::string fallback_reason;
  bool msie_fallback = false;
  svpp::ir::LinkSplitResult link_telemetry;
  if (meta.has_non_delay_one_step && snap->design.timescale.precision_exp < meta.precision_exp) {
    fallback_reason = fmt::format(
        "primary '{}' contains non-#1step delays at precision 10^{}s while overlay requires "
        "finer precision 10^{}s",
        meta.top_module, meta.precision_exp, snap->design.timescale.precision_exp);
  } else {
    svpp::ir::LinkSplitOptions link_opts;
    link_opts.primary_top_module = meta.top_module;
    for (const auto& pm : meta.params) {
      link_opts.primary_resolved_params.emplace(pm.name, pm.value_text);
    }
    auto link_res =
        svpp::ir::LinkPrimaryAndOverlay(*primary_design_res, std::move(snap->design), link_opts);
    if (!link_res.has_value()) {
      fallback_reason = link_res.error().message;
    } else {
      link_telemetry.mounted_instances = link_res->mounted_instances;
      link_telemetry.remapped_signals = link_res->remapped_signals;
      link_telemetry.merged_inout_nets = link_res->merged_inout_nets;
      link_telemetry.deduped_pkg_syms = link_res->deduped_pkg_syms;
      snap->design = std::move(link_res->design);
      snap->design_hash = svpp::frontend::ComputeSimDesignHash(snap->design);
    }
  }

  if (!fallback_reason.empty()) {
    if (!HasUnitInConfiguredLibraries(eopts, meta.top_module)) {
      return FailCli(
          svpp::Error::Make(
              svpp::ErrorCode::kElaboration,
              fmt::format("MSIE-Lite split link failed for primary '{}' ({}); monolithic fallback "
                          "unavailable because '{}' is not present in configured -L libraries",
                          meta.top_module, fallback_reason, meta.top_module)),
          in, json_mode);
    }
    if (!json_mode) {
      CliPrintStderr(
          fmt::format("sv++: note: MSIE-Lite fallback to monolithic elaboration for '{}': {}\n",
                      meta.top_module, fallback_reason));
    }
    eopts.unit_stub_overrides.clear();
    elab_diags = svpp::DiagnosticBag{};
    elab_sources.reset();
    snap = svpp::frontend::ElaborateFromLibraries(eopts);
    if (!snap.has_value()) {
      return ReportElabFailure(snap.error(), elab_diags, elab_sources.get(), in, json_mode);
    }
    msie_fallback = true;
  }

  if (!snap->diagnostics.Empty()) {
    PrintDiagnostics(snap->diagnostics, snap->sources.get(), in.diag_opts, false, false);
  }
  PrintWaiverReportIfRequested(snap->diagnostics, in.diag_opts);
  if (auto dst = EmitDpiExportStubIfRequested(in, snap->design); !dst.has_value()) {
    return FailCli(dst.error(), in, json_mode);
  }

  bool wrote_binary_cache = false;
  if (requested_snap_out.has_value()) {
    snap->snapshot_path = *requested_snap_out;
    if (auto sst = SaveSnapshotWithBinaryCache(*snap, *requested_snap_out, &wrote_binary_cache);
        !sst.has_value()) {
      return FailCli(sst.error(), in, json_mode);
    }
    if (!msie_fallback && !wrote_binary_cache) {
      std::error_code rm_ec;
      (void)std::filesystem::remove(*requested_snap_out, rm_ec);
      (void)std::filesystem::remove(BinaryIrCachePathForSnapshot(*requested_snap_out), rm_ec);
      return FailCli(
          svpp::Error::Make(
              svpp::ErrorCode::kIo,
              fmt::format("failed to write required binary IR cache sidecar for split snapshot '{}'",
                          requested_snap_out->string())),
          in, json_mode);
    }
  }

  std::optional<std::filesystem::path> native_lib_out;
  if (emit_native_dir.has_value()) {
    auto nres = EmitNativeCompiledModel(snap->design, *emit_native_dir);
    if (!nres.has_value()) return FailCli(nres.error(), in, json_mode);
    native_lib_out = std::move(*nres);
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.elaborate/1");
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_str(doc, root, "msie_mode", "secondary");
    yyjson_mut_obj_add_strcpy(doc, root, "primary_key", expected_primary_key.c_str());
    yyjson_mut_obj_add_uint(doc, root, "mounted_instances", link_telemetry.mounted_instances);
    yyjson_mut_obj_add_uint(doc, root, "remapped_signals", link_telemetry.remapped_signals);
    yyjson_mut_obj_add_uint(doc, root, "merged_inout_nets", link_telemetry.merged_inout_nets);
    yyjson_mut_obj_add_uint(doc, root, "deduped_pkg_syms", link_telemetry.deduped_pkg_syms);
    yyjson_mut_obj_add_bool(doc, root, "msie_fallback", msie_fallback);
    yyjson_mut_obj_add_strcpy(doc, root, "top_module", snap->top_module.c_str());
    yyjson_mut_val* tarr = yyjson_mut_arr(doc);
    for (const std::string& tm : snap->top_modules) {
      yyjson_mut_arr_add_strcpy(doc, tarr, tm.c_str());
    }
    yyjson_mut_obj_add_val(doc, root, "top_modules", tarr);
    yyjson_mut_obj_add_uint(doc, root, "design_hash", snap->design_hash);
    yyjson_mut_obj_add_uint(doc, root, "total_partitions", snap->cache_stats.total_partitions);
    yyjson_mut_obj_add_uint(doc, root, "cache_hits", snap->cache_stats.cache_hits);
    yyjson_mut_obj_add_uint(doc, root, "cache_misses", snap->cache_stats.cache_misses);
    yyjson_mut_obj_add_uint(doc, root, "sema_cache_hits", snap->cache_stats.sema_cache_hits);
    yyjson_mut_obj_add_bool(doc, root, "binary_cache", wrote_binary_cache);
    yyjson_mut_obj_add_uint(doc, root, "elab_wall_us", snap->cache_stats.elab_wall_us);
    if (!snap->snapshot_path.empty()) {
      yyjson_mut_obj_add_strcpy(doc, root, "snapshot", snap->snapshot_path.string().c_str());
    }
    if (native_lib_out.has_value()) {
      yyjson_mut_obj_add_strcpy(doc, root, "native_lib", native_lib_out->string().c_str());
    }
    CliPrintStdout(WriteMut(doc) + "\n");
  }
  return 0;
}

}  // namespace

bool TryConsumeMsieElaborateOption(int argc, char** argv, int& i, const ParsedInputs& in,
                                   MsieElaborateOptions& opts, svpp::Status& err_out) {
  std::string_view val;
  if (MatchCliFlagValue(argc, argv, i, {"--primary-top"}, val, err_out)) {
    if (err_out.has_value()) opts.primary_top = std::string(val);
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"--primary"}, val, err_out)) {
    if (err_out.has_value()) opts.primary_ref = std::string(val);
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"--href"}, val, err_out)) {
    if (err_out.has_value()) opts.href_path = ResolveCliPath(in.cli_cwd, val);
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"--gen-href"}, val, err_out)) {
    if (err_out.has_value()) opts.gen_href_path = ResolveCliPath(in.cli_cwd, val);
    return true;
  }
  return false;
}

svpp::Status ValidateMsieElaborateOptions(const MsieElaborateOptions& opts) {
  if (opts.primary_top.has_value() && opts.primary_top->empty()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, "--primary-top requires a non-empty module name"));
  }
  if (opts.primary_ref.has_value() && opts.primary_ref->empty()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, "--primary requires a non-empty descriptor path or key"));
  }
  if (opts.primary_top.has_value() && opts.primary_ref.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, "cannot specify both --primary-top and --primary"));
  }
  if (opts.gen_href_path.has_value() && !opts.primary_top.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, "--gen-href requires --primary-top <mod>"));
  }
  if (opts.href_path.has_value() && opts.gen_href_path.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, "cannot specify both --href and --gen-href"));
  }
  if (opts.href_path.has_value() && !opts.primary_top.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, "--href requires --primary-top <mod>"));
  }
  return svpp::OkStatus();
}

int RunMsieElaborateFlow(const ParsedInputs& in, svpp::frontend::ElaborateSnapshotOptions& eopts,
                         const MsieElaborateOptions& msie_opts,
                         const std::optional<std::filesystem::path>& requested_snap_out,
                         const std::optional<std::filesystem::path>& emit_native_dir,
                         bool json_mode) {
  std::optional<svpp::frontend::HrefManifest> discovered_href;
  if (msie_opts.gen_href_path.has_value()) {
    auto href_res = RunGenHrefDiscovery(in, eopts, *msie_opts.primary_top, *msie_opts.gen_href_path);
    if (!href_res.has_value()) return FailCli(href_res.error(), in, json_mode);
    discovered_href = std::move(*href_res);
    if (!requested_snap_out.has_value() && !msie_opts.primary_ref.has_value()) {
      if (json_mode) {
        yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
        yyjson_mut_val* root = yyjson_mut_obj(doc);
        yyjson_mut_doc_set_root(doc, root);
        yyjson_mut_obj_add_str(doc, root, "schema", "svpp.elaborate/1");
        yyjson_mut_obj_add_str(doc, root, "status", "ok");
        yyjson_mut_obj_add_str(doc, root, "msie_mode", "gen_href");
        yyjson_mut_obj_add_strcpy(doc, root, "primary_top", msie_opts.primary_top->c_str());
        yyjson_mut_obj_add_strcpy(doc, root, "href_file",
                                  msie_opts.gen_href_path->string().c_str());
        yyjson_mut_obj_add_uint(doc, root, "href_rules", discovered_href->rules.size());
        CliPrintStdout(WriteMut(doc) + "\n");
      }
      return 0;
    }
  }
  if (msie_opts.primary_top.has_value()) {
    return RunPrimaryMode(in, eopts, msie_opts, discovered_href, requested_snap_out, json_mode);
  }
  return RunSecondaryMode(in, eopts, msie_opts, requested_snap_out, emit_native_dir, json_mode);
}

}  // namespace svpp::cli
