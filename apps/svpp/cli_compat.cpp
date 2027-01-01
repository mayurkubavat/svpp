/// @file cli_compat.cpp
/// @brief Drop-in CLI compatibility flag dispatch and filelist result wiring (`apps/svpp`).

#include "cli_compat.hpp"

#include <fmt/format.h>

#include <string>
#include <string_view>

#include "cli_ir_cache.hpp"

namespace svpp::cli {

namespace {

std::string_view TrimWs(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
    s.remove_prefix(1u);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1u);
  }
  return s;
}

svpp::Status ApplyInitRegCompatPlusarg(std::string_view stripped, ParsedInputs& in,
                                       const std::optional<std::filesystem::path>& base_dir) {
  constexpr std::string_view kPrefix = "vcs+initreg+";
  if (!stripped.starts_with(kPrefix)) {
    return svpp::OkStatus();
  }
  const std::string_view rest = stripped.substr(kPrefix.size());
  if (rest.starts_with("config+")) {
    const std::string_view pval = rest.substr(7u);
    if (pval.empty()) {
      return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                               "missing path in '+vcs+initreg+config+'"));
    }
    in.initreg.config_path = ResolveCliPath(base_dir, pval);
    return svpp::OkStatus();
  }
  if (rest.starts_with("seed+")) {
    const std::string_view sval = rest.substr(5u);
    SVPP_ASSIGN_OR_RETURN(const uint64_t seed_val, ParseCliU64("+vcs+initreg+seed+", sval));
    in.initreg.seed = seed_val;
    in.initreg.seed_explicit = true;
    return svpp::OkStatus();
  }
  if (const auto parsed_mode = svpp::sim::ParseInitRegMode(rest, /*allow_none=*/true);
      parsed_mode.has_value()) {
    in.initreg.mode = *parsed_mode;
    in.initreg.mode_explicit = true;
    return svpp::OkStatus();
  }
  if (auto parsed_seed = ParseCliU64("+vcs+initreg+", rest); parsed_seed.has_value()) {
    in.initreg.seed = *parsed_seed;
    in.initreg.seed_explicit = true;
    in.initreg.implicit_random_from_seed = true;
    return svpp::OkStatus();
  }
  return std::unexpected(svpp::Error::Make(
      svpp::ErrorCode::kInvalidOption,
      fmt::format("invalid +vcs+initreg+ option '+{}' (expected 0|1|random|<seed>|config+<path>)",
                  stripped)));
}

}  // namespace

bool TryConsumeCompatOption(int argc, char** argv, int& i, ParsedInputs& in,
                            const CompatOptionPolicy& policy, std::optional<uint64_t>& max_time,
                            svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  std::string_view val;

  // 1. Language edition flags (must precede glued `-v<file>`).
  if (arg == "-sverilog" || arg == "-sv" || arg == "-sv09" || arg == "-sv12" || arg == "-sv17" ||
      arg == "-sv23" || arg == "+v2k" || arg == "-v95" || arg == "-v2001") {
    if (const auto ed = ParseLrmEditionCompat(arg); ed.has_value()) {
      in.comp_opts.lrm_edition = *ed;
    }
    return true;
  }

  // 2. Flow, build & quiet flags (must precede glued `-f<file>`).
  if (policy.allow_compile_only && (arg == "-c" || arg == "-compile" || arg == "--compile")) {
    in.compile_only = true;
    return true;
  }
  if (policy.allow_quiet && (arg == "-q" || arg == "-quiet" || arg == "--quiet")) {
    in.quiet_mode = true;
    return true;
  }
  if (arg == "-R" || arg == "-run") {
    in.run_after_build = true;
    return true;
  }
  if (arg == "-batch" || arg == "-exit") {
    return true;
  }
  if (arg == "-kdb") {
    in.emit_kdb = true;
    return true;
  }
  if (arg == "-full64" || arg == "-64bit" || arg == "-lca" || arg == "-linedebug" ||
      arg == "-debug_all" || arg.starts_with("-debug_access+") || arg.starts_with("-access+") ||
      arg == "--timing" || arg == "-licqueue" || arg == "-licwait" || arg == "-uvmnoautocompile" ||
      arg == "-covoverwrite") {
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-Mdir", "--build-dir"}, val, err_out)) {
    if (err_out.has_value()) {
      in.build_dir = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"--setup", "-setup"}, val, err_out)) {
    if (err_out.has_value()) {
      in.setup_path = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-CFLAGS", "--cflags"}, val, err_out)) {
    if (err_out.has_value()) {
      in.c_flags.emplace_back(val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-LDFLAGS", "--ldflags"}, val, err_out)) {
    if (err_out.has_value()) {
      in.ld_flags.emplace_back(val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-access", "-assert"}, val, err_out)) {
    return true;
  }
  if (policy.allow_build_out && MatchCliFlagValue(argc, argv, i, {"-o"}, val, err_out)) {
    if (err_out.has_value()) {
      in.build_out_path = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }
  if (TryConsumeIrCacheOption(argc, argv, i, in, policy, err_out)) {
    return true;
  }

  // 3. Log file options.
  if (MatchCliFlagValue(argc, argv, i, {"-l", "-log", "-logfile", "--log"}, val, err_out)) {
    if (err_out.has_value()) {
      in.log_path = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }

  // 4. UVM compatibility (`-uvmhome`, `-ntb_opts`).
  if (MatchCliFlagValue(argc, argv, i, {"-uvmhome", "--uvmhome"}, val, err_out)) {
    if (err_out.has_value()) {
      in.uvm_home = ResolveCliPath(in.cli_cwd, val);
      in.enable_uvm = true;
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-ntb_opts"}, val, err_out)) {
    if (err_out.has_value()) {
      err_out = ApplyNtbOptsValue(val, in);
    }
    return true;
  }

  // 5. DPI `-sv_root` and `-sv_liblist`.
  if (MatchCliFlagValue(argc, argv, i, {"-sv_root", "--sv_root"}, val, err_out)) {
    if (err_out.has_value()) {
      in.sv_roots.push_back(ResolveCliPath(in.cli_cwd, val));
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-sv_liblist", "--sv_liblist"}, val, err_out)) {
    if (err_out.has_value()) {
      err_out = LoadSvLiblistFile(ResolveCliPath(in.cli_cwd, val), in.sv_roots, in.sv_libs);
    }
    return true;
  }

  // 6. Work library & `=` / alias forms for top/config/libmap/incdir/param/lib.
  if (MatchCliFlagValue(argc, argv, i, {"-work", "--work"}, val, err_out)) {
    if (err_out.has_value()) {
      in.comp_opts.default_work_lib = std::string(val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"--top", "-top", "--top-module", "-top-module"}, val,
                        err_out)) {
    if (err_out.has_value()) {
      AddTopModule(in.comp_opts, val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"--config", "-config"}, val, err_out)) {
    if (err_out.has_value()) {
      in.comp_opts.config_name = std::string(val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-libmap", "--libmap"}, val, err_out)) {
    if (err_out.has_value()) {
      in.comp_opts.libmap_files.push_back(ResolveCliPath(in.cli_cwd, val));
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-incdir"}, val, err_out)) {
    if (err_out.has_value()) {
      in.comp_opts.include_dirs.push_back(ResolveCliPath(in.cli_cwd, val));
    }
    return true;
  }
  if (arg.starts_with("-pvalue+")) {
    err_out = ParseValidatedParamOverride(arg.substr(8u), in.comp_opts.param_overrides);
    return true;
  }
  if (arg.starts_with("-sv_lib=")) {
    const std::string_view lib = arg.substr(8u);
    if (lib.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '-sv_lib'"));
    } else {
      in.sv_libs.push_back(ResolveCliLibPath(in.cli_cwd, lib));
    }
    return true;
  }
  if (arg.starts_with("--vpi=")) {
    const std::string_view lib = arg.substr(6u);
    if (lib.empty()) {
      err_out = std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                                  "missing argument for option '--vpi'"));
    } else {
      in.vpi_libs.push_back(ResolveCliLibPath(in.cli_cwd, lib));
      in.comp_opts.preserve_port_signals = true;
    }
    return true;
  }

  // 7. Timescale override (`-override_timescale` / `--override_timescale`).
  if (MatchCliFlagValue(argc, argv, i, {"-override_timescale", "--override_timescale"}, val,
                        err_out)) {
    if (err_out.has_value()) {
      auto ts = ParseTimescaleFlag(val);
      if (!ts.has_value()) {
        err_out = std::unexpected(std::move(ts).error());
      } else {
        in.comp_opts.override_timescale = *ts;
      }
    }
    return true;
  }

  // 8. Coverage compatibility (`-cm`, `-cm_dir`, `-cm_name`, `-coverage`, `-covtest`).
  if (MatchCliFlagValue(argc, argv, i, {"-cm", "-coverage"}, val, err_out)) {
    if (err_out.has_value() && ValidateCoverageMetrics(arg, val, err_out)) {
      in.compat_code_cov = true;
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-cm_dir"}, val, err_out)) {
    if (err_out.has_value()) {
      in.compat_cm_dir = std::string(val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-cm_name"}, val, err_out)) {
    if (err_out.has_value()) {
      in.compat_cm_name = std::string(val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-cm_hier"}, val, err_out)) {
    if (err_out.has_value()) {
      in.cm_hier_path = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-covtest"}, val, err_out)) {
    if (err_out.has_value()) {
      in.compat_cov_test = std::string(val);
    }
    return true;
  }

  // 9. X-prop & UPF single-dash aliases.
  if (arg == "-xprop") {
    if (i + 1 < argc) {
      if (const auto next_mode = svpp::sim::ParseXPropMode(argv[i + 1]); next_mode.has_value()) {
        in.xprop.mode = *next_mode;
        ++i;
        return true;
      }
    }
    in.xprop.mode = svpp::sim::XPropMode::kTMerge;
    return true;
  }
  if (arg.starts_with("-xprop=")) {
    const std::string_view m = arg.substr(7u);
    const auto parsed = svpp::sim::ParseXPropMode(m);
    if (!parsed.has_value()) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("invalid -xprop '{}' (expected off|tmerge|xmerge)", m)));
    } else {
      in.xprop.mode = *parsed;
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-upf", "-lpf"}, val, err_out)) {
    if (err_out.has_value()) {
      in.upf_path = ResolveCliPath(in.cli_cwd, val);
      in.comp_opts.preserve_port_signals = true;
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-initreg"}, val, err_out)) {
    if (err_out.has_value()) {
      const auto parsed = svpp::sim::ParseInitRegMode(val, /*allow_none=*/true);
      if (!parsed.has_value()) {
        err_out = std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("invalid -initreg '{}' (expected 0|1|random)", val)));
      } else {
        in.initreg.mode = *parsed;
        in.initreg.mode_explicit = true;
      }
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-initreg-seed"}, val, err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseCliU64("-initreg-seed", val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        in.initreg.seed = *parsed;
        in.initreg.seed_explicit = true;
      }
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-initreg-config"}, val, err_out)) {
    if (err_out.has_value()) {
      in.initreg.config_path = ResolveCliPath(in.cli_cwd, val);
    }
    return true;
  }

  // 10. GLS & SDF flags.
  if (arg == "-maxdelays" || arg == "-mindelays" || arg == "-typdelays" || arg == "-nospecify" ||
      arg == "-notimingchecks") {
    in.plusargs.emplace_back(arg.substr(1u));
    return true;
  }
  auto consume_sdf = [&](std::initializer_list<std::string_view> flags,
                         std::optional<svpp::ir::MtmCorner> corner) -> bool {
    if (!MatchCliFlagValue(argc, argv, i, flags, val, err_out)) {
      return false;
    }
    if (err_out.has_value()) {
      auto parsed = ParseSdfCliSpec(val, corner, in.cli_cwd);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        in.sdf_specs.push_back(std::move(*parsed));
        in.comp_opts.preserve_port_signals = true;
      }
    }
    return true;
  };
  if (consume_sdf({"-sdf", "--sdf"}, std::nullopt) ||
      consume_sdf({"-sdfmin", "--sdfmin"}, svpp::ir::MtmCorner::kMin) ||
      consume_sdf({"-sdfmax", "--sdfmax"}, svpp::ir::MtmCorner::kMax) ||
      consume_sdf({"-sdftyp", "--sdftyp"}, svpp::ir::MtmCorner::kTyp)) {
    return true;
  }

  // 11. Diagnostic suppression, errormax, and runtime finish plusarg.
  if (MatchCliFlagValue(argc, argv, i, {"-suppress", "-nowarn"}, val, err_out)) {
    if (err_out.has_value()) {
      in.comp_opts.diag_filter.AddSuppress(std::string(val));
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-errormax"}, val, err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseCliU32("-errormax", val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        in.comp_opts.max_errors = *parsed;
      }
    }
    return true;
  }
  if (arg.starts_with("+vcs+finish+") || arg.starts_with("+vcs+stop+")) {
    const std::string_view stripped = arg.substr(1u);
    err_out = ApplyRuntimeFinishPlusarg(stripped, max_time);
    if (err_out.has_value()) {
      in.plusargs.emplace_back(stripped);
    }
    return true;
  }
  if (arg.starts_with("+vcs+initreg+")) {
    const std::string_view stripped = arg.substr(1u);
    err_out = ApplyInitRegCompatPlusarg(stripped, in, in.cli_cwd);
    if (err_out.has_value()) {
      in.plusargs.emplace_back(stripped);
    }
    return true;
  }
  if (arg.starts_with("+svpp+wave_max_array_elems=")) {
    const std::string_view stripped = arg.substr(1u);
    auto parsed = ParseCliU32("+svpp+wave_max_array_elems", arg.substr(27u));
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
    } else {
      in.limits.wave_max_array_elems = *parsed;
      in.plusargs.emplace_back(stripped);
    }
    return true;
  }

  // 12. Glued single-letter flags (`-I<d>`, `-y<d>`, `-v<f>`, `-f<f>`, `-F<f>`, `-G<K=V>`,
  //     `-L<lib>`). Checked after multi-char flags like `-full64`, `-v95`, `-v2001`, `-vcs-compat`.
  if (arg.starts_with("-I") && arg.size() > 2u) {
    in.comp_opts.include_dirs.push_back(ResolveCliPath(in.cli_cwd, arg.substr(2u)));
    return true;
  }
  if (arg.starts_with("-y") && arg.size() > 2u) {
    in.comp_opts.lib_dirs.push_back(ResolveCliPath(in.cli_cwd, arg.substr(2u)));
    return true;
  }
  if (arg.starts_with("-v") && arg.size() > 2u && arg != "-vcs-compat") {
    in.comp_opts.lib_files.push_back(ResolveCliPath(in.cli_cwd, arg.substr(2u)));
    return true;
  }
  if (arg.starts_with("-f") && arg.size() > 2u) {
    err_out = ParseFilelist(ResolveCliPath(in.cli_cwd, arg.substr(2u)), false, in);
    return true;
  }
  if (arg.starts_with("-F") && arg.size() > 2u) {
    err_out = ParseFilelist(ResolveCliPath(in.cli_cwd, arg.substr(2u)), true, in);
    return true;
  }
  if (arg.starts_with("-G") && arg.size() > 2u) {
    err_out = ParseValidatedParamOverride(arg.substr(2u), in.comp_opts.param_overrides);
    return true;
  }
  if (arg.starts_with("-L") && arg.size() > 2u) {
    in.comp_opts.lib_search_order.emplace_back(arg.substr(2u));
    return true;
  }

  return false;
}

svpp::Status ApplyFilelistResultToInputs(const sv::query::FilelistResult& fl_res,
                                         const std::optional<std::filesystem::path>& fl_base,
                                         ParsedInputs& out) {
  for (const std::string& inc : fl_res.include_dirs) {
    out.comp_opts.include_dirs.emplace_back(inc);
  }
  for (const auto& [k, v] : fl_res.defines) {
    out.comp_opts.defines.insert_or_assign(k, v);
  }
  for (const auto& [k, v] : fl_res.param_overrides) {
    out.comp_opts.param_overrides.insert_or_assign(k, v);
  }
  for (const std::string& tm : fl_res.top_modules) {
    AddTopModule(out.comp_opts, tm);
  }
  if (fl_res.timescale.has_value()) {
    SVPP_ASSIGN_OR_RETURN(out.comp_opts.timescale_override, ParseTimescaleFlag(*fl_res.timescale));
  }
  if (fl_res.override_timescale.has_value()) {
    SVPP_ASSIGN_OR_RETURN(out.comp_opts.override_timescale,
                          ParseTimescaleFlag(*fl_res.override_timescale));
  }
  if (fl_res.compilation_unit_mode == sv::query::CompilationUnitMode::kSingleFile) {
    out.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
  } else if (fl_res.compilation_unit_mode == sv::query::CompilationUnitMode::kMultiFile) {
    out.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kMfcu;
  }
  for (const std::string& lm : fl_res.lib_maps) {
    out.comp_opts.libmap_files.emplace_back(lm);
  }
  for (const std::string& libf : fl_res.lib_files) {
    out.comp_opts.lib_files.emplace_back(libf);
  }
  for (const std::string& libd : fl_res.lib_dirs) {
    out.comp_opts.lib_dirs.emplace_back(libd);
  }
  for (const std::string& ext : fl_res.lib_exts) {
    out.comp_opts.lib_exts.push_back(ext);
  }
  for (const std::string& lib : fl_res.lib_search_order) {
    out.comp_opts.lib_search_order.push_back(lib);
  }
  if (fl_res.work_lib.has_value()) {
    out.comp_opts.default_work_lib = *fl_res.work_lib;
  }
  if (fl_res.config_name.has_value()) {
    out.comp_opts.config_name = *fl_res.config_name;
  }
  if (fl_res.enable_uvm) {
    out.enable_uvm = true;
  }
  if (fl_res.enable_uvm_2020) {
    out.enable_uvm = true;
    out.enable_uvm_2020 = true;
  }
  if (fl_res.enable_uvm_ms) {
    out.enable_uvm = true;
    out.enable_uvm_ms = true;
  }
  if (fl_res.uvm_home.has_value()) {
    out.uvm_home = std::filesystem::path(*fl_res.uvm_home);
    out.enable_uvm = true;
  }
  if (fl_res.sv_root.has_value()) {
    out.sv_roots.emplace_back(*fl_res.sv_root);
  }
  for (const std::string& lib : fl_res.sv_libs) {
    out.sv_libs.emplace_back(lib);
  }
  for (const std::string& ll : fl_res.sv_liblists) {
    SVPP_RETURN_IF_ERROR(LoadSvLiblistFile(std::filesystem::path(ll), out.sv_roots, out.sv_libs));
  }
  if (fl_res.lrm_edition.has_value()) {
    const auto ed = ParseLrmEditionCompat(*fl_res.lrm_edition);
    if (!ed.has_value()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("invalid language edition '{}' in filelist", *fl_res.lrm_edition)));
    }
    out.comp_opts.lrm_edition = *ed;
  }
  if (fl_res.xprop_mode.has_value()) {
    const auto xp = svpp::sim::ParseXPropMode(*fl_res.xprop_mode);
    if (!xp.has_value()) {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("invalid -xprop '{}' in filelist (expected off|tmerge|xmerge)",
                      *fl_res.xprop_mode)));
    }
    out.xprop.mode = *xp;
  }
  if (fl_res.upf_file.has_value()) {
    out.upf_path = std::filesystem::path(*fl_res.upf_file);
    out.comp_opts.preserve_port_signals = true;
  }
  for (const std::string& spec : fl_res.sdf_specs) {
    SVPP_ASSIGN_OR_RETURN(CliSdfSpec parsed, ParseSdfCliSpec(spec, std::nullopt, fl_base));
    out.sdf_specs.push_back(std::move(parsed));
    out.comp_opts.preserve_port_signals = true;
  }
  if (!fl_res.warning_flags.empty()) {
    for (const std::string& wf : fl_res.warning_flags) {
      SVPP_RETURN_IF_ERROR(ApplyOrderedDiagFlag(wf, out.comp_opts));
    }
  } else {
    for (const std::string& id : fl_res.suppress_warnings) {
      out.comp_opts.diag_filter.AddSuppress(id);
    }
    if (fl_res.warnings_as_errors) {
      out.comp_opts.diag_filter.warnings_as_errors = true;
      out.comp_opts.diag_filter.AddPromoteToError("all");
    }
  }
  if (fl_res.strict_ieee) {
    out.comp_opts.diag_filter.SetStrictIeee(true);
  }
  for (const std::string& wf : fl_res.waiver_files) {
    out.comp_opts.waiver_files.push_back(wf);
  }
  if (fl_res.compat_ops) {
    out.comp_opts.vcs_compat_ops = true;
  }
  if (fl_res.log_file.has_value()) {
    out.log_path = std::filesystem::path(*fl_res.log_file);
  }
  for (const std::string& pa_raw : fl_res.plusargs) {
    const std::string_view stripped = (!pa_raw.empty() && pa_raw.front() == '+')
                                          ? std::string_view(pa_raw).substr(1u)
                                          : std::string_view(pa_raw);
    if (stripped.empty()) {
      continue;
    }
    if (stripped.starts_with("ntb_random_seed=")) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t s,
                            ParseSeedToken("+ntb_random_seed", stripped.substr(16u)));
      out.seed = s;
      out.plusargs.push_back(fmt::format("ntb_random_seed={}", s));
      continue;
    }
    if (stripped == "ntb_random_seed_automatic") {
      const uint32_t s = DrawRandomSeed32();
      out.seed = s;
      out.plusargs.emplace_back("ntb_random_seed_automatic");
      out.plusargs.push_back(fmt::format("ntb_random_seed={}", s));
      continue;
    }
    if (stripped.starts_with("vcs+initreg+")) {
      SVPP_RETURN_IF_ERROR(ApplyInitRegCompatPlusarg(stripped, out, fl_base));
      out.plusargs.emplace_back(stripped);
      continue;
    }
    if (stripped.starts_with("svpp+wave_max_array_elems=")) {
      SVPP_ASSIGN_OR_RETURN(const uint32_t cap,
                            ParseCliU32("+svpp+wave_max_array_elems", stripped.substr(26u)));
      out.limits.wave_max_array_elems = cap;
      out.plusargs.emplace_back(stripped);
      continue;
    }
    SVPP_RETURN_IF_ERROR(ApplyRuntimeFinishPlusarg(stripped, out.filelist_finish_time));
    out.plusargs.emplace_back(stripped);
  }
  for (const std::string& ef : fl_res.extra_flags) {
    const std::string_view sv(ef);
    if (sv == "-maxdelays" || sv == "-mindelays" || sv == "-typdelays" || sv == "-nospecify" ||
        sv == "-notimingchecks") {
      out.plusargs.emplace_back(sv.substr(1u));
    } else if (sv == "-c" || sv == "-compile") {
      out.compile_only = true;
    } else if (sv.starts_with("-cm ") || sv.starts_with("-coverage ")) {
      const size_t sp = sv.find(' ');
      svpp::Status st = svpp::OkStatus();
      if (!ValidateCoverageMetrics(sv.substr(0, sp), TrimWs(sv.substr(sp + 1u)), st)) {
        return st;
      }
      out.compat_code_cov = true;
    } else if (sv.starts_with("-cm_dir ")) {
      out.compat_cm_dir = std::string(TrimWs(sv.substr(8u)));
    } else if (sv.starts_with("-cm_name ")) {
      out.compat_cm_name = std::string(TrimWs(sv.substr(9u)));
    } else if (sv.starts_with("-covtest ")) {
      out.compat_cov_test = std::string(TrimWs(sv.substr(9u)));
    } else if (sv.starts_with("-ntb_opts ")) {
      SVPP_RETURN_IF_ERROR(ApplyNtbOptsValue(TrimWs(sv.substr(10u)), out));
    }
  }
  for (const std::string& f : fl_res.files) {
    SVPP_RETURN_IF_ERROR(CheckPositionalNotCSource(f));
    out.files.emplace_back(f);
  }
  return svpp::OkStatus();
}

}  // namespace svpp::cli
