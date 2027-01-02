/// @file separate_compile.cpp
/// @brief Step-1 `analyze` logical-library persistence and Step-3 `.svppsnap`
///        checksum-verified snapshot serialization and loading.

#include "svpp/frontend/separate_compile.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <type_traits>
#include <unordered_set>

#include "diag_setup.hpp"
#include "separate_compile_internal.hpp"
#include "sv/db/svdb.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "timescale_unit.hpp"
#include "unit_cas_bridge.hpp"

namespace svpp::frontend {

namespace sc_detail {

std::string WriteMutJson(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2u);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

Result<std::string> ReadTextFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}'", path.string())));
  }
  in.seekg(0, std::ios::end);
  const std::streampos end_pos = in.tellg();
  std::string content;
  if (end_pos > 0) {
    in.seekg(0, std::ios::beg);
    content.resize(static_cast<size_t>(end_pos));
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<size_t>(in.gcount()));
  }
  if (!in.good() && !in.eof()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed reading '{}'", path.string())));
  }
  return content;
}

Status WriteTextFile(const std::filesystem::path& path, std::string_view content) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed creating directory '{}': {}",
                                                  path.parent_path().string(), ec.message())));
    }
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing '{}'", path.string())));
  }
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("I/O error writing '{}'", path.string())));
  }
  return OkStatus();
}

std::string HexU64(uint64_t v) {
  return fmt::format("{:016x}", v);
}

namespace {

DesignUnitKind ParseUnitKind(std::string_view s) noexcept {
  if (s == "interface") {
    return DesignUnitKind::kInterface;
  }
  if (s == "package") {
    return DesignUnitKind::kPackage;
  }
  if (s == "program") {
    return DesignUnitKind::kProgram;
  }
  if (s == "checker") {
    return DesignUnitKind::kChecker;
  }
  if (s == "config") {
    return DesignUnitKind::kConfig;
  }
  return DesignUnitKind::kModule;
}

uint64_t HashModuleParamDefaults(const lang::ModuleDecl& m) noexcept {
  uint64_t h = kFnvOffsetBasis;
  h = HashU64(h, m.params.size());
  for (const lang::ParamDecl& p : m.params) {
    h = HashStr(h, p.name);
    h = HashU64(h, p.is_type_param ? 1u : 0u);
    h = HashU64(h, static_cast<uint64_t>(p.type.kind));
  }
  return h;
}

void CollectDepsInItems(const std::vector<lang::ModuleItem>& items,
                        std::unordered_set<std::string>& refs,
                        std::unordered_set<std::string>& pkgs) {
  for (const lang::ModuleItem& item : items) {
    if (const auto* mi = std::get_if<lang::ModuleInstDecl>(&item.node); mi != nullptr) {
      if (!mi->module_type.empty()) {
        refs.insert(mi->module_type);
      }
    } else if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node); imp != nullptr) {
      if (!imp->package_name.empty()) {
        pkgs.insert(imp->package_name);
      }
    } else if (const auto* bd = std::get_if<lang::BindDecl>(&item.node); bd != nullptr) {
      if (!bd->inst.module_type.empty()) {
        refs.insert(bd->inst.module_type);
      }
    } else if (const auto* gif = std::get_if<lang::GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectDepsInItems(gif->then_items, refs, pkgs);
      CollectDepsInItems(gif->else_items, refs, pkgs);
    } else if (const auto* gfor = std::get_if<lang::GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectDepsInItems(gfor->body_items, refs, pkgs);
    }
  }
}

void CollectPortInterfaceRefs(const lang::ModuleDecl& m, std::unordered_set<std::string>& refs) {
  for (const lang::PortDecl& p : m.ports) {
    if (!p.type.type_name.empty()) {
      refs.insert(p.type.type_name);
    }
  }
}

Status SaveLibraryManifest(const LibraryDiskData& data) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.library/1");
  yyjson_mut_obj_add_strcpy(doc, root, "name", data.lib.name.c_str());

  yyjson_mut_val* inc_arr = yyjson_mut_arr(doc);
  for (const std::string& d : data.include_dirs) {
    yyjson_mut_arr_add_strcpy(doc, inc_arr, d.c_str());
  }
  yyjson_mut_obj_add_val(doc, root, "include_dirs", inc_arr);

  yyjson_mut_val* def_obj = yyjson_mut_obj(doc);
  for (const auto& [k, v] : data.defines) {
    yyjson_mut_obj_add_strcpy(doc, def_obj, k.c_str(), v.c_str());
  }
  yyjson_mut_obj_add_val(doc, root, "defines", def_obj);

  yyjson_mut_val* units_arr = yyjson_mut_arr(doc);
  for (const AnalyzedUnitRecord& u : data.lib.units) {
    yyjson_mut_val* uo = yyjson_mut_obj(doc);
    const auto kstr = DesignUnitKindName(u.kind);
    yyjson_mut_obj_add_strncpy(doc, uo, "kind", kstr.data(), kstr.size());
    yyjson_mut_obj_add_strcpy(doc, uo, "name", u.name.c_str());
    yyjson_mut_obj_add_strcpy(doc, uo, "library", u.library.c_str());
    yyjson_mut_obj_add_strcpy(doc, uo, "source_path", u.source_path.c_str());
    yyjson_mut_obj_add_strcpy(doc, uo, "cached_source_relpath", u.cached_source_relpath.c_str());
    if (!u.cached_svdb_relpath.empty()) {
      yyjson_mut_obj_add_strcpy(doc, uo, "cached_svdb_relpath", u.cached_svdb_relpath.c_str());
    }
    yyjson_mut_obj_add_uint(doc, uo, "source_hash", u.source_hash);
    yyjson_mut_obj_add_uint(doc, uo, "interface_sig_hash", u.interface_sig_hash);
    yyjson_mut_obj_add_uint(doc, uo, "interface_sig_hash_hi", u.interface_sig_hash_hi);
    yyjson_mut_obj_add_uint(doc, uo, "param_defaults_hash", u.param_defaults_hash);

    yyjson_mut_val* ref_arr = yyjson_mut_arr(doc);
    for (const std::string& r : u.referenced_units) {
      yyjson_mut_arr_add_strcpy(doc, ref_arr, r.c_str());
    }
    yyjson_mut_obj_add_val(doc, uo, "referenced_units", ref_arr);

    yyjson_mut_val* pkg_arr = yyjson_mut_arr(doc);
    for (const std::string& p : u.imported_packages) {
      yyjson_mut_arr_add_strcpy(doc, pkg_arr, p.c_str());
    }
    yyjson_mut_obj_add_val(doc, uo, "imported_packages", pkg_arr);

    yyjson_mut_val* inc_files_arr = yyjson_mut_arr(doc);
    for (const std::string& incf : u.included_files) {
      yyjson_mut_arr_add_strcpy(doc, inc_files_arr, incf.c_str());
    }
    yyjson_mut_obj_add_val(doc, uo, "included_files", inc_files_arr);
    yyjson_mut_obj_add_uint(doc, uo, "analyze_lrm_edition", u.analyze_lrm_edition);
    yyjson_mut_obj_add_uint(doc, uo, "analyze_enabled_editions", u.analyze_enabled_editions);
    yyjson_mut_obj_add_uint(doc, uo, "analyze_disabled_features", u.analyze_disabled_features);
    yyjson_mut_obj_add_bool(doc, uo, "analyze_vcs_compat_ops", u.analyze_vcs_compat_ops);
    yyjson_mut_obj_add_bool(doc, uo, "has_resetall_or_defnet", u.has_resetall_or_defnet);
    yyjson_mut_obj_add_bool(doc, uo, "has_protected_regions", u.has_protected_regions);
    yyjson_mut_obj_add_bool(doc, uo, "has_included_inline_waivers", u.has_included_inline_waivers);
    yyjson_mut_obj_add_bool(doc, uo, "has_persistent_directives", u.has_persistent_directives);
    yyjson_mut_arr_append(units_arr, uo);
  }
  yyjson_mut_obj_add_val(doc, root, "units", units_arr);

  const std::string json_text = WriteMutJson(doc);
  return WriteTextFile(data.lib.library_dir / "library.json", json_text);
}

}  // namespace

Result<LibraryDiskData> LoadLibraryDiskData(const std::filesystem::path& lib_root_dir,
                                            std::string_view library_name) {
  return LoadLibraryDiskDataAtDir(lib_root_dir / std::string(library_name), library_name);
}

Result<LibraryDiskData> LoadLibraryDiskDataAtDir(const std::filesystem::path& lib_dir,
                                                 std::string_view library_name) {
  const std::filesystem::path manifest_path = lib_dir / "library.json";
  SVPP_ASSIGN_OR_RETURN(std::string raw_json, ReadTextFile(manifest_path));

  yyjson_doc* doc = yyjson_read(raw_json.data(), raw_json.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("malformed library manifest '{}'", manifest_path.string())));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  LibraryDiskData out;
  out.lib.name = std::string(library_name);
  out.lib.library_dir = lib_dir;

  if (yyjson_val* inc = yyjson_obj_get(root, "include_dirs");
      inc != nullptr && yyjson_is_arr(inc)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* v = nullptr;
    yyjson_arr_foreach(inc, idx, max, v) {
      if (yyjson_is_str(v)) {
        out.include_dirs.emplace_back(yyjson_get_str(v));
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
        out.defines.emplace(yyjson_get_str(k), yyjson_get_str(v));
      }
    }
  }
  if (yyjson_val* units = yyjson_obj_get(root, "units"); units != nullptr && yyjson_is_arr(units)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* uo = nullptr;
    yyjson_arr_foreach(units, idx, max, uo) {
      if (!yyjson_is_obj(uo)) {
        continue;
      }
      AnalyzedUnitRecord rec;
      auto read_str_arr = [](yyjson_val* arr, std::vector<std::string>& dst) {
        if (arr == nullptr || !yyjson_is_arr(arr)) {
          return;
        }
        size_t aidx = 0;
        size_t amax = 0;
        yyjson_val* av = nullptr;
        yyjson_arr_foreach(arr, aidx, amax, av) {
          if (yyjson_is_str(av)) {
            dst.emplace_back(yyjson_get_str(av));
          }
        }
      };
      auto read_u64 = [](yyjson_val* obj, const char* key, auto& dst) {
        if (yyjson_val* v = yyjson_obj_get(obj, key); v != nullptr && yyjson_is_uint(v)) {
          dst = static_cast<std::remove_reference_t<decltype(dst)>>(yyjson_get_uint(v));
        }
      };
      auto read_bool = [](yyjson_val* obj, const char* key, bool& dst) {
        if (yyjson_val* v = yyjson_obj_get(obj, key); v != nullptr && yyjson_is_bool(v)) {
          dst = yyjson_get_bool(v);
        }
      };
      if (yyjson_val* kv = yyjson_obj_get(uo, "kind"); kv != nullptr && yyjson_is_str(kv)) {
        rec.kind = ParseUnitKind(yyjson_get_str(kv));
      }
      if (yyjson_val* nv = yyjson_obj_get(uo, "name"); nv != nullptr && yyjson_is_str(nv)) {
        rec.name = yyjson_get_str(nv);
      }
      rec.library = std::string(library_name);
      if (yyjson_val* lv = yyjson_obj_get(uo, "library"); lv != nullptr && yyjson_is_str(lv)) {
        rec.library = yyjson_get_str(lv);
      }
      if (yyjson_val* sp = yyjson_obj_get(uo, "source_path"); sp != nullptr && yyjson_is_str(sp)) {
        rec.source_path = yyjson_get_str(sp);
      }
      if (yyjson_val* cp = yyjson_obj_get(uo, "cached_source_relpath");
          cp != nullptr && yyjson_is_str(cp)) {
        rec.cached_source_relpath = yyjson_get_str(cp);
      }
      if (yyjson_val* sp_svdb = yyjson_obj_get(uo, "cached_svdb_relpath");
          sp_svdb != nullptr && yyjson_is_str(sp_svdb)) {
        rec.cached_svdb_relpath = yyjson_get_str(sp_svdb);
      }
      read_u64(uo, "source_hash", rec.source_hash);
      read_u64(uo, "interface_sig_hash", rec.interface_sig_hash);
      read_u64(uo, "interface_sig_hash_hi", rec.interface_sig_hash_hi);
      read_u64(uo, "param_defaults_hash", rec.param_defaults_hash);
      read_u64(uo, "analyze_lrm_edition", rec.analyze_lrm_edition);
      read_u64(uo, "analyze_enabled_editions", rec.analyze_enabled_editions);
      read_u64(uo, "analyze_disabled_features", rec.analyze_disabled_features);
      read_bool(uo, "analyze_vcs_compat_ops", rec.analyze_vcs_compat_ops);
      read_bool(uo, "has_resetall_or_defnet", rec.has_resetall_or_defnet);
      read_bool(uo, "has_protected_regions", rec.has_protected_regions);
      read_bool(uo, "has_included_inline_waivers", rec.has_included_inline_waivers);
      read_bool(uo, "has_persistent_directives", rec.has_persistent_directives);
      read_str_arr(yyjson_obj_get(uo, "referenced_units"), rec.referenced_units);
      read_str_arr(yyjson_obj_get(uo, "imported_packages"), rec.imported_packages);
      read_str_arr(yyjson_obj_get(uo, "included_files"), rec.included_files);
      if (!rec.cached_source_relpath.empty() &&
          !out.lib.unit_sources.contains(rec.cached_source_relpath)) {
        auto src_res = ReadTextFile(lib_dir / rec.cached_source_relpath);
        if (!src_res.has_value()) {
          yyjson_doc_free(doc);
          return std::unexpected(src_res.error());
        }
        out.lib.unit_sources.emplace(rec.cached_source_relpath, std::move(*src_res));
      }
      out.lib.units.push_back(std::move(rec));
    }
  }
  yyjson_doc_free(doc);
  return out;
}

}  // namespace sc_detail

const AnalyzedUnitRecord* LogicalLibrary::FindUnit(std::string_view unit_name) const noexcept {
  for (const AnalyzedUnitRecord& u : units) {
    if (u.name == unit_name) {
      return &u;
    }
  }
  return nullptr;
}

uint64_t ComputeSimDesignHash(const ir::SimDesign& design) noexcept {
  uint64_t h = sc_detail::kFnvOffsetBasis;
  h = sc_detail::HashU64(h,
                         static_cast<uint64_t>(static_cast<uint32_t>(design.timescale.unit_exp)));
  h = sc_detail::HashU64(
      h, static_cast<uint64_t>(static_cast<uint32_t>(design.timescale.precision_exp)));
  h = sc_detail::HashU64(h, design.scopes.size());
  for (const ir::SimScope& sc : design.scopes) {
    h = sc_detail::HashStr(h, sc.full_path);
    h = sc_detail::HashStr(h, sc.module_name);
    h = sc_detail::HashU64(h, sc.is_program ? 1u : 0u);
    h = sc_detail::HashU64(h, sc.is_checker ? 1u : 0u);
    h = sc_detail::HashU64(h, sc.ip_protected ? 1u : 0u);
  }
  h = sc_detail::HashU64(h, design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    h = sc_detail::HashStr(h, s.full_path);
    h = sc_detail::HashU64(h, s.width);
    h = sc_detail::HashU64(h, static_cast<uint64_t>(s.net_kind));
    h = sc_detail::HashU64(h, static_cast<uint64_t>(s.hvl_kind));
    h = sc_detail::HashU64(h, s.class_id.raw);
    h = sc_detail::HashU64(h, s.enum_id.has_value() ? *s.enum_id : 0xFFFF'FFFFULL);
  }
  h = sc_detail::HashU64(h, design.signal_aliases.size());
  for (const ir::SimSignalAlias& al : design.signal_aliases) {
    h = sc_detail::HashStr(h, al.full_path);
    h = sc_detail::HashU64(h, al.target.raw);
  }
  h = sc_detail::HashU64(h, design.arrays.size());
  for (const ir::SimArray& a : design.arrays) {
    h = sc_detail::HashStr(h, a.full_path);
    h = sc_detail::HashU64(h, a.elem_width);
    h = sc_detail::HashU64(h, a.total_elems);
    h = sc_detail::HashU64(h, static_cast<uint64_t>(a.net_kind));
  }
  h = sc_detail::HashU64(h, design.nets.size());
  h = sc_detail::HashU64(h, design.processes.size());
  for (const ir::SimProcess& p : design.processes) {
    h = sc_detail::HashU64(h, static_cast<uint64_t>(p.kind));
    h = sc_detail::HashU64(h, p.is_var_init ? 1u : 0u);
  }
  h = sc_detail::HashU64(h, design.subprograms.size());
  for (const ir::SimSubprogram& sub : design.subprograms) {
    h = sc_detail::HashStr(h, sub.full_path);
    h = sc_detail::HashU64(h, sub.is_task ? 1u : 0u);
    h = sc_detail::HashU64(h, sub.is_dpi_import ? 1u : 0u);
    h = sc_detail::HashStr(h, sub.dpi_c_name);
    h = sc_detail::HashU64(h, sub.args.size());
  }
  h = sc_detail::HashU64(h, design.dpi_exports.size());
  for (const ir::SimDpiExport& ex : design.dpi_exports) {
    h = sc_detail::HashStr(h, ex.c_name);
    h = sc_detail::HashStr(h, ex.sv_name);
    h = sc_detail::HashU64(h, ex.subprogram_id);
  }
  h = sc_detail::HashU64(h, design.enums.size());
  for (const ir::SimEnumDef& e : design.enums) {
    h = sc_detail::HashU64(h, e.id);
    h = sc_detail::HashStr(h, e.name);
    h = sc_detail::HashU64(h, e.width);
    h = sc_detail::HashU64(h, e.is_signed ? 1u : 0u);
    h = sc_detail::HashU64(h, e.members.size());
  }
  h = sc_detail::HashU64(h, design.classes.size());
  for (const ir::SimClassDef& c : design.classes) {
    h = sc_detail::HashStr(h, c.name);
    h = sc_detail::HashU64(h, c.base_class.raw);
    h = sc_detail::HashU64(h, c.fields.size());
    h = sc_detail::HashU64(h, c.vtable.size());
    h = sc_detail::HashU64(h, c.static_fields.size());
  }
  h = sc_detail::HashU64(h, design.constraint_classes.size());
  for (const ir::ConstraintClassIR& cc : design.constraint_classes) {
    h = sc_detail::HashU64(h, cc.class_id.raw);
    h = sc_detail::HashStr(h, cc.name);
    h = sc_detail::HashU64(h, cc.fields.size());
    h = sc_detail::HashU64(h, cc.constraints.size());
  }
  h = sc_detail::HashU64(h, design.covergroups.size());
  for (const ir::SimCovergroup& cg : design.covergroups) {
    h = sc_detail::HashStr(h, cg.name);
    h = sc_detail::HashU64(h, cg.spec.coverpoints.size());
    h = sc_detail::HashU64(h, cg.spec.crosses.size());
  }
  h = sc_detail::HashU64(h, design.clockings.size());
  for (const ir::SimClockingBlock& cb : design.clockings) {
    h = sc_detail::HashStr(h, cb.name);
    h = sc_detail::HashU64(h, cb.clock_sig.raw);
    h = sc_detail::HashU64(h, static_cast<uint64_t>(cb.clock_edge));
    h = sc_detail::HashU64(h, cb.signals.size());
  }
  h = sc_detail::HashU64(h, design.assertions.size());
  for (const ir::SimConcurrentAssert& a : design.assertions) {
    h = sc_detail::HashStr(h, a.label);
    h = sc_detail::HashU64(h, static_cast<uint64_t>(a.kind));
  }
  return h;
}

Result<AnalyzeResult> AnalyzeBuffersToLibrary(
    const std::vector<std::pair<std::string, std::string>>& buffers,
    const AnalyzeOptions& options) {
  if (buffers.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "analyze requires at least one SystemVerilog file"));
  }
  const std::string lib_name = options.work_library.empty() ? "work" : options.work_library;
  const auto pit = options.library_paths.find(lib_name);
  const std::filesystem::path lib_dir =
      (pit != options.library_paths.end()) ? pit->second : (options.lib_root_dir / lib_name);

  // Load existing library manifest if present so incremental `analyze` accumulates units.
  sc_detail::LibraryDiskData disk;
  disk.lib.name = lib_name;
  disk.lib.library_dir = lib_dir;
  std::error_code exists_ec;
  if (std::filesystem::exists(lib_dir / "library.json", exists_ec) && !exists_ec) {
    auto existing = sc_detail::LoadLibraryDiskDataAtDir(lib_dir, lib_name);
    if (existing.has_value()) {
      disk = std::move(*existing);
    }
  }
  for (const auto& inc : options.compile_opts.include_dirs) {
    const std::string s = inc.string();
    if (std::ranges::find(disk.include_dirs, s) == disk.include_dirs.end()) {
      disk.include_dirs.push_back(s);
    }
  }
  for (const auto& [k, v] : options.compile_opts.defines) {
    disk.defines.insert_or_assign(k, v);
  }

  AnalyzeResult result;
  result.library_name = lib_name;
  result.library_manifest_path = lib_dir / "library.json";
  result.sources = std::make_shared<lang::SourceManager>();
  detail::InlineWaiverScannerState inline_scanner;
  detail::ConfigureDiagnosticBag(result.diagnostics, options.compile_opts, result.sources.get(),
                                 &inline_scanner);
  if (result.diagnostics.HasErrors()) {
    return std::unexpected(result.diagnostics.FirstError());
  }
  for (const auto& dir : options.compile_opts.include_dirs) {
    result.sources->AddIncludeDir(dir);
  }

  lang::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.compile_opts.defines;
  if (options.compile_opts.max_macro_depth > 0u) {
    pp_opts.max_macro_depth = options.compile_opts.max_macro_depth;
  }
  pp_opts.max_macro_expansions = options.compile_opts.max_macro_expansions;
  pp_opts.max_expanded_bytes = options.compile_opts.max_expanded_bytes;
  pp_opts.vcs_compat_ops = options.compile_opts.vcs_compat_ops;
  pp_opts.edition_policy = options.compile_opts.edition_policy;
  pp_opts.edition_policy.default_edition = options.compile_opts.lrm_edition;
  pp_opts.diagnostics = &result.diagnostics;

  lang::FeatureFlags parse_features = options.compile_opts.features;
  parse_features.edition = options.compile_opts.lrm_edition;
  parse_features.edition_policy = pp_opts.edition_policy;

  for (const auto& [vpath, content] : buffers) {
    (void)result.sources->AddBuffer(vpath, content);
    lang::SourceManager unit_sm;
    for (const auto& dir : options.compile_opts.include_dirs) {
      unit_sm.AddIncludeDir(std::filesystem::path(detail::CanonicalizeCachePath(dir.string())));
    }
    const uint32_t unit_fid = unit_sm.AddBuffer(vpath, content);
    inline_scanner.Sync(*result.sources, result.diagnostics);

    DiagnosticBag pp_diags;
    pp_diags.SetMaxErrors(0u);
    pp_diags.SetSourceLookup(unit_sm.MakeSourceLookup());
    lang::PreprocessOptions file_pp_opts = pp_opts;
    file_pp_opts.diagnostics = &pp_diags;
    auto pp_out =
        detail::PreprocessFilesWithMacroEscapes(unit_sm, {unit_fid}, options.compile_opts,
                                                file_pp_opts);
    for (const lang::SourceFile& sf : unit_sm.Files()) {
      if (sf.id != unit_fid) {
        (void)result.sources->AddBuffer(sf.path, sf.content);
      }
    }
    inline_scanner.Sync(*result.sources, result.diagnostics);
    result.diagnostics.MergeFrom(pp_diags);
    if (!pp_out.has_value() || result.diagnostics.HasErrors()) {
      if (!result.diagnostics.HasErrors() && !pp_out.has_value()) {
        result.diagnostics.Emit(Diagnostic::FromError(pp_out.error()));
      }
      return std::unexpected(result.diagnostics.FirstError());
    }
    detail::ApplyLineDirectiveOverrides(unit_sm, *pp_out);

    auto cu = lang::ParseTokens(*pp_out, parse_features, &unit_sm, &result.diagnostics);
    if (!cu.has_value() || result.diagnostics.HasErrors()) {
      if (!result.diagnostics.HasErrors() && !cu.has_value()) {
        result.diagnostics.Emit(Diagnostic::FromError(cu.error()));
      }
      return std::unexpected(result.diagnostics.FirstError());
    }

    std::vector<std::string> included_files;
    bool has_resetall_or_defnet = false;
    bool has_inc_inline_waivers = false;
    bool has_persistent_dirs = false;
    for (const lang::SourceFile& sf : unit_sm.Files()) {
      if (sf.content.contains("`resetall") || sf.content.contains("`default_nettype")) {
        has_resetall_or_defnet = true;
      }
      if (detail::ContainsPersistentDirectives(sf.content)) {
        has_persistent_dirs = true;
      }
      if (sf.id != unit_fid && !sf.path.empty()) {
        included_files.push_back(detail::CanonicalizeCachePath(sf.path));
        InlineWaiverTable probe;
        ScanInlineWaivers(sf.path, sf.content, probe);
        if (!probe.Empty()) {
          has_inc_inline_waivers = true;
        }
      }
    }
    std::ranges::sort(included_files);
    const auto dup = std::ranges::unique(included_files);
    included_files.erase(dup.begin(), dup.end());
    if (!included_files.empty()) {
      has_persistent_dirs = true;
    }
    const bool has_protected_regions = !pp_out->protected_regions.empty();

    const auto bmi = sv::syntax::ExtractReducedInterfaceSummary(
        *cu, included_files, result.diagnostics.HasErrors());

    const uint64_t tok_hash = detail::HashAnalyzePreprocessUnit(*pp_out);
    const std::string hex_hash = sc_detail::HexU64(tok_hash);
    const std::string rel_unit_path = fmt::format("units/{}.sv", hex_hash);
    const std::string svdb_key_hex = detail::ComputeAnalyzeSvdbKeyHex(
        *pp_out, file_pp_opts, vpath, included_files, pp_diags.Diagnostics());
    const std::string rel_svdb_path = fmt::format("units/{}.svdb", svdb_key_hex);
    const bool already_cached = disk.lib.unit_sources.contains(rel_unit_path) &&
                                disk.lib.unit_sources.at(rel_unit_path) == content;
    if (!already_cached) {
      SVPP_RETURN_IF_ERROR(sc_detail::WriteTextFile(lib_dir / rel_unit_path, content));
      disk.lib.unit_sources.insert_or_assign(rel_unit_path, content);
    }
    const std::filesystem::path abs_svdb_path = lib_dir / rel_svdb_path;
    std::error_code svdb_ec;
    const bool svdb_valid = std::filesystem::is_regular_file(abs_svdb_path, svdb_ec) && !svdb_ec &&
                            sv::db::MappedSvdbView::Open(abs_svdb_path).has_value();
    if (!svdb_valid) {
      SVPP_ASSIGN_OR_RETURN(
          const std::vector<uint8_t> svdb_bytes,
          sv::db::SerializePreprocessedUnitSvdb(*pp_out, unit_sm, bmi, pp_diags.Diagnostics(),
                                                tok_hash, "svpp-analyze"));
      SVPP_RETURN_IF_ERROR(detail::WriteAtomicBinaryFile(abs_svdb_path, svdb_bytes));
    }

    std::unordered_set<std::string> unit_level_pkgs;
    std::unordered_set<std::string> unit_level_refs;
    sc_detail::CollectDepsInItems(cu->unit_items, unit_level_refs, unit_level_pkgs);

    auto upsert_unit = [&](AnalyzedUnitRecord rec) {
      rec.included_files = included_files;
      rec.analyze_lrm_edition = static_cast<uint32_t>(file_pp_opts.edition_policy.default_edition);
      rec.analyze_enabled_editions = file_pp_opts.edition_policy.enabled_editions;
      rec.analyze_disabled_features = file_pp_opts.edition_policy.disabled_features;
      rec.analyze_vcs_compat_ops = file_pp_opts.vcs_compat_ops;
      rec.has_resetall_or_defnet = has_resetall_or_defnet;
      rec.has_protected_regions = has_protected_regions;
      rec.has_included_inline_waivers = has_inc_inline_waivers;
      rec.has_persistent_directives = has_persistent_dirs;
      const bool unchanged = std::ranges::any_of(disk.lib.units, [&](const AnalyzedUnitRecord& u) {
        return u.name == rec.name && u.kind == rec.kind && u.source_hash == rec.source_hash &&
               u.cached_svdb_relpath == rec.cached_svdb_relpath &&
               u.interface_sig_hash == rec.interface_sig_hash &&
               u.interface_sig_hash_hi == rec.interface_sig_hash_hi &&
               u.referenced_units == rec.referenced_units &&
               u.imported_packages == rec.imported_packages &&
               u.included_files == rec.included_files;
      });
      if (unchanged) {
        ++result.unchanged_units;
      }
      if (options.overwrite_existing) {
        std::erase_if(disk.lib.units, [&](const AnalyzedUnitRecord& old) {
          return old.name == rec.name && old.kind == rec.kind;
        });
      }
      result.analyzed_units.push_back(rec);
      disk.lib.units.push_back(std::move(rec));
    };

    for (const lang::PackageDecl& pkg : cu->packages) {
      std::unordered_set<std::string> refs = unit_level_refs;
      std::unordered_set<std::string> pkgs = unit_level_pkgs;
      sc_detail::CollectDepsInItems(pkg.items, refs, pkgs);
      pkgs.insert(bmi.imported_packages.begin(), bmi.imported_packages.end());
      pkgs.erase(pkg.name);
      AnalyzedUnitRecord rec{
          .kind = DesignUnitKind::kPackage,
          .name = pkg.name,
          .library = lib_name,
          .source_path = vpath,
          .cached_source_relpath = rel_unit_path,
          .cached_svdb_relpath = rel_svdb_path,
          .source_hash = tok_hash,
          .interface_sig_hash = bmi.interface_hash.lo,
          .interface_sig_hash_hi = bmi.interface_hash.hi,
          .param_defaults_hash = 0,
      };
      rec.referenced_units.assign(refs.begin(), refs.end());
      rec.imported_packages.assign(pkgs.begin(), pkgs.end());
      rec.included_files = included_files;
      std::ranges::sort(rec.referenced_units);
      std::ranges::sort(rec.imported_packages);
      upsert_unit(std::move(rec));
    }

    for (const lang::ModuleDecl& m : cu->modules) {
      DesignUnitKind dk = DesignUnitKind::kModule;
      if (m.is_interface) {
        dk = DesignUnitKind::kInterface;
      } else if (m.is_program) {
        dk = DesignUnitKind::kProgram;
      } else if (m.is_checker) {
        dk = DesignUnitKind::kChecker;
      }
      std::unordered_set<std::string> refs = unit_level_refs;
      std::unordered_set<std::string> pkgs = unit_level_pkgs;
      sc_detail::CollectDepsInItems(m.items, refs, pkgs);
      pkgs.insert(bmi.imported_packages.begin(), bmi.imported_packages.end());
      sc_detail::CollectPortInterfaceRefs(m, refs);
      refs.erase(m.name);

      AnalyzedUnitRecord rec{
          .kind = dk,
          .name = m.name,
          .library = lib_name,
          .source_path = vpath,
          .cached_source_relpath = rel_unit_path,
          .cached_svdb_relpath = rel_svdb_path,
          .source_hash = tok_hash,
          .interface_sig_hash = bmi.interface_hash.lo,
          .interface_sig_hash_hi = bmi.interface_hash.hi,
          .param_defaults_hash = sc_detail::HashModuleParamDefaults(m),
      };
      rec.referenced_units.assign(refs.begin(), refs.end());
      rec.imported_packages.assign(pkgs.begin(), pkgs.end());
      rec.included_files = included_files;
      std::ranges::sort(rec.referenced_units);
      std::ranges::sort(rec.imported_packages);
      upsert_unit(std::move(rec));
    }

    for (const lang::ConfigDecl& cfg : cu->configs) {
      std::unordered_set<std::string> refs;
      for (const auto& [l, cell] : cfg.design_cells) {
        (void)l;
        if (!cell.empty()) {
          refs.insert(cell);
        }
      }
      AnalyzedUnitRecord rec{
          .kind = DesignUnitKind::kConfig,
          .name = cfg.name,
          .library = lib_name,
          .source_path = vpath,
          .cached_source_relpath = rel_unit_path,
          .cached_svdb_relpath = rel_svdb_path,
          .source_hash = tok_hash,
          .interface_sig_hash = bmi.interface_hash.lo,
          .interface_sig_hash_hi = bmi.interface_hash.hi,
          .param_defaults_hash = 0,
      };
      rec.referenced_units.assign(refs.begin(), refs.end());
      rec.included_files = included_files;
      std::ranges::sort(rec.referenced_units);
      upsert_unit(std::move(rec));
    }
  }

  SVPP_RETURN_IF_ERROR(sc_detail::SaveLibraryManifest(disk));
  return result;
}

Result<AnalyzeResult> AnalyzeToLibrary(const std::vector<std::filesystem::path>& files,
                                       const AnalyzeOptions& options) {
  std::vector<std::pair<std::string, std::string>> buffers;
  buffers.reserve(files.size());
  for (const auto& f : files) {
    SVPP_ASSIGN_OR_RETURN(std::string text, sc_detail::ReadTextFile(f));
    buffers.emplace_back(f.string(), std::move(text));
  }
  return AnalyzeBuffersToLibrary(buffers, options);
}

Result<LogicalLibrary> LoadLogicalLibrary(const std::filesystem::path& lib_root_dir,
                                          std::string_view library_name) {
  SVPP_ASSIGN_OR_RETURN(auto disk, sc_detail::LoadLibraryDiskData(lib_root_dir, library_name));
  return std::move(disk.lib);
}

}  // namespace svpp::frontend
