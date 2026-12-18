#include <fmt/format.h>
#include <yyjson.h>

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "cli_internal.hpp"
#include "svpp/ai/ollama.hpp"
#include "svpp/query/query.hpp"
#include "svpp/sim/ucis_db.hpp"
#ifdef SVPP_HAS_FC4SC
#include "svpp/fc4sc/fc4sc_collector.hpp"
#endif

namespace svpp::cli {

int HandleEvidenceSubcommand(std::string_view subcmd, int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<uint64_t> query_time;
  std::string signal_path;
  std::string glob_query = "*";
  uint64_t t_start = 0;
  std::optional<uint64_t> t_end;
  uint32_t max_depth = 6;
  size_t max_items = 64;
  size_t budget_bytes = svpp::wavedb::kDefaultBudgetBytes;
  bool fail_on_diff = false;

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
    if ((arg == "--time" || arg == "-t") && i + 1 < argc) {
      query_time = std::strtoull(argv[++i], nullptr, 10);
    } else if ((arg == "--signal" || arg == "-s") && i + 1 < argc) {
      signal_path = argv[++i];
    } else if ((arg == "--query" || arg == "-q") && i + 1 < argc) {
      glob_query = argv[++i];
    } else if (arg == "--start" && i + 1 < argc) {
      t_start = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--end" && i + 1 < argc) {
      t_end = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--max-depth" && i + 1 < argc) {
      max_depth = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if ((arg == "--max-signals" || arg == "--max-transitions" || arg == "--max-diffs") &&
               i + 1 < argc) {
      max_items = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--budget" && i + 1 < argc) {
      budget_bytes = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--fail-on-diff") {
      fail_on_diff = true;
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ {}'\n", arg, subcmd);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      in.files.emplace_back(arg);
    }
  }

  if (subcmd == "diff-traces") {
    if (in.files.size() < 2u) {
      fmt::print(stderr, "usage: sv++ diff-traces <lhs.vcd|lhs.sv> <rhs.vcd|rhs.sv> [options]\n");
      return static_cast<int>(svpp::ExitCode::kUsage);
    }
    auto lhs = LoadWaveDbFromPath(in.files[0], in.comp_opts, max_time, in.limits);
    if (!lhs.has_value()) {
      fmt::print(stderr, "{}\n", lhs.error().Format());
      return static_cast<int>(lhs.error().CliExitCode());
    }
    auto rhs = LoadWaveDbFromPath(in.files[1], in.comp_opts, max_time, in.limits);
    if (!rhs.has_value()) {
      fmt::print(stderr, "{}\n", rhs.error().Format());
      return static_cast<int>(rhs.error().CliExitCode());
    }
    const auto pkt = svpp::wavedb::WaveDb::DiffTraces(*lhs, *rhs, glob_query, max_items);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    if (fail_on_diff && pkt.first_divergence_time.has_value()) {
      return 1;
    }
    return 0;
  }

  if (in.files.empty()) {
    fmt::print(stderr, "error: 'sv++ {}' requires at least one input file\n", subcmd);
    return static_cast<int>(svpp::ExitCode::kUsage);
  }

  svpp::wavedb::WaveDb db;
  if (in.files.size() == 1u &&
      (in.files[0].extension() == ".vcd" || in.files[0].extension() == ".fst")) {
    auto loaded = svpp::wavedb::WaveDb::LoadAuto(in.files[0], WaveDbCapBytes(in.limits));
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    db = std::move(*loaded);
  } else {
    auto rec = CompileAndRecord(in, max_time);
    if (!rec.has_value()) {
      fmt::print(stderr, "{}\n", rec.error().Format());
      return static_cast<int>(rec.error().CliExitCode());
    }
    db = std::move(rec->wavedb);
  }

  const uint64_t t = query_time.value_or(db.MaxTime());
  if (subcmd == "inspect") {
    const auto pkt = db.InspectState(t, glob_query, max_items);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    return 0;
  }
  if (subcmd == "wave-window") {
    const auto pkt =
        db.QueryWaveWindow(glob_query, t_start, t_end.value_or(db.MaxTime()), max_items);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    return 0;
  }
  if (signal_path.empty()) {
    fmt::print(stderr, "error: 'sv++ {}' requires --signal <path>\n", subcmd);
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  if (subcmd == "cone") {
    const auto pkt = db.ActiveDriverCone(signal_path, t, max_depth);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    return 0;
  }
  const auto pkt = db.FindXOrigin(signal_path, t, max_depth);
  fmt::print("{}\n", pkt.ToJson(budget_bytes));
  return 0;
}

int HandleDiagnoseSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<uint64_t> query_time;
  std::string signal_path;
  std::string question;
  svpp::ai::OllamaEndpoint endpoint;
  svpp::ai::ModelRouter router;
  bool require_ollama = false;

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
    if ((arg == "--signal" || arg == "-s") && i + 1 < argc) {
      signal_path = argv[++i];
    } else if ((arg == "--time" || arg == "-t") && i + 1 < argc) {
      query_time = std::strtoull(argv[++i], nullptr, 10);
    } else if ((arg == "--question" || arg == "-q") && i + 1 < argc) {
      question = argv[++i];
    } else if (arg == "--ollama-host" && i + 1 < argc) {
      endpoint.host = argv[++i];
    } else if (arg == "--ollama-port" && i + 1 < argc) {
      endpoint.port = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--model" && i + 1 < argc) {
      router.fast_override = argv[++i];
      router.coder_override = router.fast_override;
    } else if (arg == "--require-ollama") {
      require_ollama = true;
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ diagnose'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      in.files.emplace_back(arg);
    }
  }

  if (in.files.empty()) {
    fmt::print(stderr, "usage: sv++ diagnose <file.sv> [--signal <path>] [--time <T>]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  auto rec = CompileAndRecord(in, max_time);
  if (!rec.has_value()) {
    fmt::print(stderr, "{}\n", rec.error().Format());
    return static_cast<int>(rec.error().CliExitCode());
  }

  const uint64_t t = query_time.value_or(rec->wavedb.MaxTime());
  svpp::wavedb::EvidencePacket pkt;
  if (!signal_path.empty()) {
    pkt = rec->wavedb.FindXOrigin(signal_path, t);
  } else {
    const svpp::query::TraceIndex idx(rec->wavedb);
    if (const auto xhit = idx.FindFirstX("*"); xhit.has_value()) {
      pkt = rec->wavedb.FindXOrigin(xhit->path, t);
    } else {
      pkt = rec->wavedb.InspectState(t, "*");
    }
  }

  svpp::ai::AiCompanion companion(endpoint, router);
  auto diag = companion.DiagnoseFromEvidence(pkt, question);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.diagnose/1");
  const std::string ev_json = pkt.ToJson();
  if (yyjson_doc* edoc = yyjson_read(ev_json.data(), ev_json.size(), 0); edoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "evidence",
                           yyjson_val_mut_copy(doc, yyjson_doc_get_root(edoc)));
    yyjson_doc_free(edoc);
  }
  if (diag.has_value()) {
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_strncpy(doc, root, "model", diag->selection.resolved.data(),
                               diag->selection.resolved.size());
    yyjson_mut_obj_add_strncpy(doc, root, "analysis", diag->analysis.data(), diag->analysis.size());
    fmt::print("{}\n", WriteMut(doc));
    return 0;
  }
  yyjson_mut_obj_add_str(doc, root, "status", "evidence_only");
  yyjson_mut_obj_add_strncpy(doc, root, "ollama_error", diag.error().message.data(),
                             diag.error().message.size());
  yyjson_mut_obj_add_strncpy(doc, root, "analysis", pkt.summary.data(), pkt.summary.size());
  fmt::print("{}\n", WriteMut(doc));
  return require_ollama ? 1 : 0;
}

int HandleCovMergeSubcommand(int argc, char** argv) {
  std::vector<std::string> inputs;
  std::string output;
  std::string exclude_path;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if ((arg == "-o" || arg == "--out") && i + 1 < argc) {
      output = argv[++i];
    } else if (arg == "--exclude" && i + 1 < argc) {
      exclude_path = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ cov-merge'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      inputs.emplace_back(arg);
    }
  }
  if (inputs.empty() || output.empty()) {
    fmt::print(stderr,
               "usage: sv++ cov-merge <in1.xml> [in2.xml ...] -o <out.xml> [--exclude <file>]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  std::optional<svpp::sim::ExclusionSet> excl;
  if (!exclude_path.empty()) {
    auto loaded = svpp::sim::LoadExclusionFile(exclude_path);
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    excl = std::move(*loaded);
  }
  if (excl.has_value()) {
    auto merged = svpp::sim::MergeUnifiedUcisFiles(inputs, output, &*excl);
    if (!merged.has_value()) {
      fmt::print(stderr, "{}\n", merged.error().Format());
      return static_cast<int>(merged.error().CliExitCode());
    }
    return 0;
  }
#ifdef SVPP_HAS_FC4SC
  auto st = svpp::fc4sc_adapter::MergeUcisCoverageFiles(inputs, output);
  if (!st.has_value()) {
    fmt::print(stderr, "{}\n", st.error().Format());
    return static_cast<int>(st.error().CliExitCode());
  }
  return 0;
#else
  auto merged = svpp::sim::MergeUnifiedUcisFiles(inputs, output);
  if (!merged.has_value()) {
    fmt::print(stderr, "{}\n", merged.error().Format());
    return static_cast<int>(merged.error().CliExitCode());
  }
  return 0;
#endif
}

int HandleCovReportSubcommand(int argc, char** argv) {
  std::vector<std::string> inputs;
  std::string exclude_path;
  bool json_out = false;
  bool rank_mode = false;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--json") {
      json_out = true;
    } else if (arg == "--rank") {
      rank_mode = true;
    } else if (arg == "--exclude" && i + 1 < argc) {
      exclude_path = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'sv++ cov-report'\n", arg);
      return static_cast<int>(svpp::ExitCode::kUsage);
    } else {
      inputs.emplace_back(arg);
    }
  }
  if (inputs.empty()) {
    fmt::print(stderr,
               "usage: sv++ cov-report <db.xml> [db2.xml ...] [--json] [--exclude <file>] "
               "[--rank]\n");
    return static_cast<int>(svpp::ExitCode::kUsage);
  }
  std::optional<svpp::sim::ExclusionSet> excl;
  if (!exclude_path.empty()) {
    auto loaded = svpp::sim::LoadExclusionFile(exclude_path);
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    excl = std::move(*loaded);
  }
  if (rank_mode) {
    auto ranked = svpp::sim::RankUcisFilesByCoverage(inputs, svpp::sim::RankingScope::kCombined,
                                                     excl.has_value() ? &*excl : nullptr);
    if (!ranked.has_value()) {
      fmt::print(stderr, "{}\n", ranked.error().Format());
      return static_cast<int>(ranked.error().CliExitCode());
    }
    if (json_out) {
      fmt::print("{}\n", svpp::sim::FormatRankingReportJson(*ranked));
    } else {
      fmt::print("{}", svpp::sim::FormatRankingReportText(*ranked));
    }
    return 0;
  }
  if (excl.has_value()) {
    auto db = svpp::sim::ReadUnifiedUcisXml(inputs[0]);
    if (!db.has_value()) {
      fmt::print(stderr, "{}\n", db.error().Format());
      return static_cast<int>(db.error().CliExitCode());
    }
    const auto audit = svpp::sim::ApplyExclusions(*db, *excl);
    if (json_out) {
      fmt::print("{}\n", svpp::sim::FormatExclusionAuditJson(audit));
    } else {
      fmt::print("{}", svpp::sim::FormatExclusionAuditText(audit));
    }
    return 0;
  }
#ifdef SVPP_HAS_FC4SC
  auto rep = svpp::fc4sc_adapter::ReadUcisCoverageReport(inputs[0]);
  if (!rep.has_value()) {
    fmt::print(stderr, "{}\n", rep.error().Format());
    return static_cast<int>(rep.error().CliExitCode());
  }
  if (json_out) {
    fmt::print("{}\n", svpp::fc4sc_adapter::FormatCoverageReportJson(*rep));
  } else {
    fmt::print("{}", svpp::fc4sc_adapter::FormatCoverageReportText(*rep));
  }
  return 0;
#else
  auto db = svpp::sim::ReadUnifiedUcisXml(inputs[0]);
  if (!db.has_value()) {
    fmt::print(stderr, "{}\n", db.error().Format());
    return static_cast<int>(db.error().CliExitCode());
  }
  if (json_out) {
    fmt::print("{}\n", svpp::sim::FormatCodeCoverageJson(db->code));
  } else {
    fmt::print("{}", svpp::sim::FormatCodeCoverageSummaryText(db->code));
  }
  return 0;
#endif
}

}  // namespace svpp::cli
