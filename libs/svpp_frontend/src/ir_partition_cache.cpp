/// @file ir_partition_cache.cpp
/// @brief CAS hydration, parallel miss lowering, and `LinkModulePartitions`
///        orchestration for per-module binary IR partition caching.

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if defined(SVPP_HAS_TASKFLOW)
#include <taskflow/algorithm/for_each.hpp>
#include <taskflow/taskflow.hpp>
#endif

#include "lower_internal.hpp"
#include "separate_compile_internal.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/ir_partition.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/relocate.hpp"
#include "unit_cas_bridge.hpp"

namespace svpp::frontend::sc_detail {

namespace {

[[nodiscard]] bool IsEnvNoCacheSet() noexcept {
  const char* raw = std::getenv("SVPP_NO_CACHE");
  if (raw == nullptr || raw[0] == '\0') return false;
  const std::string_view v(raw);
  return v == "1" || v == "true" || v == "TRUE" || v == "yes" || v == "YES" || v == "on" ||
         v == "ON";
}

[[nodiscard]] std::optional<std::filesystem::path> ResolvePartitionCasDir(
    const ElaborateSnapshotOptions& options, const CompileOptions& effective_compile_opts) {
  if (IsEnvNoCacheSet()) return std::nullopt;
  if (options.cache_dir.has_value() && !options.cache_dir->empty()) return *options.cache_dir;
  if (effective_compile_opts.unit_cache_dir.has_value() &&
      !effective_compile_opts.unit_cache_dir->empty()) {
    return *effective_compile_opts.unit_cache_dir;
  }
  return std::nullopt;
}

[[nodiscard]] std::string FormatScalarParamText(const Logic4& pval) {
  if (pval.IsKnown() && pval.IsSigned() && pval.Width() == 32u) {
    if (const auto u = pval.ToU64(); u.has_value()) {
      return std::to_string(static_cast<int32_t>(*u));
    }
  }
  std::string lit = pval.FormatCompactSv();
  if (pval.IsSigned()) {
    if (const size_t tick = lit.find('\''); tick != std::string::npos) {
      lit.insert(tick + 1u, 1u, 's');
    }
  }
  return lit;
}

[[nodiscard]] bool StmtHasNonOneStepDelay(const ir::IrStmt* stmt) noexcept {
  if (stmt == nullptr) return false;
  auto any_v = [](const std::vector<ir::IrStmtPtr>& v) noexcept {
    return std::ranges::any_of(
        v, [](const auto& s) noexcept { return StmtHasNonOneStepDelay(s.get()); });
  };
  return std::visit(
      [&](const auto& n) noexcept -> bool {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
          return !n.is_step || StmtHasNonOneStepDelay(n.body.get());
        } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
          return n.IntraDelay() != nullptr;
        } else if constexpr (std::is_same_v<T, ir::TriggerEventIrStmt>) {
          return n.delay != nullptr;
        } else if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
          return any_v(n.stmts);
        } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
          return StmtHasNonOneStepDelay(n.then_branch.get()) ||
                 StmtHasNonOneStepDelay(n.else_branch.get());
        } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
          return std::ranges::any_of(n.items, [](const auto& it) noexcept {
            return StmtHasNonOneStepDelay(it.body.get());
          });
        } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
          return any_v(n.init) || any_v(n.step) || StmtHasNonOneStepDelay(n.body.get());
        } else if constexpr (std::is_same_v<T, ir::ForkIrStmt>) {
          return any_v(n.branches);
        } else if constexpr (requires { n.body; }) {
          return StmtHasNonOneStepDelay(n.body.get());
        } else if constexpr (requires { n.pass_stmt; n.fail_stmt; }) {
          return StmtHasNonOneStepDelay(n.pass_stmt.get()) ||
                 StmtHasNonOneStepDelay(n.fail_stmt.get());
        } else if constexpr (std::is_same_v<T, std::unique_ptr<ir::AssertIrStmt>>) {
          return n != nullptr && (StmtHasNonOneStepDelay(n->pass_stmt.get()) ||
                                  StmtHasNonOneStepDelay(n->fail_stmt.get()));
        } else {
          return false;
        }
      },
      stmt->node);
}

[[nodiscard]] bool DesignHasNonOneStepDelay(const ir::SimDesign& d) noexcept {
  return !d.gls.specify_paths.empty() || !d.gls.timing_checks.empty() ||
         std::ranges::any_of(d.gate_switch.net_meta, [](const auto& m) noexcept {
           return m.has_net_delay || m.has_trireg_decay;
         }) ||
         std::ranges::any_of(d.gate_switch.driver_meta,
                             [](const auto& m) noexcept { return m.has_delay; }) ||
         std::ranges::any_of(d.process_templates, [](const auto& t) noexcept {
           return StmtHasNonOneStepDelay(t.body.get());
         }) ||
         std::ranges::any_of(d.processes, [](const auto& p) noexcept {
           return !p.template_id.IsValid() && StmtHasNonOneStepDelay(p.body.get());
         }) ||
         std::ranges::any_of(d.subprograms, [](const auto& sub) noexcept {
           return std::ranges::any_of(
               sub.body, [](const auto& s) noexcept { return StmtHasNonOneStepDelay(s.get()); });
         });
}

std::vector<PrimaryPortMeta> ExtractRootPorts(const ir::SimDesign& d, std::string_view mod_name) {
  std::vector<PrimaryPortMeta> ports;
  const auto rit = std::ranges::find_if(d.scopes, [&](const ir::SimScope& sc) noexcept {
    return !sc.parent.IsValid() && (sc.module_name == mod_name || sc.name == mod_name);
  });
  if (rit == d.scopes.end()) return ports;
  for (const SignalId sid : rit->signals) {
    if (!sid.IsValid() || sid.Index() >= d.signals.size()) continue;
    const auto& s = d.signals[sid.Index()];
    if (!s.is_port) continue;
    const auto dir = s.is_ref
                         ? PrimaryPortDir::kRef
                         : (s.is_inout ? PrimaryPortDir::kInout
                                       : (s.is_input_port ? PrimaryPortDir::kInput
                                                          : PrimaryPortDir::kOutput));
    ports.push_back({s.name, dir, s.width, s.is_signed, s.four_state, s.net_kind != NetKind::kVar,
                     s.net_kind, s.msb, s.lsb, {}});
  }
  return ports;
}

[[nodiscard]] std::optional<detail::PrebuiltUnitSvdb> BuildPrebuiltSvdb(
    const LibraryDiskData& ldata, const AnalyzedUnitRecord& rec, const std::string& content,
    const std::string& vpath) {
  if (rec.cached_svdb_relpath.empty()) return std::nullopt;
  const std::filesystem::path svdb_abs = ldata.lib.library_dir / rec.cached_svdb_relpath;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(svdb_abs, ec) || ec) return std::nullopt;
  return detail::PrebuiltUnitSvdb{
      .svdb_path = svdb_abs,
      .virtual_path = vpath,
      .source_content_digest = cache::Blake3Stream::HashBytes(content),
      .source_hash = rec.source_hash,
      .included_files = rec.included_files,
      .analyze_defines = ldata.defines,
      .analyze_include_dirs = ldata.include_dirs,
      .analyze_lrm_edition = rec.analyze_lrm_edition,
      .analyze_enabled_editions = rec.analyze_enabled_editions,
      .analyze_disabled_features = rec.analyze_disabled_features,
      .analyze_vcs_compat_ops = rec.analyze_vcs_compat_ops,
      .has_resetall_or_defnet = rec.has_resetall_or_defnet,
      .has_protected_regions = rec.has_protected_regions,
      .has_included_inline_waivers = rec.has_included_inline_waivers,
      .has_persistent_directives = rec.has_persistent_directives,
  };
}

}  // namespace

std::optional<PartitionedElabOutput> TryElaborateFromLibrariesPartitioned(
    const ElaborateSnapshotOptions& options, std::span<const LibraryDiskData> libs,
    std::span<const ResolvedUnit> ordered_pkgs, std::span<const ResolvedUnit> ordered_units,
    std::span<const std::string> resolved_root_names, const CompileOptions& effective_compile_opts,
    uint32_t& fallbacks_out) {
  if (!options.enable_ir_partitions || !options.unit_stub_overrides.empty() ||
      options.config_name.has_value() || ordered_units.size() <= resolved_root_names.size()) {
    return std::nullopt;
  }
  const auto cas_dir_opt = ResolvePartitionCasDir(options, effective_compile_opts);
  if (!cas_dir_opt.has_value()) return std::nullopt;

  std::unordered_set<std::string> root_set(resolved_root_names.begin(), resolved_root_names.end());
  std::unordered_map<std::string, uint32_t> skey_counts;
  std::unordered_map<std::string, ResolvedUnit> unit_by_name;
  std::unordered_map<std::string, ResolvedUnit> pkg_by_name;
  std::unordered_set<std::string> known_packages;
  std::vector<std::pair<std::string, std::string>> all_unit_sources;
  all_unit_sources.reserve(ordered_pkgs.size() + ordered_units.size());

  auto source_of = [&](const ResolvedUnit& ru) -> const std::string* {
    const auto& src_map = libs[ru.lib_idx].lib.unit_sources;
    const auto it = src_map.find(ru.rec->cached_source_relpath);
    return (it != src_map.end()) ? &it->second : nullptr;
  };
  auto make_skey = [](const AnalyzedUnitRecord& rec) {
    return rec.library + ":" + rec.cached_source_relpath;
  };

  for (const ResolvedUnit& ru : ordered_pkgs) {
    ++skey_counts[make_skey(*ru.rec)];
    pkg_by_name.try_emplace(ru.rec->name, ru);
    known_packages.insert(ru.rec->name);
    if (const std::string* src = source_of(ru); src != nullptr) {
      all_unit_sources.emplace_back(ru.rec->name, *src);
    }
  }
  for (const ResolvedUnit& ru : ordered_units) {
    ++skey_counts[make_skey(*ru.rec)];
    unit_by_name.try_emplace(ru.rec->name, ru);
    if (const std::string* src = source_of(ru); src != nullptr) {
      all_unit_sources.emplace_back(ru.rec->name, *src);
    }
  }

  // Stage A: Static eligibility filtering + parametric header stub synthesis.
  struct CandidateInfo {
    ResolvedUnit ru;
    ModulePartitionEligibility elig;
    std::string stub_source;
  };
  std::unordered_map<std::string, CandidateInfo> active_candidates;
  const HrefManifest* href_ptr =
      effective_compile_opts.href_manifest ? &(*effective_compile_opts.href_manifest) : nullptr;
  for (const ResolvedUnit& ru : ordered_units) {
    const AnalyzedUnitRecord& rec = *ru.rec;
    if (root_set.contains(rec.name) || skey_counts[make_skey(rec)] > 1u) continue;
    const std::string* src = source_of(ru);
    if (src == nullptr) continue;
    std::unordered_set<std::string> closure_mods{rec.name};
    std::deque<const AnalyzedUnitRecord*> cq;
    cq.push_back(&rec);
    while (!cq.empty()) {
      const AnalyzedUnitRecord* cur = cq.front();
      cq.pop_front();
      for (const std::string& ref : cur->referenced_units) {
        if (const auto uit = unit_by_name.find(ref);
            uit != unit_by_name.end() && closure_mods.insert(ref).second) {
          cq.push_back(uit->second.rec);
        }
      }
    }
    auto elig = CheckModulePartitionEligibility(rec, *src, all_unit_sources,
                                                effective_compile_opts.cu_mode, href_ptr,
                                                &known_packages, &effective_compile_opts,
                                                &closure_mods);
    if (!elig.eligible) continue;
    auto stub = GenerateParametricHeaderStub(*src, rec.name);
    if (!stub.has_value()) continue;
    active_candidates.emplace(rec.name, CandidateInfo{ru, std::move(elig), std::move(*stub)});
  }
  if (active_candidates.empty()) return std::nullopt;

  auto build_host_skeleton = [&]() -> CompileResult {
    std::vector<std::pair<std::string, std::string>> vfiles;
    std::vector<std::optional<detail::PrebuiltUnitSvdb>> svdbs;
    std::unordered_set<std::string> emitted_skeys;
    bool any_svdb = false;
    auto push_real = [&](const ResolvedUnit& ru) {
      const std::string skey = make_skey(*ru.rec);
      if (!emitted_skeys.insert(skey).second) return;
      const std::string* src = source_of(ru);
      if (src == nullptr) return;
      const std::string vpath =
          ru.rec->source_path.empty() ? fmt::format("host_{}.sv", vfiles.size())
                                      : ru.rec->source_path;
      auto pre = BuildPrebuiltSvdb(libs[ru.lib_idx], *ru.rec, *src, vpath);
      if (pre.has_value()) any_svdb = true;
      svdbs.push_back(std::move(pre));
      vfiles.emplace_back(vpath, *src);
    };
    for (const ResolvedUnit& ru : ordered_pkgs) push_real(ru);
    for (const ResolvedUnit& ru : ordered_units) {
      if (const auto cit = active_candidates.find(ru.rec->name); cit != active_candidates.end()) {
        svdbs.push_back(std::nullopt);
        vfiles.emplace_back(fmt::format("__svpp_ir_part_stub_{}.sv", ru.rec->name),
                            cit->second.stub_source);
      } else {
        push_real(ru);
      }
    }
    CompileOptions host_opts = effective_compile_opts;
    host_opts.partition_cache = nullptr;
    for (const auto& [mname, info] : active_candidates) {
      (void)info;
      host_opts.stub_port_preserve_modules.insert(mname);
    }
    detail::ScopedAnalyzedSvdbRegistry svdb_guard(any_svdb ? &svdbs : nullptr);
    return detail::CompileVirtualFilesWithDiagnostics(vfiles, host_opts);
  };

  CompileResult host_comp = build_host_skeleton();
  if (!host_comp.design.has_value() || host_comp.diagnostics.HasErrors()) {
    ++fallbacks_out;
    return std::nullopt;
  }

  // Stage B: Inspect stubbed instances in `host_skeleton`; drop non-scalar/invalid candidates once.
  auto find_lp = [](const std::vector<std::pair<std::string, Logic4>>& lps,
                    std::string_view name) -> const Logic4* {
    for (const auto& [k, v] : lps) {
      if (k == name) return &v;
    }
    return nullptr;
  };
  auto inspect_stubs = [&](const ir::SimDesign& host_design,
                           std::unordered_set<std::string>& dropped_out) {
    dropped_out.clear();
    for (const ir::SimScope& sc : host_design.scopes) {
      if (!sc.parent.IsValid()) continue;
      const auto cit = active_candidates.find(sc.module_name);
      if (cit == active_candidates.end()) continue;
      const CandidateInfo& cinfo = cit->second;
      for (const std::string& pname : cinfo.elig.overridable_param_names) {
        const Logic4* pval = find_lp(sc.localparams, pname);
        if (pval == nullptr || !Logic4::ParseSvLiteral(FormatScalarParamText(*pval)).has_value()) {
          dropped_out.insert(sc.module_name);
          break;
        }
      }
      if (!cinfo.elig.port_names.empty() && sc.signals.empty() && sc.signal_aliases.empty()) {
        dropped_out.insert(sc.module_name);
      }
    }
  };

  std::unordered_set<std::string> dropped;
  inspect_stubs(*host_comp.design, dropped);
  if (!dropped.empty()) {
    for (const std::string& dm : dropped) active_candidates.erase(dm);
    if (active_candidates.empty()) return std::nullopt;
    host_comp = build_host_skeleton();
    if (!host_comp.design.has_value() || host_comp.diagnostics.HasErrors()) {
      ++fallbacks_out;
      return std::nullopt;
    }
    inspect_stubs(*host_comp.design, dropped);
    if (!dropped.empty()) {
      ++fallbacks_out;
      return std::nullopt;
    }
  }

  // Group stubbed instances by `(module_name, canonical_resolved_params)`.
  struct SpecWorkItem {
    std::string module_name;
    std::string library;
    std::vector<std::string> target_stub_full_paths;
    std::unordered_map<std::string, std::string> param_overrides;
    IrPartitionManifestData manifest;
    CompileOptions standalone_opts;
    cache::Blake3Digest partition_key{};
    std::string partition_key_hex;
    bool is_hit_candidate = false;
    cache::Blake3Digest blob_key{};
    std::optional<ir::SimDesign> loaded_design;
    bool counted_as_hit = false;
    bool failed = false;
  };
  std::map<std::string, SpecWorkItem> grouped;
  for (const ir::SimScope& sc : host_comp.design->scopes) {
    if (!sc.parent.IsValid()) continue;
    const auto cit = active_candidates.find(sc.module_name);
    if (cit == active_candidates.end()) continue;
    std::vector<PrimaryParamMeta> rparams;
    rparams.reserve(sc.localparams.size());
    for (const auto& [pname, pval] : sc.localparams) {
      rparams.push_back({pname, FormatScalarParamText(pval), false});
    }
    std::ranges::sort(rparams, [](const auto& a, const auto& b) { return a.name < b.name; });
    std::string gkey = sc.module_name;
    for (const auto& p : rparams) {
      gkey.push_back('|');
      gkey.append(p.name);
      gkey.push_back('=');
      gkey.append(p.value_text);
    }
    auto [git, inserted] = grouped.try_emplace(gkey);
    SpecWorkItem& item = git->second;
    if (inserted) {
      const CandidateInfo& cinfo = cit->second;
      item.module_name = sc.module_name;
      item.library = cinfo.ru.rec->library;
      item.manifest.module_name = sc.module_name;
      item.manifest.library = cinfo.ru.rec->library;
      item.manifest.module_source_hash = HexU64(cinfo.ru.rec->source_hash);
      item.manifest.eligibility_flags = cinfo.elig.flags;
      item.manifest.resolved_params = rparams;
      if (href_ptr != nullptr) item.manifest.href_rules = href_ptr->rules;
      for (const std::string& pname : cinfo.elig.overridable_param_names) {
        if (const Logic4* pval = find_lp(sc.localparams, pname); pval != nullptr) {
          item.param_overrides.emplace(pname, FormatScalarParamText(*pval));
        }
      }
    }
    item.target_stub_full_paths.push_back(sc.full_path);
  }
  if (grouped.empty()) return std::nullopt;

  cache::CasStore cas(*cas_dir_opt);
  std::vector<SpecWorkItem> work_items;
  work_items.reserve(grouped.size());
  for (auto& [gk, item] : grouped) {
    (void)gk;
    std::ranges::sort(item.target_stub_full_paths);
    const CandidateInfo& cinfo = active_candidates.at(item.module_name);

    std::deque<ResolvedUnit> q;
    std::unordered_set<std::string> visited_u{item.module_name};
    std::unordered_map<std::string, size_t> pkg_idx_map;
    q.push_back(cinfo.ru);
    auto record_pkg = [&](const std::string& pname, bool is_self) {
      const bool used_const = !is_self || cinfo.elig.const_eval_packages.contains(pname);
      if (const auto eit = pkg_idx_map.find(pname); eit != pkg_idx_map.end()) {
        auto& existing = item.manifest.imports.pkg_imports[eit->second];
        existing.used_in_const_eval = existing.used_in_const_eval || used_const;
        return;
      }
      const auto pit = pkg_by_name.find(pname);
      if (pit == pkg_by_name.end()) return;
      const AnalyzedUnitRecord& prec = *pit->second.rec;
      pkg_idx_map.emplace(pname, item.manifest.imports.pkg_imports.size());
      item.manifest.imports.pkg_imports.push_back(IrPartitionPkgImport{
          .package_name = prec.name,
          .interface_hash_lo = prec.interface_sig_hash,
          .interface_hash_hi = prec.interface_sig_hash_hi,
          .source_hash = HexU64(prec.source_hash),
          .used_in_const_eval = used_const,
      });
      q.push_back(pit->second);
    };
    while (!q.empty()) {
      const ResolvedUnit cur = q.front();
      q.pop_front();
      const bool is_self = (cur.rec->name == item.module_name);
      for (const std::string& p : cur.rec->imported_packages) record_pkg(p, is_self);
      for (const std::string& ref : cur.rec->referenced_units) {
        if (pkg_by_name.contains(ref)) {
          record_pkg(ref, is_self);
        } else if (const auto uit = unit_by_name.find(ref);
                   uit != unit_by_name.end() && visited_u.insert(ref).second) {
          const AnalyzedUnitRecord& urec = *uit->second.rec;
          item.manifest.imports.child_deps.push_back(IrPartitionChildDep{
              .unit_name = urec.name,
              .library = urec.library,
              .source_hash = HexU64(urec.source_hash),
              .interface_hash_lo = urec.interface_sig_hash,
              .interface_hash_hi = urec.interface_sig_hash_hi,
              .is_nested_partition_stub = false,
          });
          q.push_back(uit->second);
        }
      }
    }
    std::ranges::sort(item.manifest.imports.pkg_imports,
                      [](const auto& a, const auto& b) { return a.package_name < b.package_name; });
    std::ranges::sort(item.manifest.imports.child_deps,
                      [](const auto& a, const auto& b) { return a.unit_name < b.unit_name; });

    item.standalone_opts = effective_compile_opts;
    item.standalone_opts.top_module = item.module_name;
    item.standalone_opts.top_modules = {item.module_name};
    item.standalone_opts.param_overrides = item.param_overrides;
    item.standalone_opts.partition_cache = nullptr;
    item.standalone_opts.stub_port_preserve_modules.clear();
    item.standalone_opts.force_single_instance_templates =
        (item.target_stub_full_paths.size() >= 2u);

    item.partition_key = ComputeIrPartitionKey(item.manifest, item.standalone_opts);
    item.partition_key_hex = item.partition_key.ToHex();
    item.manifest.partition_key_hex = item.partition_key_hex;

    auto mres = cas.LoadIrPartitionManifest(item.partition_key);
    if (mres.has_value() && mres->has_value() && (*mres)->Root() != nullptr) {
      const IrPartitionManifestData decoded = DecodeIrPartitionManifest(*(*mres)->Root());
      if (decoded.schema_tag == kIrPartitionSchemaTag &&
          decoded.partition_key_hex == item.partition_key_hex &&
          ValidateIrPartitionManifest(decoded).has_value() &&
          decoded.ir_schema_version == ir::kIrCacheSchemaVersion &&
          decoded.ir_layout_fingerprint == ir::kIrCacheLayoutFingerprint) {
        if (decoded.has_non_delay_one_step &&
            host_comp.design->timescale.precision_exp < decoded.precision_exp) {
          ++fallbacks_out;
          return std::nullopt;
        }
        if (auto bk = cache::Blake3Digest::FromHex(decoded.ir_blob_key_hex); bk.has_value()) {
          item.is_hit_candidate = true;
          item.blob_key = *bk;
        }
      }
    }
    work_items.push_back(std::move(item));
  }

  std::ranges::sort(work_items, [](const SpecWorkItem& a, const SpecWorkItem& b) {
    if (a.module_name != b.module_name) return a.module_name < b.module_name;
    return a.partition_key_hex < b.partition_key_hex;
  });

  auto exec_work = [&](size_t idx) {
    SpecWorkItem& w = work_items[idx];
    if (w.is_hit_candidate) {
      auto blob_res = cas.LoadIrPartitionIrBlob(w.blob_key);
      if (blob_res.has_value() && blob_res->has_value() &&
          cache::Blake3Stream::HashBytes(**blob_res) == w.blob_key) {
        if (auto d_res = ir::DeserializeSimDesignFromBuffer(**blob_res); d_res.has_value()) {
          w.loaded_design = std::move(*d_res);
          w.counted_as_hit = true;
          return;
        }
      }
    }

    std::vector<std::pair<std::string, std::string>> vfiles;
    std::vector<std::optional<detail::PrebuiltUnitSvdb>> svdbs;
    std::unordered_set<std::string> emitted_skeys;
    bool any_svdb = false;
    auto push_unit = [&](const ResolvedUnit& ru) {
      const std::string skey = make_skey(*ru.rec);
      if (!emitted_skeys.insert(skey).second) return;
      const std::string* src = source_of(ru);
      if (src == nullptr) return;
      const std::string vpath = ru.rec->source_path.empty()
                                    ? fmt::format("{}_{}.sv", w.module_name, vfiles.size())
                                    : ru.rec->source_path;
      auto pre = BuildPrebuiltSvdb(libs[ru.lib_idx], *ru.rec, *src, vpath);
      if (pre.has_value()) any_svdb = true;
      svdbs.push_back(std::move(pre));
      vfiles.emplace_back(vpath, *src);
    };
    for (const ResolvedUnit& ru : ordered_pkgs) push_unit(ru);
    push_unit(active_candidates.at(w.module_name).ru);
    for (const IrPartitionChildDep& ch : w.manifest.imports.child_deps) {
      if (const auto uit = unit_by_name.find(ch.unit_name); uit != unit_by_name.end()) {
        push_unit(uit->second);
      }
    }

    CompileResult sres;
    {
      detail::ScopedAnalyzedSvdbRegistry svdb_guard(any_svdb ? &svdbs : nullptr);
      sres = detail::CompileVirtualFilesWithDiagnostics(vfiles, w.standalone_opts);
    }
    if (!sres.design.has_value() || sres.diagnostics.HasErrors()) {
      w.failed = true;
      return;
    }

    w.manifest.unit_exp = sres.design->timescale.unit_exp;
    w.manifest.precision_exp = sres.design->timescale.precision_exp;
    w.manifest.has_non_delay_one_step = DesignHasNonOneStepDelay(*sres.design);
    w.manifest.has_process_templates = !sres.design->process_templates.empty();
    w.manifest.ports = ExtractRootPorts(*sres.design, w.module_name);
    if (auto ir_buf = ir::SerializeSimDesignToBuffer(*sres.design); ir_buf.has_value()) {
      const cache::Blake3Digest bkey = cache::Blake3Stream::HashBytes(*ir_buf);
      w.manifest.ir_blob_key_hex = bkey.ToHex();
      w.manifest.ir_schema_version = ir::kIrCacheSchemaVersion;
      w.manifest.ir_layout_fingerprint = ir::kIrCacheLayoutFingerprint;
      if (cas.PutIrPartitionIrBlob(bkey, *ir_buf).has_value()) {
        (void)cas.PutIrPartitionManifest(w.partition_key, EncodeIrPartitionManifest(w.manifest));
      }
    }
    w.loaded_design = std::move(*sres.design);
    w.counted_as_hit = false;
  };

#if defined(SVPP_HAS_TASKFLOW)
  if (options.max_partition_jobs != 1u && work_items.size() > 1u) {
    const size_t hw = std::max<size_t>(1u, std::thread::hardware_concurrency());
    const size_t num_workers =
        (options.max_partition_jobs == 0u)
            ? std::min<size_t>(hw, work_items.size())
            : std::min<size_t>(static_cast<size_t>(options.max_partition_jobs), work_items.size());
    tf::Executor executor(num_workers);
    tf::Taskflow taskflow;
    taskflow.for_each_index(size_t{0}, work_items.size(), size_t{1},
                            [&](size_t idx) { exec_work(idx); });
    executor.run(taskflow).wait();
  } else
#endif
  {
    for (size_t idx = 0u; idx < work_items.size(); ++idx) exec_work(idx);
  }

  std::vector<ir::PartitionMountSpec> mounts;
  mounts.reserve(work_items.size());
  uint32_t hits = 0u;
  uint32_t misses = 0u;
  for (const SpecWorkItem& w : work_items) {
    if (w.failed || !w.loaded_design.has_value()) {
      ++fallbacks_out;
      return std::nullopt;
    }
    if (!w.counted_as_hit && w.manifest.has_non_delay_one_step &&
        host_comp.design->timescale.precision_exp < w.manifest.precision_exp) {
      ++fallbacks_out;
      return std::nullopt;
    }
    if (w.counted_as_hit) ++hits;
    else ++misses;
    ir::PartitionMountSpec spec;
    spec.partition_design = &(*w.loaded_design);
    spec.module_name = w.module_name;
    spec.target_stub_full_paths = w.target_stub_full_paths;
    for (const auto& p : w.manifest.resolved_params) {
      spec.expected_params.emplace(p.name, p.value_text);
    }
    mounts.push_back(std::move(spec));
  }

  const auto t_link_start = std::chrono::steady_clock::now();
  auto linked = ir::LinkModulePartitions(std::move(*host_comp.design), mounts,
                                         ir::LinkPartitionsOptions{
                                             .max_jobs = options.max_partition_jobs,
                                         });
  const uint64_t link_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                                            t_link_start)
          .count());
  if (!linked.has_value()) {
    ++fallbacks_out;
    return std::nullopt;
  }

  host_comp.design = std::move(linked->design);
  return PartitionedElabOutput{
      .comp = std::move(host_comp),
      .ir_partition_hits = hits,
      .ir_partition_misses = misses,
      .ir_partition_mounted_instances = linked->mounted_instances,
      .ir_partition_link_us = link_us,
  };
}

}  // namespace svpp::frontend::sc_detail
