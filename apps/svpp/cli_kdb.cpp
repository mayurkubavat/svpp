/// @file cli_kdb.cpp
/// @brief `.svkdb` v1 persistence (`sv++ kdb-dump`), formal bundle export, and BTOR2
///        counterexample replay (`sv++ replay-cex`) (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "cli_compat.hpp"
#include "cli_cov_uvm.hpp"
#include "cli_internal.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::cli {

namespace {

std::string ReadAllText(const std::filesystem::path& p, bool& ok) {
  std::ifstream ifs(p, std::ios::binary);
  if (!ifs.is_open()) {
    ok = false;
    return {};
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  ok = true;
  return ss.str();
}

}  // namespace

int HandleKdbDumpSubcommand(int argc, char** argv) {
  ParsedInputs in;
  CovUvmCliOptions cov_uvm_opts;
  std::optional<uint64_t> max_time;
  std::optional<std::filesystem::path> out_kdb;
  std::optional<std::filesystem::path> bundle_dir;
  bool json_mode = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-o") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "sv++ kdb-dump: missing argument for option '-o'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      out_kdb = ResolveCliPath(in.cli_cwd, argv[++i]);
      continue;
    }
    if (arg == "--bundle") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "sv++ kdb-dump: missing argument for option '--bundle'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      bundle_dir = ResolveCliPath(in.cli_cwd, argv[++i]);
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "-h" || arg == "--help") {
      fmt::print(
          "Usage: sv++ kdb-dump <file.sv>... [-o out.svkdb] [--top M] [--upf file.upf] "
          "[-uvm] [--bundle dir] [--json]\n");
      return 0;
    }
    svpp::Status cov_st = svpp::OkStatus();
    if (TryConsumeCovUvmOption(argc, argv, i, cov_uvm_opts, cov_st)) {
      if (!cov_st.has_value()) {
        fmt::print(stderr, "sv++ kdb-dump: {}\n", cov_st.error().Format());
        return static_cast<int>(cov_st.error().CliExitCode());
      }
      continue;
    }
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "sv++ kdb-dump: {}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "sv++ kdb-dump: unknown option '{}'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    in.files.push_back(ResolveCliPath(in.cli_cwd, arg));
  }

  if (in.files.empty()) {
    fmt::print(stderr, "sv++ kdb-dump: missing input SystemVerilog file(s)\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  if (out_kdb.has_value()) {
    out_kdb = ResolveCliPath(in.cli_cwd, out_kdb->string());
  }
  if (bundle_dir.has_value()) {
    bundle_dir = ResolveCliPath(in.cli_cwd, bundle_dir->string());
  }
  SyncParsedInputsToCovUvm(in, cov_uvm_opts);
  if (auto ust = PrepareUvmCompileInputs(argv[0], cov_uvm_opts, in.comp_opts, in.files);
      !ust.has_value()) {
    fmt::print(stderr, "sv++ kdb-dump: {}\n", ust.error().Format());
    return static_cast<int>(ust.error().CliExitCode());
  }

  sv::syntax::SourceManager sources;
  for (const auto& inc : in.comp_opts.include_dirs) {
    sources.AddIncludeDir(inc);
  }
  std::vector<uint32_t> fids;
  fids.reserve(in.files.size());
  for (const auto& f : in.files) {
    auto fid = sources.LoadFile(f);
    if (!fid.has_value()) {
      fmt::print(stderr, "sv++ kdb-dump: {}\n", fid.error().Format());
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    fids.push_back(*fid);
  }

  sv::DiagnosticBag diags(in.comp_opts.diag_filter);
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.initial_defines = in.comp_opts.defines;
  if (in.comp_opts.max_macro_depth > 0u) {
    pp_opts.max_macro_depth = in.comp_opts.max_macro_depth;
  }
  pp_opts.max_macro_expansions = in.comp_opts.max_macro_expansions;
  pp_opts.max_expanded_bytes = in.comp_opts.max_expanded_bytes;
  pp_opts.vcs_compat_ops = in.comp_opts.vcs_compat_ops;
  pp_opts.edition_policy = in.comp_opts.edition_policy;
  pp_opts.edition_policy.default_edition = in.comp_opts.lrm_edition;
  pp_opts.record_metadata = true;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sources, pp_opts);
  auto toks = pp.PreprocessFiles(fids);
  if (!toks.has_value()) {
    fmt::print(stderr, "sv++ kdb-dump: {}\n", toks.error().Format());
    return static_cast<int>(svpp::ExitCode::kCompile);
  }

  sv::syntax::FeatureFlags parse_features = in.comp_opts.features;
  parse_features.edition = in.comp_opts.lrm_edition;
  parse_features.edition_policy = pp_opts.edition_policy;
  auto unit = sv::syntax::ParseTokens(*toks, parse_features, &sources, &diags);
  if (!unit.has_value()) {
    fmt::print(stderr, "sv++ kdb-dump: {}\n", unit.error().Format());
    return static_cast<int>(svpp::ExitCode::kCompile);
  }

  sv::sema::ElaborateOptions elab_opts;
  elab_opts.top_module = in.comp_opts.top_module;
  elab_opts.top_modules = in.comp_opts.top_modules;
  elab_opts.param_overrides = in.comp_opts.param_overrides;
  elab_opts.vcs_compat = in.comp_opts.vcs_compat_ops;
  elab_opts.sources = &sources;
  elab_opts.diagnostics = &diags;
  auto design = sv::sema::Elaborate(*unit, elab_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "sv++ kdb-dump: {}\n", design.error().Format());
    return static_cast<int>(svpp::ExitCode::kCompile);
  }

  auto nl = sv::ir_rtl::LowerToNetlist(*design, {}, &diags);
  if (!nl.has_value()) {
    fmt::print(stderr, "sv++ kdb-dump: {}\n", nl.error().Format());
    return static_cast<int>(svpp::ExitCode::kCompile);
  }

  sv::kdb::KdbSnapshot snap;
  snap.producer = fmt::format("sv++ {}", kSvppVersion);
  snap.netlist = std::move(*nl);

  std::vector<sv::ir_power::LpViolation> lp_violations;
  if (in.upf_path.has_value()) {
    auto upf = sv::ir_power::ParseUpfFile(*in.upf_path);
    if (!upf.has_value()) {
      fmt::print(stderr, "sv++ kdb-dump: {}\n", upf.error().Format());
      return static_cast<int>(svpp::ExitCode::kCompile);
    }
    lp_violations = sv::ir_power::ValidatePowerIntent(*upf, &(*design), &snap.netlist);
    snap.power_intent = std::move(*upf);
  }

  if (out_kdb.has_value()) {
    auto st = sv::kdb::SaveKdbFile(snap, *out_kdb);
    if (!st.has_value()) {
      fmt::print(stderr, "sv++ kdb-dump: {}\n", st.error().Format());
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
  }

  std::optional<sv::kdb::InformalBundleResult> bundle_res;
  if (bundle_dir.has_value()) {
    auto bres = sv::kdb::EmitInformalBundle(snap, *bundle_dir);
    if (!bres.has_value()) {
      fmt::print(stderr, "sv++ kdb-dump: {}\n", bres.error().Format());
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    bundle_res = std::move(*bres);
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "top", snap.netlist.top_name.c_str());
    yyjson_mut_obj_add_uint(doc, root, "states", snap.netlist.states.size());
    yyjson_mut_obj_add_uint(doc, root, "ports", snap.netlist.ports.size());
    yyjson_mut_obj_add_uint(doc, root, "checks", snap.netlist.checks.size());
    yyjson_mut_obj_add_uint(doc, root, "lp_violations", lp_violations.size());
    yyjson_mut_obj_add_uint(doc, root, "inactive_ranges", toks->inactive_ranges.size());
    if (out_kdb.has_value()) {
      const std::string ks = out_kdb->string();
      yyjson_mut_obj_add_strcpy(doc, root, "kdb_path", ks.c_str());
    }
    if (bundle_res.has_value()) {
      const std::string ms = bundle_res->manifest_path.string();
      yyjson_mut_obj_add_strcpy(doc, root, "bundle_manifest", ms.c_str());
    }
    fmt::print("{}\n", WriteMut(doc));
  } else {
    fmt::print("sv++ kdb-dump: top={} ports={} states={} checks={} lp_violations={}\n",
               snap.netlist.top_name, snap.netlist.ports.size(), snap.netlist.states.size(),
               snap.netlist.checks.size(), lp_violations.size());
    for (const auto& v : lp_violations) {
      fmt::print("  [{}] {} ({})\n", v.rule_id, v.message, v.target.empty() ? v.domain : v.target);
    }
  }
  return 0;
}

int HandleReplayCexSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<std::filesystem::path> kdb_path;
  std::optional<std::filesystem::path> witness_path;
  std::optional<std::filesystem::path> vcd_path;
  std::optional<std::filesystem::path> emit_tb_path;
  bool json_mode = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    auto need_val = [&]() -> bool {
      if (i + 1 >= argc) {
        fmt::print(stderr, "sv++ replay-cex: missing argument for option '{}'\n", arg);
        return false;
      }
      return true;
    };
    if (arg == "--kdb") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      kdb_path = ResolveCliPath(in.cli_cwd, argv[++i]);
    } else if (arg == "--witness") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      witness_path = ResolveCliPath(in.cli_cwd, argv[++i]);
    } else if (arg == "--vcd") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      vcd_path = ResolveCliPath(in.cli_cwd, argv[++i]);
    } else if (arg == "--emit-tb") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      emit_tb_path = ResolveCliPath(in.cli_cwd, argv[++i]);
    } else if (arg == "--json") {
      json_mode = true;
    } else if (arg == "-h" || arg == "--help") {
      fmt::print(
          "Usage: sv++ replay-cex <dut.sv>... --kdb <design.svkdb> --witness <cex.btor2> "
          "[--vcd out.vcd] [--emit-tb tb.sv] [--json]\n");
      return 0;
    } else {
      svpp::Status st = svpp::OkStatus();
      if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
        if (!st.has_value()) {
          fmt::print(stderr, "sv++ replay-cex: {}\n", st.error().Format());
          return static_cast<int>(st.error().CliExitCode());
        }
        continue;
      }
      if (!arg.empty() && arg[0] == '-') {
        fmt::print(stderr, "sv++ replay-cex: unknown option '{}'\n", arg);
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      in.files.push_back(ResolveCliPath(in.cli_cwd, arg));
    }
  }

  if (in.files.empty() || !kdb_path.has_value() || !witness_path.has_value()) {
    fmt::print(stderr,
               "sv++ replay-cex: requires <dut.sv>..., --kdb <design.svkdb>, and --witness "
               "<cex.btor2>\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  kdb_path = ResolveCliPath(in.cli_cwd, kdb_path->string());
  witness_path = ResolveCliPath(in.cli_cwd, witness_path->string());
  if (vcd_path.has_value()) {
    vcd_path = ResolveCliPath(in.cli_cwd, vcd_path->string());
  }
  if (emit_tb_path.has_value()) {
    emit_tb_path = ResolveCliPath(in.cli_cwd, emit_tb_path->string());
  }

  auto snap = sv::kdb::LoadKdbFile(*kdb_path);
  if (!snap.has_value()) {
    fmt::print(stderr, "sv++ replay-cex: {}\n", snap.error().Format());
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  bool ok = false;
  const std::string witness_text = ReadAllText(*witness_path, ok);
  if (!ok) {
    fmt::print(stderr, "sv++ replay-cex: cannot read witness '{}'\n", witness_path->string());
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  auto trace = sv::kdb::ParseBtor2Witness(witness_text, snap->netlist);
  if (!trace.has_value()) {
    fmt::print(stderr, "sv++ replay-cex: {}\n", trace.error().Format());
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  auto tb_sv = sv::kdb::EmitReplayTestbench(*trace, snap->netlist);
  if (!tb_sv.has_value()) {
    fmt::print(stderr, "sv++ replay-cex: {}\n", tb_sv.error().Format());
    return static_cast<int>(svpp::ExitCode::kCompile);
  }

  // Write generated replay testbench (either to user-requested `--emit-tb` or a temp file).
  std::filesystem::path tb_file;
  bool cleanup_tb = false;
  if (emit_tb_path.has_value()) {
    tb_file = *emit_tb_path;
  } else {
    std::error_code ec;
    const auto tmp_dir = std::filesystem::temp_directory_path(ec);
    if (ec || tmp_dir.empty()) {
      fmt::print(stderr, "sv++ replay-cex: cannot resolve temp directory: {}\n", ec.message());
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    const auto ts = std::chrono::steady_clock::now().time_since_epoch().count();
    tb_file = tmp_dir / fmt::format("svpp_cex_replay_{}_{}.sv", snap->netlist.top_name, ts);
    cleanup_tb = true;
  }
  {
    std::ofstream ofs(tb_file, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      fmt::print(stderr, "sv++ replay-cex: failed to write replay testbench '{}'\n",
                 tb_file.string());
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    ofs.write(tb_sv->data(), static_cast<std::streamsize>(tb_sv->size()));
  }

  std::vector<std::filesystem::path> sim_files = in.files;
  sim_files.push_back(tb_file);

  svpp::frontend::CompileOptions copts = in.comp_opts;
  copts.top_module = fmt::format("tb_replay_{}", snap->netlist.top_name);
  auto design = svpp::frontend::CompileFiles(sim_files, copts);
  if (cleanup_tb) {
    std::error_code ec;
    std::filesystem::remove(tb_file, ec);
  }
  if (!design.has_value()) {
    fmt::print(stderr, "sv++ replay-cex: {}\n", design.error().Format());
    return static_cast<int>(svpp::ExitCode::kCompile);
  }

  // Declare WaveDb and recorder BEFORE kernel so kernel is destroyed first.
  svpp::wavedb::WaveDb wavedb;
  std::unique_ptr<svpp::wavedb::WaveDbRecorder> rec;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.plusargs = in.plusargs;
  ropts.xprop = in.xprop;
  ropts.initreg = in.initreg;
  if (in.cli_cwd.has_value()) {
    ropts.work_dir = *in.cli_cwd;
  }
  ApplyRuntimeLimits(in.limits, ropts);
  ApplyWaveDbLimit(in.limits, wavedb);
  svpp::sim::Kernel kernel(*design, ropts);
  if (vcd_path.has_value()) {
    rec = std::make_unique<svpp::wavedb::WaveDbRecorder>(wavedb, *design);
    rec->CaptureInitial(kernel.State());
    kernel.SetPhaseHook(rec.get());
  }

  auto run_res = kernel.Run();
  kernel.SetPhaseHook(nullptr);
  if (!run_res.has_value()) {
    fmt::print(stderr, "sv++ replay-cex: {}\n", run_res.error().Format());
    return static_cast<int>(svpp::ExitCode::kRuntime);
  }

  if (vcd_path.has_value()) {
    if (auto vst = wavedb.WriteVcd(*vcd_path); !vst.has_value()) {
      fmt::print(stderr, "sv++ replay-cex: {}\n", vst.error().Format());
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
  }

  if (json_mode) {
    yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "top", snap->netlist.top_name.c_str());
    yyjson_mut_obj_add_str(doc, root, "property_tag", trace->property_tag.c_str());
    yyjson_mut_obj_add_uint(doc, root, "cycles", trace->frames.size());
    yyjson_mut_obj_add_uint(doc, root, "end_time", run_res->end_time);
    yyjson_mut_obj_add_uint(doc, root, "assertions_failed", run_res->assertions_failed);
    if (vcd_path.has_value()) {
      const std::string vs = vcd_path->string();
      yyjson_mut_obj_add_strcpy(doc, root, "vcd_path", vs.c_str());
    }
    fmt::print("{}\n", WriteMut(doc));
  } else {
    fmt::print("{}", run_res->stdout_text);
    fmt::print("sv++ replay-cex: top={} property={} cycles={} end_time={} assertions_failed={}\n",
               snap->netlist.top_name, trace->property_tag, trace->frames.size(), run_res->end_time,
               run_res->assertions_failed);
  }
  return 0;
}

}  // namespace svpp::cli
