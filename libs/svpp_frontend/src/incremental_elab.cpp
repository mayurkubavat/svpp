/// @file incremental_elab.cpp
/// @brief Partitioned incremental elaboration cache (`ElabCache`) and bottom-up
///        Merkle partition fingerprinting across logical libraries.

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <unordered_set>

#include "separate_compile_internal.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "timescale_unit.hpp"
#include "unit_cas_bridge.hpp"

namespace svpp::frontend {

namespace {

std::string MakeUnitKey(std::string_view lib, std::string_view unit) {
  std::string k;
  k.reserve(lib.size() + 2u + unit.size());
  k.append(lib);
  k.append("::");
  k.append(unit);
  return k;
}

}  // namespace

ElabCache::ElabCache(std::filesystem::path cache_dir) : cache_dir_(std::move(cache_dir)) {}

void ElabCache::Clear() noexcept {
  partitions_by_path_.clear();
  partitions_by_hash_.clear();
  unit_source_hashes_.clear();
  if (sema_cache_ != nullptr) {
    sema_cache_->Clear();
  }
}

lang::PartitionedElabCache* ElabCache::SemaPartitionCache() {
  if (sema_cache_ == nullptr) {
    sema_cache_ = std::make_shared<lang::PartitionedElabCache>();
  }
  return sema_cache_.get();
}

bool ElabCache::HasPartition(std::string_view instance_path,
                             uint64_t combined_hash) const noexcept {
  const auto it = partitions_by_path_.find(std::string(instance_path));
  if (it != partitions_by_path_.end() && it->second.combined_hash == combined_hash) {
    return true;
  }
  return partitions_by_hash_.contains(combined_hash);
}

std::optional<uint64_t> ElabCache::PreviousPartitionHash(
    std::string_view instance_path) const noexcept {
  const auto it = partitions_by_path_.find(std::string(instance_path));
  if (it == partitions_by_path_.end()) {
    return std::nullopt;
  }
  return it->second.combined_hash;
}

void ElabCache::RecordPartition(const PartitionFingerprint& fp) {
  partitions_by_path_.insert_or_assign(fp.instance_path, fp);
  partitions_by_hash_.insert_or_assign(fp.combined_hash, fp);
}

bool ElabCache::HasUnitDigest(std::string_view library, std::string_view unit_name,
                              uint64_t source_hash) const noexcept {
  const auto it = unit_source_hashes_.find(MakeUnitKey(library, unit_name));
  return it != unit_source_hashes_.end() && it->second == source_hash;
}

void ElabCache::RecordUnitDigest(std::string_view library, std::string_view unit_name,
                                 uint64_t source_hash) {
  unit_source_hashes_.insert_or_assign(MakeUnitKey(library, unit_name), source_hash);
}

Status ElabCache::Load() {
  if (cache_dir_.empty()) {
    return OkStatus();
  }
  const std::filesystem::path cache_file = cache_dir_ / "elab_cache.json";
  std::error_code exists_ec;
  if (!std::filesystem::exists(cache_file, exists_ec) || exists_ec) {
    return OkStatus();
  }
  SVPP_ASSIGN_OR_RETURN(std::string raw, sc_detail::ReadTextFile(cache_file));
  yyjson_doc* doc = yyjson_read(raw.data(), raw.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("corrupt elab cache '{}'", cache_file.string())));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  Clear();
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
      RecordPartition(fp);
    }
  }
  if (yyjson_val* units = yyjson_obj_get(root, "unit_digests");
      units != nullptr && yyjson_is_obj(units)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* k = nullptr;
    yyjson_val* v = nullptr;
    yyjson_obj_foreach(units, idx, max, k, v) {
      if (yyjson_is_str(k) && yyjson_is_uint(v)) {
        unit_source_hashes_.emplace(yyjson_get_str(k), yyjson_get_uint(v));
      }
    }
  }
  yyjson_doc_free(doc);
  return OkStatus();
}

Status ElabCache::Save() const {
  if (cache_dir_.empty()) {
    return OkStatus();
  }
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.elab_cache/1");

  std::vector<const PartitionFingerprint*> sorted_parts;
  sorted_parts.reserve(partitions_by_path_.size());
  for (const auto& [k, fp] : partitions_by_path_) {
    (void)k;
    sorted_parts.push_back(&fp);
  }
  std::ranges::sort(sorted_parts, [](const PartitionFingerprint* a, const PartitionFingerprint* b) {
    return a->instance_path < b->instance_path;
  });

  yyjson_mut_val* parts_arr = yyjson_mut_arr(doc);
  for (const PartitionFingerprint* fp : sorted_parts) {
    yyjson_mut_val* po = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, po, "instance_path", fp->instance_path.c_str());
    yyjson_mut_obj_add_strcpy(doc, po, "module_name", fp->module_name.c_str());
    yyjson_mut_obj_add_strcpy(doc, po, "library", fp->library.c_str());
    yyjson_mut_obj_add_uint(doc, po, "source_hash", fp->source_hash);
    yyjson_mut_obj_add_uint(doc, po, "param_env_hash", fp->param_env_hash);
    yyjson_mut_obj_add_uint(doc, po, "interface_sig_hash", fp->interface_sig_hash);
    yyjson_mut_obj_add_uint(doc, po, "dep_hash", fp->dep_hash);
    yyjson_mut_obj_add_uint(doc, po, "combined_hash", fp->combined_hash);
    yyjson_mut_obj_add_uint(doc, po, "signal_count", fp->signal_count);
    yyjson_mut_obj_add_uint(doc, po, "array_count", fp->array_count);
    yyjson_mut_arr_append(parts_arr, po);
  }
  yyjson_mut_obj_add_val(doc, root, "partitions", parts_arr);

  yyjson_mut_val* uobj = yyjson_mut_obj(doc);
  std::vector<std::string> ukeys;
  ukeys.reserve(unit_source_hashes_.size());
  for (const auto& [k, h] : unit_source_hashes_) {
    (void)h;
    ukeys.push_back(k);
  }
  std::ranges::sort(ukeys);
  for (const std::string& k : ukeys) {
    yyjson_mut_obj_add_uint(doc, uobj, k.c_str(), unit_source_hashes_.at(k));
  }
  yyjson_mut_obj_add_val(doc, root, "unit_digests", uobj);

  return sc_detail::WriteTextFile(cache_dir_ / "elab_cache.json", sc_detail::WriteMutJson(doc));
}

namespace sc_detail {

void ComputeAndUpdatePartitionCache(
    const ir::SimDesign& design,
    const std::unordered_map<std::string, std::string>& unit_provenance,
    const std::unordered_map<std::string, uint64_t>& unit_source_hashes,
    const std::unordered_map<std::string, std::vector<std::string>>& unit_pkg_deps,
    ElabCache* cache, std::vector<PartitionFingerprint>& partitions_out,
    ElabCacheStats& stats_out) {
  partitions_out.clear();
  if (design.scopes.empty()) {
    return;
  }

  // Compute fingerprints strictly bottom-up so every parent's `dep_hash` incorporates its
  // children's `combined_hash` (sound invalidation propagation on parameter/port/interface edits).
  // State values: `0` = unvisited, `1` = in-progress (cycle guard), `2` = completed.
  std::vector<PartitionFingerprint> by_scope(design.scopes.size());
  std::vector<uint8_t> computed(design.scopes.size(), 0u);

  auto compute_scope = [&](auto&& self, ScopeId sid) -> const PartitionFingerprint& {
    const size_t idx = sid.Index();
    if (computed[idx] != 0u) {
      return by_scope[idx];
    }
    computed[idx] = 1u;
    const ir::SimScope& sc = design.scopes[idx];
    PartitionFingerprint fp;
    fp.instance_path = sc.full_path;
    fp.module_name = sc.module_name;
    if (const auto pit = unit_provenance.find(sc.module_name); pit != unit_provenance.end()) {
      fp.library = pit->second;
    } else {
      fp.library = "work";
    }
    if (const auto sit = unit_source_hashes.find(sc.module_name); sit != unit_source_hashes.end()) {
      fp.source_hash = sit->second;
    } else {
      fp.source_hash = HashStr(kFnvOffsetBasis, sc.module_name);
    }

    // 1. Resolved parameter environment hash (sorted by parameter name).
    std::vector<std::pair<std::string, const Logic4*>> sorted_params;
    sorted_params.reserve(sc.localparams.size());
    for (const auto& [pname, pval] : sc.localparams) {
      sorted_params.emplace_back(pname, &pval);
    }
    std::ranges::sort(sorted_params,
                      [](const auto& a, const auto& b) { return a.first < b.first; });
    uint64_t ph = kFnvOffsetBasis;
    ph = HashU64(ph, sorted_params.size());
    for (const auto& [pname, pval] : sorted_params) {
      ph = HashStr(ph, pname);
      ph = HashLogic4(ph, *pval);
    }
    fp.param_env_hash = ph;

    // 2. Port & interface signature hash (exact resolved signal widths/directions/kinds).
    uint64_t ih = kFnvOffsetBasis;
    std::vector<SignalId> sorted_sigs = sc.signals;
    std::ranges::sort(sorted_sigs, [&](SignalId a, SignalId b) {
      return design.signals[a.Index()].name < design.signals[b.Index()].name;
    });
    ih = HashU64(ih, sorted_sigs.size());
    for (SignalId s_id : sorted_sigs) {
      const ir::SimSignal& s = design.signals[s_id.Index()];
      ih = HashStr(ih, s.name);
      ih = HashU64(ih, s.width);
      ih = HashU64(ih, s.is_signed ? 1u : 0u);
      ih = HashU64(ih, s.four_state ? 1u : 0u);
      ih = HashU64(ih, static_cast<uint64_t>(s.net_kind));
      ih = HashU64(ih, static_cast<uint64_t>(s.hvl_kind));
      ih = HashU64(ih, s.is_port ? 1u : 0u);
      ih = HashU64(ih, s.is_input_port ? 1u : 0u);
      ih = HashU64(ih, s.is_inout ? 1u : 0u);
    }
    std::vector<ArrayId> sorted_arrs;
    sorted_arrs.reserve(sc.arrays.size());
    for (ArrayId a_id : sc.arrays) {
      if (a_id.IsValid() && a_id.Index() < design.arrays.size()) {
        sorted_arrs.push_back(a_id);
      }
    }
    std::ranges::sort(sorted_arrs, [&](ArrayId a, ArrayId b) {
      return design.arrays[a.Index()].name < design.arrays[b.Index()].name;
    });
    ih = HashU64(ih, sorted_arrs.size());
    for (ArrayId a_id : sorted_arrs) {
      const ir::SimArray& a = design.arrays[a_id.Index()];
      ih = HashStr(ih, a.name);
      ih = HashU64(ih, a.elem_width);
      ih = HashU64(ih, a.total_elems);
    }
    fp.interface_sig_hash = ih;
    fp.signal_count = static_cast<uint32_t>(sc.signals.size());
    fp.array_count = static_cast<uint32_t>(sc.arrays.size());

    // 3. Dependency hash: imported packages + child instance fingerprints.
    uint64_t dh = kFnvOffsetBasis;
    if (const auto pit = unit_pkg_deps.find(sc.module_name); pit != unit_pkg_deps.end()) {
      for (const std::string& pkg_name : pit->second) {
        dh = HashStr(dh, pkg_name);
        if (const auto sh = unit_source_hashes.find(pkg_name); sh != unit_source_hashes.end()) {
          dh = HashU64(dh, sh->second);
        }
      }
    }
    std::vector<std::pair<std::string, uint64_t>> child_hashes;
    child_hashes.reserve(sc.children.size());
    for (ScopeId child : sc.children) {
      if (!child.IsValid() || child.Index() >= design.scopes.size()) {
        continue;
      }
      const PartitionFingerprint& cfp = self(self, child);
      child_hashes.emplace_back(design.scopes[child.Index()].name, cfp.combined_hash);
    }
    std::ranges::sort(child_hashes, [](const auto& a, const auto& b) { return a.first < b.first; });
    dh = HashU64(dh, child_hashes.size());
    for (const auto& [cname, chash] : child_hashes) {
      dh = HashStr(dh, cname);
      dh = HashU64(dh, chash);
    }
    fp.dep_hash = dh;

    // 4. Combined partition fingerprint.
    uint64_t ch = kFnvOffsetBasis;
    ch = HashStr(ch, fp.library);
    ch = HashStr(ch, fp.module_name);
    ch = HashU64(ch, fp.source_hash);
    ch = HashU64(ch, fp.param_env_hash);
    ch = HashU64(ch, fp.interface_sig_hash);
    ch = HashU64(ch, fp.dep_hash);
    fp.combined_hash = ch;

    by_scope[idx] = std::move(fp);
    computed[idx] = 2u;
    return by_scope[idx];
  };

  for (size_t i = 0; i < design.scopes.size(); ++i) {
    (void)compute_scope(compute_scope, ScopeId(static_cast<uint32_t>(i)));
  }

  stats_out.total_partitions = static_cast<uint32_t>(by_scope.size());
  for (const PartitionFingerprint& fp : by_scope) {
    if (cache != nullptr) {
      const auto prev = cache->PreviousPartitionHash(fp.instance_path);
      if (cache->HasPartition(fp.instance_path, fp.combined_hash)) {
        ++stats_out.cache_hits;
        stats_out.hit_partitions.push_back(fp.instance_path);
      } else {
        ++stats_out.cache_misses;
        stats_out.missed_partitions.push_back(fp.instance_path);
        if (prev.has_value() && *prev != fp.combined_hash) {
          stats_out.invalidated_partitions.push_back(fp.instance_path);
        }
      }
      cache->RecordPartition(fp);
    } else {
      ++stats_out.cache_misses;
      stats_out.missed_partitions.push_back(fp.instance_path);
    }
    partitions_out.push_back(fp);
  }
}

}  // namespace sc_detail

Result<ElaboratedSnapshot> ElaborateFromLibraries(const ElaborateSnapshotOptions& options) {
  const auto t_start = std::chrono::steady_clock::now();

  std::vector<std::string> search_order = options.library_search_order;
  if (search_order.empty()) {
    search_order.emplace_back("work");
  }
  // Auto-include any library explicitly referenced via `<lib>.<top>` if present in `library_paths`.
  auto maybe_add_top_lib = [&](const std::string& spec) {
    const size_t dot = spec.find('.');
    if (dot != std::string::npos && dot > 0u && dot + 1u < spec.size()) {
      const std::string req_lib = spec.substr(0, dot);
      if (std::ranges::find(search_order, req_lib) == search_order.end()) {
        search_order.push_back(req_lib);
      }
    }
  };
  if (options.top_module.has_value()) {
    maybe_add_top_lib(*options.top_module);
  }
  for (const std::string& tm : options.top_modules) {
    maybe_add_top_lib(tm);
  }

  // Load requested logical libraries in strict `-L` search order, honoring per-library
  // physical path overrides from setup files when provided.
  std::vector<sc_detail::LibraryDiskData> libs;
  libs.reserve(search_order.size());
  for (const std::string& lib_name : search_order) {
    const auto pit = options.library_paths.find(lib_name);
    if (pit != options.library_paths.end()) {
      SVPP_ASSIGN_OR_RETURN(auto disk, sc_detail::LoadLibraryDiskDataAtDir(pit->second, lib_name));
      libs.push_back(std::move(disk));
    } else {
      SVPP_ASSIGN_OR_RETURN(auto disk,
                            sc_detail::LoadLibraryDiskData(options.lib_root_dir, lib_name));
      libs.push_back(std::move(disk));
    }
  }

  // Optional disk-backed cache when caller passed `cache_dir` instead of in-memory `ElabCache*`.
  std::unique_ptr<ElabCache> owned_cache;
  ElabCache* active_cache = options.elab_cache;
  if (active_cache == nullptr && options.cache_dir.has_value()) {
    owned_cache = std::make_unique<ElabCache>(*options.cache_dir);
    SVPP_RETURN_IF_ERROR(owned_cache->Load());
    active_cache = owned_cache.get();
  }

  // Build winning unit index (`unit_name -> (lib_idx, unit_ptr)`) honoring `-L` search order.
  using sc_detail::ResolvedUnit;
  std::unordered_map<std::string, ResolvedUnit> unit_index;
  std::unordered_map<std::string, ResolvedUnit> pkg_index;
  for (size_t li = 0; li < libs.size(); ++li) {
    for (const AnalyzedUnitRecord& u : libs[li].lib.units) {
      if (u.kind == DesignUnitKind::kPackage) {
        pkg_index.try_emplace(u.name, ResolvedUnit{.lib_idx = li, .rec = &u});
      } else {
        unit_index.try_emplace(u.name, ResolvedUnit{.lib_idx = li, .rec = &u});
      }
    }
  }

  // Pick root unit(s) (`config_name`, explicit `top_module`/`top_modules`, or first module in
  // first library). Supports `<lib>.<unit>` qualification as well as bare unit names.
  std::vector<std::string> requested_roots;
  auto push_req_root = [&](const std::string& name) {
    if (!name.empty() && std::ranges::find(requested_roots, name) == requested_roots.end()) {
      requested_roots.push_back(name);
    }
  };
  if (options.config_name.has_value() && unit_index.contains(*options.config_name)) {
    push_req_root(*options.config_name);
  } else {
    if (options.top_module.has_value()) {
      push_req_root(*options.top_module);
    }
    for (const std::string& tm : options.top_modules) {
      push_req_root(tm);
    }
    if (requested_roots.empty() && !libs.empty() && !libs[0].lib.units.empty()) {
      for (const AnalyzedUnitRecord& u : libs[0].lib.units) {
        if (u.kind == DesignUnitKind::kModule && !options.unit_stub_overrides.contains(u.name)) {
          push_req_root(u.name);
          break;
        }
      }
    }
  }

  auto resolve_root_unit = [&](std::string_view spec) -> std::optional<ResolvedUnit> {
    if (const auto it = unit_index.find(std::string(spec)); it != unit_index.end()) {
      return it->second;
    }
    const size_t dot = spec.find('.');
    if (dot != std::string_view::npos && dot > 0u && dot + 1u < spec.size()) {
      const std::string_view req_lib = spec.substr(0, dot);
      const std::string_view req_unit = spec.substr(dot + 1u);
      for (size_t li = 0; li < libs.size(); ++li) {
        if (libs[li].lib.name != req_lib) {
          continue;
        }
        if (const AnalyzedUnitRecord* rec = libs[li].lib.FindUnit(req_unit); rec != nullptr) {
          return ResolvedUnit{.lib_idx = li, .rec = rec};
        }
      }
    }
    return std::nullopt;
  };

  std::vector<ResolvedUnit> resolved_roots;
  std::vector<std::string> resolved_root_names;
  for (const std::string& rspec : requested_roots) {
    const auto ru = resolve_root_unit(rspec);
    if (!ru.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      fmt::format("top unit '{}' not found across logical libraries", rspec)));
    }
    resolved_roots.push_back(*ru);
    if (std::ranges::find(resolved_root_names, ru->rec->name) == resolved_root_names.end()) {
      resolved_root_names.push_back(ru->rec->name);
    }
  }
  if (resolved_roots.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "no top unit found across logical libraries"));
  }

  // Transitive cross-library dependency closure starting from all requested roots.
  std::deque<ResolvedUnit> queue;
  std::unordered_set<std::string> visited_units;
  std::unordered_set<std::string> visited_pkgs;
  std::vector<ResolvedUnit> ordered_pkgs;
  std::vector<ResolvedUnit> ordered_units;

  auto enqueue_pkg = [&](const std::string& pname) {
    if (visited_pkgs.insert(pname).second) {
      if (const auto it = pkg_index.find(pname); it != pkg_index.end()) {
        queue.push_back(it->second);
        ordered_pkgs.push_back(it->second);
      }
    }
  };
  auto enqueue_resolved_unit = [&](const ResolvedUnit& ru) {
    if (visited_units.insert(ru.rec->name).second) {
      queue.push_back(ru);
      ordered_units.push_back(ru);
    }
  };
  auto enqueue_unit = [&](const std::string& uname) {
    if (options.unit_stub_overrides.contains(uname)) {
      return;
    }
    if (const auto it = unit_index.find(uname); it != unit_index.end()) {
      enqueue_resolved_unit(it->second);
    }
  };

  // Seed closure from every root unit and include all transitively referenced units/packages.
  for (const ResolvedUnit& root_ru : resolved_roots) {
    enqueue_resolved_unit(root_ru);
  }
  while (!queue.empty()) {
    const ResolvedUnit cur = queue.front();
    queue.pop_front();
    for (const std::string& pkg : cur.rec->imported_packages) {
      enqueue_pkg(pkg);
    }
    for (const std::string& ref : cur.rec->referenced_units) {
      if (pkg_index.contains(ref)) {
        enqueue_pkg(ref);
      } else {
        enqueue_unit(ref);
      }
    }
  }

  // Topologically sort `ordered_pkgs` so dependencies always precede dependents (with cycle guard).
  {
    std::unordered_map<std::string, ResolvedUnit> pkg_by_name;
    for (const ResolvedUnit& ru : ordered_pkgs) {
      pkg_by_name.try_emplace(ru.rec->name, ru);
    }
    std::unordered_map<std::string, uint8_t> state;  // 1 = visiting, 2 = done
    std::vector<ResolvedUnit> topo_pkgs;
    topo_pkgs.reserve(ordered_pkgs.size());
    auto dfs_pkg = [&](auto&& self, const std::string& pname) -> void {
      const auto it = pkg_by_name.find(pname);
      if (it == pkg_by_name.end()) {
        return;
      }
      uint8_t& st = state[pname];
      if (st != 0u) {
        return;
      }
      st = 1u;
      for (const std::string& dep : it->second.rec->imported_packages) {
        self(self, dep);
      }
      for (const std::string& ref : it->second.rec->referenced_units) {
        if (pkg_by_name.contains(ref)) {
          self(self, ref);
        }
      }
      st = 2u;
      topo_pkgs.push_back(it->second);
    };
    for (const ResolvedUnit& ru : ordered_pkgs) {
      dfs_pkg(dfs_pkg, ru.rec->name);
    }
    ordered_pkgs = std::move(topo_pkgs);
  }

  // Assemble deduplicated source entries (packages first, then design units) & track unit cache.
  ElaboratedSnapshot snap;
  snap.top_modules = resolved_root_names;
  snap.top_module = resolved_root_names.front();
  snap.library_search_order = search_order;
  snap.effective_compile_opts = options.compile_opts;
  snap.effective_compile_opts.top_module = snap.top_module;
  snap.effective_compile_opts.top_modules = snap.top_modules;
  snap.runtime_defaults = options.runtime_defaults;
  if (options.config_name.has_value()) {
    snap.effective_compile_opts.config_name = options.config_name;
  }
  if (active_cache != nullptr) {
    snap.effective_compile_opts.partition_cache = active_cache->SemaPartitionCache();
  }
  if (!snap.effective_compile_opts.unit_cache_dir.has_value() && options.cache_dir.has_value()) {
    snap.effective_compile_opts.unit_cache_dir = *options.cache_dir;
  }

  std::unordered_map<std::string, uint64_t> unit_source_hashes;
  std::unordered_map<std::string, std::vector<std::string>> unit_pkg_deps;
  std::unordered_set<std::string> emitted_source_keys;
  std::vector<std::optional<detail::PrebuiltUnitSvdb>> analyzed_svdbs;
  bool any_analyzed_svdb = false;

  auto emit_resolved = [&](const ResolvedUnit& ru) {
    const sc_detail::LibraryDiskData& ldata = libs[ru.lib_idx];
    const AnalyzedUnitRecord& rec = *ru.rec;
    snap.unit_provenance.insert_or_assign(rec.name, rec.library);
    unit_source_hashes.insert_or_assign(rec.name, rec.source_hash);
    unit_pkg_deps.insert_or_assign(rec.name, rec.imported_packages);

    if (active_cache != nullptr) {
      if (active_cache->HasUnitDigest(rec.library, rec.name, rec.source_hash)) {
        ++snap.cache_stats.unit_cache_hits;
      } else {
        ++snap.cache_stats.unit_cache_misses;
      }
      active_cache->RecordUnitDigest(rec.library, rec.name, rec.source_hash);
    } else {
      ++snap.cache_stats.unit_cache_misses;
    }

    // Merge library's analyze-time include_dirs & defines into effective compile options.
    for (const std::string& inc : ldata.include_dirs) {
      const std::filesystem::path p(inc);
      if (std::ranges::find(snap.effective_compile_opts.include_dirs, p) ==
          snap.effective_compile_opts.include_dirs.end()) {
        snap.effective_compile_opts.include_dirs.push_back(p);
      }
    }
    for (const auto& [k, v] : ldata.defines) {
      snap.effective_compile_opts.defines.try_emplace(k, v);
    }

    const std::string skey = rec.library + ":" + rec.cached_source_relpath;
    if (emitted_source_keys.insert(skey).second) {
      if (const auto sit = ldata.lib.unit_sources.find(rec.cached_source_relpath);
          sit != ldata.lib.unit_sources.end()) {
        const size_t entry_idx = snap.resolved_sources.size();
        const std::string vpath = rec.source_path.empty()
                                      ? fmt::format("{}_{}.sv", snap.top_module, entry_idx)
                                      : rec.source_path;
        std::optional<detail::PrebuiltUnitSvdb> prebuilt;
        if (!rec.cached_svdb_relpath.empty()) {
          const std::filesystem::path svdb_abs = ldata.lib.library_dir / rec.cached_svdb_relpath;
          std::error_code svdb_ec;
          if (std::filesystem::is_regular_file(svdb_abs, svdb_ec) && !svdb_ec) {
            prebuilt = detail::PrebuiltUnitSvdb{
                .svdb_path = svdb_abs,
                .virtual_path = vpath,
                .source_content_digest = svpp::cache::Blake3Stream::HashBytes(sit->second),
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
            any_analyzed_svdb = true;
          }
        }
        analyzed_svdbs.push_back(std::move(prebuilt));
        snap.resolved_sources.push_back(ElaboratedSnapshot::ResolvedSourceEntry{
            .library = rec.library,
            .virtual_path = rec.source_path,
            .source_hash = rec.source_hash,
            .content = sit->second,
        });
      }
    }
  };

  for (const ResolvedUnit& ru : ordered_pkgs) {
    emit_resolved(ru);
  }
  for (const ResolvedUnit& ru : ordered_units) {
    emit_resolved(ru);
  }
  if (!options.unit_stub_overrides.empty()) {
    std::vector<std::string> stub_names;
    stub_names.reserve(options.unit_stub_overrides.size());
    for (const auto& [name, text] : options.unit_stub_overrides) {
      (void)text;
      stub_names.push_back(name);
      snap.effective_compile_opts.stub_port_preserve_modules.insert(name);
    }
    std::ranges::sort(stub_names);
    for (const std::string& name : stub_names) {
      const std::string& stub_sv = options.unit_stub_overrides.at(name);
      const uint64_t sh = sc_detail::HashStr(sc_detail::kFnvOffsetBasis, stub_sv);
      snap.unit_provenance.insert_or_assign(name, "__svpp_stub__");
      unit_source_hashes.insert_or_assign(name, sh);
      analyzed_svdbs.push_back(std::nullopt);
      snap.resolved_sources.push_back(ElaboratedSnapshot::ResolvedSourceEntry{
          .library = "__svpp_stub__",
          .virtual_path = fmt::format("__svpp_stub_{}.sv", name),
          .source_hash = sh,
          .content = stub_sv,
      });
    }
  }

  // Compile and elaborate the resolved cross-library unit closure as distinct virtual files
  // so per-file `__FILE__`/`__LINE__` and `-sfcu` isolation remain intact.
  std::vector<std::pair<std::string, std::string>> virtual_files;
  virtual_files.reserve(snap.resolved_sources.size());
  for (size_t i = 0; i < snap.resolved_sources.size(); ++i) {
    const auto& se = snap.resolved_sources[i];
    std::string vpath =
        se.virtual_path.empty() ? fmt::format("{}_{}.sv", snap.top_module, i) : se.virtual_path;
    virtual_files.emplace_back(std::move(vpath), se.content);
  }
  CompileResult comp;
  if (auto part_out = sc_detail::TryElaborateFromLibrariesPartitioned(
          options, libs, ordered_pkgs, ordered_units, resolved_root_names,
          snap.effective_compile_opts, snap.cache_stats.ir_partition_fallbacks);
      part_out.has_value()) {
    comp = std::move(part_out->comp);
    snap.ir_partitioned = true;
    snap.cache_stats.ir_partition_hits = part_out->ir_partition_hits;
    snap.cache_stats.ir_partition_misses = part_out->ir_partition_misses;
    snap.cache_stats.ir_partition_mounted_instances = part_out->ir_partition_mounted_instances;
    snap.cache_stats.ir_partition_link_us = part_out->ir_partition_link_us;
  } else {
    detail::ScopedAnalyzedSvdbRegistry svdb_guard(any_analyzed_svdb ? &analyzed_svdbs : nullptr);
    comp = detail::CompileVirtualFilesWithDiagnostics(virtual_files, snap.effective_compile_opts);
  }
  if (options.diagnostics_out != nullptr) {
    *options.diagnostics_out = comp.diagnostics;
  }
  if (options.sources_out != nullptr) {
    *options.sources_out = comp.sources;
  }
  if (!comp.design.has_value() || comp.diagnostics.HasErrors()) {
    return std::unexpected(comp.diagnostics.FirstError());
  }
  snap.diagnostics = std::move(comp.diagnostics);
  snap.sources = std::move(comp.sources);
  snap.cache_stats.unit_cas_hits = static_cast<uint32_t>(comp.unit_cas_hits);
  snap.cache_stats.unit_cas_misses = static_cast<uint32_t>(comp.unit_cas_misses);
  snap.cache_stats.sema_cache_hits = static_cast<uint32_t>(comp.sema_partition_cache_hits);
  snap.cache_stats.sema_cache_misses = static_cast<uint32_t>(comp.sema_partition_cache_misses);
  snap.design = std::move(*comp.design);
  snap.design_hash = ComputeSimDesignHash(snap.design);

  // Compute bottom-up partition fingerprints & record incremental cache hits/misses/invalidations.
  sc_detail::ComputeAndUpdatePartitionCache(snap.design, snap.unit_provenance, unit_source_hashes,
                                            unit_pkg_deps, active_cache, snap.partitions,
                                            snap.cache_stats);

  if (owned_cache != nullptr) {
    SVPP_RETURN_IF_ERROR(owned_cache->Save());
  } else if (active_cache != nullptr && !active_cache->CacheDir().empty()) {
    SVPP_RETURN_IF_ERROR(active_cache->Save());
  }

  if (options.snapshot_out.has_value()) {
    snap.snapshot_path = *options.snapshot_out;
    SVPP_RETURN_IF_ERROR(SaveElaboratedSnapshot(snap, *options.snapshot_out));
  }

  const auto t_end = std::chrono::steady_clock::now();
  snap.cache_stats.elab_wall_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(t_end - t_start).count());
  return snap;
}

}  // namespace svpp::frontend
