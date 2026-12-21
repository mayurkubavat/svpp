/// @file sdk.cpp
/// @brief PIMPL implementation of the frozen `svpp::v1` C++23 embedder SDK facade
///        (`libs/svpp_sdk`).
///
/// Architectural invariants:
///   - Keeps `svpp/sdk.hpp` completely free of internal `svpp/*` headers.
///   - Handles moved-from `Session` (`impl_ == nullptr`) safely without dereferencing null.
///   - Validates `RunOptions::xprop_mode` explicitly and JSON-escapes all error payloads.

#include "svpp/sdk.hpp"

#include <utility>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::v1 {

namespace {

frontend::CompileOptions ToFrontendOptions(const CompileOptions& opts) {
  frontend::CompileOptions out;
  out.include_dirs = opts.include_dirs;
  out.defines = opts.defines;
  out.top_module = opts.top_module;
  out.param_overrides = opts.param_overrides;
  out.allow_no_modules = opts.allow_no_modules;
  return out;
}

CompileSummary BuildCompileSummary(const frontend::CompileResult& res) {
  CompileSummary sum;
  sum.ok = res.Ok();
  sum.error_count = static_cast<uint32_t>(res.diagnostics.ErrorCount());
  sum.warning_count = static_cast<uint32_t>(res.diagnostics.WarningCount());
  sum.diagnostics_json = svpp::RenderJson(res.diagnostics);
  if (!sum.ok) {
    sum.first_error = res.diagnostics.FirstError().Format();
  }
  return sum;
}

CompileSummary MakeMovedFromCompileSummary() {
  CompileSummary sum;
  sum.ok = false;
  sum.error_count = 1u;
  sum.first_error = "cannot compile into a moved-from svpp::v1::Session";
  sum.diagnostics_json = R"({"schema":"svpp.diagnostics/1","diagnostics":[]})";
  return sum;
}

}  // namespace

struct Session::Impl {
  std::optional<ir::SimDesign> design;
  std::unique_ptr<wavedb::WaveDb> wave_db;
  std::unique_ptr<sim::Kernel> kernel;
};

ApiVersion GetApiVersion() {
  return ApiVersion{
      .major = kApiVersionMajor,
      .minor = kApiVersionMinor,
      .product_version = "1.12.0",
  };
}

Session::Session() : impl_(std::make_unique<Impl>()) {}
Session::~Session() = default;
Session::Session(Session&&) noexcept = default;
Session& Session::operator=(Session&&) noexcept = default;

CompileSummary Session::CompileString(std::string virtual_path, std::string content,
                                      const CompileOptions& options) {
  if (impl_ == nullptr) {
    return MakeMovedFromCompileSummary();
  }
  auto res = frontend::CompileStringWithDiagnostics(std::move(virtual_path), std::move(content),
                                                    ToFrontendOptions(options));
  CompileSummary sum = BuildCompileSummary(res);
  impl_->kernel.reset();
  impl_->wave_db.reset();
  if (res.Ok()) {
    impl_->design = std::move(res.design);
  } else {
    impl_->design.reset();
  }
  return sum;
}

CompileSummary Session::CompileFiles(const std::vector<std::filesystem::path>& files,
                                     const CompileOptions& options) {
  if (impl_ == nullptr) {
    return MakeMovedFromCompileSummary();
  }
  auto res = frontend::CompileFilesWithDiagnostics(files, ToFrontendOptions(options));
  CompileSummary sum = BuildCompileSummary(res);
  impl_->kernel.reset();
  impl_->wave_db.reset();
  if (res.Ok()) {
    impl_->design = std::move(res.design);
  } else {
    impl_->design.reset();
  }
  return sum;
}

bool Session::HasDesign() const noexcept {
  return impl_ != nullptr && impl_->design.has_value();
}

RunSummary Session::Run(const RunOptions& options) {
  RunSummary sum;
  if (impl_ == nullptr || !impl_->design.has_value()) {
    sum.error_message = "no compiled design loaded in svpp::v1::Session";
    return sum;
  }
  const ir::SimDesign& design = *impl_->design;

  sim::RunOptions kopts;
  kopts.backend = options.parallel ? sim::BackendKind::kCpuParallel : sim::BackendKind::kCpuScalar;
  kopts.threads = options.threads;
  kopts.max_time = options.max_time;
  kopts.strict_time_limit = options.strict_time_limit;
  kopts.plusargs = options.plusargs;
  kopts.vcd_path = options.vcd_path;
  if (const auto xm = sim::ParseXPropMode(options.xprop_mode); xm.has_value()) {
    kopts.xprop.mode = *xm;
  } else {
    sum.error_message =
        "invalid xprop_mode '" + options.xprop_mode + "' (expected off|tmerge|xmerge)";
    return sum;
  }
  kopts.xprop.clock_edges = options.xprop_clock_edges;
  kopts.xprop.warn_two_state = options.xprop_warn_two_state;
  kopts.xprop.scopes = options.xprop_scopes;
  kopts.xprop.modules = options.xprop_modules;
  kopts.xprop.exclude = options.xprop_exclude;

  impl_->kernel.reset();
  impl_->kernel = std::make_unique<sim::Kernel>(design, kopts);

  std::unique_ptr<wavedb::WaveDbRecorder> recorder;
  if (options.record_waves) {
    impl_->wave_db = std::make_unique<wavedb::WaveDb>();
    if (options.max_wave_mb > 0u) {
      impl_->wave_db->SetMemoryCapMb(options.max_wave_mb);
    }
    recorder = std::make_unique<wavedb::WaveDbRecorder>(*impl_->wave_db, design);
    recorder->CaptureInitial(impl_->kernel->State());
    impl_->kernel->SetPhaseHook(recorder.get());
  } else {
    impl_->wave_db.reset();
  }

  auto r = impl_->kernel->Run();
  impl_->kernel->SetPhaseHook(nullptr);
  if (!r.has_value()) {
    sum.error_message = r.error().Format();
    return sum;
  }
  sum.ok = true;
  sum.end_time = r->end_time;
  sum.delta_count = r->delta_count;
  sum.finished = r->finished_by_system_task;
  sum.hit_time_limit = r->hit_time_limit;
  sum.stdout_text = std::move(r->stdout_text);
  return sum;
}

std::vector<std::string> Session::SignalPaths() const {
  std::vector<std::string> paths;
  if (impl_ == nullptr || !impl_->design.has_value()) {
    return paths;
  }
  const ir::SimDesign& design = *impl_->design;
  paths.reserve(design.signals.size());
  for (const ir::SimSignal& s : design.signals) {
    paths.push_back(s.full_path);
  }
  return paths;
}

std::optional<SignalSnapshot> Session::ReadSignal(std::string_view signal_path) const {
  if (impl_ == nullptr || !impl_->design.has_value() || impl_->kernel == nullptr) {
    return std::nullopt;
  }
  const ir::SimDesign& design = *impl_->design;
  const auto it = design.signal_by_path.find(std::string(signal_path));
  if (it == design.signal_by_path.end()) {
    return std::nullopt;
  }
  const ir::SimSignal& meta = design.signals[it->second.Index()];
  const auto vr = impl_->kernel->State().ReadEffective(it->second);
  if (!vr.has_value()) {
    return std::nullopt;
  }
  const Logic4& v = *vr;
  return SignalSnapshot{
      .path = meta.full_path,
      .width = meta.width,
      .is_signed = meta.is_signed,
      .value = v.FormatCompactSv(),
      .has_x = v.HasX(),
      .has_z = v.HasZ(),
  };
}

std::string Session::InspectStateJson(uint64_t time, std::string_view glob_pattern,
                                      size_t max_signals, size_t budget_bytes) const {
  if (impl_ == nullptr || impl_->wave_db == nullptr) {
    return "{}";
  }
  return impl_->wave_db->InspectState(time, glob_pattern, max_signals).ToJson(budget_bytes);
}

std::string Session::ActiveDriverConeJson(std::string_view signal_path, uint64_t time,
                                          uint32_t max_depth, size_t budget_bytes) const {
  if (impl_ == nullptr || impl_->wave_db == nullptr) {
    return "{}";
  }
  return impl_->wave_db->ActiveDriverCone(signal_path, time, max_depth).ToJson(budget_bytes);
}

std::string Session::FindXOriginJson(std::string_view signal_path, uint64_t time,
                                     uint32_t max_depth, size_t budget_bytes) const {
  if (impl_ == nullptr || impl_->wave_db == nullptr) {
    return "{}";
  }
  return impl_->wave_db->FindXOrigin(signal_path, time, max_depth).ToJson(budget_bytes);
}

std::string Session::WriteVcd(const std::filesystem::path& path) const {
  if (impl_ == nullptr || impl_->wave_db == nullptr) {
    return "no waveform database recorded in session";
  }
  auto st = impl_->wave_db->WriteVcd(path);
  return st.has_value() ? std::string{} : st.error().Format();
}

std::string Session::WriteFst(const std::filesystem::path& path) const {
  if (impl_ == nullptr || impl_->wave_db == nullptr) {
    return "no waveform database recorded in session";
  }
  auto st = impl_->wave_db->WriteFst(path);
  return st.has_value() ? std::string{} : st.error().Format();
}

std::string Session::DiffTraceFilesJson(const std::filesystem::path& lhs_path,
                                        const std::filesystem::path& rhs_path,
                                        std::string_view glob_pattern, size_t max_diffs) {
  auto lhs = wavedb::WaveDb::LoadAuto(lhs_path);
  if (!lhs.has_value()) {
    return std::string(R"({"error":")") + svpp::base::EscapeJson(lhs.error().Format()) + R"("})";
  }
  auto rhs = wavedb::WaveDb::LoadAuto(rhs_path);
  if (!rhs.has_value()) {
    return std::string(R"({"error":")") + svpp::base::EscapeJson(rhs.error().Format()) + R"("})";
  }
  return wavedb::WaveDb::DiffTraces(*lhs, *rhs, glob_pattern, max_diffs).ToJson();
}

}  // namespace svpp::v1
