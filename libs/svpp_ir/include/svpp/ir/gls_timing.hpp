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
//      12 checks (`$setup`, `$hold`, `$setuphold`, `$recovery`, `$removal`,
//      `$recrem`, `$width`, `$period`, `$skew`, `$nochange`, `$timeskew`,
//      `$fullskew`), notifier registers, and §31.9 negative timing limits.
//   4. IEEE 1497-2001 SDF AST (`SdfFile`, `SdfCell`, `SdfDelayEntry`,
//      `SdfTimingCheckEntry`), structured annotation diagnostics
//      (`SdfDiagnostic`), and per-instance timing waiver rules (`TfileRule`).
// =============================================================================

/// @file gls_timing.hpp
/// @brief IEEE 1800-2023 §29-§31 UDP, specify path, timing check, IEEE 1497-2001
///        SDF AST, and per-instance waiver (`tfile`) IR and parsers.

#pragma once

#include <algorithm>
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

/// @brief IEEE 1800-2023 §11.11 / IEEE 1497-2001 §5.3 min:typ:max corner selector.
enum class MtmCorner : uint8_t {
  kMin = 0,  ///< Minimum delay corner.
  kTyp = 1,  ///< Typical delay corner.
  kMax = 2,  ///< Maximum delay corner.
};

/// @brief Signed min:typ:max timing value triplet (in module timescale or SDF timescale units).
struct DelayTriplet {
  std::optional<double> min_val;  ///< Optional minimum corner value.
  std::optional<double> typ_val;  ///< Optional typical corner value.
  std::optional<double> max_val;  ///< Optional maximum corner value.

  /// @brief Returns true if at least one of `min_val`, `typ_val`, or `max_val` is populated.
  /// @return True when any corner slot holds a value.
  [[nodiscard]] bool HasAny() const noexcept {
    return min_val.has_value() || typ_val.has_value() || max_val.has_value();
  }

  /// @brief Constructs a uniform triplet with all three corners equal to @p v.
  /// @param v Delay value applied to min, typ, and max corners.
  /// @return Populated `DelayTriplet`.
  [[nodiscard]] static DelayTriplet Single(double v) noexcept {
    return DelayTriplet{.min_val = v, .typ_val = v, .max_val = v};
  }

  /// @brief Selects corner value with IEEE 1497-2001 fallback when a triplet slot is omitted.
  /// @param corner Active min/typ/max corner selector.
  /// @return Selected timing value (or `0.0` if all slots are empty).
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

/// @brief IEEE 1800-2023 §30.5 & IEEE 1497-2001 §5.3 1/2/3/6/12-transition delay tuple.
struct DelayTuple {
  std::vector<DelayTriplet> values;  ///< Ordered transition delay triplets (1, 2, 3, 6, or 12).

  /// @brief Returns true if no delay triplets are stored.
  /// @return True iff `values.empty()`.
  [[nodiscard]] bool Empty() const noexcept { return values.empty(); }

  /// @brief Selects effective transition delay `(@p from -> @p to)` at @p corner per IEEE 1800
  ///        Table 30-2.
  /// @param from Previous 4-state bit value.
  /// @param to Target 4-state bit value.
  /// @param corner Active min/typ/max corner.
  /// @return Selected transition delay value.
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
      return std::min(t01, t10);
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
      return std::min({t01, t10, tz});
    }
    // 6-tuple: (01, 10, 0z, z1, 1z, z0) with IEEE 1800-2023 Table 30-2 X-transition rules.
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
      if (from == Bit4::kZero && to == Bit4::kX) {
        return std::min(t01, t0z);
      }
      if (from == Bit4::kX && to == Bit4::kOne) {
        return std::min(t01, tz1);
      }
      if (from == Bit4::kOne && to == Bit4::kX) {
        return std::min(t10, t1z);
      }
      if (from == Bit4::kX && to == Bit4::kZero) {
        return std::min(t10, tz0);
      }
      if (from == Bit4::kX && to == Bit4::kZ) {
        return std::min(t0z, t1z);
      }
      if (from == Bit4::kZ && to == Bit4::kX) {
        return std::min(tz1, tz0);
      }
      if (to == Bit4::kOne) {
        return t01;
      }
      if (to == Bit4::kZero) {
        return t10;
      }
      if (to == Bit4::kZ) {
        return std::min(t0z, t1z);
      }
      return std::min(t01, t10);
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

/// @brief Edge qualifier for module paths and system timing checks (IEEE 1800 §30-§31).
enum class GlsEdgeKind : uint8_t {
  kAny = 0,  ///< Any value change.
  kPosedge,  ///< `posedge` (`0->1`, `0->X/Z`, `X/Z->1`).
  kNegedge,  ///< `negedge` (`1->0`, `1->X/Z`, `X/Z->0`).
  kEdge01,   ///< Explicit `01` transition.
  kEdge10,   ///< Explicit `10` transition.
  kEdge0x,   ///< Explicit `0x` transition.
  kEdgex1,   ///< Explicit `x1` transition.
  kEdge1x,   ///< Explicit `1x` transition.
  kEdgex0,   ///< Explicit `x0` transition.
};

/// @brief IEEE 1800-2023 §30.4.5 pulse error reporting style.
enum class PulseStyle : uint8_t {
  kOnEvent = 0,   ///< `pulsestyle_onevent` (report X pulse on scheduled output event).
  kOnDetect = 1,  ///< `pulsestyle_ondetect` (drive X immediately upon pulse detection).
};

// =============================================================================
// 1. IEEE 1800-2023 §29 User-Defined Primitives (UDP)
// =============================================================================

/// @brief Compact bitmask symbol for IEEE 1800-2023 Table 29-1 UDP entries.
///
/// Value mask bits: bit 0 = `0`, bit 1 = `1`, bit 2 = `X` (`Z` treated as `X` per §29.5).
struct UdpSymbol {
  static constexpr uint8_t kBit0 = 1u << 0u;  ///< Bitmask for logical `0`.
  static constexpr uint8_t kBit1 = 1u << 1u;  ///< Bitmask for logical `1`.
  static constexpr uint8_t kBitX = 1u << 2u;  ///< Bitmask for logical `X` (and `Z`).
  /// Bitmask for `b` (`0` or `1`).
  static constexpr uint8_t kBitB = static_cast<uint8_t>(unsigned{kBit0} | unsigned{kBit1});
  /// Bitmask for `?` (`0`, `1`, or `X`).
  static constexpr uint8_t kBitQ =
      static_cast<uint8_t>(unsigned{kBit0} | unsigned{kBit1} | unsigned{kBitX});

  bool is_edge = false;        ///< True when this symbol matches a transition `(from -> to)`.
  bool is_no_change = false;   ///< True for `-` in the sequential next-state column.
  uint8_t level_mask = kBitQ;  ///< Level match bitmask when `!is_edge`.
  uint8_t edge_from_mask = 0;  ///< Source value bitmask when `is_edge`.
  uint8_t edge_to_mask = 0;    ///< Target value bitmask when `is_edge`.

  /// @brief Maps a 4-state `Bit4` value to its UDP 3-value bitmask (`Z` maps to `kBitX`).
  /// @param b Input 4-state bit.
  /// @return One of `kBit0`, `kBit1`, or `kBitX`.
  [[nodiscard]] static constexpr uint8_t BitToMask(Bit4 b) noexcept {
    if (b == Bit4::kZero) {
      return kBit0;
    }
    if (b == Bit4::kOne) {
      return kBit1;
    }
    return kBitX;
  }

  /// @brief Checks whether this level symbol matches steady-state value @p b.
  /// @param b Current input/state bit value.
  /// @return True iff `!is_edge` and `level_mask` contains `BitToMask(b)`.
  [[nodiscard]] constexpr bool MatchesLevel(Bit4 b) const noexcept {
    return !is_edge && ((level_mask & BitToMask(b)) != 0u);
  }

  /// @brief Checks whether this edge symbol matches transition `(@p from -> @p to)`.
  /// @param from Previous bit value.
  /// @param to New bit value.
  /// @return True iff `is_edge`, the 3-value state changed, and both masks match.
  [[nodiscard]] constexpr bool MatchesEdge(Bit4 from, Bit4 to) const noexcept {
    if (!is_edge) {
      return false;
    }
    const uint8_t fm = BitToMask(from);
    const uint8_t tm = BitToMask(to);
    return (fm != tm) && ((edge_from_mask & fm) != 0u) && ((edge_to_mask & tm) != 0u);
  }
};

/// @brief Single row of a combinational or sequential IEEE 1800 §29 UDP state table.
struct UdpTableRowIR {
  std::vector<UdpSymbol> inputs;  ///< Input column symbols matching port order.
  UdpSymbol current_state{};      ///< Current state symbol (sequential UDPs only).
  UdpSymbol next_state{};         ///< Output / next-state symbol (`0`, `1`, `x`, or `-`).
};

/// @brief Elaborated IEEE 1800 §29 UDP primitive definition.
struct UdpDefIR {
  std::string name;                     ///< Primitive type name.
  bool is_sequential = false;           ///< True when output is a `reg` sequential UDP.
  Bit4 initial_val = Bit4::kX;          ///< Optional `initial` value for sequential UDPs.
  std::vector<std::string> port_names;  ///< Output port followed by input port names.
  std::vector<UdpTableRowIR> rows;      ///< Ordered state table rows.
};

/// @brief Instantiated UDP primitive bound to signals and optional net driver.
struct UdpInstanceIR {
  uint32_t udp_def_idx = 0;                      ///< Index into `GlsTimingIR::udp_defs`.
  ScopeId parent_scope = ScopeId::Invalid();     ///< Enclosing module scope.
  ScopeId udp_scope = ScopeId::Invalid();        ///< Dedicated instance scope.
  SignalId output_sig = SignalId::Invalid();     ///< Driven output signal.
  NetId output_net = NetId::Invalid();           ///< Target multi-driver net (if output is a net).
  DriverId output_driver = DriverId::Invalid();  ///< Allocated driver slot on `output_net`.
  std::vector<SignalId> input_sigs;              ///< Ordered input signals matching UDP definition.
  std::string inst_path;                         ///< Full hierarchical instance path.
  DelayTuple delays;                             ///< Instance delay tuple `#(r, f, t)`.
  double unit_to_precision_scale = 1.0;          ///< Scope timeunit-to-global-precision scale.
};

// =============================================================================
// 2. IEEE 1800-2023 §30 Module Paths & §31 System Timing Checks
// =============================================================================

/// @brief Single literal term in a runtime timing condition (`&&& cond` / `if (cond)`).
struct TimingCondTerm {
  SignalId sig = SignalId::Invalid();  ///< Referenced condition signal.
  bool negate = false;                 ///< True for `!sig` / `~sig`.
  bool has_cmp = false;       ///< True when comparing `sig == cmp_val` or `sig != cmp_val`.
  bool is_ne = false;         ///< True for `!=`, false for `==`.
  Bit4 cmp_val = Bit4::kOne;  ///< Right-hand bit literal for comparison.
};

/// @brief Conjunction or disjunction of `TimingCondTerm` literals.
struct TimingConditionIR {
  bool is_or = false;                 ///< True for logical OR across `terms`, false for AND.
  std::vector<TimingCondTerm> terms;  ///< Condition predicate terms.
};

/// @brief Elaborated IEEE 1800-2023 §30 `specify` module path delay and pulse filter entry.
struct SpecifyPathIR {
  ScopeId scope = ScopeId::Invalid();        ///< Owning cell instance scope.
  std::string scope_path;                    ///< Full hierarchical path of the cell instance.
  std::string module_name;                   ///< Cell module/celltype name.
  std::string src_port;                      ///< Source port name.
  std::string dst_port;                      ///< Destination port name.
  SignalId src_sig = SignalId::Invalid();    ///< Bound source port signal.
  SignalId dst_sig = SignalId::Invalid();    ///< Bound destination port signal.
  GlsEdgeKind src_edge = GlsEdgeKind::kAny;  ///< Source edge qualifier for edge-sensitive paths.
  bool is_full_connection = false;           ///< True for `*>`, false for `=>`.
  bool is_edge_sensitive = false;            ///< True when path triggers on `src_edge`.
  bool is_ifnone = false;                    ///< True for `ifnone` fallback path.
  std::optional<TimingConditionIR> cond;     ///< Optional parsed state-dependent `if (cond)` guard.
  std::string cond_text;                     ///< Raw condition text for SDF matching.
  DelayTuple delays;                         ///< Module path transition delay tuple.
  double unit_to_precision_scale = 1.0;      ///< Scope timeunit-to-global-precision scale.
  bool has_pathpulse = false;                ///< True when `PATHPULSE$` limits are specified.
  DelayTriplet pulse_reject;                 ///< Pulse rejection threshold (`reject`).
  DelayTriplet pulse_error;                  ///< Pulse X-error threshold (`error`).
  PulseStyle pulse_style = PulseStyle::kOnEvent;  ///< Pulse error reporting style.
};

/// @brief IEEE 1800-2023 §31 system timing check kinds.
enum class TimingCheckKind : uint8_t {
  kSetup = 0,  ///< `$setup`
  kHold,       ///< `$hold`
  kSetupHold,  ///< `$setuphold`
  kRecovery,   ///< `$recovery`
  kRemoval,    ///< `$removal`
  kRecRem,     ///< `$recrem`
  kWidth,      ///< `$width`
  kPeriod,     ///< `$period`
  kSkew,       ///< `$skew`
  kNoChange,   ///< `$nochange`
  kTimeSkew,   ///< `$timeskew`
  kFullSkew,   ///< `$fullskew`
};

/// @brief Returns the IEEE 1800 system task name (e.g. `"$setuphold"`) for @p k.
/// @param k Timing check kind.
/// @return Static string view of the task name.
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

/// @brief Elaborated IEEE 1800-2023 §31 system timing check descriptor.
struct TimingCheckIR {
  ScopeId scope = ScopeId::Invalid();              ///< Owning cell instance scope.
  std::string scope_path;                          ///< Full hierarchical path of the cell instance.
  std::string module_name;                         ///< Cell module name.
  TimingCheckKind kind = TimingCheckKind::kSetup;  ///< Timing check opcode.
  std::string ref_port;                            ///< Reference event port name.
  std::string data_port;                   ///< Data event port name (empty for `$width`/`$period`).
  SignalId ref_sig = SignalId::Invalid();  ///< Bound reference signal.
  SignalId data_sig = SignalId::Invalid();     ///< Bound data signal.
  GlsEdgeKind ref_edge = GlsEdgeKind::kAny;    ///< Reference event edge.
  GlsEdgeKind data_edge = GlsEdgeKind::kAny;   ///< Data event edge.
  std::optional<TimingConditionIR> ref_cond;   ///< Optional `&&&` condition on reference event.
  std::optional<TimingConditionIR> data_cond;  ///< Optional `&&&` condition on data event.
  std::optional<TimingConditionIR> timestamp_cond;  ///< Optional timestamp condition (§31.4).
  std::optional<TimingConditionIR> timecheck_cond;  ///< Optional timecheck condition (§31.4).
  DelayTriplet limit1;                   ///< Primary limit (setup/hold/recovery/width/period).
  DelayTriplet limit2;                   ///< Secondary limit (`$setuphold`/`$recrem`/etc.).
  double unit_to_precision_scale = 1.0;  ///< Scope timeunit-to-global-precision scale.
  SignalId notifier_sig =
      SignalId::Invalid();    ///< Optional notifier register toggled on violation.
  std::string notifier_name;  ///< Notifier register name.
  SignalId delayed_ref_sig = SignalId::Invalid();   ///< §31.9 negative-limit delayed ref signal.
  SignalId delayed_data_sig = SignalId::Invalid();  ///< §31.9 negative-limit delayed data signal.
  std::string delayed_ref_name;                     ///< Delayed reference signal name.
  std::string delayed_data_name;                    ///< Delayed data signal name.
  bool event_based_flag = false;                    ///< Optional flag for `$timeskew`/`$fullskew`.
  bool remain_active_flag = false;                  ///< Optional flag for `$timeskew`/`$fullskew`.
};

/// @brief Aggregated GLS timing IR payload attached to `SimDesign`.
struct GlsTimingIR {
  std::vector<UdpDefIR> udp_defs;            ///< Elaborated UDP definitions.
  std::vector<UdpInstanceIR> udp_instances;  ///< Elaborated UDP instances.
  std::vector<SpecifyPathIR> specify_paths;  ///< Elaborated `specify` module paths.
  std::vector<TimingCheckIR> timing_checks;  ///< Elaborated system timing checks.
  std::unordered_map<std::string, uint32_t> udp_def_by_name;  ///< UDP name -> `udp_defs` index.

  /// @brief Returns true if no UDP instances, specify paths, or timing checks exist.
  /// @return True when GLS timing engine has no active items.
  [[nodiscard]] bool Empty() const noexcept {
    return udp_instances.empty() && specify_paths.empty() && timing_checks.empty();
  }
};

// =============================================================================
// 3. IEEE 1497-2001 SDF AST, Diagnostics & Per-Instance Waiver (`tfile`) IR
// =============================================================================

/// @brief Port specification with optional edge qualifier and `COND` predicate in SDF.
struct SdfPortSpec {
  std::string port;  ///< Port identifier or hierarchical terminal path.
  GlsEdgeKind edge =
      GlsEdgeKind::kAny;  ///< Optional edge qualifier (`posedge`/`negedge`/`01`/`10`).
  std::string cond_text;  ///< Optional `COND` expression text.
};

/// @brief Single delay annotation entry inside an SDF `(DELAY (ABSOLUTE|INCREMENT ...))` block.
struct SdfDelayEntry {
  /// @brief SDF delay entry category.
  enum class Kind : uint8_t {
    kIopath = 0,    ///< `(IOPATH src dst ...)`
    kInterconnect,  ///< `(INTERCONNECT src dst ...)`
    kPort,          ///< `(PORT dst ...)`
    kNetDelay,      ///< `(NETDELAY dst ...)`
    kDevice,        ///< `(DEVICE [dst] ...)`
  };
  Kind kind = Kind::kIopath;  ///< Delay construct kind.
  bool is_increment = false;  ///< True inside `(INCREMENT ...)`, false inside `(ABSOLUTE ...)`.
  SdfPortSpec src;            ///< Source port specification.
  SdfPortSpec dst;            ///< Destination port specification.
  DelayTuple delays;          ///< Annotated transition delay tuple.
  uint32_t line = 0;          ///< 1-based SDF source line number.
};

/// @brief Single timing-check limit annotation inside an SDF `(TIMINGCHECK ...)` block.
struct SdfTimingCheckEntry {
  TimingCheckKind kind = TimingCheckKind::kSetup;  ///< Timing check kind.
  SdfPortSpec arg1;                                ///< First port specification.
  SdfPortSpec arg2;                                ///< Second port specification (when binary).
  DelayTriplet limit1;                             ///< First timing limit triplet.
  DelayTriplet limit2;                             ///< Second timing limit triplet (when dual).
  uint32_t line = 0;                               ///< 1-based SDF source line number.
};

/// @brief Single `(CELL ...)` annotation record in an IEEE 1497-2001 SDF file.
struct SdfCell {
  std::string celltype;                            ///< `(CELLTYPE ...)` module name.
  std::string instance;                            ///< `(INSTANCE ...)` relative path or `*`.
  bool is_wildcard = false;                        ///< True when `(INSTANCE *)` wildcard applies.
  std::vector<SdfDelayEntry> delays;               ///< Delay annotation entries.
  std::vector<SdfTimingCheckEntry> timing_checks;  ///< Timing-check annotation entries.
  uint32_t line = 0;                               ///< 1-based SDF line of `(CELL ...)`.
};

/// @brief Parsed IEEE 1497-2001 Standard Delay Format (`DELAYFILE`) AST.
struct SdfFile {
  std::string sdf_version;          ///< `(SDFVERSION ...)` header string.
  std::string design_name;          ///< `(DESIGN ...)` header string.
  char divider = '.';               ///< `(DIVIDER ...)` hierarchy separator (`.` or `/`).
  double timescale_seconds = 1e-9;  ///< `(TIMESCALE ...)` scaling factor in seconds.
  bool has_timescale = false;       ///< True if `(TIMESCALE ...)` was present.
  std::vector<SdfCell> cells;       ///< Ordered `(CELL ...)` entries.
};

/// @brief Category of a structured SDF back-annotation diagnostic.
enum class SdfDiagKind : uint8_t {
  kParseError = 0,           ///< Syntax or lexical error in SDF file.
  kUnannotatedCell,          ///< SDF instance path matched no elaborated scope.
  kCelltypeMismatch,         ///< Instance exists but module name disagrees with `CELLTYPE`.
  kMissingPort,              ///< Annotated port or specify path was not found on the cell.
  kInfeasibleNegativeLimit,  ///< Negative timing-check limits could not be satisfied.
  kInfo,                     ///< Informational annotation summary entry.
};

/// @brief Severity level of an `SdfDiagnostic`.
enum class SdfDiagSeverity : uint8_t {
  kInfo = 0,  ///< Informational message.
  kWarning,   ///< Non-fatal warning.
  kError,     ///< Hard annotation error.
};

/// @brief Structured diagnostic emitted during SDF parsing or back-annotation.
struct SdfDiagnostic {
  SdfDiagKind kind = SdfDiagKind::kInfo;                 ///< Diagnostic category.
  SdfDiagSeverity severity = SdfDiagSeverity::kWarning;  ///< Severity level.
  std::string sdf_file;                                  ///< Source SDF file path.
  uint32_t line = 0;                                     ///< 1-based line number in `sdf_file`.
  std::string instance_path;                             ///< Target hierarchical instance path.
  std::string celltype;                                  ///< Expected celltype name.
  std::string port_name;                                 ///< Target port name (if applicable).
  std::string message;                                   ///< Human-readable diagnostic description.
};

/// @brief Target matching domain for a per-instance timing waiver (`tfile`) rule.
enum class TfileTargetKind : uint8_t {
  kInstancePath = 0,  ///< Match against hierarchical instance path (`PATH` / `INSTANCE`).
  kModuleName,        ///< Match against module/celltype name (`MODULE`).
};

/// @brief Action applied by a timing waiver (`tfile`) rule.
enum class TfileAction : uint8_t {
  kTcheckOff = 0,  ///< Disable all timing checks on matched scopes (`tcheck_off`).
  kNoNotifier,     ///< Suppress notifier X-injection while still logging violations.
  kTcheckOn,       ///< Re-enable timing checks on matched scopes (`tcheck_on`).
};

/// @brief Parsed rule from a timing-check waiver file (`tfile`).
struct TfileRule {
  TfileTargetKind target_kind = TfileTargetKind::kInstancePath;  ///< Instance vs module matcher.
  std::string pattern;                                           ///< Glob pattern (`*` / `?`).
  TfileAction action = TfileAction::kTcheckOff;                  ///< Waiver action.
  uint32_t line = 0;                                             ///< 1-based line number in file.
};

// =============================================================================
// 4. IEEE 1497-2001 SDF / Waiver Parsers & Hierarchy Utilities
// =============================================================================

/// @brief Parses IEEE 1497-2001 SDF text (`DELAYFILE`, `CELL`, `DELAY`, `TIMINGCHECK`, `DIVIDER`).
/// @param text Raw SDF source text.
/// @param virtual_name Display filename used in parse error messages.
/// @return Parsed `SdfFile` AST, or `ErrorCode::kCompile` on syntax error.
[[nodiscard]] Result<SdfFile> ParseSdfString(std::string_view text,
                                             std::string_view virtual_name = "<sdf>");

/// @brief Loads and parses an IEEE 1497-2001 SDF file from disk.
/// @param path Path to the `.sdf` file.
/// @return Parsed `SdfFile` AST, or `ErrorCode::kIo`/`ErrorCode::kCompile` on failure.
[[nodiscard]] Result<SdfFile> ParseSdfFile(const std::filesystem::path& path);

/// @brief Parses a per-instance timing-check waiver file (`PATH ... { tcheck_off; }`).
/// @param text Raw timing waiver file contents.
/// @return Ordered vector of `TfileRule` entries, or `ErrorCode::kCompile` on malformed input.
[[nodiscard]] Result<std::vector<TfileRule>> ParseTfileString(std::string_view text);

/// @brief Loads and parses a timing-check waiver file (`tfile`) from disk.
/// @param path Path to the waiver file.
/// @return Ordered vector of `TfileRule` entries, or an error on I/O or syntax failure.
[[nodiscard]] Result<std::vector<TfileRule>> ParseTfileFile(const std::filesystem::path& path);

/// @brief Splits an SDF/SV hierarchical path on unescaped @p divider characters and unescapes
///        segments.
/// @param path Hierarchical path string.
/// @param divider Hierarchy delimiter character (typically `.` or `/`).
/// @return Vector of unescaped path segments.
[[nodiscard]] std::vector<std::string> SplitHierPath(std::string_view path, char divider = '.');

/// @brief Removes SDF/SV escape backslashes from an identifier (e.g. `u_bus\[0\]` -> `u_bus[0]`).
/// @param raw Escaped identifier string view.
/// @return Unescaped identifier string.
[[nodiscard]] std::string UnescapeIdent(std::string_view raw);

/// @brief Matches `*` and `?` wildcards against a normalized hierarchical instance or module name.
/// @param pattern Glob pattern supporting `*` (zero or more chars) and `?` (any single char).
/// @param text Candidate hierarchical path or module name.
/// @return True iff @p text matches @p pattern in full.
[[nodiscard]] bool GlobMatchHier(std::string_view pattern, std::string_view text) noexcept;

}  // namespace svpp::ir
