/// @file tcl_commands_wave.cpp
/// @brief Waveform database/probe, checkpoint, coverage, low-power, SDF, and plusarg
///        `::svpp::*` Tcl commands.

#include <fmt/format.h>

#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "svpp/sim/cov_port.hpp"
#include "svpp/sim/lp_port.hpp"
#include "tcl_internal.hpp"

namespace svpp::tcl::detail {

bool ParseU64Strict(std::string_view raw, uint64_t& out) {
  if (raw.find('\0') != std::string_view::npos) {
    return false;
  }
  const std::string_view s = base::TrimAscii(raw);
  if (s.empty() || std::isdigit(static_cast<unsigned char>(s.front())) == 0) {
    return false;
  }
  uint64_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val, 10);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return false;
  }
  out = val;
  return true;
}

bool ParseI64Strict(std::string_view raw, int64_t& out) {
  if (raw.find('\0') != std::string_view::npos) {
    return false;
  }
  const std::string_view s = base::TrimAscii(raw);
  if (s.empty() || s.front() == '+') {
    return false;
  }
  if (s.front() == '-') {
    if (s.size() < 2u || std::isdigit(static_cast<unsigned char>(s[1])) == 0) {
      return false;
    }
  } else if (std::isdigit(static_cast<unsigned char>(s.front())) == 0) {
    return false;
  }
  int64_t val = 0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val, 10);
  if (ec != std::errc{} || ptr != s.data() + s.size()) {
    return false;
  }
  out = val;
  return true;
}

bool ParseU32Strict(std::string_view raw, uint32_t& out) {
  uint64_t v = 0;
  if (!ParseU64Strict(raw, v) || v > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  out = static_cast<uint32_t>(v);
  return true;
}

bool ParseDoubleStrict(std::string_view raw, double& out) {
  if (raw.find('\0') != std::string_view::npos) {
    return false;
  }
  const std::string_view s = base::TrimAscii(raw);
  if (s.empty() || s.front() == '+') {
    return false;
  }
  double val = 0.0;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), val);
  if (ec != std::errc{} || ptr != s.data() + s.size() || !std::isfinite(val)) {
    return false;
  }
  out = val;
  return true;
}

Result<uint64_t> ParseTimeTokens(const std::vector<std::string_view>& args, size_t& idx,
                                 ir::TimescaleInfo ts) {
  if (idx >= args.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "missing simulation time argument"));
  }
  const std::string_view first = args[idx];
  if (first.find('\0') != std::string_view::npos) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "simulation time contains embedded NUL"));
  }
  auto is_time_unit = [](std::string_view tok) -> bool {
    const std::string low = base::ToLowerAscii(base::TrimAscii(tok));
    return low == "fs" || low == "ps" || low == "ns" || low == "us" || low == "ms" || low == "s";
  };
  if (idx + 1u < args.size() && is_time_unit(args[idx + 1u])) {
    std::string combined(first);
    combined.push_back(' ');
    combined.append(args[idx + 1u]);
    auto parsed = control::ParseSimTimeTicks(combined, ts);
    if (!parsed.has_value()) {
      return std::unexpected(parsed.error());
    }
    idx += 2u;
    return *parsed;
  }
  auto parsed = control::ParseSimTimeTicks(first, ts);
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }
  idx += 1u;
  return *parsed;
}

namespace {

std::string_view SupplyStateCodeName(int code) noexcept {
  switch (code) {
    case 0:
      return "OFF";
    case 1:
      return "UNDETERMINED";
    case 2:
      return "PARTIAL_ON";
    case 3:
      return "FULL_ON";
    default:
      return "UNKNOWN";
  }
}

std::string FormatCoverageReportText(const sim::CoverageReport& report) {
  std::ostringstream oss;
  oss << fmt::format("total_coverage={:.2f}% covergroups={}", report.total_coverage_pct,
                     report.covergroups.size());
  for (const auto& cg : report.covergroups) {
    oss << fmt::format("\n  {}::{} inst={:.2f}% type={:.2f}%", cg.type_name, cg.inst_name,
                       cg.inst_coverage_pct, cg.type_coverage_pct);
  }
  return oss.str();
}

std::string FormatPowerSummaryText(const sim::PowerSummaryReport& report) {
  std::ostringstream oss;
  oss << fmt::format("enabled={} domains={} psts={} events={}", report.enabled ? "1" : "0",
                     report.domains.size(), report.psts.size(), report.events.size());
  for (const auto& dom : report.domains) {
    oss << fmt::format("\n  domain {} simstate={} iso={} ret={} collapses={}", dom.name,
                       dom.simstate, dom.iso_asserted ? "1" : "0", dom.retention_valid ? "1" : "0",
                       dom.collapse_count);
  }
  return oss.str();
}

}  // namespace

void RegisterWaveAndSubsystemCommands(EngineState& state) {
  Tcl_Interp* interp = state.guard.interp;

  // ::svpp::database -open|-close|-flush|-list ...
  RegisterObjCommand(
      interp, "::svpp::database",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        if (args.size() == 1u ||
            (args.size() == 2u && (args[1] == "-list" || args[1] == "-show"))) {
          std::vector<std::string> out;
          for (const auto& db : state.ctrl.Dumps().ListDatabases()) {
            out.push_back(fmt::format("{} ({}, {}, {})", db.name,
                                      control::DumpFormatName(db.format), db.path.string(),
                                      db.enabled ? "on" : "off"));
          }
          SetResultList(ip, out);
          return TCL_OK;
        }
        if (args[1] == "-open") {
          std::string name;
          std::string raw_path;
          control::DumpFormat fmt = control::DumpFormat::kFst;
          bool fmt_explicit = false;
          bool make_default = false;
          uint64_t limit_bytes = 0u;
          for (size_t i = 2u; i < args.size(); ++i) {
            const std::string_view tok = args[i];
            if (tok == "-fst" || tok == "-shm") {
              fmt = control::DumpFormat::kFst;
              fmt_explicit = true;
            } else if (tok == "-vcd") {
              fmt = control::DumpFormat::kVcd;
              fmt_explicit = true;
            } else if (tok == "-into" || tok == "-file") {
              if (i + 1u >= args.size()) {
                return ReturnTclErrorMsg(
                    ip, fmt::format("database -open: {} requires a file path", tok));
              }
              raw_path = std::string(args[++i]);
            } else if (tok == "-default") {
              make_default = true;
            } else if (tok == "-limit") {
              if (i + 1u >= args.size()) {
                return ReturnTclErrorMsg(ip, "database -open: -limit requires a byte count");
              }
              if (!ParseU64Strict(args[++i], limit_bytes)) {
                return ReturnTclErrorMsg(ip, "database -open: invalid -limit");
              }
            } else if (!tok.starts_with('-') && name.empty()) {
              name = std::string(tok);
            } else {
              return ReturnTclErrorMsg(ip, fmt::format("database -open: unknown option '{}'", tok));
            }
          }
          const std::string_view effective_path =
              raw_path.empty() ? std::string_view(name) : std::string_view(raw_path);
          auto checked = CheckSafeFileIo(state, "database -open", effective_path);
          if (!checked.has_value()) {
            return ReturnTclError(ip, checked.error());
          }
          if (!fmt_explicit && base::ToLowerAscii(checked->extension().string()) == ".vcd") {
            fmt = control::DumpFormat::kVcd;
          }
          auto opened =
              state.ctrl.Dumps().OpenDatabase(name, *checked, fmt, make_default, limit_bytes);
          if (!opened.has_value()) {
            return ReturnTclError(ip, opened.error());
          }
          SetResultStr(ip, *opened);
          return TCL_OK;
        }
        if (args[1] == "-close") {
          if (args.size() > 3u) {
            return ReturnTclErrorMsg(ip, "usage: database -close [db|-all]");
          }
          const std::string_view db = args.size() == 3u ? args[2] : "";
          auto st = (db == "-all" || db == "*") ? state.ctrl.Dumps().CloseAll()
                                                : state.ctrl.Dumps().CloseDatabase(db);
          if (!st.has_value()) {
            return ReturnTclError(ip, st.error());
          }
          return TCL_OK;
        }
        if (args[1] == "-flush") {
          if (args.size() > 3u) {
            return ReturnTclErrorMsg(ip, "usage: database -flush [db|-all]");
          }
          std::string_view db = args.size() == 3u ? args[2] : "";
          if (db == "-all") {
            db = "*";
          }
          if (auto st = state.ctrl.Dumps().FlushDatabase(db); !st.has_value()) {
            return ReturnTclError(ip, st.error());
          }
          return TCL_OK;
        }
        return ReturnTclErrorMsg(ip, fmt::format("database: unknown subcommand '{}'", args[1]));
      });

  // ::svpp::probe -create|-disable|-enable ...
  RegisterObjCommand(
      interp, "::svpp::probe",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        if (args.size() < 2u) {
          return ReturnTclErrorMsg(ip, "usage: probe -create|-disable|-enable <target>");
        }
        if (args[1] == "-disable" || args[1] == "-enable") {
          const bool en = (args[1] == "-enable");
          std::string_view db;
          bool has_db = false;
          for (size_t i = 2u; i < args.size(); ++i) {
            const std::string_view tok = args[i];
            if (tok == "-all") {
              db = "*";
              has_db = true;
            } else if (tok == "-database" || tok == "-db") {
              if (i + 1u >= args.size()) {
                return ReturnTclErrorMsg(
                    ip, fmt::format("probe {}: {} requires a database name", args[1], tok));
              }
              db = args[++i];
              has_db = true;
            } else if (!tok.starts_with('-')) {
              if (has_db) {
                return ReturnTclErrorMsg(
                    ip, fmt::format("probe {}: unexpected extra argument '{}'", args[1], tok));
              }
              db = tok;
              has_db = true;
            } else {
              return ReturnTclErrorMsg(ip,
                                       fmt::format("probe {}: unknown option '{}'", args[1], tok));
            }
          }
          if (auto st = state.ctrl.Dumps().SetEnabled(db, en, state.ctrl.Kernel().CurrentTime(),
                                                      &state.ctrl.Kernel().State());
              !st.has_value()) {
            return ReturnTclError(ip, st.error());
          }
          return TCL_OK;
        }
        if (args[1] == "-create" || args[1] == "-add") {
          std::string db_name;
          uint32_t depth = 0u;
          bool memories = false;
          std::vector<std::string> targets;
          for (size_t i = 2u; i < args.size(); ++i) {
            const std::string_view tok = args[i];
            if (tok == "-database" || tok == "-db") {
              if (i + 1u >= args.size()) {
                return ReturnTclErrorMsg(ip,
                                         fmt::format("probe: {} requires a database name", tok));
              }
              db_name = std::string(args[++i]);
            } else if (tok == "-depth") {
              if (i + 1u >= args.size()) {
                return ReturnTclErrorMsg(ip, "probe: -depth requires a value");
              }
              const std::string_view dv = args[++i];
              if (dv == "all" || dv == "to_cells") {
                depth = 0u;
              } else if (!ParseU32Strict(dv, depth)) {
                return ReturnTclErrorMsg(ip, "probe: invalid -depth");
              }
            } else if (tok == "-memories" || tok == "-aggregates") {
              memories = true;
            } else if (tok == "-all" || tok == "-ports" || tok == "-variables" || tok == "-shm") {
              continue;
            } else if (!tok.starts_with('-')) {
              targets.push_back(state.ctrl.ResolvePath(tok));
            } else {
              return ReturnTclErrorMsg(ip, fmt::format("probe: unknown option '{}'", tok));
            }
          }
          if (targets.empty()) {
            targets.emplace_back("");
          }
          for (const std::string& t : targets) {
            if (auto st = state.ctrl.Dumps().AddProbe(db_name, t, depth, memories);
                !st.has_value()) {
              return ReturnTclError(ip, st.error());
            }
          }
          return TCL_OK;
        }
        return ReturnTclErrorMsg(ip, fmt::format("probe: unknown subcommand '{}'", args[1]));
      });

  // ::svpp::save / ::svpp::restore (routed through `SimController` for policy + state sync)
  RegisterObjCommand(interp, "::svpp::save",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 2u) {
                         return ReturnTclErrorMsg(ip, "usage: save <checkpoint_path>");
                       }
                       auto checked = CheckSafeFileIo(state, "save", args[1]);
                       if (!checked.has_value()) {
                         return ReturnTclError(ip, checked.error());
                       }
                       if (auto st = state.ctrl.SaveCheckpoint(*checked); !st.has_value()) {
                         return ReturnTclError(ip, st.error());
                       }
                       return TCL_OK;
                     });
  RegisterObjCommand(interp, "::svpp::restore",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 2u) {
                         return ReturnTclErrorMsg(ip, "usage: restore <checkpoint_path>");
                       }
                       auto checked = CheckSafeFileIo(state, "restore", args[1]);
                       if (!checked.has_value()) {
                         return ReturnTclError(ip, checked.error());
                       }
                       if (auto st = state.ctrl.RestoreCheckpoint(*checked); !st.has_value()) {
                         return ReturnTclError(ip, st.error());
                       }
                       return TCL_OK;
                     });

  // ::svpp::coverage -save|-dump <xml> | -report
  RegisterObjCommand(
      interp, "::svpp::coverage",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        auto* cov = state.ctrl.Kernel().GetCoverageCollector();
        if (cov == nullptr) {
          return ReturnTclErrorMsg(ip, "coverage collector is not enabled in this session");
        }
        if (args.size() == 1u || (args.size() == 2u && args[1] == "-report")) {
          SetResultStr(ip, FormatCoverageReportText(cov->BuildReport()));
          return TCL_OK;
        }
        if (args[1] == "-save" || args[1] == "-dump") {
          if (args.size() != 3u) {
            return ReturnTclErrorMsg(ip, "usage: coverage -save <xml_path>");
          }
          auto checked = CheckSafeFileIo(state, "coverage -save", args[2]);
          if (!checked.has_value()) {
            return ReturnTclError(ip, checked.error());
          }
          if (auto st = cov->SaveUcis(checked->string()); !st.has_value()) {
            return ReturnTclError(ip, st.error());
          }
          return TCL_OK;
        }
        return ReturnTclErrorMsg(ip, fmt::format("coverage: unknown option '{}'", args[1]));
      });

  // ::svpp::power -on <net> [v] | -off <net> | -state <net> | -report
  RegisterObjCommand(
      interp, "::svpp::power",
      [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
        auto* lp = state.ctrl.Kernel().GetPowerIntentEngine();
        if (lp == nullptr) {
          return ReturnTclErrorMsg(ip, "low-power engine is not enabled in this session");
        }
        if (args.size() == 1u || (args.size() == 2u && args[1] == "-report")) {
          SetResultStr(ip, FormatPowerSummaryText(lp->Summary()));
          return TCL_OK;
        }
        if (args[1] == "-on") {
          if (state.ctrl.Policy().read_only) {
            return ReturnTclErrorMsg(ip, "power -on denied in read-only control mode");
          }
          if (args.size() != 3u && args.size() != 4u) {
            return ReturnTclErrorMsg(ip, "usage: power -on <net> [voltage]");
          }
          double volts = 1.0;
          if (args.size() == 4u && (!ParseDoubleStrict(args[3], volts) || volts < 0.0)) {
            return ReturnTclErrorMsg(ip, "power -on: invalid voltage (must be finite and >= 0)");
          }
          const bool ok = lp->SupplyOn(args[2], volts);
          SetResultStr(ip, ok ? "1" : "0");
          return TCL_OK;
        }
        if (args[1] == "-off") {
          if (state.ctrl.Policy().read_only) {
            return ReturnTclErrorMsg(ip, "power -off denied in read-only control mode");
          }
          if (args.size() != 3u) {
            return ReturnTclErrorMsg(ip, "usage: power -off <net>");
          }
          const bool ok = lp->SupplyOff(args[2]);
          SetResultStr(ip, ok ? "1" : "0");
          return TCL_OK;
        }
        if (args[1] == "-state") {
          if (args.size() != 3u) {
            return ReturnTclErrorMsg(ip, "usage: power -state <net>");
          }
          SetResultStr(ip, SupplyStateCodeName(lp->GetSupplyState(args[2])));
          return TCL_OK;
        }
        return ReturnTclErrorMsg(ip, fmt::format("power: unknown option '{}'", args[1]));
      });

  // ::svpp::sdf <file.sdf>
  RegisterObjCommand(interp, "::svpp::sdf",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 2u) {
                         return ReturnTclErrorMsg(ip, "usage: sdf_annotate <file.sdf>");
                       }
                       if (state.ctrl.Policy().read_only) {
                         return ReturnTclErrorMsg(ip, "sdf denied in read-only control mode");
                       }
                       auto checked = CheckSafeFileIo(state, "sdf", args[1]);
                       if (!checked.has_value()) {
                         return ReturnTclError(ip, checked.error());
                       }
                       if (auto st = state.ctrl.Kernel().AnnotateSdfFile(checked->string());
                           !st.has_value()) {
                         return ReturnTclError(ip, st.error());
                       }
                       return TCL_OK;
                     });

  // ::svpp::plusargs <prefix>
  RegisterObjCommand(interp, "::svpp::plusargs",
                     [&state](Tcl_Interp* ip, const std::vector<std::string_view>& args) -> int {
                       if (args.size() != 2u) {
                         return ReturnTclErrorMsg(ip, "usage: plusargs <prefix>");
                       }
                       SetResultStr(ip, state.ctrl.Kernel().TestPlusarg(args[1]) ? "1" : "0");
                       return TCL_OK;
                     });
}

}  // namespace svpp::tcl::detail
