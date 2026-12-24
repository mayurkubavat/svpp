// =============================================================================
// svpp/ir/gate_switch.hpp — IEEE 1800-2023 §6.6 / §10.11 / §28 Gate, Switch,
//                           Strength, Trireg & Alias IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Format-neutral, immutable IR structures shared between `svpp_frontend` and
// `svpp_sim` (and introspected by `svpp_vpi`) for IEEE 1800-2023 gate/switch
// primitives, 8-level drive strengths, resistive attenuation, capacitive
// `trireg` charge storage/decay, `#(rise, fall, turnoff)` gate/net delays,
// and §10.11 bidirectional `alias` net merging:
//
//   1. 8-Level Strength Algebra (IEEE 1800-2023 §28.11 Table 28-6/28-7/28-8):
//        0 = HighZ, 1 = Small, 2 = Medium, 3 = Weak,
//        4 = Large, 5 = Pull,  6 = Strong, 7 = Supply
//      Per-bit `StrengthBit{val, s0, s1}` with exact `L`/`H`/`X` strength
//      resolution and resistive/non-resistive MOS attenuation tables.
//   2. Switch & Pull Primitives (`SwitchPrimitiveIR`, `PullPrimitiveIR`):
//        - Directed MOS switches: `nmos`, `pmos`, `cmos`, `rnmos`, `rpmos`, `rcmos`
//        - Passive bidirectional switches: `tran`, `rtran`, `tranif0`, `tranif1`,
//          `rtranif0`, `rtranif1`
//        - Pull sources: `pullup`, `pulldown`
//   3. Net & Driver Strength/Delay Metadata (`NetStrengthDelayIR`,
//      `DriverStrengthDelayIR`) for `#(rise, fall, turnoff)` inertial delays,
//      `trireg (small|medium|large) #(r, f, decay)` charge storage & decay,
//      and per-driver `(strength0, strength1)` specifications.
//   4. Net Aliases (`NetAliasIR`) for IEEE 1800-2023 §10.11 `alias a = b [= c];`.
// =============================================================================

/// @file gate_switch.hpp
/// @brief IEEE 1800-2023 §28 8-level drive/charge strength algebra, MOS and
///        bidirectional switch primitives, pullups/pulldowns, `trireg`, and `alias` IR.

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/gls_timing.hpp"

namespace svpp::ir {

// =============================================================================
// 1. IEEE 1800-2023 §28.11 8-Level Drive & Charge Strengths
// =============================================================================

/// @brief IEEE 1800-2023 Table 28-6 8-level strength ordering (`HiZ=0` .. `Supply=7`).
enum class StrengthLevel : uint8_t {
  kHighZ = 0,   ///< `highz0` / `highz1` (HiZ).
  kSmall = 1,   ///< `small` capacitive charge strength (Sm).
  kMedium = 2,  ///< `medium` capacitive charge strength (Me).
  kWeak = 3,    ///< `weak0` / `weak1` (We).
  kLarge = 4,   ///< `large` capacitive charge strength (La).
  kPull = 5,    ///< `pull0` / `pull1` (Pu).
  kStrong = 6,  ///< `strong0` / `strong1` (St — default gate/assign strength).
  kSupply = 7,  ///< `supply0` / `supply1` (Su).
};

/// @brief Pair of `(strength0, strength1)` drive strengths for a gate or continuous assign.
struct DriveStrengthPair {
  StrengthLevel s0 = StrengthLevel::kStrong;  ///< Drive strength when outputting `0`.
  StrengthLevel s1 = StrengthLevel::kStrong;  ///< Drive strength when outputting `1`.

  /// @brief Returns true when both strengths are the default `(strong0, strong1)`.
  /// @return True iff `s0 == kStrong && s1 == kStrong`.
  [[nodiscard]] bool IsDefaultStrong() const noexcept {
    return s0 == StrengthLevel::kStrong && s1 == StrengthLevel::kStrong;
  }

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff both strength components match.
  bool operator==(const DriveStrengthPair&) const noexcept = default;
};

/// @brief Single 4-state bit annotated with IEEE 1800-2023 §28.11 0-strength and 1-strength.
///
/// Representation invariants:
/// - Driven `0`: `val == kZero`, `s0 > 0`, `s1 == 0`.
/// - Driven `1`: `val == kOne`,  `s0 == 0`, `s1 > 0`.
/// - Driven `Z`: `val == kZ`,    `s0 == 0`, `s1 == 0`.
/// - Driven `X`/`L`/`H`: `val == kX`, `s0` = 0-side strength (`0` for `H`),
///   `s1` = 1-side strength (`0` for `L`).
struct StrengthBit {
  Bit4 val = Bit4::kZ;  ///< Logical 4-state bit value.
  uint8_t s0 = 0;       ///< Strength of the `0` component (`0..7`).
  uint8_t s1 = 0;       ///< Strength of the `1` component (`0..7`).

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff `val`, `s0`, and `s1` match.
  bool operator==(const StrengthBit&) const noexcept = default;

  /// @brief Constructs a high-impedance (`HiZ`) bit with zero strength.
  /// @return `StrengthBit{Bit4::kZ, 0, 0}`.
  [[nodiscard]] static constexpr StrengthBit HighZ() noexcept {
    return StrengthBit{.val = Bit4::kZ, .s0 = 0, .s1 = 0};
  }

  /// @brief Combines a 4-state bit @p b with a driver's `(strength0, strength1)` pair @p str.
  /// @param b Driven 4-state bit value.
  /// @param str Driver strength pair.
  /// @return Corresponding `StrengthBit` (downgrading zero-strength drives to `HighZ`).
  [[nodiscard]] static constexpr StrengthBit FromBit(Bit4 b, DriveStrengthPair str) noexcept {
    const auto str0 = static_cast<uint8_t>(str.s0);
    const auto str1 = static_cast<uint8_t>(str.s1);
    switch (b) {
      case Bit4::kZero:
        return (str0 == 0u) ? HighZ() : StrengthBit{.val = Bit4::kZero, .s0 = str0, .s1 = 0};
      case Bit4::kOne:
        return (str1 == 0u) ? HighZ() : StrengthBit{.val = Bit4::kOne, .s0 = 0, .s1 = str1};
      case Bit4::kZ:
        return HighZ();
      case Bit4::kX:
        if (str0 == 0u && str1 == 0u) {
          return HighZ();
        }
        return StrengthBit{.val = Bit4::kX, .s0 = str0, .s1 = str1};
    }
    return HighZ();
  }
};

/// @brief IEEE 1800-2023 Table 28-8 resistive switch strength attenuation
///        (`rnmos`/`rpmos`/`rcmos`/`rtran*`).
/// @param level Input 8-level strength (`0..7`).
/// @return Attenuated strength level per IEEE Table 28-8.
[[nodiscard]] constexpr uint8_t AttenuateResistiveStrength(uint8_t level) noexcept {
  switch (level) {
    case 7u:  // Supply -> Pull
    case 6u:  // Strong -> Pull
      return 5u;
    case 5u:  // Pull -> Weak
      return 3u;
    case 4u:  // Large -> Medium
    case 3u:  // Weak -> Medium
      return 2u;
    case 2u:  // Medium -> Small
    case 1u:  // Small -> Small
      return 1u;
    default:  // HighZ -> HighZ
      return 0u;
  }
}

/// @brief IEEE 1800-2023 §28.7 non-resistive MOS switch attenuation (`Supply` -> `Strong`).
/// @param level Input 8-level strength (`0..7`).
/// @return Attenuated strength level (`6` for `7`, unchanged otherwise).
[[nodiscard]] constexpr uint8_t AttenuateNonResistiveMosStrength(uint8_t level) noexcept {
  return (level == 7u) ? 6u : level;
}

/// @brief Accumulator for IEEE 1800-2023 §28.11 strength-resolved single-bit contention.
struct StrengthBitAccum {
  uint8_t known_0 = 0;  ///< Max strength among unambiguous `0` drivers.
  uint8_t known_1 = 0;  ///< Max strength among unambiguous `1` drivers.
  uint8_t any_0 = 0;    ///< Max 0-component strength among `0`, `X`, and `L` drivers.
  uint8_t any_1 = 0;    ///< Max 1-component strength among `1`, `X`, and `H` drivers.

  /// @brief Incorporates one driver's `StrengthBit` contribution @p b.
  /// @param b Driver bit with strength annotations.
  constexpr void Add(StrengthBit b) noexcept {
    if (b.val == Bit4::kZ || (b.s0 == 0u && b.s1 == 0u)) {
      return;
    }
    if (b.val == Bit4::kZero) {
      known_0 = std::max(known_0, b.s0);
      any_0 = std::max(any_0, b.s0);
    } else if (b.val == Bit4::kOne) {
      known_1 = std::max(known_1, b.s1);
      any_1 = std::max(any_1, b.s1);
    } else {
      any_0 = std::max(any_0, b.s0);
      any_1 = std::max(any_1, b.s1);
    }
  }

  /// @brief Propagates an ambiguous (`L`/`H`/`X`) contribution when a switch control is `X`/`Z`.
  /// @param s0 Ambiguous 0-side strength component.
  /// @param s1 Ambiguous 1-side strength component.
  constexpr void AddAmbiguous(uint8_t s0, uint8_t s1) noexcept {
    any_0 = std::max(any_0, s0);
    any_1 = std::max(any_1, s1);
  }

  /// @brief Resolves accumulated contributions under @p net_kind (excluding `trireg` charge).
  /// @param net_kind IEEE 1800 net kind (`wire`, `wand`, `wor`, `tri0`, `tri1`, `supply0/1`, ...).
  /// @return Resolved `StrengthBit` per IEEE 1800-2023 §28.11 Table 28-7.
  [[nodiscard]] constexpr StrengthBit Resolve(NetKind net_kind) const noexcept {
    if (net_kind == NetKind::kSupply0) {
      return StrengthBit{.val = Bit4::kZero, .s0 = 7u, .s1 = 0u};
    }
    if (net_kind == NetKind::kSupply1) {
      return StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = 7u};
    }
    if (any_0 == 0u && any_1 == 0u) {
      if (net_kind == NetKind::kTri0) {
        return StrengthBit{.val = Bit4::kZero, .s0 = 5u, .s1 = 0u};
      }
      if (net_kind == NetKind::kTri1) {
        return StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = 5u};
      }
      return StrengthBit::HighZ();
    }
    if (net_kind == NetKind::kWand || net_kind == NetKind::kTriand) {
      if (known_0 > 0u) {
        return StrengthBit{.val = Bit4::kZero, .s0 = known_0, .s1 = 0u};
      }
      if (any_0 > 0u) {
        return StrengthBit{.val = Bit4::kX, .s0 = any_0, .s1 = any_1};
      }
      if (known_1 > 0u) {
        return StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = known_1};
      }
      return StrengthBit{.val = Bit4::kX, .s0 = any_0, .s1 = any_1};
    }
    if (net_kind == NetKind::kWor || net_kind == NetKind::kTrior) {
      if (known_1 > 0u) {
        return StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = known_1};
      }
      if (any_1 > 0u) {
        return StrengthBit{.val = Bit4::kX, .s0 = any_0, .s1 = any_1};
      }
      if (known_0 > 0u) {
        return StrengthBit{.val = Bit4::kZero, .s0 = known_0, .s1 = 0u};
      }
      return StrengthBit{.val = Bit4::kX, .s0 = any_0, .s1 = any_1};
    }
    // Standard IEEE 1800-2023 §28.11 Table 28-7 strength resolution.
    if (known_0 > any_1) {
      return StrengthBit{.val = Bit4::kZero, .s0 = known_0, .s1 = 0u};
    }
    if (known_1 > any_0) {
      return StrengthBit{.val = Bit4::kOne, .s0 = 0u, .s1 = known_1};
    }
    return StrengthBit{.val = Bit4::kX, .s0 = any_0, .s1 = any_1};
  }
};

// =============================================================================
// 2. Switch, Pull, Net-Delay, Driver-Strength & Alias IR
// =============================================================================

/// @brief IEEE 1800-2023 §28.7 / §28.8 / §28.10 switch primitive kinds.
enum class SwitchPrimKind : uint8_t {
  kNmos = 0,  ///< `nmos`
  kPmos,      ///< `pmos`
  kCmos,      ///< `cmos`
  kRnmos,     ///< `rnmos`
  kRpmos,     ///< `rpmos`
  kRcmos,     ///< `rcmos`
  kTran,      ///< `tran`
  kRtran,     ///< `rtran`
  kTranif0,   ///< `tranif0`
  kTranif1,   ///< `tranif1`
  kRtranif0,  ///< `rtranif0`
  kRtranif1,  ///< `rtranif1`
};

/// @brief Returns true if @p k is a passive bidirectional switch (`tran*`/`rtran*`).
/// @param k Switch primitive kind.
/// @return True for `tran`, `rtran`, `tranif0`, `tranif1`, `rtranif0`, or `rtranif1`.
[[nodiscard]] constexpr bool IsPassiveBidiSwitch(SwitchPrimKind k) noexcept {
  return k == SwitchPrimKind::kTran || k == SwitchPrimKind::kRtran ||
         k == SwitchPrimKind::kTranif0 || k == SwitchPrimKind::kTranif1 ||
         k == SwitchPrimKind::kRtranif0 || k == SwitchPrimKind::kRtranif1;
}

/// @brief Returns true if @p k is a resistive switch applying Table 28-8 attenuation.
/// @param k Switch primitive kind.
/// @return True for `rnmos`, `rpmos`, `rcmos`, `rtran`, `rtranif0`, or `rtranif1`.
[[nodiscard]] constexpr bool IsResistiveSwitch(SwitchPrimKind k) noexcept {
  return k == SwitchPrimKind::kRnmos || k == SwitchPrimKind::kRpmos ||
         k == SwitchPrimKind::kRcmos || k == SwitchPrimKind::kRtran ||
         k == SwitchPrimKind::kRtranif0 || k == SwitchPrimKind::kRtranif1;
}

/// @brief Returns the SystemVerilog keyword string for @p k.
/// @param k Switch primitive kind.
/// @return Lowercase keyword view (e.g. `"nmos"`, `"tranif1"`).
[[nodiscard]] constexpr std::string_view SwitchPrimKindName(SwitchPrimKind k) noexcept {
  switch (k) {
    case SwitchPrimKind::kNmos:
      return "nmos";
    case SwitchPrimKind::kPmos:
      return "pmos";
    case SwitchPrimKind::kCmos:
      return "cmos";
    case SwitchPrimKind::kRnmos:
      return "rnmos";
    case SwitchPrimKind::kRpmos:
      return "rpmos";
    case SwitchPrimKind::kRcmos:
      return "rcmos";
    case SwitchPrimKind::kTran:
      return "tran";
    case SwitchPrimKind::kRtran:
      return "rtran";
    case SwitchPrimKind::kTranif0:
      return "tranif0";
    case SwitchPrimKind::kTranif1:
      return "tranif1";
    case SwitchPrimKind::kRtranif0:
      return "rtranif0";
    case SwitchPrimKind::kRtranif1:
      return "rtranif1";
  }
  return "switch";
}

/// @brief Bit-slice endpoint on a physical signal (and optional backing `SimNet`).
struct SignalBitRef {
  SignalId signal = SignalId::Invalid();  ///< Target packed signal identifier.
  NetId net = NetId::Invalid();           ///< Backing multi-driver `SimNet` (if any).
  uint32_t lsb = 0;                       ///< Zero-based starting bit offset.
  uint32_t width = 1;                     ///< Connected bit width.
};

/// @brief Directed MOS (`nmos`/`pmos`/`cmos`/`r*`) or bidirectional passive (`tran*`) switch.
struct SwitchPrimitiveIR {
  SwitchPrimKind kind = SwitchPrimKind::kNmos;  ///< Switch primitive kind.
  ScopeId scope = ScopeId::Invalid();           ///< Owning hierarchical scope.
  std::string inst_name;                        ///< Instance name (may be synthesized).
  uint32_t width = 1;                           ///< Vector width of the switch array/terminals.
  SignalBitRef term_a;                          ///< Output (MOS) or terminal A (`tran*`).
  SignalBitRef term_b;                          ///< Data input (MOS) or terminal B (`tran*`).
  std::optional<SignalBitRef> ctrl_n;         ///< Primary control (`nmos`/`pmos`/`cmos`/`tranif`).
  std::optional<SignalBitRef> ctrl_p;         ///< P-channel control for `cmos`/`rcmos`.
  DriverId out_driver = DriverId::Invalid();  ///< Driver slot on `term_a` for directed MOS.
  DelayTuple delays;                          ///< Switch propagation delay tuple.
  double unit_to_precision_scale = 1.0;       ///< Scope timeunit-to-global-precision scale.
  SourceLoc loc = SourceLoc::Unknown();       ///< Declaration source location.
};

/// @brief IEEE 1800-2023 §28.10 `pullup` / `pulldown` primitive instance.
struct PullPrimitiveIR {
  bool is_pullup = true;                          ///< True for `pullup`, false for `pulldown`.
  ScopeId scope = ScopeId::Invalid();             ///< Owning hierarchical scope.
  std::string inst_name;                          ///< Instance name.
  SignalBitRef target;                            ///< Target net bit-slice endpoint.
  DriverId driver = DriverId::Invalid();          ///< Allocated driver slot on target net.
  StrengthLevel strength = StrengthLevel::kPull;  ///< Configured pull strength (default `pull`).
  SourceLoc loc = SourceLoc::Unknown();           ///< Declaration source location.
};

/// @brief IEEE 1800-2023 §10.11 `alias a = b [= c ...];` net alias group.
struct NetAliasIR {
  ScopeId scope = ScopeId::Invalid();    ///< Owning hierarchical scope.
  uint32_t width = 1;                    ///< Bit width shared by all aliased members.
  std::vector<SignalBitRef> members;     ///< Bidirectional aliased net bit-slices.
  SourceLoc loc = SourceLoc::Unknown();  ///< Declaration source location.
};

/// @brief Per-net charge strength, `#(rise, fall, turnoff/decay)` delay, and `trireg` metadata.
struct NetStrengthDelayIR {
  NetId net = NetId::Invalid();                            ///< Target `SimNet`.
  SignalId signal = SignalId::Invalid();                   ///< Target `SimSignal`.
  StrengthLevel charge_strength = StrengthLevel::kMedium;  ///< `trireg` charge strength.
  DelayTuple net_delay;                                    ///< Net propagation delay tuple.
  double unit_to_precision_scale = 1.0;  ///< Scope timeunit-to-global-precision scale.
  bool has_net_delay = false;            ///< True when `#delay` is present on the net.
  bool has_trireg_decay = false;         ///< True when `trireg` charge decay time is set.
  DelayTriplet trireg_decay;             ///< `trireg` charge decay delay triplet.
};

/// @brief Per-driver strength and `#(rise, fall, turnoff)` delay for gates, assigns, and UDPs.
struct DriverStrengthDelayIR {
  NetId net = NetId::Invalid();                  ///< Target `SimNet` (when net-driven).
  DriverId driver = DriverId::Invalid();         ///< Driver slot on `net`.
  SignalId direct_signal = SignalId::Invalid();  ///< Direct target signal (single-driver path).
  ProcessId proc = ProcessId::Invalid();         ///< Originating process ID.
  ScopeId scope = ScopeId::Invalid();            ///< Owning hierarchical scope.
  std::string prim_name;                         ///< Gate or continuous-assign label.
  DriveStrengthPair strength{};                  ///< Configured `(strength0, strength1)` pair.
  DelayTuple delays;                             ///< Inertial propagation delay tuple.
  double unit_to_precision_scale = 1.0;          ///< Scope timeunit-to-global-precision scale.
  bool has_strength = false;  ///< True when explicit non-default strength applies.
  bool has_delay = false;     ///< True when `#delay` is attached to this driver.
};

/// @brief Bidirectional synchronization bridge between a `SimArray` element and a proxy `SimNet`.
struct ArrayElemNetBridgeIR {
  ArrayId array = ArrayId::Invalid();           ///< Target unpacked `SimArray`.
  uint32_t linear_index = 0;                    ///< Flattened zero-based element index in `array`.
  SignalId proxy_signal = SignalId::Invalid();  ///< Synthetic net-backed proxy `SimSignal`.
  NetId proxy_net = NetId::Invalid();           ///< Backing `SimNet` for alias/switch resolution.
  DriverId array_driver = DriverId::Invalid();  ///< Dedicated driver slot fed by `SimArray` writes.
};

/// @brief Immutable gate/switch/strength/trireg/alias IR payload attached to `SimDesign`.
struct GateSwitchIR {
  std::vector<SwitchPrimitiveIR> switches;  ///< Elaborated MOS and bidirectional switches.
  std::vector<PullPrimitiveIR> pulls;       ///< Elaborated `pullup` and `pulldown` instances.
  std::vector<NetAliasIR> aliases;          ///< Elaborated §10.11 `alias` groups.
  std::vector<ArrayElemNetBridgeIR>
      array_bridges;                               ///< Unpacked array element to proxy net bridges.
  std::vector<NetStrengthDelayIR> net_meta;        ///< Net delay and `trireg` metadata table.
  std::vector<DriverStrengthDelayIR> driver_meta;  ///< Driver strength and delay metadata table.
  std::unordered_map<uint32_t, size_t> net_meta_by_net;      ///< `NetId.raw` -> `net_meta` index.
  std::unordered_map<uint64_t, size_t> driver_meta_by_key;   ///< `MakeDriverKey` -> index.
  std::unordered_map<uint32_t, size_t> driver_meta_by_proc;  ///< `ProcessId.raw` -> index.

  /// @brief Packs a `(NetId, DriverId)` pair into a 64-bit lookup key for `driver_meta_by_key`.
  /// @param n Target net identifier.
  /// @param d Driver slot identifier on @p n.
  /// @return Packed 64-bit composite key.
  [[nodiscard]] static constexpr uint64_t MakeDriverKey(NetId n, DriverId d) noexcept {
    return (static_cast<uint64_t>(n.raw) << 32u) | static_cast<uint64_t>(d.raw);
  }

  /// @brief Returns true if any switch, pull, alias, net metadata, driver metadata, or array
  ///        element net bridge is present.
  /// @return True when gate/switch/strength simulation features are active.
  [[nodiscard]] bool HasActiveFeatures() const noexcept {
    return !switches.empty() || !pulls.empty() || !aliases.empty() || !net_meta.empty() ||
           !driver_meta.empty() || !array_bridges.empty();
  }
};

}  // namespace svpp::ir
