// =============================================================================
// svpp/ir/gls_timing.hpp — IEEE 1800-2023 §29-§31 & IEEE 1497-2001 GLS Timing IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Format-neutral, immutable IR structures for Gate-Level Simulation (GLS)
// timing, shared cleanly across `svpp_frontend` and `svpp_sim` without violating
// the acyclic library DAG (`svpp_base -> svpp_ir -> {svpp_frontend, svpp_sim}`):
//
//   1. IEEE 1800-2023 §29 User-Defined Primitives (`UdpDefIR`, `UdpInstanceIR`)
//      supporting both combinational and sequential tables with full edge and
//      notifier wildcard matching (`*`, `?`, `r`, `f`, `p`, `n`, `(ab)`, `-`).
//   2. IEEE 1800-2023 §30 Module Path Delays & Pulse Filtering (`SpecifyPathIR`)
//      including `PATHPULSE$` reject/error limits and `on-detect` vs `on-event`.
//   3. IEEE 1800-2023 §31 System Timing Checks (`TimingCheckIR`) covering all
//      10 checks (`$setup`, `$hold`, `$setuphold`, `$recovery`, `$removal`,
//      `$recrem`, `$width`, `$period`, `$skew`, `$nochange`), notifier registers,
//      and §31.9 negative timing limit delayed signals.
//   4. IEEE 1497-2001 SDF AST (`SdfFile`, `SdfCell`, `SdfDelayEntry`,
//      `SdfTimingCheckEntry`), structured annotation diagnostics
//      (`SdfDiagnostic`), and per-instance timing waiver rules (`TfileRule`).
// =============================================================================

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"

namespace svpp::ir {

/// IEEE 1800-2023 §11.11 / IEEE 1497-2001 §5.3 min:typ:max corner selector.
enum class MtmCorner : uint8_t {
  kMin = 0,
  kTyp = 1,
  kMax = 2,
};

/// Signed min:typ:max timing value triplet (units in module timescale or SDF timescale).
struct DelayTriplet {
  std::optional<double> min_val;
  std::optional<double> typ_val;
  std::optional<double> max_val;

  [[nodiscard]] bool HasAny() const noexcept {
    return min_val.has_value() || typ_val.has_value() || max_val.has_value();
  }

  [[nodiscard]] static DelayTriplet Single(double v) noexcept {
    return DelayTriplet{.min_val = v, .typ_val = v, .max_val = v};
  }

  /// Selects corner value with IEEE 1497-2001 fallback when a triplet slot is omitted.
  [[nodiscard]] double Select(MtmCorner corner) const noexcept {
    switch (corner) {
      case MtmCorner::kMin:
        if (min_val.has_value()) {
          return *min_val;
        }
        if (typ_val.has_value()) {
          return *typ_val;
        }
        return max_val.value_or(0.0);
      case MtmCorner::kTyp:
        if (typ_val.has_value()) {
          return *typ_val;
        }
        if (min_val.has_value() && max_val.has_value()) {
          return 0.5 * (*min_val + *max_val);
        }
        if (min_val.has_value()) {
          return *min_val;
        }
        return max_val.value_or(0.0);
      case MtmCorner::kMax:
        if (max_val.has_value()) {
          return *max_val;
        }
        if (typ_val.has_value()) {
          return *typ_val;
        }
        return min_val.value_or(0.0);
    }
    return 0.0;
  }
};

/// IEEE 1800-2023 §30.5 & IEEE 1497-2001 §5.3 1/2/3/6/12-transition delay tuple.
struct DelayTuple {
  std::vector<DelayTriplet> values;

  [[nodiscard]] bool Empty() const noexcept { return values.empty(); }

  /// Selects effective transition delay `(from -> to)` at `corner` per IEEE 1800 Table 30-2.
  [[nodiscard]] double SelectTransition(Bit4 from, Bit4 to, MtmCorner corner) const noexcept {
    if (values.empty()) {
      return 0.0;
    }
    const auto v = [&](size_t idx) noexcept -> double {
      return idx < values.size() ? values[idx].Select(corner) : values[0].Select(corner);
    };
    const size_t n = values.size();
    if (n == 1u) {
      return v(0);
    }
    // 2-tuple: (rise, fall)
    const double t01 = v(0);
    const double t10 = v(1);
    if (n == 2u) {
      if (to == Bit4::kOne) {
        return t01;
      }
      if (to == Bit4::kZero) {
        return t10;
      }
      return t01 < t10 ? t01 : t10;
    }
    // 3-tuple: (rise, fall, turn-off/z)
    if (n == 3u) {
      const double tz = v(2);
      if (to == Bit4::kZ) {
        return tz;
      }
      if (to == Bit4::kOne) {
        return t01;
      }
      if (to == Bit4::kZero) {
        return t10;
      }
      const double m = t01 < t10 ? t01 : t10;
      return m < tz ? m : tz;
    }
    // 6-tuple: (01, 10, 0z, z1, 1z, z0)
    const double t0z = v(2);
    const double tz1 = v(3);
    const double t1z = v(4);
    const double tz0 = v(5);
    if (n < 12u) {
      if (from == Bit4::kZero && to == Bit4::kOne) {
        return t01;
      }
      if (from == Bit4::kOne && to == Bit4::kZero) {
        return t10;
      }
      if (from == Bit4::kZero && to == Bit4::kZ) {
        return t0z;
      }
      if (from == Bit4::kZ && to == Bit4::kOne) {
        return tz1;
      }
      if (from == Bit4::kOne && to == Bit4::kZ) {
        return t1z;
      }
      if (from == Bit4::kZ && to == Bit4::kZero) {
        return tz0;
      }
      if (to == Bit4::kOne) {
        return t01;
      }
      if (to == Bit4::kZero) {
        return t10;
      }
      if (to == Bit4::kZ) {
        return t0z < t1z ? t0z : t1z;
      }
      return t01 < t10 ? t01 : t10;
    }
    // 12-tuple: (01, 10, 0z, z1, 1z, z0, 0x, x1, 1x, x0, xz, zx)
    if (from == Bit4::kZero && to == Bit4::kOne) {
      return v(0);
    }
    if (from == Bit4::kOne && to == Bit4::kZero) {
      return v(1);
    }
    if (from == Bit4::kZero && to == Bit4::kZ) {
      return v(2);
    }
    if (from == Bit4::kZ && to == Bit4::kOne) {
      return v(3);
    }
    if (from == Bit4::kOne && to == Bit4::kZ) {
      return v(4);
    }
    if (from == Bit4::kZ && to == Bit4::kZero) {
      return v(5);
    }
    if (from == Bit4::kZero && to == Bit4::kX) {
      return v(6);
    }
    if (from == Bit4::kX && to == Bit4::kOne) {
      return v(7);
    }
    if (from == Bit4::kOne && to == Bit4::kX) {
      return v(8);
    }
    if (from == Bit4::kX && to == Bit4::kZero) {
      return v(9);
    }
    if (from == Bit4::kX && to == Bit4::kZ) {
      return v(10);
    }
    if (from == Bit4::kZ && to == Bit4::kX) {
      return v(11);
    }
    return to == Bit4::kOne ? v(0) : v(1);
  }
};

/// Edge qualifier for module paths and system timing checks (IEEE 1800 §30-§31).
enum class GlsEdgeKind : uint8_t {
  kAny = 0,
  kPosedge,
  kNegedge,
  kEdge01,
  kEdge10,
  kEdge0x,
  kEdgex1,
  kEdge1x,
  kEdgex0,
};

/// IEEE 1800-2023 §30.4.5 pulse error reporting style.
enum class PulseStyle : uint8_t {
  kOnEvent = 0,
  kOnDetect = 1,
};

// =============================================================================
// 1. IEEE 1800-2023 §29 User-Defined Primitives (UDP)
// =============================================================================

/// Compact bitmask symbol for IEEE 1800-2023 Table 29-1 UDP entries.
/// Value mask bits: bit 0 = `0`, bit 1 = `1`, bit 2 = `X` (Z treated as X per §29.5).
struct UdpSymbol {
  static constexpr uint8_t kBit0 = 1u << 0u;
  static constexpr uint8_t kBit1 = 1u << 1u;
  static constexpr uint8_t kBitX = 1u << 2u;
  static constexpr uint8_t kBitB = static_cast<uint8_t>(unsigned{kBit0} | unsigned{kBit1});
  static constexpr uint8_t kBitQ =
      static_cast<uint8_t>(unsigned{kBit0} | unsigned{kBit1} | unsigned{kBitX});

  bool is_edge = false;
  bool is_no_change = false;  ///< `-` in sequential next-state column.
  uint8_t level_mask = kBitQ;
  uint8_t edge_from_mask = 0;
  uint8_t edge_to_mask = 0;

  [[nodiscard]] static constexpr uint8_t BitToMask(Bit4 b) noexcept {
    if (b == Bit4::kZero) {
      return kBit0;
    }
    if (b == Bit4::kOne) {
      return kBit1;
    }
    return kBitX;
  }

  [[nodiscard]] constexpr bool MatchesLevel(Bit4 b) const noexcept {
    return !is_edge && ((level_mask & BitToMask(b)) != 0u);
  }

  [[nodiscard]] constexpr bool MatchesEdge(Bit4 from, Bit4 to) const noexcept {
    if (!is_edge) {
      return false;
    }
    const uint8_t fm = BitToMask(from);
    const uint8_t tm = BitToMask(to);
    return (fm != tm) && ((edge_from_mask & fm) != 0u) && ((edge_to_mask & tm) != 0u);
  }
};

struct UdpTableRowIR {
  std::vector<UdpSymbol> inputs;
  UdpSymbol current_state{};
  UdpSymbol next_state{};
};

struct UdpDefIR {
  std::string name;
  bool is_sequential = false;
  Bit4 initial_val = Bit4::kX;
  std::vector<std::string> port_names;
  std::vector<UdpTableRowIR> rows;
};

struct UdpInstanceIR {
  uint32_t udp_def_idx = 0;
  ScopeId parent_scope = ScopeId::Invalid();
  ScopeId udp_scope = ScopeId::Invalid();
  SignalId output_sig = SignalId::Invalid();
  NetId output_net = NetId::Invalid();
  DriverId output_driver = DriverId::Invalid();
  std::vector<SignalId> input_sigs;
  std::string inst_path;
  DelayTuple delays;
  double unit_to_precision_scale = 1.0;
};

// =============================================================================
// 2. IEEE 1800-2023 §30 Module Paths & §31 System Timing Checks
// =============================================================================

/// Simple runtime condition predicate (`&&& cond` / `if (cond)`).
struct TimingCondTerm {
  SignalId sig = SignalId::Invalid();
  bool negate = false;
  bool has_cmp = false;
  bool is_ne = false;
  Bit4 cmp_val = Bit4::kOne;
};

struct TimingConditionIR {
  bool is_or = false;
  std::vector<TimingCondTerm> terms;
};

struct SpecifyPathIR {
  ScopeId scope = ScopeId::Invalid();
  std::string scope_path;
  std::string module_name;
  std::string src_port;
  std::string dst_port;
  SignalId src_sig = SignalId::Invalid();
  SignalId dst_sig = SignalId::Invalid();
  GlsEdgeKind src_edge = GlsEdgeKind::kAny;
  bool is_full_connection = false;
  bool is_edge_sensitive = false;
  bool is_ifnone = false;
  std::optional<TimingConditionIR> cond;
  std::string cond_text;
  DelayTuple delays;
  double unit_to_precision_scale = 1.0;
  bool has_pathpulse = false;
  DelayTriplet pulse_reject;
  DelayTriplet pulse_error;
  PulseStyle pulse_style = PulseStyle::kOnEvent;
};

enum class TimingCheckKind : uint8_t {
  kSetup = 0,
  kHold,
  kSetupHold,
  kRecovery,
  kRemoval,
  kRecRem,
  kWidth,
  kPeriod,
  kSkew,
  kNoChange,
  kTimeSkew,
  kFullSkew,
};

[[nodiscard]] constexpr std::string_view TimingCheckKindName(TimingCheckKind k) noexcept {
  switch (k) {
    case TimingCheckKind::kSetup:
      return "$setup";
    case TimingCheckKind::kHold:
      return "$hold";
    case TimingCheckKind::kSetupHold:
      return "$setuphold";
    case TimingCheckKind::kRecovery:
      return "$recovery";
    case TimingCheckKind::kRemoval:
      return "$removal";
    case TimingCheckKind::kRecRem:
      return "$recrem";
    case TimingCheckKind::kWidth:
      return "$width";
    case TimingCheckKind::kPeriod:
      return "$period";
    case TimingCheckKind::kSkew:
      return "$skew";
    case TimingCheckKind::kNoChange:
      return "$nochange";
    case TimingCheckKind::kTimeSkew:
      return "$timeskew";
    case TimingCheckKind::kFullSkew:
      return "$fullskew";
  }
  return "$timingcheck";
}

struct TimingCheckIR {
  ScopeId scope = ScopeId::Invalid();
  std::string scope_path;
  std::string module_name;
  TimingCheckKind kind = TimingCheckKind::kSetup;
  std::string ref_port;
  std::string data_port;
  SignalId ref_sig = SignalId::Invalid();
  SignalId data_sig = SignalId::Invalid();
  GlsEdgeKind ref_edge = GlsEdgeKind::kAny;
  GlsEdgeKind data_edge = GlsEdgeKind::kAny;
  std::optional<TimingConditionIR> ref_cond;
  std::optional<TimingConditionIR> data_cond;
  std::optional<TimingConditionIR> timestamp_cond;
  std::optional<TimingConditionIR> timecheck_cond;
  DelayTriplet limit1;
  DelayTriplet limit2;
  double unit_to_precision_scale = 1.0;
  SignalId notifier_sig = SignalId::Invalid();
  std::string notifier_name;
  SignalId delayed_ref_sig = SignalId::Invalid();
  SignalId delayed_data_sig = SignalId::Invalid();
  std::string delayed_ref_name;
  std::string delayed_data_name;
  bool event_based_flag = false;    ///< Optional flag for `$timeskew` / `$fullskew` (§31.4.4-5).
  bool remain_active_flag = false;  ///< Optional flag for `$timeskew` / `$fullskew` (§31.4.4-5).
};

struct GlsTimingIR {
  std::vector<UdpDefIR> udp_defs;
  std::vector<UdpInstanceIR> udp_instances;
  std::vector<SpecifyPathIR> specify_paths;
  std::vector<TimingCheckIR> timing_checks;
  std::unordered_map<std::string, uint32_t> udp_def_by_name;

  [[nodiscard]] bool Empty() const noexcept {
    return udp_instances.empty() && specify_paths.empty() && timing_checks.empty();
  }
};

// =============================================================================
// 3. IEEE 1497-2001 SDF AST, Diagnostics & Per-Instance Waiver (`tfile`) IR
// =============================================================================

struct SdfPortSpec {
  std::string port;
  GlsEdgeKind edge = GlsEdgeKind::kAny;
  std::string cond_text;
};

struct SdfDelayEntry {
  enum class Kind : uint8_t {
    kIopath = 0,
    kInterconnect,
    kPort,
    kNetDelay,
    kDevice,
  };
  Kind kind = Kind::kIopath;
  bool is_increment = false;
  SdfPortSpec src;
  SdfPortSpec dst;
  DelayTuple delays;
  uint32_t line = 0;
};

struct SdfTimingCheckEntry {
  TimingCheckKind kind = TimingCheckKind::kSetup;
  SdfPortSpec arg1;
  SdfPortSpec arg2;
  DelayTriplet limit1;
  DelayTriplet limit2;
  uint32_t line = 0;
};

struct SdfCell {
  std::string celltype;
  std::string instance;
  bool is_wildcard = false;
  std::vector<SdfDelayEntry> delays;
  std::vector<SdfTimingCheckEntry> timing_checks;
  uint32_t line = 0;
};

struct SdfFile {
  std::string sdf_version;
  std::string design_name;
  char divider = '.';
  double timescale_seconds = 1e-9;
  bool has_timescale = false;
  std::vector<SdfCell> cells;
};

enum class SdfDiagKind : uint8_t {
  kParseError = 0,
  kUnannotatedCell,
  kCelltypeMismatch,
  kMissingPort,
  kInfeasibleNegativeLimit,
  kInfo,
};

enum class SdfDiagSeverity : uint8_t {
  kInfo = 0,
  kWarning,
  kError,
};

struct SdfDiagnostic {
  SdfDiagKind kind = SdfDiagKind::kInfo;
  SdfDiagSeverity severity = SdfDiagSeverity::kWarning;
  std::string sdf_file;
  uint32_t line = 0;
  std::string instance_path;
  std::string celltype;
  std::string port_name;
  std::string message;
};

enum class TfileTargetKind : uint8_t {
  kInstancePath = 0,
  kModuleName,
};

enum class TfileAction : uint8_t {
  kTcheckOff = 0,
  kNoNotifier,
  kTcheckOn,
};

struct TfileRule {
  TfileTargetKind target_kind = TfileTargetKind::kInstancePath;
  std::string pattern;
  TfileAction action = TfileAction::kTcheckOff;
  uint32_t line = 0;
};

// =============================================================================
// 4. IEEE 1497-2001 SDF / Waiver Parsers & Hierarchy Utilities
// =============================================================================

/// Parses IEEE 1497-2001 SDF text (`DELAYFILE`, `CELL`, `DELAY`, `TIMINGCHECK`, `DIVIDER`).
[[nodiscard]] Result<SdfFile> ParseSdfString(std::string_view text,
                                             std::string_view virtual_name = "<sdf>");

/// Loads and parses an IEEE 1497-2001 SDF file from disk.
[[nodiscard]] Result<SdfFile> ParseSdfFile(const std::filesystem::path& path);

/// Parses a per-instance timing-check waiver file (`PATH ... { tcheck_off; }`, `INSTANCE ...`).
[[nodiscard]] Result<std::vector<TfileRule>> ParseTfileString(std::string_view text);

/// Loads and parses a timing-check waiver file (`tfile`) from disk.
[[nodiscard]] Result<std::vector<TfileRule>> ParseTfileFile(const std::filesystem::path& path);

/// Splits an SDF/SV hierarchical path on unescaped `divider` characters and unescapes segments.
[[nodiscard]] std::vector<std::string> SplitHierPath(std::string_view path, char divider = '.');

/// Removes SDF/SV escape backslashes from an identifier (`\u_bus[0]` / `u_bus\[0\]` -> `u_bus[0]`).
[[nodiscard]] std::string UnescapeIdent(std::string_view raw);

/// Matches `*` and `?` wildcards against a normalized hierarchical instance or module name.
[[nodiscard]] bool GlobMatchHier(std::string_view pattern, std::string_view text) noexcept;

}  // namespace svpp::ir
