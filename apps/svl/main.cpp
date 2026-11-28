// =============================================================================
// apps/svl/main.cpp — Unified Pure-C++23 `svl` Command-Line Interface
// =============================================================================
//
// Default mode is headless CLI simulation (`svl design.sv [options]`).
// Passing `-gui` or `--gui` launches the SVL Studio GUI host (`SVL.app` on
// macOS, `svl-studio` on Linux).
//
// Exit codes (stable contract):
//   0 = success
//   1 = runtime simulation error / `$fatal`
//   2 = invalid CLI usage / unknown option
//   3 = compile / elaboration error
//   4 = unsupported LRM construct (e.g. `rand` / `covergroup`)
//   5 = reached `--max-time` with `--strict-time-limit`
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svl/base/error.hpp"
#include "svl/frontend/lower.hpp"
#include "svl/mcp/server.hpp"
#include "svl/sim/kernel.hpp"

namespace {

void PrintHelp() {
  fmt::print(
      "svl 0.5.0 (pure C++23 IEEE 1800-2023 SystemVerilog simulator)\n"
      "\n"
      "Usage:\n"
      "  svl [options] <file.sv>...\n"
      "  svl mcp [--ui-bridge-dir <dir>]\n"
      "  svl -gui [file.sv]\n"
      "\n"
      "Options:\n"
      "  --top <module>          Select explicit top module\n"
      "  -I <dir>, +incdir+<dir> Add include search directory\n"
      "  -D <K[=V]>, +define+... Define preprocessor macro\n"
      "  -G <NAME=VAL>           Override top-level parameter\n"
      "  --backend scalar|parallel  Execution backend (default: scalar)\n"
      "  --threads <N>           Worker threads for parallel backend (default: 4)\n"
      "  --max-time <T>          Stop simulation at time T\n"
      "  --strict-time-limit     Exit with code 5 if --max-time is reached\n"
      "  --vcd <path>            Write IEEE 1364 VCD waveform to <path>\n"
      "  --json                  Emit structured JSON result (`svl.run/1`)\n"
      "  -gui, --gui             Launch SVL Studio GUI workbench\n"
      "  -V, --version           Print version and exit\n"
      "  -h, --help              Print this help and exit\n");
}

std::string FormatRunJson(const svl::sim::RunResult& res, std::string_view backend_name) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svl.run/1");
  yyjson_mut_obj_add_str(doc, root, "status", "ok");
  yyjson_mut_obj_add_strncpy(doc, root, "backend", backend_name.data(), backend_name.size());
  yyjson_mut_obj_add_uint(doc, root, "end_time", res.end_time);
  yyjson_mut_obj_add_uint(doc, root, "delta_count", res.delta_count);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", res.wall_us);
  yyjson_mut_obj_add_bool(doc, root, "finished", res.finished_by_system_task);
  yyjson_mut_obj_add_bool(doc, root, "hit_time_limit", res.hit_time_limit);
  yyjson_mut_obj_add_strncpy(doc, root, "stdout", res.stdout_text.data(), res.stdout_text.size());

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string FormatErrorJson(const svl::Error& err) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svl.error/1");
  const std::string_view code = svl::ErrorCodeName(err.code);
  yyjson_mut_obj_add_strncpy(doc, root, "code", code.data(), code.size());
  yyjson_mut_obj_add_strncpy(doc, root, "message", err.message.data(), err.message.size());

  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

void ParseKeyValue(std::string_view kv, std::unordered_map<std::string, std::string>& out) {
  const size_t eq = kv.find('=');
  if (eq == std::string_view::npos) {
    out.insert_or_assign(std::string(kv), "1");
  } else {
    out.insert_or_assign(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1)));
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2 && std::string_view(argv[1]) == "mcp") {
    std::optional<std::filesystem::path> bridge_dir;
    if (const char* env = std::getenv("SVL_UI_BRIDGE_DIR"); env != nullptr && env[0] != '\0') {
      bridge_dir = std::filesystem::path(env);
    }
    for (int i = 2; i < argc; ++i) {
      if (std::string_view(argv[i]) == "--ui-bridge-dir" && i + 1 < argc) {
        bridge_dir = std::filesystem::path(argv[++i]);
      }
    }
    svl::mcp::McpServer server(std::move(bridge_dir));
    return server.RunStdio(std::cin, std::cout);
  }

  svl::frontend::CompileOptions comp_opts;
  svl::sim::RunOptions run_opts;
  std::vector<std::filesystem::path> files;
  bool json_mode = false;
  bool launch_gui = false;
  std::string backend_name = "scalar";

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      PrintHelp();
      return 0;
    }
    if (arg == "-V" || arg == "--version") {
      fmt::print("svl 0.5.0 (C++23)\n");
      return 0;
    }
    if (arg == "-gui" || arg == "--gui") {
      launch_gui = true;
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "--strict-time-limit") {
      run_opts.strict_time_limit = true;
      continue;
    }
    if (arg == "--top" && i + 1 < argc) {
      comp_opts.top_module = argv[++i];
      continue;
    }
    if (arg == "-I" && i + 1 < argc) {
      comp_opts.include_dirs.emplace_back(argv[++i]);
      continue;
    }
    if (arg.starts_with("+incdir+")) {
      comp_opts.include_dirs.emplace_back(arg.substr(8));
      continue;
    }
    if (arg == "-D" && i + 1 < argc) {
      ParseKeyValue(argv[++i], comp_opts.defines);
      continue;
    }
    if (arg.starts_with("-D") && arg.size() > 2) {
      ParseKeyValue(arg.substr(2), comp_opts.defines);
      continue;
    }
    if (arg.starts_with("+define+")) {
      ParseKeyValue(arg.substr(8), comp_opts.defines);
      continue;
    }
    if (arg == "-G" && i + 1 < argc) {
      ParseKeyValue(argv[++i], comp_opts.param_overrides);
      continue;
    }
    if (arg == "--backend" && i + 1 < argc) {
      backend_name = argv[++i];
      if (backend_name == "scalar") {
        run_opts.backend = svl::sim::BackendKind::kCpuScalar;
      } else if (backend_name == "parallel") {
        run_opts.backend = svl::sim::BackendKind::kCpuParallel;
      } else {
        fmt::print(stderr, "error: unknown backend '{}' (expected scalar or parallel)\n",
                   backend_name);
        return static_cast<int>(svl::ExitCode::kUsage);
      }
      continue;
    }
    if (arg == "--threads" && i + 1 < argc) {
      run_opts.threads = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
      continue;
    }
    if (arg == "--max-time" && i + 1 < argc) {
      run_opts.max_time = std::strtoull(argv[++i], nullptr, 10);
      continue;
    }
    if (arg == "--vcd" && i + 1 < argc) {
      run_opts.vcd_path = argv[++i];
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    }
    files.emplace_back(arg);
  }

  if (launch_gui) {
    // Prefer sibling `svl-studio` binary built alongside `svl` (cross-platform macOS + Linux).
    std::error_code ec;
    const auto self_dir = std::filesystem::canonical(argv[0], ec).parent_path();
    const auto sibling_studio = self_dir.parent_path() / "svl-studio" / "host" / "svl-studio";
    const auto same_dir_studio = self_dir / "svl-studio";
    std::string extra;
    for (const auto& f : files) {
      extra += " \"" + f.string() + "\"";
    }
    if (std::filesystem::exists(same_dir_studio, ec)) {
      return std::system(("\"" + same_dir_studio.string() + "\"" + extra).c_str()) == 0 ? 0 : 1;
    }
    if (std::filesystem::exists(sibling_studio, ec)) {
      return std::system(("\"" + sibling_studio.string() + "\"" + extra).c_str()) == 0 ? 0 : 1;
    }
#ifdef __APPLE__
    if (std::filesystem::exists("/Applications/SVL.app", ec)) {
      return std::system("open -a /Applications/SVL.app") == 0 ? 0 : 1;
    }
#endif
    fmt::print(stderr, "error: svl-studio GUI host binary not found\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }

  if (files.empty()) {
    PrintHelp();
    return static_cast<int>(svl::ExitCode::kUsage);
  }

  auto design = svl::frontend::CompileFiles(files, comp_opts);
  if (!design.has_value()) {
    if (json_mode) {
      fmt::print("{}\n", FormatErrorJson(design.error()));
    } else {
      fmt::print(stderr, "{}\n", design.error().Format());
    }
    return static_cast<int>(design.error().CliExitCode());
  }

  svl::sim::Kernel kernel(*design, run_opts);
  auto res = kernel.Run();
  if (!res.has_value()) {
    if (json_mode) {
      fmt::print("{}\n", FormatErrorJson(res.error()));
    } else {
      fmt::print(stderr, "{}\n", res.error().Format());
    }
    return static_cast<int>(res.error().CliExitCode());
  }

  if (json_mode) {
    fmt::print("{}\n", FormatRunJson(*res, backend_name));
  } else {
    fmt::print("{}", res->stdout_text);
  }
  return static_cast<int>(svl::ExitCode::kOk);
}
