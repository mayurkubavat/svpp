// =============================================================================
// svpp_frontend/src/separate_compile.cpp — Persistent Libraries & Snapshots
// =============================================================================

#include "svpp/frontend/separate_compile.hpp"

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <unordered_set>

#include "separate_compile_internal.hpp"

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

uint64_t HashTokenStream(std::span<const lang::Token> tokens) noexcept {
  uint64_t h = kFnvOffsetBasis;
  for (const lang::Token& tok : tokens) {
    h = HashU64(h, static_cast<uint64_t>(tok.kind));
    h = HashStr(h, tok.text);
  }
  return h;
}

uint64_t HashModuleInterfaceSignature(const lang::ModuleDecl& m) noexcept {
  uint64_t h = kFnvOffsetBasis;
  h = HashStr(h, m.name);
  h = HashU64(h, m.is_interface ? 1u : 0u);
  h = HashU64(h, m.is_program ? 1u : 0u);
  h = HashU64(h, m.is_checker ? 1u : 0u);
  h = HashU64(h, m.ports.size());
  for (const lang::PortDecl& p : m.ports) {
    h = HashU64(h, static_cast<uint64_t>(p.dir));
    h = HashStr(h, p.name);
    h = HashU64(h, static_cast<uint64_t>(p.type.kind));
    h = HashStr(h, p.type.type_name);
    h = HashU64(h, p.type.is_signed ? 1u : 0u);
    h = HashU64(h, p.type.packed_dims.size());
    h = HashU64(h, p.unpacked_dims.size());
  }
  return h;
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
    yyjson_mut_obj_add_uint(doc, uo, "source_hash", u.source_hash);
    yyjson_mut_obj_add_uint(doc, uo, "interface_sig_hash", u.interface_sig_hash);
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
    yyjson_mut_arr_append(units_arr, uo);
  }
  yyjson_mut_obj_add_val(doc, root, "units", units_arr);

  const std::string json_text = WriteMutJson(doc);
  return WriteTextFile(data.lib.library_dir / "library.json", json_text);
}

}  // namespace

Result<LibraryDiskData> LoadLibraryDiskData(const std::filesystem::path& lib_root_dir,
                                            std::string_view library_name) {
  const std::filesystem::path lib_dir = lib_root_dir / std::string(library_name);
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
      if (yyjson_val* kv = yyjson_obj_get(uo, "kind"); kv != nullptr && yyjson_is_str(kv)) {
        rec.kind = ParseUnitKind(yyjson_get_str(kv));
      }
      if (yyjson_val* nv = yyjson_obj_get(uo, "name"); nv != nullptr && yyjson_is_str(nv)) {
        rec.name = yyjson_get_str(nv);
      }
      if (yyjson_val* lv = yyjson_obj_get(uo, "library"); lv != nullptr && yyjson_is_str(lv)) {
        rec.library = yyjson_get_str(lv);
      } else {
        rec.library = std::string(library_name);
      }
      if (yyjson_val* sp = yyjson_obj_get(uo, "source_path"); sp != nullptr && yyjson_is_str(sp)) {
        rec.source_path = yyjson_get_str(sp);
      }
      if (yyjson_val* cp = yyjson_obj_get(uo, "cached_source_relpath");
          cp != nullptr && yyjson_is_str(cp)) {
        rec.cached_source_relpath = yyjson_get_str(cp);
      }
      if (yyjson_val* sh = yyjson_obj_get(uo, "source_hash"); sh != nullptr && yyjson_is_uint(sh)) {
        rec.source_hash = yyjson_get_uint(sh);
      }
      if (yyjson_val* ih = yyjson_obj_get(uo, "interface_sig_hash");
          ih != nullptr && yyjson_is_uint(ih)) {
        rec.interface_sig_hash = yyjson_get_uint(ih);
      }
      if (yyjson_val* ph = yyjson_obj_get(uo, "param_defaults_hash");
          ph != nullptr && yyjson_is_uint(ph)) {
        rec.param_defaults_hash = yyjson_get_uint(ph);
      }
      if (yyjson_val* ra = yyjson_obj_get(uo, "referenced_units");
          ra != nullptr && yyjson_is_arr(ra)) {
        size_t ridx = 0;
        size_t rmax = 0;
        yyjson_val* rv = nullptr;
        yyjson_arr_foreach(ra, ridx, rmax, rv) {
          if (yyjson_is_str(rv)) {
            rec.referenced_units.emplace_back(yyjson_get_str(rv));
          }
        }
      }
      if (yyjson_val* pa = yyjson_obj_get(uo, "imported_packages");
          pa != nullptr && yyjson_is_arr(pa)) {
        size_t pidx = 0;
        size_t pmax = 0;
        yyjson_val* pv = nullptr;
        yyjson_arr_foreach(pa, pidx, pmax, pv) {
          if (yyjson_is_str(pv)) {
            rec.imported_packages.emplace_back(yyjson_get_str(pv));
          }
        }
      }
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
  h = sc_detail::HashU64(h, design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    h = sc_detail::HashStr(h, s.full_path);
    h = sc_detail::HashU64(h, s.width);
    h = sc_detail::HashU64(h, static_cast<uint64_t>(s.net_kind));
  }
  h = sc_detail::HashU64(h, design.arrays.size());
  for (const ir::SimArray& a : design.arrays) {
    h = sc_detail::HashStr(h, a.full_path);
    h = sc_detail::HashU64(h, a.elem_width);
    h = sc_detail::HashU64(h, a.total_elems);
  }
  h = sc_detail::HashU64(h, design.nets.size());
  h = sc_detail::HashU64(h, design.processes.size());
  for (const ir::SimProcess& p : design.processes) {
    h = sc_detail::HashU64(h, static_cast<uint64_t>(p.kind));
  }
  h = sc_detail::HashU64(h, design.subprograms.size());
  h = sc_detail::HashU64(h, design.classes.size());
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
  const std::filesystem::path lib_dir = options.lib_root_dir / lib_name;

  // Load existing library manifest if present so incremental `analyze` accumulates units.
  sc_detail::LibraryDiskData disk;
  disk.lib.name = lib_name;
  disk.lib.library_dir = lib_dir;
  if (std::filesystem::exists(lib_dir / "library.json")) {
    auto existing = sc_detail::LoadLibraryDiskData(options.lib_root_dir, lib_name);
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
  result.diagnostics = DiagnosticBag(options.compile_opts.diag_filter);
  for (const auto& dir : options.compile_opts.include_dirs) {
    result.sources->AddIncludeDir(dir);
  }

  lang::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.compile_opts.defines;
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
    const uint32_t fid = result.sources->AddBuffer(vpath, content);
    lang::Preprocessor pp(*result.sources, pp_opts);
    auto pp_out = pp.PreprocessFiles({fid});
    if (!pp_out.has_value() || result.diagnostics.HasErrors()) {
      if (!result.diagnostics.HasErrors() && !pp_out.has_value()) {
        result.diagnostics.Emit(Diagnostic::FromError(pp_out.error()));
      }
      return std::unexpected(result.diagnostics.FirstError());
    }
    auto cu = lang::ParseTokens(*pp_out, parse_features, result.sources.get(), &result.diagnostics);
    if (!cu.has_value() || result.diagnostics.HasErrors()) {
      if (!result.diagnostics.HasErrors() && !cu.has_value()) {
        result.diagnostics.Emit(Diagnostic::FromError(cu.error()));
      }
      return std::unexpected(result.diagnostics.FirstError());
    }

    const uint64_t tok_hash = sc_detail::HashTokenStream(pp_out->tokens);
    const std::string rel_unit_path = fmt::format("units/{}.sv", sc_detail::HexU64(tok_hash));
    SVPP_RETURN_IF_ERROR(sc_detail::WriteTextFile(lib_dir / rel_unit_path, content));
    disk.lib.unit_sources.insert_or_assign(rel_unit_path, content);

    std::unordered_set<std::string> unit_level_pkgs;
    std::unordered_set<std::string> unit_level_refs;
    sc_detail::CollectDepsInItems(cu->unit_items, unit_level_refs, unit_level_pkgs);

    auto upsert_unit = [&](AnalyzedUnitRecord rec) {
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
      pkgs.erase(pkg.name);
      AnalyzedUnitRecord rec{
          .kind = DesignUnitKind::kPackage,
          .name = pkg.name,
          .library = lib_name,
          .source_path = vpath,
          .cached_source_relpath = rel_unit_path,
          .source_hash = tok_hash,
          .interface_sig_hash = tok_hash,
          .param_defaults_hash = 0,
      };
      rec.referenced_units.assign(refs.begin(), refs.end());
      rec.imported_packages.assign(pkgs.begin(), pkgs.end());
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
      sc_detail::CollectPortInterfaceRefs(m, refs);
      refs.erase(m.name);

      AnalyzedUnitRecord rec{
          .kind = dk,
          .name = m.name,
          .library = lib_name,
          .source_path = vpath,
          .cached_source_relpath = rel_unit_path,
          .source_hash = tok_hash,
          .interface_sig_hash = sc_detail::HashModuleInterfaceSignature(m),
          .param_defaults_hash = sc_detail::HashModuleParamDefaults(m),
      };
      rec.referenced_units.assign(refs.begin(), refs.end());
      rec.imported_packages.assign(pkgs.begin(), pkgs.end());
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
          .source_hash = tok_hash,
          .interface_sig_hash = tok_hash,
          .param_defaults_hash = 0,
      };
      rec.referenced_units.assign(refs.begin(), refs.end());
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

Status SaveElaboratedSnapshot(const ElaboratedSnapshot& snapshot,
                              const std::filesystem::path& path) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.snapshot/1");
  yyjson_mut_obj_add_strcpy(doc, root, "top_module", snapshot.top_module.c_str());
  yyjson_mut_obj_add_uint(doc, root, "design_hash", snapshot.design_hash);
  yyjson_mut_obj_add_sint(doc, root, "timescale_unit_exp", snapshot.design.timescale.unit_exp);
  yyjson_mut_obj_add_sint(doc, root, "timescale_precision_exp",
                          snapshot.design.timescale.precision_exp);
  yyjson_mut_obj_add_bool(doc, root, "enable_crv",
                          snapshot.effective_compile_opts.features.enable_crv);
  yyjson_mut_obj_add_bool(doc, root, "enable_coverage",
                          snapshot.effective_compile_opts.features.enable_coverage);

  yyjson_mut_val* lso = yyjson_mut_arr(doc);
  for (const std::string& lib : snapshot.library_search_order) {
    yyjson_mut_arr_add_strcpy(doc, lso, lib.c_str());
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
    yyjson_mut_obj_add_strcpy(doc, prov, k.c_str(), snapshot.unit_provenance.at(k).c_str());
  }
  yyjson_mut_obj_add_val(doc, root, "unit_provenance", prov);

  yyjson_mut_val* pov = yyjson_mut_obj(doc);
  for (const auto& [k, v] : snapshot.effective_compile_opts.param_overrides) {
    yyjson_mut_obj_add_strcpy(doc, pov, k.c_str(), v.c_str());
  }
  yyjson_mut_obj_add_val(doc, root, "param_overrides", pov);

  yyjson_mut_val* defs = yyjson_mut_obj(doc);
  for (const auto& [k, v] : snapshot.effective_compile_opts.defines) {
    yyjson_mut_obj_add_strcpy(doc, defs, k.c_str(), v.c_str());
  }
  yyjson_mut_obj_add_val(doc, root, "defines", defs);

  yyjson_mut_val* incs = yyjson_mut_arr(doc);
  for (const auto& d : snapshot.effective_compile_opts.include_dirs) {
    yyjson_mut_arr_add_strcpy(doc, incs, d.string().c_str());
  }
  yyjson_mut_obj_add_val(doc, root, "include_dirs", incs);

  yyjson_mut_val* parts = yyjson_mut_arr(doc);
  for (const PartitionFingerprint& fp : snapshot.partitions) {
    yyjson_mut_val* po = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, po, "instance_path", fp.instance_path.c_str());
    yyjson_mut_obj_add_strcpy(doc, po, "module_name", fp.module_name.c_str());
    yyjson_mut_obj_add_strcpy(doc, po, "library", fp.library.c_str());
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
    yyjson_mut_obj_add_strcpy(doc, so, "library", se.library.c_str());
    yyjson_mut_obj_add_strcpy(doc, so, "virtual_path", se.virtual_path.c_str());
    yyjson_mut_obj_add_uint(doc, so, "source_hash", se.source_hash);
    yyjson_mut_obj_add_strcpy(doc, so, "content", se.content.c_str());
    yyjson_mut_arr_append(srcs, so);
  }
  yyjson_mut_obj_add_val(doc, root, "resolved_sources", srcs);

  const std::string body_json = sc_detail::WriteMutJson(doc);
  const uint64_t checksum = sc_detail::Fnv1a64(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(body_json.data()), body_json.size()));

  const std::string framed =
      fmt::format("SVPP_SNAP_V1:{}\n{}", sc_detail::HexU64(checksum), body_json);
  return sc_detail::WriteTextFile(path, framed);
}

Result<ElaboratedSnapshot> LoadElaboratedSnapshot(const std::filesystem::path& path) {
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
  if (yyjson_val* dh = yyjson_obj_get(root, "design_hash"); dh != nullptr && yyjson_is_uint(dh)) {
    snap.design_hash = yyjson_get_uint(dh);
  }
  if (yyjson_val* ec = yyjson_obj_get(root, "enable_crv"); ec != nullptr && yyjson_is_bool(ec)) {
    snap.effective_compile_opts.features.enable_crv = yyjson_get_bool(ec);
  }
  if (yyjson_val* ev = yyjson_obj_get(root, "enable_coverage");
      ev != nullptr && yyjson_is_bool(ev)) {
    snap.effective_compile_opts.features.enable_coverage = yyjson_get_bool(ev);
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
  yyjson_doc_free(doc);

  // Reconstruct the exact `SimDesign` from the snapshot's resolved source closure.
  std::string combined;
  for (const auto& se : snap.resolved_sources) {
    combined += se.content;
    combined += '\n';
  }
  SVPP_ASSIGN_OR_RETURN(snap.design, CompileString(path.filename().string(), std::move(combined),
                                                   snap.effective_compile_opts));
  const uint64_t actual_hash = ComputeSimDesignHash(snap.design);
  if (snap.design_hash != 0u && actual_hash != snap.design_hash) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("snapshot '{}' design fingerprint mismatch on load", path.string())));
  }
  snap.design_hash = actual_hash;
  return snap;
}

}  // namespace svpp::frontend
