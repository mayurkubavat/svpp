#include "studio_controller.hpp"

#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "studio_controller_internal.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/code_coverage.hpp"

namespace svpp::studio {

namespace {

constexpr size_t kMaxBufferedEvents = 128;
constexpr size_t kMaxFolderScanFiles = 256;

constexpr int32_t SignedExpToI32(int8_t exp) noexcept {
  const auto u = static_cast<uint8_t>(exp);
  return (u >= 128u) ? (static_cast<int32_t>(u) - 256) : static_cast<int32_t>(u);
}

std::string LowerExt(const std::filesystem::path& p) {
  std::string ext = p.extension().string();
  std::ranges::transform(ext, ext.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ext;
}

bool NeedsUvmPackage(std::string_view text) noexcept {
  return text.find("uvm_pkg") != std::string_view::npos ||
         text.find("uvm_macros.svh") != std::string_view::npos;
}

bool IsLikelyPackageFile(const std::filesystem::path& p) {
  std::string stem = p.stem().string();
  std::ranges::transform(stem, stem.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return stem == "uvm_pkg" || stem.ends_with("_pkg") || stem.ends_with("pkg") ||
         stem.starts_with("pkg_");
}

bool ShouldSkipFolderEntry(const std::filesystem::path& p) {
  const std::string name = p.filename().string();
  if (name.empty() || name[0] == '.') {
    return true;
  }
  return name == "node_modules" || name == "build" || name == "out" || name == "target";
}

bool ReadTextFile(const std::filesystem::path& p, std::string& out) {
  std::ifstream in(p, std::ios::binary);
  if (!in.is_open()) {
    return false;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return !in.bad() && !ss.bad();
}

void AppendUniqueDir(std::vector<std::filesystem::path>& dirs, const std::filesystem::path& d) {
  if (d.empty()) {
    return;
  }
  if (std::ranges::find(dirs, d) == dirs.end()) {
    dirs.push_back(d);
  }
}

}  // namespace

std::optional<std::filesystem::path> DiscoverBundleUvmShareDir(
    const std::filesystem::path& executable_path) {
  std::error_code ec;
  std::vector<std::filesystem::path> candidates;

  // 1. Executable-relative paths FIRST (mandatory for App Sandbox `SV++.app/Contents/share/uvm`).
  if (!executable_path.empty()) {
    std::filesystem::path exe = std::filesystem::weakly_canonical(executable_path, ec);
    if (ec || exe.empty()) {
      ec.clear();
      exe = executable_path;
    }
    const auto exe_dir = exe.parent_path();
    if (!exe_dir.empty()) {
      // Standard macOS bundle (`Contents/share/uvm`) & Linux FHS (`share/svpp/uvm`, `share/uvm`)
      candidates.push_back(exe_dir.parent_path() / "share" / "svpp" / "uvm");
      candidates.push_back(exe_dir.parent_path() / "share" / "uvm");
      candidates.push_back(exe_dir.parent_path() / "Resources" / "share" / "uvm");
      // Build-tree / portable install walk-up (never reads `$HOME`).
      auto dir = exe_dir;
      for (int depth = 0; depth < 6 && !dir.empty(); ++depth) {
        candidates.push_back(dir / "share" / "uvm");
        const auto parent = dir.parent_path();
        if (parent == dir) {
          break;
        }
        dir = parent;
      }
    }
  }

  // 2. Explicit runtime `SVPP_SHARE_DIR` override (never `$HOME`).
  if (const char* env_share = std::getenv("SVPP_SHARE_DIR");
      env_share != nullptr && env_share[0] != '\0') {
    const std::filesystem::path env_path(env_share);
    candidates.push_back(env_path / "uvm");
    candidates.push_back(env_path);
  }

  // 3. Current working directory `share/uvm`.
  if (const auto cwd = std::filesystem::current_path(ec); !ec && !cwd.empty()) {
    candidates.push_back(cwd / "share" / "uvm");
  }

#if defined(SVPP_SHARE_DIR) && !defined(SVPP_MAS_SANDBOX)
  candidates.emplace_back(std::filesystem::path(SVPP_SHARE_DIR) / "uvm");
#endif

  for (const auto& cand : candidates) {
    ec.clear();
    if (std::filesystem::exists(cand / "uvm_pkg.sv", ec) && !ec) {
      auto resolved = std::filesystem::weakly_canonical(cand, ec);
      return (!ec && !resolved.empty()) ? resolved : cand;
    }
  }
  return std::nullopt;
}

StudioController::StudioController(std::optional<std::filesystem::path> mailbox_dir,
                                   uint16_t driver_port)
    : mailbox_dir_(std::move(mailbox_dir)), driver_port_(driver_port), ui_("studio-1") {
  ollama_status_.host = ollama_endpoint_.host;
  ollama_status_.port = ollama_endpoint_.port;
  ollama_status_.url = fmt::format("http://{}:{}", ollama_endpoint_.host, ollama_endpoint_.port);
  {
    const std::scoped_lock ai_lk(ai_mu_);
    (void)EnsureActiveThreadLocked();
  }
  if (const auto st = LoadDemo("x-origin"); !st.has_value()) {
    console_.push_back(ConsoleLine{
        .source = "error",
        .headline = "Failed to initialize default demo",
        .detail = st.error().message,
    });
  }
}

StudioController::~StudioController() {
  {
    const std::scoped_lock lk(ai_mu_);
    CancelActiveOllamaJobLocked();
  }
  {
    const std::scoped_lock join_lk(ai_join_mu_);
    if (ai_worker_.joinable()) {
      ai_worker_.join();
    }
  }
  NotifyEventWaiters();
}

void StudioController::SetNativeFilePicker(NativeFilePicker picker) {
  const std::scoped_lock lk(mu_);
  native_file_picker_ = std::move(picker);
}

void StudioController::SetNativeFolderPicker(NativeFolderPicker picker) {
  const std::scoped_lock lk(mu_);
  native_folder_picker_ = std::move(picker);
}

void StudioController::SetNativeSavePicker(NativeSavePicker picker) {
  const std::scoped_lock lk(mu_);
  native_save_picker_ = std::move(picker);
}

void StudioController::SetDriverPort(uint16_t port) {
  const std::scoped_lock lk(mu_);
  driver_port_ = port;
}

void StudioController::SetExecutablePath(std::filesystem::path exe_path) {
  const std::scoped_lock lk(mu_);
  executable_path_ = std::move(exe_path);
}

void StudioController::SetOllamaEndpoint(ai::OllamaEndpoint endpoint) {
  {
    const std::scoped_lock lk(mu_);
    ollama_endpoint_ = endpoint;
  }
  CachedOllamaStatus reset_st;
  reset_st.checked = false;
  reset_st.reachable = false;
  reset_st.host = endpoint.host;
  reset_st.port = endpoint.port;
  reset_st.url = fmt::format("http://{}:{}", endpoint.host, endpoint.port);
  {
    const std::scoped_lock ai_lk(ai_mu_);
    ollama_status_ = reset_st;
  }
  PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(reset_st));
}

Status StudioController::LoadDemo(std::string_view demo_key) {
  const std::scoped_lock lk(mu_);
  if (demo_key == "counter") {
    return LoadFromSourceUnlocked("Demo: 8-bit Counter", "counter", "demo/counter_top.sv",
                                  std::string(detail::kDemoCounterSv), 100);
  }
  if (demo_key == "tristate") {
    return LoadFromSourceUnlocked("Demo: Tri-State Bus", "tristate", "demo/tristate_top.sv",
                                  std::string(detail::kDemoTristateSv), 80);
  }
  return LoadFromSourceUnlocked("Demo: X-Origin Pipeline", "x-origin", "demo/x_origin_pipe.sv",
                                std::string(detail::kDemoXOriginSv), 100);
}

Status StudioController::LoadFile(const std::filesystem::path& path,
                                  std::optional<uint64_t> max_time) {
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec) && !ec) {
    return LoadFolder(path, max_time);
  }
  const std::string ext = LowerExt(path);
  if (ext == ".fst" || ext == ".vcd") {
    const std::scoped_lock lk(mu_);
    return LoadWaveformFileUnlocked(path);
  }
  if (ext == ".svppw") {
    const std::scoped_lock lk(mu_);
    return LoadLayoutFileUnlocked(path);
  }
  std::string text;
  if (!ReadTextFile(path, text)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}'", path.string())));
  }

  std::filesystem::path exe_path;
  std::optional<std::filesystem::path> ws_dir;
  {
    const std::scoped_lock lk(mu_);
    exe_path = executable_path_;
    ws_dir = workspace_dir_;
  }

  std::vector<std::filesystem::path> include_dirs;
  if (path.has_parent_path()) {
    AppendUniqueDir(include_dirs, path.parent_path());
  }
  if (ws_dir) {
    // Keep folder-relative includes for files in that folder only.
    const auto relative = std::filesystem::relative(path, *ws_dir, ec);
    if (!ec && !relative.empty() && *relative.begin() != "..") {
      AppendUniqueDir(include_dirs, *ws_dir);
    }
  }

  std::vector<std::filesystem::path> files;
  if (const auto uvm_dir = DiscoverBundleUvmShareDir(exe_path); uvm_dir.has_value()) {
    AppendUniqueDir(include_dirs, *uvm_dir);
    if (NeedsUvmPackage(text) && path.filename() != "uvm_pkg.sv") {
      files.push_back(*uvm_dir / "uvm_pkg.sv");
    }
  }
  files.push_back(path);

  std::unordered_map<std::string, std::string> source_texts;
  source_texts.emplace(path.string(), std::move(text));

  const bool allow_no_modules = (ext == ".svh" || ext == ".vh");
  const std::scoped_lock lk(mu_);
  return LoadFromFilesUnlocked(fmt::format("File: {}", path.filename().string()), files,
                               include_dirs, std::move(source_texts), max_time, allow_no_modules);
}

Status StudioController::LoadFolder(const std::filesystem::path& folder_path,
                                    std::optional<uint64_t> max_time) {
  std::error_code ec;
  if (!std::filesystem::exists(folder_path, ec) ||
      !std::filesystem::is_directory(folder_path, ec)) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("folder does not exist: '{}'", folder_path.string())));
  }

  std::vector<std::filesystem::path> sv_files;
  std::vector<std::filesystem::path> header_files;
  std::vector<std::filesystem::path> include_dirs;
  AppendUniqueDir(include_dirs, folder_path);

  std::filesystem::recursive_directory_iterator it(folder_path, ec);
  const std::filesystem::recursive_directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    const auto& entry_path = it->path();
    if (ShouldSkipFolderEntry(entry_path)) {
      if (it->is_directory(ec)) {
        it.disable_recursion_pending();
      }
      continue;
    }
    if (it.depth() > 6) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("folder scan depth exceeded at '{}'", entry_path.string())));
    }
    if (it->is_directory(ec)) {
      AppendUniqueDir(include_dirs, entry_path);
      continue;
    }
    if (!it->is_regular_file(ec)) {
      continue;
    }
    const std::string ext = LowerExt(entry_path);
    if (ext == ".sv" || ext == ".v") {
      sv_files.push_back(entry_path);
      AppendUniqueDir(include_dirs, entry_path.parent_path());
    } else if (ext == ".svh" || ext == ".vh") {
      header_files.push_back(entry_path);
      AppendUniqueDir(include_dirs, entry_path.parent_path());
    }
    if (sv_files.size() + header_files.size() > kMaxFolderScanFiles) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("folder exceeds {} source files, first omitted '{}'",
                                      kMaxFolderScanFiles, entry_path.string())));
    }
  }
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("cannot scan '{}': {}", folder_path.string(), ec.message())));
  }

  if (sv_files.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("no SystemVerilog (.sv/.v) files found in '{}'", folder_path.string())));
  }

  // Order package files ahead of modules for clean `import pkg::*;` elaboration.
  std::ranges::sort(sv_files, [](const std::filesystem::path& a, const std::filesystem::path& b) {
    const bool a_pkg = IsLikelyPackageFile(a);
    const bool b_pkg = IsLikelyPackageFile(b);
    if (a_pkg != b_pkg) {
      return a_pkg;
    }
    return a.string() < b.string();
  });

  std::unordered_map<std::string, std::string> source_texts;
  bool needs_uvm = false;
  for (const auto* group : {&sv_files, &header_files}) {
    for (const auto& file : *group) {
      std::string text;
      if (!ReadTextFile(file, text)) {
        return std::unexpected(Error::Make(
            ErrorCode::kIo, fmt::format("cannot read project source '{}'", file.string())));
      }
      needs_uvm = needs_uvm || NeedsUvmPackage(text);
      source_texts.emplace(file.string(), std::move(text));
    }
  }

  std::filesystem::path exe_path;
  {
    const std::scoped_lock lk(mu_);
    exe_path = executable_path_;
  }
  if (const auto uvm_dir = DiscoverBundleUvmShareDir(exe_path); uvm_dir.has_value()) {
    AppendUniqueDir(include_dirs, *uvm_dir);
    if (needs_uvm) {
      const bool already_has_uvm = std::ranges::any_of(
          sv_files, [](const std::filesystem::path& f) { return f.filename() == "uvm_pkg.sv"; });
      if (!already_has_uvm) {
        sv_files.insert(sv_files.begin(), *uvm_dir / "uvm_pkg.sv");
      }
    }
  }

  const std::string folder_name =
      folder_path.filename().empty() ? folder_path.string() : folder_path.filename().string();
  const std::scoped_lock lk(mu_);
  return LoadFromFilesUnlocked(fmt::format("Folder: {}", folder_name), sv_files, include_dirs,
                               std::move(source_texts), max_time, /*allow_no_modules=*/false,
                               folder_path);
}

Status StudioController::LoadLayoutFileUnlocked(const std::filesystem::path& path) {
  std::string raw;
  if (!ReadTextFile(path, raw)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open layout '{}'", path.string())));
  }
  yyjson_doc* doc = yyjson_read(raw.data(), raw.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "invalid JSON in .svppw layout file"));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  const auto schema = detail::OptStr(root, "schema");
  if (!schema.has_value() || *schema != "svpp.wave_layout/1") {
    yyjson_doc_free(doc);
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    "invalid .svppw layout file (expected schema 'svpp.wave_layout/1')"));
  }

  const std::vector<std::string> signals = detail::ParseStringArray(root, "signals");
  if (!signals.empty()) {
    (void)ui_.Apply(CmdSetWatchedSignals{.signals = signals});
  }
  if (yyjson_val* vp = yyjson_obj_get(root, "viewport"); vp != nullptr && yyjson_is_obj(vp)) {
    const uint64_t t_start = detail::OptU64(vp, "t_start").value_or(0u);
    const uint64_t t_end =
        detail::OptU64(vp, "t_end").value_or(std::max<uint64_t>(20u, wavedb_.MaxTime()));
    (void)ui_.Apply(CmdFocusTime{
        .t_start = t_start,
        .t_end = t_end,
        .cursor_primary = detail::OptU64(vp, "cursor_primary"),
        .cursor_secondary = detail::OptU64(vp, "cursor_secondary"),
    });
  }
  yyjson_doc_free(doc);
  loaded_layout_json_ = raw;

  console_.push_back(ConsoleLine{
      .source = "layout",
      .headline =
          fmt::format("Loaded layout {} ({} signals)", path.filename().string(), signals.size()),
      .detail = path.string(),
  });
  PublishMailboxStateUnlocked();
  PublishEvent("ui_state", ui_.Snapshot().ToJson());
  PublishEvent("layout_loaded", raw);
  return OkStatus();
}

std::string StudioController::BuildDefaultLayoutJsonUnlocked() const {
  const UiState st = ui_.Snapshot();
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_str(d, r, "schema", "svpp.wave_layout/1");
  yyjson_mut_val* sigs = yyjson_mut_arr(d);
  for (const std::string& s : st.watched_signals) {
    yyjson_mut_arr_add_strncpy(d, sigs, s.data(), s.size());
  }
  yyjson_mut_obj_add_val(d, r, "signals", sigs);
  yyjson_mut_obj_add_val(d, r, "groups", yyjson_mut_arr(d));
  yyjson_mut_obj_add_val(d, r, "signalConfigs", yyjson_mut_obj(d));
  yyjson_mut_obj_add_val(d, r, "expandedBuses", yyjson_mut_arr(d));
  yyjson_mut_obj_add_val(d, r, "markers", yyjson_mut_arr(d));
  yyjson_mut_obj_add_str(d, r, "radix", "hex");
  yyjson_mut_val* vp = yyjson_mut_obj(d);
  yyjson_mut_obj_add_uint(d, vp, "t_start", st.viewport.t_start);
  yyjson_mut_obj_add_uint(d, vp, "t_end", st.viewport.t_end);
  if (st.viewport.cursor_primary.has_value()) {
    yyjson_mut_obj_add_uint(d, vp, "cursor_primary", *st.viewport.cursor_primary);
  } else {
    yyjson_mut_obj_add_null(d, vp, "cursor_primary");
  }
  if (st.viewport.cursor_secondary.has_value()) {
    yyjson_mut_obj_add_uint(d, vp, "cursor_secondary", *st.viewport.cursor_secondary);
  } else {
    yyjson_mut_obj_add_null(d, vp, "cursor_secondary");
  }
  yyjson_mut_obj_add_val(d, r, "viewport", vp);
  return detail::WriteMut(d);
}

Result<size_t> StudioController::SaveLayoutToPath(
    const std::filesystem::path& path, std::optional<std::string_view> content_override) {
  std::string payload;
  {
    const std::scoped_lock lk(mu_);
    if (content_override.has_value() && !content_override->empty()) {
      payload.assign(*content_override);
    } else {
      payload = BuildDefaultLayoutJsonUnlocked();
    }
  }
  // Write directly to `path` (never a sibling `.tmp` file) because macOS App Sandbox
  // `NSSavePanel` grants a security-scoped extension strictly for the exact chosen URL,
  // not its parent directory.
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed to open '{}' for writing", path.string())));
  }
  out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  out.flush();
  if (!out.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed writing layout to '{}'", path.string())));
  }
  {
    const std::scoped_lock lk(mu_);
    console_.push_back(ConsoleLine{
        .source = "layout",
        .headline = fmt::format("Saved layout {}", path.filename().string()),
        .detail = fmt::format("{} ({} bytes)", path.string(), payload.size()),
    });
  }
  return payload.size();
}

Status StudioController::ExportWaveformToPath(const std::filesystem::path& path,
                                              std::string_view format_hint) {
  const std::string ext = LowerExt(path);
  const bool use_fst = (format_hint == "fst") || (format_hint.empty() && ext == ".fst");
  {
    const std::scoped_lock lk(mu_);
    wavedb::FstDumpFilter filter;
    filter.timescale_exp = wavedb_.TimescaleExp();
    if (use_fst) {
      SVPP_RETURN_IF_ERROR(wavedb_.WriteFst(path, filter));
    } else {
      SVPP_RETURN_IF_ERROR(wavedb_.WriteVcd(path, filter));
    }
    console_.push_back(ConsoleLine{
        .source = "wave",
        .headline = fmt::format("Exported {} waveform {}", use_fst ? "FST" : "VCD",
                                path.filename().string()),
        .detail = path.string(),
    });
  }
  return OkStatus();
}

Status StudioController::LoadWaveformFileUnlocked(const std::filesystem::path& path) {
  SVPP_ASSIGN_OR_RETURN(wavedb::WaveDb db, wavedb::WaveDb::LoadAuto(path));

  ClearRunUnlocked();
  project_folder_.reset();
  diagnostics_.clear();

  ir::SimDesign synth;
  synth.timescale.unit_exp = SignedExpToI32(db.TimeunitExp());
  synth.timescale.precision_exp = SignedExpToI32(db.TimescaleExp());
  std::unordered_map<std::string, ScopeId> scope_ids;
  auto get_scope = [&](const std::string& sc_path) -> ScopeId {
    if (const auto it = scope_ids.find(sc_path); it != scope_ids.end()) {
      return it->second;
    }
    const ScopeId sid(static_cast<uint32_t>(synth.scopes.size()));
    ir::SimScope sc;
    sc.id = sid;
    sc.full_path = sc_path;
    const size_t dot = sc_path.rfind('.');
    sc.name = (dot == std::string::npos) ? sc_path : sc_path.substr(dot + 1u);
    sc.module_name = sc.name;
    synth.scopes.push_back(std::move(sc));
    scope_ids.emplace(sc_path, sid);
    return sid;
  };

  for (size_t i = 0; i < db.Signals().size(); ++i) {
    const wavedb::WaveSignalRecord& rec = db.Signals()[i];
    const size_t dot = rec.path.rfind('.');
    const std::string sc_path = (dot == std::string::npos) ? "top" : rec.path.substr(0, dot);
    const std::string leaf = (dot == std::string::npos) ? rec.path : rec.path.substr(dot + 1u);
    const ScopeId sc_id = get_scope(sc_path);
    const SignalId sig_id(static_cast<uint32_t>(i));
    ir::SimSignal s;
    s.id = sig_id;
    s.scope = sc_id;
    s.name = leaf;
    s.full_path = rec.path;
    s.width = rec.width;
    s.is_signed = rec.is_signed;
    synth.signals.push_back(std::move(s));
    synth.InsertSignalPath(sig_id);
    synth.scopes[sc_id.Index()].signals.push_back(sig_id);
  }

  title_ = fmt::format("Waveform: {}", path.filename().string());
  demo_key_.reset();
  source_path_ = path.string();
  ++source_revision_;
  attached_source_root_.clear();
  source_texts_.clear();
  source_index_.Clear();
  design_ = std::move(synth);
  wavedb_ = std::move(db);
  last_run_.end_time = wavedb_.MaxTime();
  run_limit_.reset();
  max_time_ = std::max<uint64_t>(20, wavedb_.MaxTime());
  loaded_layout_json_.reset();

  SetInitialViewUnlocked();
  console_.push_back(ConsoleLine{
      .source = "wave",
      .headline =
          fmt::format("Loaded {} ({} signals)", path.filename().string(), design_.signals.size()),
      .detail = fmt::format("end_time={}", wavedb_.MaxTime()),
  });

  // Auto-apply companion `<stem>.svppw` layout if present next to the waveform file.
  std::error_code companion_ec;
  std::filesystem::path companion_layout = path;
  companion_layout.replace_extension(".svppw");
  if (std::filesystem::is_regular_file(companion_layout, companion_ec) && !companion_ec) {
    if (auto layout_st = LoadLayoutFileUnlocked(companion_layout); !layout_st.has_value()) {
      console_.push_back(ConsoleLine{
          .source = "layout",
          .headline =
              fmt::format("Skipped companion layout {}", companion_layout.filename().string()),
          .detail = layout_st.error().message,
      });
    }
  }

  // Auto-attach companion SystemVerilog sources in the waveform directory if any declare a
  // top-level scope present in the waveform (preserves all FST/VCD transitions).
  {
    std::vector<std::string> top_scopes;
    for (const ir::SimScope& sc : design_.scopes) {
      if (sc.full_path.empty()) {
        continue;
      }
      const size_t dot = sc.full_path.find('.');
      const std::string head =
          (dot == std::string::npos) ? sc.full_path : sc.full_path.substr(0, dot);
      if (std::ranges::find(top_scopes, head) == top_scopes.end()) {
        top_scopes.push_back(head);
      }
      if (dot != std::string::npos) {
        const size_t dot2 = sc.full_path.find('.', dot + 1u);
        const std::string second = sc.full_path.substr(
            dot + 1u, (dot2 == std::string::npos) ? std::string::npos : (dot2 - dot - 1u));
        if (!second.empty() && std::ranges::find(top_scopes, second) == top_scopes.end()) {
          top_scopes.push_back(second);
        }
      }
    }
    if (const auto comp_dir = SourceCodeIndex::DetectCompanionSourceDir(path, top_scopes);
        comp_dir.has_value()) {
      if (auto st = AttachSourcesUnlocked(*comp_dir, /*is_auto_companion=*/true); !st) {
        console_.push_back(ConsoleLine{.source = "source",
                                       .headline = "Could not attach sources",
                                       .detail = st.error().message});
      }
    }
  }

  PublishMailboxStateUnlocked();
  PublishEvent("ui_state", ui_.Snapshot().ToJson());
  return OkStatus();
}

Status StudioController::AttachSourcesToWaveform(const std::filesystem::path& path) {
  std::string ui_json;
  {
    const std::scoped_lock lk(mu_);
    SVPP_RETURN_IF_ERROR(AttachSourcesUnlocked(path, /*is_auto_companion=*/false));
    ++source_revision_;
    auto state = ui_.Snapshot();
    ++state.revision;  // Notify live clients even when the viewport is unchanged.
    ui_.SyncFrom(std::move(state));
    PublishMailboxStateUnlocked();
    ui_json = ui_.Snapshot().ToJson();
  }
  PublishEvent("ui_state", std::move(ui_json));
  return OkStatus();
}

Status StudioController::AttachSourcesUnlocked(const std::filesystem::path& path,
                                               bool is_auto_companion) {
  SVPP_ASSIGN_OR_RETURN(std::vector<std::filesystem::path> files,
                        SourceCodeIndex::CollectFiles(path));
  std::unordered_map<std::string, std::string> loaded;
  loaded.reserve(files.size());
  for (const auto& f : files) {
    std::string text;
    if (!ReadTextFile(f, text)) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("cannot read attached source '{}'", f.string())));
    }
    loaded.emplace(f.string(), std::move(text));
  }
  if (loaded.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("could not read source files from '{}'", path.string())));
  }

  source_texts_ = std::move(loaded);
  attached_source_root_ = path.string();
  source_index_.Build(source_texts_, wavedb_);
  wavedb_.ClearProcessMetadata();
  const size_t bound_procs = source_index_.BindToWaveDb(wavedb_);

  if (focused_source_ && !source_texts_.contains(focused_source_->file)) {
    focused_source_.reset();
  }
  if (!focused_source_.has_value()) {
    if (const auto top_unit = source_index_.PrimaryTopUnit(); top_unit.has_value()) {
      focused_source_ = SourceFocus{.file = top_unit->file, .line = top_unit->line};
    }
    if (!focused_source_.has_value()) {
      const auto watched = ui_.Snapshot().watched_signals;
      for (const std::string& sig : watched) {
        if (const auto decl = source_index_.FindDeclaration(sig); decl.has_value()) {
          focused_source_ = SourceFocus{.file = decl->file, .line = decl->line};
          break;
        }
      }
    }
    if (!focused_source_.has_value() && !files.empty()) {
      focused_source_ = SourceFocus{.file = files.front().string(), .line = 1u};
    }
  }

  console_.push_back(ConsoleLine{
      .source = "source",
      .headline = fmt::format("{} {} SystemVerilog files from {}",
                              is_auto_companion ? "Auto-attached" : "Attached",
                              source_texts_.size(), path.filename().string()),
      .detail = fmt::format("{} static driver/port links bound to waveform", bound_procs),
  });
  return OkStatus();
}

void StudioController::SetInitialViewUnlocked() {
  std::vector<std::string> watch;
  watch.reserve(std::min<size_t>(design_.signals.size(), 12u));
  for (size_t i = 0; i < std::min<size_t>(design_.signals.size(), 12u); ++i) {
    watch.push_back(design_.signals[i].full_path);
  }
  (void)ui_.Apply(CmdSetWatchedSignals{.signals = std::move(watch)});
  (void)ui_.Apply(CmdFocusTime{
      .t_start = 0,
      .t_end = std::max<uint64_t>(20, last_run_.end_time),
      .cursor_primary = last_run_.end_time,
      .cursor_secondary = std::nullopt,
  });
}

// Owners of references to the design and wave database must be destroyed first.
void StudioController::ClearRunUnlocked() {
  kernel_.reset();
  recorder_.reset();
  func_cov_.reset();
  crv_solver_.reset();
  code_cov_.reset();
  active_forces_.clear();
  rewind_checkpoints_.clear();
  diff_ref_label_.clear();
  diff_spans_.clear();
  last_evidence_json_.reset();
  focused_source_.reset();
  last_run_ = {};
}

Status StudioController::RestartKernelUnlocked() {
  if (!kernel_) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "no live simulation kernel loaded"));
  }
  // The immutable design retains the ordered inputs, includes, defines and elaboration
  // from the last successful load. Only an explicit reload should read changed disk files.
  ClearRunUnlocked();
  SVPP_RETURN_IF_ERROR(StartKernelUnlocked(/*run_initial=*/false));
  if (!attached_source_root_.empty()) {
    wavedb_.ClearProcessMetadata();
    (void)source_index_.BindToWaveDb(wavedb_);
  }
  return OkStatus();
}

Status StudioController::StartKernelUnlocked(bool run_initial) {
  wavedb_ = wavedb::WaveDb{};
  sim::RunOptions ropts;
  ropts.max_time = run_limit_;
  code_cov_ = std::make_unique<sim::CodeCoverageCollector>(design_);
  recorder_ = std::make_unique<wavedb::WaveDbRecorder>(wavedb_, design_);
  kernel_ = std::make_unique<sim::Kernel>(design_, ropts);
  kernel_->SetCodeCoverageCollector(code_cov_.get());
#ifdef SVPP_HAS_CRAVE
  crv_solver_ = crave_adapter::CreateCraveSolver();
  if (crv_solver_ != nullptr) {
    kernel_->SetConstraintSolver(crv_solver_.get());
  }
#endif
#ifdef SVPP_HAS_FC4SC
  func_cov_ = fc4sc_adapter::CreateFc4scCollector();
  if (func_cov_ != nullptr) {
    kernel_->SetCoverageCollector(func_cov_.get());
  }
#endif
  recorder_->CaptureInitial(kernel_->State());
  kernel_->SetPhaseHook(recorder_.get());

  if (run_initial) {
    // A preview limit is a pause. Run() would finalize assertions and final blocks here.
    SVPP_ASSIGN_OR_RETURN(last_run_, kernel_->RunUntil(max_time_));
  } else {
    SyncBreakpointsToKernelUnlocked();
  }
  return OkStatus();
}

Status StudioController::LoadFromFilesUnlocked(
    std::string title, const std::vector<std::filesystem::path>& files,
    const std::vector<std::filesystem::path>& include_dirs,
    std::unordered_map<std::string, std::string> source_texts, std::optional<uint64_t> max_time,
    bool allow_no_modules, std::optional<std::filesystem::path> folder) {
  frontend::CompileOptions copts;
  copts.include_dirs = include_dirs;
  copts.allow_no_modules = allow_no_modules;
  const bool uses_uvm_pkg = std::ranges::any_of(
      files, [](const std::filesystem::path& f) { return f.filename() == "uvm_pkg.sv"; });
  if (uses_uvm_pkg) {
    copts.features.enable_crv = true;
  }
#ifdef SVPP_HAS_CRAVE
  copts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
  copts.features.enable_coverage = true;
#endif
  return InstallDesignUnlocked(frontend::CompileFilesWithDiagnostics(files, copts),
                               std::move(title), std::nullopt, files.back().string(),
                               std::move(source_texts), max_time, std::move(folder));
}

Status StudioController::LoadFromSourceUnlocked(std::string title,
                                                std::optional<std::string> demo_key,
                                                std::string virtual_path, std::string source_text,
                                                std::optional<uint64_t> max_time) {
  frontend::CompileOptions copts;
#ifdef SVPP_HAS_CRAVE
  copts.features.enable_crv = true;
#endif
#ifdef SVPP_HAS_FC4SC
  copts.features.enable_coverage = true;
#endif
  auto comp = frontend::CompileStringWithDiagnostics(virtual_path, source_text, copts);
  std::unordered_map<std::string, std::string> texts;
  texts.emplace(virtual_path, std::move(source_text));
  return InstallDesignUnlocked(std::move(comp), std::move(title), std::move(demo_key),
                               std::move(virtual_path), std::move(texts), max_time, std::nullopt);
}

Status StudioController::InstallDesignUnlocked(
    frontend::CompileResult comp, std::string title, std::optional<std::string> demo_key,
    std::string primary_path, std::unordered_map<std::string, std::string> source_texts,
    std::optional<uint64_t> max_time, std::optional<std::filesystem::path> folder) {
  if (!comp.Ok() || !comp.design.has_value()) {
    return std::unexpected(comp.diagnostics.FirstError());
  }

  // The kernel and recorder refer to design_ and wavedb_ by address. Under mu_,
  // exchange their contents for the preview, then restore the previous run before
  // deciding which set of owners to discard. Only a successful preview replaces the UI.
  wavedb::WaveDb waves;
  std::unique_ptr<sim::CodeCoverageCollector> coverage;
  std::unique_ptr<sim::ConstraintSolver> crv_solver;
  std::unique_ptr<sim::CoverageCollector> func_cov;
  std::unique_ptr<wavedb::WaveDbRecorder> recorder;
  std::unique_ptr<sim::Kernel> kernel;
  sim::RunResult run;
  constexpr uint64_t kPreviewTicks = 200;
  uint64_t horizon = max_time.value_or(kPreviewTicks);
  auto exchange_run = [&] {
    std::swap(design_, *comp.design);
    std::swap(wavedb_, waves);
    std::swap(code_cov_, coverage);
    std::swap(crv_solver_, crv_solver);
    std::swap(func_cov_, func_cov);
    std::swap(recorder_, recorder);
    std::swap(kernel_, kernel);
    std::swap(last_run_, run);
    std::swap(run_limit_, max_time);
    std::swap(max_time_, horizon);
  };
  exchange_run();
  auto preview = StartKernelUnlocked(/*run_initial=*/true);
  exchange_run();
  SVPP_RETURN_IF_ERROR(preview);
  ClearRunUnlocked();
  exchange_run();
  diagnostics_.clear();
  for (size_t i = 0; i < comp.diagnostics.Diagnostics().size(); ++i) {
    const Diagnostic& diag = comp.diagnostics.Diagnostics()[i];
    std::string fpath = diag.span.file_path.empty() ? primary_path : diag.span.file_path;
    diagnostics_.push_back(DiagnosticRecord{
        .id = fmt::format("diag-{}", i + 1u),
        .code = std::string(DiagnosticCodeId(diag.code)),
        .severity = std::string(DiagnosticSeverityName(diag.severity)),
        .message = diag.message,
        .file = std::move(fpath),
        .line = diag.span.line > 0u ? diag.span.line : 1u,
        .col = diag.span.column > 0u ? diag.span.column : 1u,
        .snippet = {},
        .caret_len = std::max<uint32_t>(1u, diag.span.length),
    });
  }
  ++source_revision_;
  title_ = std::move(title);
  demo_key_ = std::move(demo_key);
  project_folder_ = std::move(folder);
  if (project_folder_) {
    workspace_dir_ = project_folder_;
  }
  source_path_ = std::move(primary_path);
  source_texts_ = std::move(source_texts);
  SyncBreakpointsToKernelUnlocked();
  SetInitialViewUnlocked();
  console_.push_back(ConsoleLine{
      .source = "sim",
      .headline = fmt::format("Compiled & simulated {} ({} files)", title_, source_texts_.size()),
      .detail = fmt::format("end_time={} deltas={} wall_us={}", last_run_.end_time,
                            last_run_.delta_count, last_run_.wall_us),
  });
  attached_source_root_.clear();
  source_index_.Build(source_texts_, wavedb_);
  PublishMailboxStateUnlocked();
  PublishEvent("ui_state", ui_.Snapshot().ToJson());
  return OkStatus();
}

std::string StudioController::GetUiStateJson() {
  const std::scoped_lock lk(mu_);
  return ui_.Snapshot().ToJson();
}

std::string StudioController::GetOllamaStatusJson() {
  const std::scoped_lock ai_lk(ai_mu_);
  return detail::SerializeOllamaStatusJson(ollama_status_);
}

Result<std::string> StudioController::ApplyUiCommandJson(std::string_view cmd_json) {
  SVPP_ASSIGN_OR_RETURN(UiCommand cmd, UiCommandFromJson(cmd_json));
  std::optional<PendingToolProposal> approved_proposal;
  std::string out_json;
  {
    const std::scoped_lock lk(mu_);
    const UiState st = ui_.Apply(cmd);
    if (const auto* res = std::get_if<CmdResolveDecision>(&cmd);
        res != nullptr && res->option_id == "approve") {
      auto it = std::ranges::find_if(pending_tool_proposals_, [&](const PendingToolProposal& p) {
        return p.decision_id == res->decision_id;
      });
      if (it != pending_tool_proposals_.end()) {
        approved_proposal = *it;
        pending_tool_proposals_.erase(it);
      }
    } else if (const auto* dis = std::get_if<CmdDismissDecision>(&cmd); dis != nullptr) {
      std::erase_if(pending_tool_proposals_, [&](const PendingToolProposal& p) {
        return p.decision_id == dis->decision_id;
      });
    }
    PublishMailboxStateUnlocked();
    out_json = st.ToJson();
  }
  PublishEvent("ui_state", out_json);
  if (approved_proposal.has_value()) {
    const ai::ChatToolCall tc{
        .id = fmt::format("approved-{}", approved_proposal->decision_id),
        .name = approved_proposal->tool_name,
        .arguments_json = approved_proposal->arguments_json,
    };
    (void)ExecuteCopilotTool(tc, "agent");
    const std::scoped_lock lk(mu_);
    out_json = ui_.Snapshot().ToJson();
  }
  return out_json;
}

Result<std::string> StudioController::ApplyWaveDiagramJson(std::string_view patch_json) {
  yyjson_doc* doc = yyjson_read(patch_json.data(), patch_json.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "apply_wave_diagram: invalid JSON payload"));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (root == nullptr || !yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "apply_wave_diagram: JSON root must be an object"));
  }
  yyjson_val* patch = yyjson_obj_get(root, "patch");
  if (patch == nullptr || !yyjson_is_obj(patch)) {
    patch = root;
  }

  size_t raw_len = 0;
  char* raw_buf = yyjson_val_write(patch, 0, &raw_len);
  std::string normalized(raw_buf != nullptr ? raw_buf : "{}", raw_buf != nullptr ? raw_len : 2);
  std::free(raw_buf);

  const std::string op = detail::OptStr(patch, "op").value_or("merge");
  const std::vector<std::string> sigs = detail::ParseStringArray(patch, "signals");
  std::optional<CmdFocusTime> focus_cmd;
  if (yyjson_val* vp = yyjson_obj_get(patch, "viewport"); vp != nullptr && yyjson_is_obj(vp)) {
    focus_cmd = CmdFocusTime{
        .t_start = detail::OptU64(vp, "t_start").value_or(0u),
        .t_end = detail::OptU64(vp, "t_end").value_or(std::max<uint64_t>(20u, last_run_.end_time)),
        .cursor_primary = detail::OptU64(vp, "cursor_primary"),
        .cursor_secondary = detail::OptU64(vp, "cursor_secondary"),
    };
  }
  yyjson_doc_free(doc);

  std::string ui_json;
  bool ui_changed = false;
  {
    const std::scoped_lock lk(mu_);
    if (op == "clear") {
      wave_diagram_json_.reset();
    } else {
      wave_diagram_json_ = normalized;
    }
    if (!sigs.empty()) {
      if (op == "replace") {
        (void)ui_.Apply(CmdSetWatchedSignals{.signals = sigs});
      } else {
        (void)ui_.Apply(CmdAddSignals{.signals = sigs});
      }
      ui_changed = true;
    }
    if (focus_cmd.has_value()) {
      (void)ui_.Apply(*focus_cmd);
      ui_changed = true;
    }
    console_.push_back(ConsoleLine{
        .source = "diagram",
        .headline = fmt::format("Applied wave_diagram ({})", op),
        .detail = "",
    });
    if (ui_changed) {
      PublishMailboxStateUnlocked();
      ui_json = ui_.Snapshot().ToJson();
    }
  }
  if (ui_changed) {
    PublishEvent("ui_state", std::move(ui_json));
  }
  PublishEvent("wave_diagram_patch", normalized);
  return normalized;
}

std::string StudioController::GetWaveDiagramJson() {
  const std::scoped_lock lk(mu_);
  return wave_diagram_json_.value_or("null");
}

void StudioController::PollMailboxOnce() {
  std::optional<std::filesystem::path> mb;
  {
    const std::scoped_lock lk(mu_);
    mb = mailbox_dir_;
  }
  if (!mb.has_value()) {
    return;
  }
  const std::filesystem::path inbox = *mb / "inbox";
  const std::filesystem::path outbox = *mb / "outbox";
  std::error_code ec;
  if (!std::filesystem::exists(inbox, ec)) {
    return;
  }
  for (const auto& entry : std::filesystem::directory_iterator(inbox, ec)) {
    if (entry.path().extension() != ".json") {
      continue;
    }
    std::ifstream in(entry.path());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string raw = ss.str();
    std::filesystem::remove(entry.path(), ec);
    bool is_wave_diagram = false;
    if (yyjson_doc* mdoc = yyjson_read(raw.data(), raw.size(), 0); mdoc != nullptr) {
      yyjson_val* mroot = yyjson_doc_get_root(mdoc);
      const auto act = detail::OptStr(mroot, "action");
      is_wave_diagram = act.has_value() && *act == "wave_diagram";
      yyjson_doc_free(mdoc);
    }
    auto applied = is_wave_diagram ? ApplyWaveDiagramJson(raw) : ApplyUiCommandJson(raw);
    if (applied.has_value()) {
      const std::scoped_lock lk(mu_);
      ++mcp_commands_processed_;
      mcp_last_command_ = entry.path().filename().string();
      if (const auto wst = WriteAtomicFile(outbox / entry.path().filename(), *applied);
          !wst.has_value()) {
        // Best-effort mailbox reply write.
      }
    }
  }
}

void StudioController::PublishMailboxStateUnlocked() {
  if (!mailbox_dir_.has_value()) {
    return;
  }
  std::error_code ec;
  std::filesystem::create_directories(*mailbox_dir_ / "inbox", ec);
  std::filesystem::create_directories(*mailbox_dir_ / "outbox", ec);
  if (const auto st1 = WriteAtomicFile(*mailbox_dir_ / "ui_state.json", ui_.Snapshot().ToJson());
      !st1.has_value()) {
    return;
  }
  if (const auto st2 = WriteAtomicFile(
          *mailbox_dir_ / "heartbeat.json",
          fmt::format(R"({{"schema":"svpp.heartbeat/1","ts_ms":{}}})", detail::NowEpochMs()));
      !st2.has_value()) {
    return;
  }
}

void StudioController::PublishEvent(std::string event, std::string data_json) {
  {
    const std::scoped_lock lk(event_mu_);
    ++next_event_id_;
    event_log_.push_back(StudioEvent{
        .id = next_event_id_,
        .event = std::move(event),
        .data_json = std::move(data_json),
    });
    while (event_log_.size() > kMaxBufferedEvents) {
      event_log_.pop_front();
    }
  }
  event_cv_.notify_all();
}

uint64_t StudioController::LatestEventId() const {
  const std::scoped_lock lk(event_mu_);
  return next_event_id_;
}

std::vector<StudioEvent> StudioController::WaitForEvents(uint64_t after_id,
                                                         const std::atomic<bool>& running,
                                                         std::chrono::milliseconds timeout) const {
  std::unique_lock lk(event_mu_);
  (void)event_cv_.wait_for(lk, timeout, [&]() {
    return !running.load(std::memory_order_acquire) || next_event_id_ > after_id;
  });
  std::vector<StudioEvent> out;
  for (const StudioEvent& ev : event_log_) {
    if (ev.id > after_id) {
      out.push_back(ev);
    }
  }
  return out;
}

void StudioController::NotifyEventWaiters() const {
  {
    const std::scoped_lock lk(event_mu_);
  }
  event_cv_.notify_all();
}

}  // namespace svpp::studio
