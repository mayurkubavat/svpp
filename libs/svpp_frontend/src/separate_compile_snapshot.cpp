/**
 * @file separate_compile_snapshot.cpp
 * @brief JSON serialization and deserialization for `ElaboratedSnapshot` disk artifacts.
 */
#include <fmt/format.h>
#include <yyjson.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "separate_compile_internal.hpp"
#include "timescale_unit.hpp"

namespace svpp::frontend {

Status SaveElaboratedSnapshot(const ElaboratedSnapshot& snapshot,
                              const std::filesystem::path& path) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.snapshot/1");
  yyjson_mut_obj_add_strncpy(doc, root, "top_module", snapshot.top_module.data(),
                             snapshot.top_module.size());
  yyjson_mut_val* tms = yyjson_mut_arr(doc);
  if (!snapshot.top_modules.empty()) {
    for (const std::string& tm : snapshot.top_modules) {
      yyjson_mut_arr_add_strncpy(doc, tms, tm.data(), tm.size());
    }
  } else if (!snapshot.top_module.empty()) {
    yyjson_mut_arr_add_strncpy(doc, tms, snapshot.top_module.data(), snapshot.top_module.size());
  }
  yyjson_mut_obj_add_val(doc, root, "top_modules", tms);
  yyjson_mut_obj_add_uint(doc, root, "design_hash", snapshot.design_hash);
  if (snapshot.ir_partitioned) {
    yyjson_mut_obj_add_bool(doc, root, "ir_partitioned", true);
  }
  yyjson_mut_obj_add_sint(doc, root, "timescale_unit_exp", snapshot.design.timescale.unit_exp);
  yyjson_mut_obj_add_sint(doc, root, "timescale_precision_exp",
                          snapshot.design.timescale.precision_exp);
  yyjson_mut_obj_add_bool(doc, root, "has_timescale_override",
                          snapshot.effective_compile_opts.timescale_override.has_value());
  if (snapshot.effective_compile_opts.timescale_override.has_value()) {
    yyjson_mut_obj_add_sint(doc, root, "timescale_override_unit_exp",
                            snapshot.effective_compile_opts.timescale_override->unit_exp);
    yyjson_mut_obj_add_sint(doc, root, "timescale_override_precision_exp",
                            snapshot.effective_compile_opts.timescale_override->precision_exp);
  }
  yyjson_mut_obj_add_bool(doc, root, "has_override_timescale",
                          snapshot.effective_compile_opts.override_timescale.has_value());
  if (snapshot.effective_compile_opts.override_timescale.has_value()) {
    yyjson_mut_obj_add_sint(doc, root, "override_timescale_unit_exp",
                            snapshot.effective_compile_opts.override_timescale->unit_exp);
    yyjson_mut_obj_add_sint(doc, root, "override_timescale_precision_exp",
                            snapshot.effective_compile_opts.override_timescale->precision_exp);
  }
  yyjson_mut_obj_add_uint(doc, root, "cu_mode",
                          static_cast<uint64_t>(snapshot.effective_compile_opts.cu_mode));
  yyjson_mut_obj_add_bool(doc, root, "enable_crv",
                          snapshot.effective_compile_opts.features.enable_crv);
  yyjson_mut_obj_add_bool(doc, root, "enable_coverage",
                          snapshot.effective_compile_opts.features.enable_coverage);
  yyjson_mut_obj_add_bool(doc, root, "vcs_compat_ops",
                          snapshot.effective_compile_opts.vcs_compat_ops);

  yyjson_mut_val* lso = yyjson_mut_arr(doc);
  for (const std::string& lib : snapshot.library_search_order) {
    yyjson_mut_arr_add_strncpy(doc, lso, lib.data(), lib.size());
  }
  yyjson_mut_obj_add_val(doc, root, "library_search_order", lso);

  yyjson_mut_val* prov = yyjson_mut_obj(doc);
  std::vector<std::string> pkeys;
  pkeys.reserve(snapshot.unit_provenance.size());
  for (const auto& [k, v] : snapshot.unit_provenance) {
    (void)v;
    pkeys.push_back(k);
  }
  std::ranges::sort(pkeys);
  for (const std::string& k : pkeys) {
    const std::string& pv = snapshot.unit_provenance.at(k);
    yyjson_mut_obj_add_strncpy(doc, prov, k.c_str(), pv.data(), pv.size());
  }
  yyjson_mut_obj_add_val(doc, root, "unit_provenance", prov);

  yyjson_mut_val* pov = yyjson_mut_obj(doc);
  for (const auto& [k, v] : snapshot.effective_compile_opts.param_overrides) {
    yyjson_mut_obj_add_strncpy(doc, pov, k.c_str(), v.data(), v.size());
  }
  yyjson_mut_obj_add_val(doc, root, "param_overrides", pov);

  yyjson_mut_val* defs = yyjson_mut_obj(doc);
  for (const auto& [k, v] : snapshot.effective_compile_opts.defines) {
    yyjson_mut_obj_add_strncpy(doc, defs, k.c_str(), v.data(), v.size());
  }
  yyjson_mut_obj_add_val(doc, root, "defines", defs);

  yyjson_mut_val* incs = yyjson_mut_arr(doc);
  for (const auto& d : snapshot.effective_compile_opts.include_dirs) {
    const std::string ds = d.string();
    yyjson_mut_arr_add_strncpy(doc, incs, ds.data(), ds.size());
  }
  yyjson_mut_obj_add_val(doc, root, "include_dirs", incs);

  yyjson_mut_val* parts = yyjson_mut_arr(doc);
  for (const PartitionFingerprint& fp : snapshot.partitions) {
    yyjson_mut_val* po = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, po, "instance_path", fp.instance_path.data(),
                               fp.instance_path.size());
    yyjson_mut_obj_add_strncpy(doc, po, "module_name", fp.module_name.data(),
                               fp.module_name.size());
    yyjson_mut_obj_add_strncpy(doc, po, "library", fp.library.data(), fp.library.size());
    yyjson_mut_obj_add_uint(doc, po, "source_hash", fp.source_hash);
    yyjson_mut_obj_add_uint(doc, po, "param_env_hash", fp.param_env_hash);
    yyjson_mut_obj_add_uint(doc, po, "interface_sig_hash", fp.interface_sig_hash);
    yyjson_mut_obj_add_uint(doc, po, "dep_hash", fp.dep_hash);
    yyjson_mut_obj_add_uint(doc, po, "combined_hash", fp.combined_hash);
    yyjson_mut_obj_add_uint(doc, po, "signal_count", fp.signal_count);
    yyjson_mut_obj_add_uint(doc, po, "array_count", fp.array_count);
    yyjson_mut_arr_append(parts, po);
  }
  yyjson_mut_obj_add_val(doc, root, "partitions", parts);

  yyjson_mut_val* srcs = yyjson_mut_arr(doc);
  for (const auto& se : snapshot.resolved_sources) {
    yyjson_mut_val* so = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, so, "library", se.library.data(), se.library.size());
    yyjson_mut_obj_add_strncpy(doc, so, "virtual_path", se.virtual_path.data(),
                               se.virtual_path.size());
    yyjson_mut_obj_add_uint(doc, so, "source_hash", se.source_hash);
    yyjson_mut_obj_add_strncpy(doc, so, "content", se.content.data(), se.content.size());
    yyjson_mut_arr_append(srcs, so);
  }
  yyjson_mut_obj_add_val(doc, root, "resolved_sources", srcs);

  // Build-time runtime defaults (UPF, SDF, DPI libs/roots, X-prop, coverage, KDB).
  {
    const auto& rd = snapshot.runtime_defaults;
    yyjson_mut_val* rdo = yyjson_mut_obj(doc);
    if (rd.upf_path.has_value()) {
      const std::string s = rd.upf_path->string();
      yyjson_mut_obj_add_strncpy(doc, rdo, "upf_path", s.data(), s.size());
    }
    if (!rd.sdf_specs.empty()) {
      yyjson_mut_val* sa = yyjson_mut_arr(doc);
      for (const auto& se : rd.sdf_specs) {
        yyjson_mut_val* so = yyjson_mut_obj(doc);
        const std::string p = se.path.string();
        yyjson_mut_obj_add_strncpy(doc, so, "path", p.data(), p.size());
        yyjson_mut_obj_add_strncpy(doc, so, "scope", se.scope_path.data(), se.scope_path.size());
        yyjson_mut_obj_add_strncpy(doc, so, "corner", se.corner.data(), se.corner.size());
        yyjson_mut_arr_append(sa, so);
      }
      yyjson_mut_obj_add_val(doc, rdo, "sdf_specs", sa);
    }
    if (!rd.sv_libs.empty()) {
      yyjson_mut_val* la = yyjson_mut_arr(doc);
      for (const auto& lp : rd.sv_libs) {
        const std::string s = lp.string();
        yyjson_mut_arr_add_strncpy(doc, la, s.data(), s.size());
      }
      yyjson_mut_obj_add_val(doc, rdo, "sv_libs", la);
    }
    if (!rd.sv_roots.empty()) {
      yyjson_mut_val* ra = yyjson_mut_arr(doc);
      for (const auto& rp : rd.sv_roots) {
        const std::string s = rp.string();
        yyjson_mut_arr_add_strncpy(doc, ra, s.data(), s.size());
      }
      yyjson_mut_obj_add_val(doc, rdo, "sv_roots", ra);
    }
    if (!rd.xprop_mode.empty()) {
      yyjson_mut_obj_add_strncpy(doc, rdo, "xprop_mode", rd.xprop_mode.data(),
                                 rd.xprop_mode.size());
    }
    yyjson_mut_obj_add_bool(doc, rdo, "enable_code_cov", rd.enable_code_cov);
    if (rd.cm_dir.has_value()) {
      yyjson_mut_obj_add_strncpy(doc, rdo, "cm_dir", rd.cm_dir->data(), rd.cm_dir->size());
    }
    if (rd.cm_name.has_value()) {
      yyjson_mut_obj_add_strncpy(doc, rdo, "cm_name", rd.cm_name->data(), rd.cm_name->size());
    }
    if (rd.cm_hier_path.has_value()) {
      const std::string s = rd.cm_hier_path->string();
      yyjson_mut_obj_add_strncpy(doc, rdo, "cm_hier_path", s.data(), s.size());
    }
    if (rd.kdb_path.has_value()) {
      const std::string s = rd.kdb_path->string();
      yyjson_mut_obj_add_strncpy(doc, rdo, "kdb_path", s.data(), s.size());
    }
    yyjson_mut_obj_add_val(doc, root, "runtime_defaults", rdo);
  }

  const std::string body_json = sc_detail::WriteMutJson(doc);
  const uint64_t checksum = sc_detail::Fnv1a64(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(body_json.data()), body_json.size()));

  const std::string framed =
      fmt::format("SVPP_SNAP_V1:{}\n{}", sc_detail::HexU64(checksum), body_json);
  return sc_detail::WriteTextFile(path, framed);
}

Result<ElaboratedSnapshot> LoadElaboratedSnapshotMetaOnly(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(std::string raw, sc_detail::ReadTextFile(path));
  constexpr std::string_view kPrefix = "SVPP_SNAP_V1:";
  const size_t nl = raw.find('\n');
  if (!raw.starts_with(kPrefix) || nl == std::string::npos || nl <= kPrefix.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("invalid snapshot header in '{}'", path.string())));
  }
  const std::string stored_hex = raw.substr(kPrefix.size(), nl - kPrefix.size());
  const std::string_view body_json = std::string_view(raw).substr(nl + 1u);
  const uint64_t calc_hash = sc_detail::Fnv1a64(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(body_json.data()), body_json.size()));
  if (stored_hex != sc_detail::HexU64(calc_hash)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("snapshot '{}' failed integrity checksum", path.string())));
  }

  yyjson_doc* doc = yyjson_read(body_json.data(), body_json.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "malformed snapshot JSON payload"));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  ElaboratedSnapshot snap;
  snap.snapshot_path = path;
  if (yyjson_val* tm = yyjson_obj_get(root, "top_module"); tm != nullptr && yyjson_is_str(tm)) {
    snap.top_module = yyjson_get_str(tm);
    if (!snap.top_module.empty()) {
      snap.effective_compile_opts.top_module = snap.top_module;
    }
  }
  if (yyjson_val* tms = yyjson_obj_get(root, "top_modules"); tms != nullptr && yyjson_is_arr(tms)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(tms, idx, max, item) {
      if (yyjson_is_str(item)) {
        const std::string s = yyjson_get_str(item);
        if (!s.empty() && std::ranges::find(snap.top_modules, s) == snap.top_modules.end()) {
          snap.top_modules.push_back(s);
        }
      }
    }
  }
  if (snap.top_modules.empty() && !snap.top_module.empty()) {
    snap.top_modules.push_back(snap.top_module);
  }
  if (!snap.top_modules.empty()) {
    if (snap.top_module.empty()) {
      snap.top_module = snap.top_modules.front();
    }
    snap.effective_compile_opts.top_module = snap.top_module;
    snap.effective_compile_opts.top_modules = snap.top_modules;
  }
  if (yyjson_val* dh = yyjson_obj_get(root, "design_hash"); dh != nullptr && yyjson_is_uint(dh)) {
    snap.design_hash = yyjson_get_uint(dh);
  }
  if (yyjson_val* ip = yyjson_obj_get(root, "ir_partitioned");
      ip != nullptr && yyjson_is_bool(ip)) {
    snap.ir_partitioned = yyjson_get_bool(ip);
  }
  if (yyjson_val* hto = yyjson_obj_get(root, "has_timescale_override");
      hto != nullptr && yyjson_is_bool(hto)) {
    if (yyjson_get_bool(hto)) {
      yyjson_val* tu = yyjson_obj_get(root, "timescale_override_unit_exp");
      yyjson_val* tp = yyjson_obj_get(root, "timescale_override_precision_exp");
      if (tu != nullptr && yyjson_is_int(tu) && tp != nullptr && yyjson_is_int(tp)) {
        snap.effective_compile_opts.timescale_override = ir::TimescaleInfo{
            .unit_exp = static_cast<int32_t>(yyjson_get_sint(tu)),
            .precision_exp = static_cast<int32_t>(yyjson_get_sint(tp)),
        };
      }
    }
  } else if (yyjson_val* tu = yyjson_obj_get(root, "timescale_unit_exp");
             tu != nullptr && yyjson_is_int(tu)) {
    if (yyjson_val* tp = yyjson_obj_get(root, "timescale_precision_exp");
        tp != nullptr && yyjson_is_int(tp)) {
      snap.effective_compile_opts.timescale_override = ir::TimescaleInfo{
          .unit_exp = static_cast<int32_t>(yyjson_get_sint(tu)),
          .precision_exp = static_cast<int32_t>(yyjson_get_sint(tp)),
      };
    }
  }
  if (yyjson_val* hot = yyjson_obj_get(root, "has_override_timescale");
      hot != nullptr && yyjson_is_bool(hot) && yyjson_get_bool(hot)) {
    yyjson_val* tu = yyjson_obj_get(root, "override_timescale_unit_exp");
    yyjson_val* tp = yyjson_obj_get(root, "override_timescale_precision_exp");
    if (tu != nullptr && yyjson_is_int(tu) && tp != nullptr && yyjson_is_int(tp)) {
      snap.effective_compile_opts.override_timescale = ir::TimescaleInfo{
          .unit_exp = static_cast<int32_t>(yyjson_get_sint(tu)),
          .precision_exp = static_cast<int32_t>(yyjson_get_sint(tp)),
      };
    }
  }
  if (yyjson_val* cm = yyjson_obj_get(root, "cu_mode"); cm != nullptr && yyjson_is_uint(cm)) {
    snap.effective_compile_opts.cu_mode =
        (yyjson_get_uint(cm) == static_cast<uint64_t>(CompilationUnitMode::kSfcu))
            ? CompilationUnitMode::kSfcu
            : CompilationUnitMode::kMfcu;
  }
  if (yyjson_val* ec = yyjson_obj_get(root, "enable_crv"); ec != nullptr && yyjson_is_bool(ec)) {
    snap.effective_compile_opts.features.enable_crv = yyjson_get_bool(ec);
  }
  if (yyjson_val* ev = yyjson_obj_get(root, "enable_coverage");
      ev != nullptr && yyjson_is_bool(ev)) {
    snap.effective_compile_opts.features.enable_coverage = yyjson_get_bool(ev);
  }
  if (yyjson_val* vc = yyjson_obj_get(root, "vcs_compat_ops");
      vc != nullptr && yyjson_is_bool(vc)) {
    snap.effective_compile_opts.vcs_compat_ops = yyjson_get_bool(vc);
  }
  if (yyjson_val* lso = yyjson_obj_get(root, "library_search_order");
      lso != nullptr && yyjson_is_arr(lso)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* v = nullptr;
    yyjson_arr_foreach(lso, idx, max, v) {
      if (yyjson_is_str(v)) {
        snap.library_search_order.emplace_back(yyjson_get_str(v));
      }
    }
  }
  if (yyjson_val* prov = yyjson_obj_get(root, "unit_provenance");
      prov != nullptr && yyjson_is_obj(prov)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* k = nullptr;
    yyjson_val* v = nullptr;
    yyjson_obj_foreach(prov, idx, max, k, v) {
      if (yyjson_is_str(k) && yyjson_is_str(v)) {
        snap.unit_provenance.emplace(yyjson_get_str(k), yyjson_get_str(v));
      }
    }
  }
  if (yyjson_val* pov = yyjson_obj_get(root, "param_overrides");
      pov != nullptr && yyjson_is_obj(pov)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* k = nullptr;
    yyjson_val* v = nullptr;
    yyjson_obj_foreach(pov, idx, max, k, v) {
      if (yyjson_is_str(k) && yyjson_is_str(v)) {
        snap.effective_compile_opts.param_overrides.emplace(yyjson_get_str(k), yyjson_get_str(v));
      }
    }
  }
  if (yyjson_val* defs = yyjson_obj_get(root, "defines"); defs != nullptr && yyjson_is_obj(defs)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* k = nullptr;
    yyjson_val* v = nullptr;
    yyjson_obj_foreach(defs, idx, max, k, v) {
      if (yyjson_is_str(k) && yyjson_is_str(v)) {
        snap.effective_compile_opts.defines.emplace(yyjson_get_str(k), yyjson_get_str(v));
      }
    }
  }
  if (yyjson_val* incs = yyjson_obj_get(root, "include_dirs");
      incs != nullptr && yyjson_is_arr(incs)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* v = nullptr;
    yyjson_arr_foreach(incs, idx, max, v) {
      if (yyjson_is_str(v)) {
        snap.effective_compile_opts.include_dirs.emplace_back(yyjson_get_str(v));
      }
    }
  }
  if (yyjson_val* parts = yyjson_obj_get(root, "partitions");
      parts != nullptr && yyjson_is_arr(parts)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* po = nullptr;
    yyjson_arr_foreach(parts, idx, max, po) {
      if (!yyjson_is_obj(po)) {
        continue;
      }
      PartitionFingerprint fp;
      if (auto* v = yyjson_obj_get(po, "instance_path"); v && yyjson_is_str(v)) {
        fp.instance_path = yyjson_get_str(v);
      }
      if (auto* v = yyjson_obj_get(po, "module_name"); v && yyjson_is_str(v)) {
        fp.module_name = yyjson_get_str(v);
      }
      if (auto* v = yyjson_obj_get(po, "library"); v && yyjson_is_str(v)) {
        fp.library = yyjson_get_str(v);
      }
      if (auto* v = yyjson_obj_get(po, "source_hash"); v && yyjson_is_uint(v)) {
        fp.source_hash = yyjson_get_uint(v);
      }
      if (auto* v = yyjson_obj_get(po, "param_env_hash"); v && yyjson_is_uint(v)) {
        fp.param_env_hash = yyjson_get_uint(v);
      }
      if (auto* v = yyjson_obj_get(po, "interface_sig_hash"); v && yyjson_is_uint(v)) {
        fp.interface_sig_hash = yyjson_get_uint(v);
      }
      if (auto* v = yyjson_obj_get(po, "dep_hash"); v && yyjson_is_uint(v)) {
        fp.dep_hash = yyjson_get_uint(v);
      }
      if (auto* v = yyjson_obj_get(po, "combined_hash"); v && yyjson_is_uint(v)) {
        fp.combined_hash = yyjson_get_uint(v);
      }
      if (auto* v = yyjson_obj_get(po, "signal_count"); v && yyjson_is_uint(v)) {
        fp.signal_count = static_cast<uint32_t>(yyjson_get_uint(v));
      }
      if (auto* v = yyjson_obj_get(po, "array_count"); v && yyjson_is_uint(v)) {
        fp.array_count = static_cast<uint32_t>(yyjson_get_uint(v));
      }
      snap.partitions.push_back(std::move(fp));
    }
  }
  if (yyjson_val* srcs = yyjson_obj_get(root, "resolved_sources");
      srcs != nullptr && yyjson_is_arr(srcs)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* so = nullptr;
    yyjson_arr_foreach(srcs, idx, max, so) {
      if (!yyjson_is_obj(so)) {
        continue;
      }
      ElaboratedSnapshot::ResolvedSourceEntry se;
      if (auto* v = yyjson_obj_get(so, "library"); v && yyjson_is_str(v)) {
        se.library = yyjson_get_str(v);
      }
      if (auto* v = yyjson_obj_get(so, "virtual_path"); v && yyjson_is_str(v)) {
        se.virtual_path = yyjson_get_str(v);
      }
      if (auto* v = yyjson_obj_get(so, "source_hash"); v && yyjson_is_uint(v)) {
        se.source_hash = yyjson_get_uint(v);
      }
      if (auto* v = yyjson_obj_get(so, "content"); v && yyjson_is_str(v)) {
        se.content = yyjson_get_str(v);
      }
      snap.resolved_sources.push_back(std::move(se));
    }
  }
  if (yyjson_val* rdo = yyjson_obj_get(root, "runtime_defaults");
      rdo != nullptr && yyjson_is_obj(rdo)) {
    auto& rd = snap.runtime_defaults;
    if (auto* v = yyjson_obj_get(rdo, "upf_path"); v && yyjson_is_str(v)) {
      rd.upf_path = std::filesystem::path(yyjson_get_str(v));
    }
    if (auto* sa = yyjson_obj_get(rdo, "sdf_specs"); sa && yyjson_is_arr(sa)) {
      size_t idx = 0;
      size_t max = 0;
      yyjson_val* so = nullptr;
      yyjson_arr_foreach(sa, idx, max, so) {
        if (!yyjson_is_obj(so)) {
          continue;
        }
        SnapshotRuntimeDefaults::SdfEntry entry;
        if (auto* v = yyjson_obj_get(so, "path"); v && yyjson_is_str(v)) {
          entry.path = std::filesystem::path(yyjson_get_str(v));
        }
        if (auto* v = yyjson_obj_get(so, "scope"); v && yyjson_is_str(v)) {
          entry.scope_path = yyjson_get_str(v);
        }
        if (auto* v = yyjson_obj_get(so, "corner"); v && yyjson_is_str(v)) {
          entry.corner = yyjson_get_str(v);
        }
        if (!entry.path.empty()) {
          rd.sdf_specs.push_back(std::move(entry));
        }
      }
    }
    if (auto* la = yyjson_obj_get(rdo, "sv_libs"); la && yyjson_is_arr(la)) {
      size_t idx = 0;
      size_t max = 0;
      yyjson_val* v = nullptr;
      yyjson_arr_foreach(la, idx, max, v) {
        if (yyjson_is_str(v)) {
          rd.sv_libs.emplace_back(yyjson_get_str(v));
        }
      }
    }
    if (auto* ra = yyjson_obj_get(rdo, "sv_roots"); ra && yyjson_is_arr(ra)) {
      size_t idx = 0;
      size_t max = 0;
      yyjson_val* v = nullptr;
      yyjson_arr_foreach(ra, idx, max, v) {
        if (yyjson_is_str(v)) {
          rd.sv_roots.emplace_back(yyjson_get_str(v));
        }
      }
    }
    if (auto* v = yyjson_obj_get(rdo, "xprop_mode"); v && yyjson_is_str(v)) {
      rd.xprop_mode = yyjson_get_str(v);
    }
    if (auto* v = yyjson_obj_get(rdo, "enable_code_cov"); v && yyjson_is_bool(v)) {
      rd.enable_code_cov = yyjson_get_bool(v);
    }
    if (auto* v = yyjson_obj_get(rdo, "cm_dir"); v && yyjson_is_str(v)) {
      rd.cm_dir = yyjson_get_str(v);
    }
    if (auto* v = yyjson_obj_get(rdo, "cm_name"); v && yyjson_is_str(v)) {
      rd.cm_name = yyjson_get_str(v);
    }
    if (auto* v = yyjson_obj_get(rdo, "cm_hier_path"); v && yyjson_is_str(v)) {
      rd.cm_hier_path = std::filesystem::path(yyjson_get_str(v));
    }
    if (auto* v = yyjson_obj_get(rdo, "kdb_path"); v && yyjson_is_str(v)) {
      rd.kdb_path = std::filesystem::path(yyjson_get_str(v));
    }
  }
  yyjson_doc_free(doc);
  return snap;
}

Result<ElaboratedSnapshot> LoadElaboratedSnapshot(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(ElaboratedSnapshot snap, LoadElaboratedSnapshotMetaOnly(path));

  // Reconstruct the exact `SimDesign` from the snapshot's resolved source closure, preserving
  // per-file virtual paths and `-sfcu` compilation-unit boundaries.
  std::vector<std::pair<std::string, std::string>> virtual_files;
  virtual_files.reserve(snap.resolved_sources.size());
  for (size_t i = 0; i < snap.resolved_sources.size(); ++i) {
    const auto& se = snap.resolved_sources[i];
    std::string vpath = se.virtual_path.empty()
                            ? fmt::format("{}_{}.sv", path.filename().string(), i)
                            : se.virtual_path;
    virtual_files.emplace_back(std::move(vpath), se.content);
  }
  CompileResult comp =
      detail::CompileVirtualFilesWithDiagnostics(virtual_files, snap.effective_compile_opts);
  if (!comp.design.has_value() || comp.diagnostics.HasErrors()) {
    return std::unexpected(comp.diagnostics.FirstError());
  }
  snap.design = std::move(*comp.design);
  const uint64_t actual_hash = ComputeSimDesignHash(snap.design);
  if (!snap.ir_partitioned && snap.design_hash != 0u && actual_hash != snap.design_hash) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("snapshot '{}' design fingerprint mismatch on load", path.string())));
  }
  snap.design_hash = actual_hash;
  return snap;
}

}  // namespace svpp::frontend
