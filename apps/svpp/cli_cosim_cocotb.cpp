/// @file cli_cosim_cocotb.cpp
/// @brief `sv++ cosim` (lockstep co-simulation & XGuard) and `sv++ cocotb` (Python VPI bridge)
///        subcommand implementations (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/vpi/vpi.hpp"

namespace svpp::cli {

namespace {

class WaveDbRefAdapter final : public svpp::sc::ScModelAdapter {
 public:
  explicit WaveDbRefAdapter(const svpp::wavedb::WaveDb& ref_db) : ref_db_(ref_db) {}
  void WritePort(std::string_view /*sc_port*/, const svpp::Logic4& /*value*/) override {}
  void AdvanceTo(uint64_t target_time) override { cur_time_ = target_time; }
  std::optional<svpp::Logic4> ReadPort(std::string_view sc_port) const override {
    if (const auto tv = ref_db_.ValueAtPath(sc_port, cur_time_); tv.has_value()) {
      return tv->value;
    }
    return std::nullopt;
  }

 private:
  const svpp::wavedb::WaveDb& ref_db_;
  uint64_t cur_time_ = 0;
};

}  // namespace

int HandleCosimSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<std::filesystem::path> ref_path;
  bool strict_xguard = false;
  std::vector<svpp::sc::PortBinding> bindings;

  for (int i = 2; i < argc; ++i) {
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg == "--ref") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing argument for option '--ref'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      ref_path = argv[++i];
    } else if (arg == "--strict-xguard") {
      strict_xguard = true;
    } else if (arg == "--bind") {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing argument for option '--bind'\n");
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      // Format: sv_path[:sc_port[:in|out[:2state|4state]]]
      std::string_view spec(argv[++i]);
      std::vector<std::string> parts;
      size_t start = 0;
      while (start <= spec.size()) {
        const size_t colon = spec.find(':', start);
        if (colon == std::string_view::npos) {
          parts.emplace_back(spec.substr(start));
          break;
        }
        parts.emplace_back(spec.substr(start, colon - start));
        start = colon + 1;
      }
      if (!parts.empty() && !parts[0].empty()) {
        svpp::sc::PortBinding b;
        b.sv_path = parts[0];
        b.sc_port = (parts.size() > 1 && !parts[1].empty()) ? parts[1] : parts[0];
        b.sv_to_sc = (parts.size() > 2 && parts[2] == "in");
        b.sc_is_2state = (parts.size() <= 3 || parts[3] != "4state");
        bindings.push_back(std::move(b));
      }
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ cosim'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                                ? (*in.cli_cwd / arg)
                                : std::filesystem::path(arg));
    }
  }

  if (in.files.empty() && in.comp_opts.libmap_files.empty()) {
    fmt::print(stderr, "usage: sv++ cosim <dut.sv> [--ref <ref.sv|ref.vcd>] [--bind ...]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  auto design = svpp::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "{}\n", design.error().Format());
    return static_cast<int>(design.error().CliExitCode());
  }

  svpp::wavedb::WaveDb ref_db;
  if (ref_path.has_value()) {
    auto loaded = LoadWaveDbFromPath(*ref_path, in.comp_opts, max_time, in.limits);
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    ref_db = std::move(*loaded);
  }

  // Auto-bind common top signals when no explicit `--bind` flags are given.
  if (bindings.empty()) {
    for (const svpp::ir::SimSignal& s : design->signals) {
      if (!ref_path.has_value() || ref_db.FindSignal(s.full_path).has_value()) {
        bindings.push_back(svpp::sc::PortBinding{
            .sv_path = s.full_path,
            .sc_port = s.full_path,
            .width = s.width,
            .sv_to_sc = false,
            .sc_is_2state = true,
        });
      }
    }
  } else {
    for (auto& b : bindings) {
      if (const auto sid = design->FindSignal(b.sv_path); sid.has_value()) {
        b.width = design->signals[sid->Index()].width;
      }
    }
  }

  WaveDbRefAdapter adapter(ref_db);
  svpp::sc::CosimCoordinator coord(*design, adapter, std::move(bindings),
                                   strict_xguard ? svpp::sc::XGuardMode::kStrictError
                                                 : svpp::sc::XGuardMode::kWarnAndCoerceZero);
  ScopedSignalStopGuard sig_guard;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.xprop = in.xprop;
  ApplyRuntimeLimits(in.limits, ropts);
  ropts.stop_flag = sig_guard.StopFlag();
  auto rep = coord.Run(ropts);
  if (!rep.has_value()) {
    fmt::print(stderr, "{}\n", rep.error().Format());
    return static_cast<int>(rep.error().CliExitCode());
  }

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.cosim/1");
  yyjson_mut_obj_add_bool(doc, root, "equivalent", rep->equivalent);
  yyjson_mut_obj_add_uint(doc, root, "end_time", rep->end_time);
  yyjson_mut_obj_add_uint(doc, root, "x_violation_count", rep->x_violations.size());
  yyjson_mut_val* xarr = yyjson_mut_arr(doc);
  for (const auto& xv : rep->x_violations) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", xv.time);
    yyjson_mut_obj_add_strncpy(doc, o, "sv_signal", xv.sv_signal.data(), xv.sv_signal.size());
    yyjson_mut_obj_add_strncpy(doc, o, "sc_port", xv.sc_port.data(), xv.sc_port.size());
    yyjson_mut_obj_add_strncpy(doc, o, "sv_value", xv.sv_value.data(), xv.sv_value.size());
    yyjson_mut_arr_append(xarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "x_violations", xarr);
  const std::string diff_json = rep->diff_packet.ToJson();
  if (yyjson_doc* ddoc = yyjson_read(diff_json.data(), diff_json.size(), 0); ddoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "diff", yyjson_val_mut_copy(doc, yyjson_doc_get_root(ddoc)));
    yyjson_doc_free(ddoc);
  }
  fmt::print("{}\n", WriteMut(doc));
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    return 128 + sig;
  }
  return 0;
}

int HandleCocotbSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::string py_module;
  std::optional<std::filesystem::path> py_bin;
  std::optional<std::filesystem::path> py_path;
  std::optional<std::filesystem::path> vcd_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;

  for (int i = 2; i < argc; ++i) {
    svpp::Status st = svpp::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    auto need_val = [&]() -> bool {
      if (i + 1 >= argc) {
        fmt::print(stderr, "error: missing argument for option '{}'\n", arg);
        return false;
      }
      return true;
    };
    if (arg == "--module" || arg == "-m") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      py_module = argv[++i];
    } else if (arg == "--python") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      py_bin = argv[++i];
    } else if (arg == "--pythonpath") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      py_path = argv[++i];
    } else if (arg == "--vcd") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      vcd_path = argv[++i];
    } else if (arg == "--fst") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      fst_path = argv[++i];
    } else if (arg == "--fst-depth") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      auto d = ParseCliU32(arg, argv[++i]);
      if (!d.has_value()) {
        fmt::print(stderr, "{}\n", d.error().Format());
        return static_cast<int>(d.error().CliExitCode());
      }
      fst_filter.depth = *d;
    } else if (arg == "--fst-scope") {
      if (!need_val()) {
        return static_cast<int>(svpp::ExitCode::kUsage);
      }
      fst_filter.scope = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ cocotb'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      in.files.emplace_back(in.cli_cwd.has_value() && std::filesystem::path(arg).is_relative()
                                ? (*in.cli_cwd / arg)
                                : std::filesystem::path(arg));
    }
  }

  if (in.files.empty() || py_module.empty()) {
    fmt::print(stderr, "usage: sv++ cocotb <file.sv>... --module <py_mod> [--pythonpath <dir>]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  auto env = svpp::vpi::DiscoverCocotbEnv(py_bin);
  if (!env.has_value()) {
    fmt::print(stderr, "{}\n", env.error().Format());
    return static_cast<int>(env.error().CliExitCode());
  }
  auto design = svpp::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "{}\n", design.error().Format());
    return static_cast<int>(design.error().CliExitCode());
  }
  if (in.timescale_override.has_value()) {
    design->timescale = *in.timescale_override;
  }

  ScopedSignalStopGuard sig_guard;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.vcd_path = vcd_path;
  ropts.plusargs = in.plusargs;
  ropts.xprop = in.xprop;
  ApplyRuntimeLimits(in.limits, ropts);
  ropts.stop_flag = sig_guard.StopFlag();

  CliSimSession sess;
  CliSimBootstrapOptions bopts;
  bopts.sim_only = true;
  bopts.fst_path = fst_path;
  bopts.fst_filter = fst_filter;
  bopts.attach_fst_recorder = true;
  if (auto st = BootstrapCliSimSession(*design, in, ropts, bopts, sess); !st.has_value()) {
    fmt::print(stderr, "{}\n", st.error().Format());
    return static_cast<int>(st.error().CliExitCode());
  }

  std::vector<std::string> vlog_args;
  vlog_args.reserve(static_cast<size_t>(argc));
  for (int i = 0; i < argc; ++i) {
    vlog_args.emplace_back(argv[i]);
  }

  const char* res_env = std::getenv("COCOTB_RESULTS_FILE");
  const std::filesystem::path results_xml = (res_env != nullptr && res_env[0] != '\0')
                                                ? std::filesystem::path(res_env)
                                                : std::filesystem::path("results.xml");
  std::error_code ec;
  const auto pre_mtime = std::filesystem::exists(results_xml, ec)
                             ? std::optional(std::filesystem::last_write_time(results_xml, ec))
                             : std::nullopt;

  svpp::vpi::VpiSession vpi(*design, *sess.kernel);
  vpi.SetProductVersion(std::string(kSvppVersion));
  vpi.SetVlogArgs(std::move(vlog_args));
  for (const auto& vlib : in.vpi_libs) {
    if (auto st = vpi.LoadPlugin(vlib); !st.has_value()) {
      fmt::print(stderr, "{}\n", st.error().Format());
      return static_cast<int>(st.error().CliExitCode());
    }
  }
  if (auto st = vpi.LoadCocotb(*env, py_module, py_path); !st.has_value()) {
    fmt::print(stderr, "{}\n", st.error().Format());
    return static_cast<int>(st.error().CliExitCode());
  }
  auto res = vpi.Run();
  sess.kernel->SetPhaseHook(nullptr);
  if (fst_path.has_value()) {
    if (auto fst_st = sess.fst_writer.Close(); !fst_st.has_value()) {
      fmt::print(stderr, "{}\n", fst_st.error().Format());
      return static_cast<int>(fst_st.error().CliExitCode());
    }
  }
  if (!res.has_value()) {
    fmt::print(stderr, "{}\n", res.error().Format());
    return static_cast<int>(res.error().CliExitCode());
  }
  if (!res->stdout_text.empty()) {
    fmt::print("{}", res->stdout_text);
  }
  if (!vpi.VpiLog().empty()) {
    fmt::print("{}", vpi.VpiLog());
  }
  if (const int sig = sig_guard.ReceivedSignal(); sig != 0) {
    return 128 + sig;
  }
  if (std::filesystem::exists(results_xml, ec)) {
    const auto post_mtime = std::filesystem::last_write_time(results_xml, ec);
    if (!pre_mtime.has_value() || post_mtime != *pre_mtime) {
      std::ifstream xml_in(results_xml);
      std::string xml_text((std::istreambuf_iterator<char>(xml_in)),
                           std::istreambuf_iterator<char>());
      if (xml_text.find("<failure") != std::string::npos ||
          xml_text.find("<error") != std::string::npos) {
        return static_cast<int>(svpp::ExitCode::kRuntime);
      }
    }
  }
  return 0;
}

}  // namespace svpp::cli
