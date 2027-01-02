// =============================================================================
// svpp/ir/types.hpp — Core Structural, Type, Scope, Net & Class IR Metadata
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Declares the expression-independent structural types of `svpp_ir`:
//   * `TimescaleInfo`, `SourceFileInfo`, IEEE 1735-2014 `IpProtectionRights`
//   * Packed/unpacked type & declaration records (`SimSignal`, `SimArray`,
//     `SimNet`, `SimEnumDef`, `SimScope`)
//   * Subprogram/class metadata (`SubprogramArgMeta`, `LocalSlotMeta`,
//     `ClassFieldMeta`, `SimClassDef`)
//
// Re-exported by `svpp/ir/design.hpp`. Zero dependency on `sv::syntax`/`sv::sema`.
// =============================================================================

/// @file types.hpp
/// @brief Core structural, timescale, IP-protection, signal, array, net, scope,
///        and class metadata types for `SimDesign`.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/ids.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/crv.hpp"

namespace svpp::ir {

/// @brief Phantom tag type distinguishing `TemplateId` from other `StrongId` handles.
struct TemplateIdTag {};

/// @brief Dense 0-based index into `SimDesign::process_templates`.
using TemplateId = StrongId<TemplateIdTag>;

/// @brief High-bit tag distinguishing template-relative signal/array slots from concrete IDs.
inline constexpr uint32_t kTemplateSlotBit = 0x8000'0000u;

/// @brief Returns true if @p id encodes a template-relative signal slot rather than a concrete ID.
/// @param id Signal identifier to inspect.
/// @return True iff @p id is valid and carries `kTemplateSlotBit`.
[[nodiscard]] constexpr bool IsTemplateSignalSlot(SignalId id) noexcept {
  return id.IsValid() && (id.raw & kTemplateSlotBit) != 0u;
}

/// @brief Encodes a 0-based template signal slot index as a tagged `SignalId`.
/// @param slot Zero-based index into `SimScope::template_sig_table`.
/// @return Tagged `SignalId` representing template signal slot @p slot.
[[nodiscard]] constexpr SignalId MakeTemplateSignalSlot(uint32_t slot) noexcept {
  return SignalId(slot | kTemplateSlotBit);
}

/// @brief Extracts the 0-based template signal slot index from a tagged `SignalId`.
/// @param id Tagged template signal slot identifier.
/// @return Zero-based index into `SimScope::template_sig_table`.
[[nodiscard]] constexpr uint32_t TemplateSignalSlotIndex(SignalId id) noexcept {
  return id.raw & ~kTemplateSlotBit;
}

/// @brief Resolves a possibly template-relative signal ID against a per-scope signal slot table.
/// @param id Concrete `SignalId` or tagged template signal slot.
/// @param sig_map Per-scope signal slot table (`SimScope::template_sig_table`).
/// @return Concrete `SignalId`, or `SignalId::Invalid()` if the slot is out of bounds.
[[nodiscard]] inline SignalId ResolveTemplateSignal(SignalId id,
                                                    std::span<const SignalId> sig_map) noexcept {
  if (!IsTemplateSignalSlot(id)) {
    return id;
  }
  const uint32_t idx = TemplateSignalSlotIndex(id);
  return (idx < sig_map.size()) ? sig_map[idx] : SignalId::Invalid();
}

/// @brief Returns true if @p id encodes a template-relative array slot rather than a concrete ID.
/// @param id Array identifier to inspect.
/// @return True iff @p id is valid and carries `kTemplateSlotBit`.
[[nodiscard]] constexpr bool IsTemplateArraySlot(ArrayId id) noexcept {
  return id.IsValid() && (id.raw & kTemplateSlotBit) != 0u;
}

/// @brief Encodes a 0-based template array slot index as a tagged `ArrayId`.
/// @param slot Zero-based index into `SimScope::template_arr_table`.
/// @return Tagged `ArrayId` representing template array slot @p slot.
[[nodiscard]] constexpr ArrayId MakeTemplateArraySlot(uint32_t slot) noexcept {
  return ArrayId(slot | kTemplateSlotBit);
}

/// @brief Extracts the 0-based template array slot index from a tagged `ArrayId`.
/// @param id Tagged template array slot identifier.
/// @return Zero-based index into `SimScope::template_arr_table`.
[[nodiscard]] constexpr uint32_t TemplateArraySlotIndex(ArrayId id) noexcept {
  return id.raw & ~kTemplateSlotBit;
}

/// @brief Resolves a possibly template-relative array ID against a per-scope array slot table.
/// @param id Concrete `ArrayId` or tagged template array slot.
/// @param arr_map Per-scope array slot table (`SimScope::template_arr_table`).
/// @return Concrete `ArrayId`, or `ArrayId::Invalid()` if the slot is out of bounds.
[[nodiscard]] inline ArrayId ResolveTemplateArray(ArrayId id,
                                                  std::span<const ArrayId> arr_map) noexcept {
  if (!IsTemplateArraySlot(id)) {
    return id;
  }
  const uint32_t idx = TemplateArraySlotIndex(id);
  return (idx < arr_map.size()) ? arr_map[idx] : ArrayId::Invalid();
}

/// @brief IEEE 1800-2023 §3.14.2.2 timescale unit and precision exponents (base-10 seconds).
struct TimescaleInfo {
  int32_t unit_exp = -9;       ///< Time unit exponent (e.g. `-9` for `1ns`).
  int32_t precision_exp = -9;  ///< Time precision exponent (e.g. `-12` for `1ps`).

  /// @brief Computes `10^{diff}` clamped to `[1, 10^{15}]` for non-negative @p diff.
  /// @param diff Base-10 exponent difference.
  /// @return Saturated power of ten (`1` when `diff <= 0`).
  [[nodiscard]] static constexpr uint64_t Pow10(int32_t diff) noexcept {
    if (diff <= 0) {
      return 1u;
    }
    uint64_t scale = 1u;
    const int32_t clamped = diff > 15 ? 15 : diff;
    for (int32_t i = 0; i < clamped; ++i) {
      scale *= 10u;
    }
    return scale;
  }

  /// @brief Number of local precision steps (`10^{precision_exp}` s) per timeunit.
  /// @return Precision steps per single local time unit.
  [[nodiscard]] constexpr uint64_t TicksPerUnit() const noexcept {
    return Pow10(unit_exp - precision_exp);
  }

  /// @brief Number of global simulation ticks (`10^{global_prec_exp}` s) per this scope's timeunit.
  /// @param global_prec_exp Global simulation precision exponent.
  /// @return Global ticks corresponding to one local time unit.
  [[nodiscard]] constexpr uint64_t GlobalTicksPerUnit(int32_t global_prec_exp) const noexcept {
    return Pow10(unit_exp - global_prec_exp);
  }

  /// @brief Number of global simulation ticks per this scope's precision step.
  /// @param global_prec_exp Global simulation precision exponent.
  /// @return Global ticks corresponding to one local precision step.
  [[nodiscard]] constexpr uint64_t GlobalTicksPerPrecisionStep(
      int32_t global_prec_exp) const noexcept {
    return Pow10(precision_exp - global_prec_exp);
  }
};

/// @brief Registered source file metadata indexed by `FileId`.
struct SourceFileInfo {
  uint32_t id = 0;            ///< Dense 1-based source file identifier.
  std::string path;           ///< Original file path or virtual buffer name.
  bool ip_protected = false;  ///< True when file originated from an IEEE 1735 protected envelope.
};

/// @brief IEEE 1735-2014 error-handling policy for diagnostics inside protected envelopes.
enum class IpErrorHandling : uint8_t {
  kRedact = 0,     ///< Redact source snippets & sensitive identifiers (default for protected IP).
  kHide = 1,       ///< Emit generic opaque error without line/column/detail.
  kDelegated = 2,  ///< Emit only the delegated error status with redacted source lines.
  kPlain = 3,      ///< Unredacted diagnostics (only when explicitly permitted by rights block).
};

/// @brief IEEE 1735-2014 parsed rights block governing visibility & introspection of a scope.
struct IpProtectionRights {
  bool allow_waveform = false;  ///< Permit VCD/FST/WaveDb dumping of internal signals.
  bool allow_vpi = false;       ///< Permit VPI handle/value/name introspection of internals.
  bool allow_debug = false;     ///< Permit breakpoints, force/deposit, source-loc trace.
  IpErrorHandling error_handling = IpErrorHandling::kRedact;  ///< Diagnostic redaction policy.
  /// Explicitly visible port/signal names granted via `viewport = (object = "...")`.
  std::vector<std::string> viewport_signals;

  /// @brief Checks whether @p local_name is explicitly exposed via a viewport grant.
  /// @param local_name Unqualified local signal or array name within the protected scope.
  /// @return True iff @p local_name matches an explicit viewport entry or wildcard `"*"`.
  [[nodiscard]] bool IsViewportSignal(std::string_view local_name) const noexcept {
    for (const std::string& vp : viewport_signals) {
      if (vp == local_name || vp == "*") {
        return true;
      }
    }
    return false;
  }
};

/// @brief Packed struct field bit-slice descriptor attached to `SimSignal`.
struct StructFieldInfo {
  std::string name;         ///< Member field identifier.
  uint32_t lsb_offset = 0;  ///< Zero-based bit offset from the enclosing struct LSB.
  uint32_t width = 1;       ///< Bit width of this member field.
  bool is_signed = false;   ///< True for signed member fields.
  bool four_state = true;   ///< True for 4-state member fields.
  bool is_real = false;     ///< True for IEEE-754 `real` fields inside struct/UDN payloads.

  /// @brief Member-wise equality comparison across all field descriptor attributes.
  /// @param other Right-hand descriptor to compare against.
  /// @return True iff all field attributes match identically.
  [[nodiscard]] bool operator==(const StructFieldInfo& other) const noexcept = default;
};

/// @brief Dynamic HVL handle category for simulation-only IEEE 1800-2023 types.
enum class HvlKind : uint8_t {
  kNone = 0,          ///< Plain integral/packed/real value (not an HVL handle).
  kEvent,             ///< Named synchronization `event`.
  kSemaphore,         ///< Built-in `semaphore` handle.
  kMailbox,           ///< Built-in `mailbox` handle.
  kQueue,             ///< Dynamic queue `T q[$]`.
  kDynArray,          ///< Dynamic array `T da[]`.
  kAssocArray,        ///< Associative array `T aa[K]`.
  kString,            ///< Dynamic `string` handle.
  kClassObject,       ///< OOP `class` object handle.
  kVirtualInterface,  ///< `virtual interface` scope handle.
  kProcess,           ///< Built-in `std::process` handle.
  kCovergroup,        ///< Instantiated `covergroup` handle.
  kFixedArrayRef,     ///< Reference wrapper around a fixed-size unpacked array.
};

/// @brief Elaborated SystemVerilog `enum` type metadata.
struct SimEnumDef {
  uint32_t id = 0;        ///< Dense enum type index.
  std::string name;       ///< Enum typedef or synthetic name.
  uint32_t width = 32;    ///< Base integral bit width.
  bool is_signed = true;  ///< Base integral signedness.
  std::vector<std::pair<std::string, Logic4>>
      members;  ///< Ordered `(enumerator_name, value)` list.
};

/// @brief Elaborated packed signal, variable, net, or HVL handle declaration.
struct SimSignal {
  SignalId id = SignalId::Invalid();      ///< Dense signal identifier in `SimDesign::signals`.
  ScopeId scope = ScopeId::Invalid();     ///< Owning hierarchical scope.
  std::string name;                       ///< Local unqualified declaration name.
  std::string full_path;                  ///< Dot-delimited hierarchical full path.
  uint32_t width = 1;                     ///< Packed bit width (>= 1).
  int32_t msb = 0;                        ///< Declared left/MSB range bound.
  int32_t lsb = 0;                        ///< Declared right/LSB range bound.
  bool is_signed = false;                 ///< True when signal has signed arithmetic semantics.
  bool four_state = true;                 ///< True for 4-state (`logic`/`reg`/`wire`).
  NetKind net_kind = NetKind::kVar;       ///< Variable vs resolved net kind.
  HvlKind hvl_kind = HvlKind::kNone;      ///< HVL handle category (`kNone` for packed RTL).
  ClassId class_id = ClassId::Invalid();  ///< Target class ID for `kClassObject` handles.
  std::optional<uint32_t> covergroup_id;  ///< Covergroup definition ID for `kCovergroup`.
  std::optional<uint32_t> enum_id;        ///< Enum definition ID when declared with an enum type.
  bool hvl_key_is_string = false;         ///< For `kAssocArray`: true if keyed by `string`.
  uint32_t hvl_key_width = 0;             ///< For `kAssocArray`: integral key width (`0` = `[*]`).
  bool hvl_key_signed = true;             ///< For `kAssocArray`: integral key signedness.
  ClassId hvl_key_class_id = ClassId::Invalid();  ///< For `kAssocArray`: class key type.
  std::optional<uint32_t> hvl_key_enum_id;        ///< For `kAssocArray`: enum key type.
  bool hvl_elem_is_string = false;                ///< True if container element type is `string`.
  bool hvl_elem_is_real = false;                  ///< True if container element type is `real`.
  HvlKind hvl_elem_kind = HvlKind::kNone;         ///< Inner collection kind for nested containers.
  uint32_t hvl_elem_width = 32;                   ///< Element bit width for HVL containers.
  bool hvl_elem_signed = true;                    ///< Element signedness for HVL containers.
  bool hvl_elem_four_state = false;               ///< Element 4-state flag for HVL containers.
  uint32_t queue_capacity = 0;                    ///< Bounded queue capacity (`bound + 1`, 0=inf).
  uint32_t elem_queue_capacity = 0;               ///< Inner queue capacity for nested queues.
  uint32_t fixed_array_size = 0;                  ///< Element count for fixed array handles.
  int64_t fixed_array_lo = 0;                     ///< Lowest declared index of fixed array.
  bool fixed_array_descending = false;            ///< True when fixed array range is descending.
  bool is_port = false;                           ///< True if signal is a module/interface port.
  bool is_input_port = false;                     ///< True if signal is an input port.
  bool is_inout = false;                          ///< True if signal is an inout port.
  bool is_ref = false;                            ///< True if signal is a `ref` port.
  bool has_explicit_init = false;                 ///< True if declared with an explicit initializer.
  Logic4 init_val = Logic4::AllX(1);              ///< Elaboration-time initial value.
  NetId backing_net = NetId::Invalid();           ///< Multi-driver `SimNet` backing this signal.
  /// Shared canonical packed struct member descriptors (`nullptr` for non-struct signals).
  std::shared_ptr<const std::vector<StructFieldInfo>> struct_fields;
  /// Bit offsets of 64-bit embedded handles inside unpacked struct signals/elements (for GC/clone).
  std::vector<uint32_t> embedded_handle_offsets;
  /// Container kinds parallel to `embedded_handle_offsets` (non-`kNone` for deep-cloned
  /// containers).
  std::vector<HvlKind> embedded_handle_kinds;
  SourceLoc loc = SourceLoc::Unknown();  ///< Declaration source location.
  bool is_real = false;          ///< True for IEEE-754 `real`/`shortreal`/`realtime` variables.
  bool is_shortreal = false;     ///< True for 32-bit IEEE-754 `shortreal`.
  bool is_user_nettype = false;  ///< True for IEEE 1800-2023 §6.6.7 user-defined `nettype`.
  bool is_const = false;         ///< True for `const` variables / static const class properties.
  bool ip_protected = false;     ///< True if declared inside an IEEE 1735-2014 protected scope.
  /// @brief Returns a non-owning view over the signal's packed struct member descriptors.
  /// @return Empty span when `struct_fields` is null or empty; otherwise all member descriptors.
  [[nodiscard]] std::span<const StructFieldInfo> StructFields() const noexcept {
    if (struct_fields == nullptr || struct_fields->empty()) {
      return {};
    }
    return *struct_fields;
  }

  /// @brief Assigns packed struct member descriptors, normalizing empty lists to `nullptr`.
  /// @param fields Shared descriptor list to attach (`nullptr` or empty clears the metadata).
  void SetStructFields(std::shared_ptr<const std::vector<StructFieldInfo>> fields) noexcept {
    if (fields == nullptr || fields->empty()) {
      struct_fields.reset();
    } else {
      struct_fields = std::move(fields);
    }
  }
};

/// @brief Metadata record for a collapsed input/output port aliased onto a parent `SimSignal`.
struct SimSignalAlias {
  ScopeId scope = ScopeId::Invalid();     ///< Owning child scope declaring this aliased port.
  std::string name;                       ///< Local unqualified port name in `scope`.
  std::string full_path;                  ///< Dot-delimited hierarchical full path of this alias.
  SignalId target = SignalId::Invalid();  ///< Canonical physical `SimSignal` backing this alias.
  NetKind net_kind = NetKind::kVar;       ///< Declared variable vs net kind on the child port.
  bool is_port = false;                   ///< True when this alias represents a module port.
  bool is_input_port = false;             ///< True when this alias is an `input` port.
  bool is_inout = false;                  ///< True when this alias is an `inout` port.
  bool ip_protected = false;              ///< True if inside an IEEE 1735-2014 protected scope.
};

/// @brief Declared range and element count for one unpacked array dimension.
struct ArrayDimInfo {
  int32_t left = 0;    ///< Left declared index bound.
  int32_t right = 0;   ///< Right declared index bound.
  uint32_t count = 0;  ///< Number of elements along this dimension.
};

/// @brief Elaborated fixed-size unpacked array descriptor.
struct SimArray {
  ArrayId id = ArrayId::Invalid();         ///< Dense array identifier in `SimDesign::arrays`.
  ScopeId scope = ScopeId::Invalid();      ///< Owning hierarchical scope.
  std::string name;                        ///< Local unqualified array name.
  std::string full_path;                   ///< Dot-delimited hierarchical full path.
  uint32_t elem_width = 1;                 ///< Bit width of each unpacked element.
  bool elem_signed = false;                ///< True when elements have signed semantics.
  bool elem_four_state = true;             ///< True for 4-state element storage.
  NetKind net_kind = NetKind::kVar;        ///< Net resolution kind (`kVar` for variable arrays).
  bool elem_is_real = false;               ///< True for `real` / IEEE-754 floating-point elements.
  HvlKind hvl_elem_kind = HvlKind::kNone;  ///< Non-`kNone` when array elements are HVL handles.
  std::vector<ArrayDimInfo> dims;          ///< Unpacked dimension bounds (outermost first).
  uint32_t total_elems = 0;                ///< Product of all dimension element counts.
  Logic4 elem_init = Logic4::AllX(1);      ///< Default initial value for every element.
  SourceLoc loc = SourceLoc::Unknown();    ///< Declaration source location.
  bool ip_protected = false;               ///< True if inside an IEEE 1735-2014 protected scope.
  std::vector<uint32_t> embedded_handle_offsets;  ///< Bit LSBs of embedded 64-bit handle fields.

  /// @brief Converts a user SV index @p idx along dimension @p dim_idx into a 0-based
  ///        normalized offset.
  /// @param dim_idx Zero-based dimension index into `dims`.
  /// @param idx User-supplied SystemVerilog array subscript.
  /// @return Zero-based offset within the dimension, or `std::nullopt` if out of bounds.
  [[nodiscard]] std::optional<uint32_t> NormalizeIndex(size_t dim_idx, int64_t idx) const noexcept {
    if (dim_idx >= dims.size()) {
      return std::nullopt;
    }
    const ArrayDimInfo& d = dims[dim_idx];
    if (d.left <= d.right) {
      if (idx < d.left || idx > d.right) {
        return std::nullopt;
      }
      return static_cast<uint32_t>(idx - d.left);
    }
    if (idx > d.left || idx < d.right) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(d.left - idx);
  }
};

/// @brief Driver slot descriptor within a multi-driver resolved `SimNet`.
struct NetDriverSlot {
  DriverId id = DriverId::Invalid();     ///< Dense driver index within the owning `SimNet`.
  uint32_t bit_lsb = 0;                  ///< Slice LSB on target net (`0` for full-net driver).
  uint32_t width = 1;                    ///< Slice width on target net.
  SourceLoc loc = SourceLoc::Unknown();  ///< Source location of the continuous driver.
};

/// @brief Multi-driver resolved net (IEEE 1800-2023 §6.6: `wire`/`tri`/`tri0`/`tri1` & UDN).
struct SimNet {
  NetId id = NetId::Invalid();            ///< Dense net identifier in `SimDesign::nets`.
  SignalId signal = SignalId::Invalid();  ///< Backing resolved signal updated after resolution.
  NetKind kind = NetKind::kWire;          ///< IEEE 1800 net resolution kind.
  uint32_t width = 1;                     ///< Net bit width.
  bool is_real = false;                   ///< True for `wreal` or `nettype real`.
  std::optional<uint32_t> resolution_fn;  ///< IEEE §6.6.7 UDN `with <resolve_fn>` subprogram ID.
  std::vector<NetDriverSlot> drivers;     ///< Registered continuous/gate/switch drivers.
};

/// @brief Elaborated hierarchical instance scope (module, interface, program, checker, generate).
struct SimScope {
  ScopeId id = ScopeId::Invalid();       ///< Dense scope identifier in `SimDesign::scopes`.
  ScopeId parent = ScopeId::Invalid();   ///< Parent scope (`Invalid` for top-level roots).
  std::string name;                      ///< Local instance or block name.
  std::string full_path;                 ///< Dot-delimited hierarchical full path.
  std::string module_name;               ///< Definition name (module/interface/program/checker).
  TimescaleInfo timescale{};             ///< Active timescale for delays inside this scope.
  bool has_timescale = false;            ///< True when explicit timescale applies to this scope.
  bool is_program = false;               ///< True for IEEE 1800 §24 `program` reactive scopes.
  bool is_checker = false;               ///< True for IEEE 1800 §17 `checker` scopes.
  bool ip_protected = false;             ///< True if elaborated from an IEEE 1735 protected region.
  IpProtectionRights ip_rights{};        ///< Active IEEE 1735-2014 rights block when protected.
  std::vector<ScopeId> children;         ///< Direct child scopes in elaboration order.
  std::vector<SignalId> signals;         ///< Direct signals declared in this scope.
  std::vector<uint32_t> signal_aliases;  ///< Collapsed port aliases in `SimDesign::signal_aliases`.
  std::vector<ArrayId> arrays;           ///< Direct unpacked arrays declared in this scope.
  std::vector<SignalId> template_sig_table;  ///< Canonical signal slot table for `ProcessTemplate`.
  std::vector<ArrayId> template_arr_table;   ///< Canonical array slot table for `ProcessTemplate`.
  std::vector<std::pair<std::string, Logic4>> localparams;  ///< Elaborated params/localparams.
  std::unordered_map<std::string, uint32_t> subprograms;    ///< Local name -> `SubprogramId`.
};

/// @brief Subprogram formal argument direction (IEEE 1800-2023 §13.5).
enum class ArgDir : uint8_t {
  kInput,   ///< Pass-by-value `input` argument.
  kOutput,  ///< Copy-out `output` argument.
  kInout,   ///< Copy-in/copy-out `inout` argument.
  kRef,     ///< Pass-by-reference `ref` argument.
};

/// @brief IEEE 1800-2023 §35 DPI-C marshaling type tag for formal arguments and returns.
enum class DpiTypeKind : uint8_t {
  kVoid = 0,        ///< `void` return type.
  kInt32,           ///< Signed 32-bit `int`.
  kUint32,          ///< Unsigned 32-bit `int unsigned`.
  kInt64,           ///< 64-bit `longint`.
  kReal,            ///< IEEE-754 `double` (`real`).
  kShortReal,       ///< IEEE-754 `float` (`shortreal`).
  kString,          ///< NUL-terminated `const char*` (`string`).
  kLogicVec,        ///< 4-state packed vector (`svLogicVecVal*`).
  kBitVec,          ///< 2-state packed vector (`svBitVecVal*`).
  kChandle,         ///< Opaque C pointer (`void*`).
  kLogicScalar,     ///< 1-bit 4-state `svLogic`.
  kBitScalar,       ///< 1-bit 2-state `svBit`.
  kInt8,            ///< 8-bit `byte` (`int8_t`/`uint8_t`).
  kInt16,           ///< 16-bit `shortint` (`int16_t`/`uint16_t`).
  kUnpackedStruct,  ///< Unpacked struct passed by pointer (`struct S*`).
};

/// @brief Recursive IEEE 1800-2023 §35.5.5 / §35.5.6 C-ABI field layout descriptor for
///        unpacked struct DPI-C parameters.
struct DpiStructFieldLayout {
  std::string name;                            ///< Member field identifier.
  DpiTypeKind dpi_type = DpiTypeKind::kInt32;  ///< Canonical C-ABI field type category.
  uint32_t sv_lsb_offset = 0;  ///< Zero-based bit LSB offset inside the SV `Logic4` payload.
  uint32_t width = 32;         ///< Packed bit width of one element (leaf or nested struct).
  bool is_signed = false;      ///< True for signed integral fields.
  bool four_state = false;     ///< True for 4-state fields.
  std::vector<ArrayDimInfo> unpacked_dims;   ///< Fixed unpacked dims on this field (outer first).
  std::vector<DpiStructFieldLayout> fields;  ///< Nested member fields when `kUnpackedStruct`.
};

/// @brief Formal parameter metadata for a `SimSubprogram`.
struct SubprogramArgMeta {
  std::string name;             ///< Formal argument identifier.
  ArgDir dir = ArgDir::kInput;  ///< Parameter direction (`input`/`output`/`inout`/`ref`).
  bool is_const = false;        ///< True for `const ref` read-only parameters.
  uint32_t local_slot = 0;      ///< Bound slot index in `SimSubprogram::locals`.
  uint32_t width = 32;          ///< Packed bit width of the parameter.
  bool is_signed = false;       ///< Signedness flag.
  bool four_state = true;       ///< True for 4-state integral parameters.
  bool is_real = false;         ///< True for `real`/`realtime` parameters.
  bool is_shortreal = false;    ///< True for `shortreal` parameters.
  bool is_open_array = false;   ///< True for DPI-C open array `[]` parameters.
  DpiTypeKind dpi_type = DpiTypeKind::kInt32;  ///< DPI-C ABI marshaling category.
  std::vector<ArrayDimInfo> dpi_fixed_dims;    ///< Fixed unpacked dims for non-open DPI arrays.
  std::vector<DpiStructFieldLayout>
      dpi_struct_fields;  ///< Recursive field layout tree when `dpi_type == kUnpackedStruct`.
};

/// @brief Declared dimension descriptor for one unpacked dimension of a container/field/local.
struct ClassFieldDim {
  HvlKind kind = HvlKind::kNone;  ///< Container kind for this unpacked dimension.
  uint32_t fixed_size = 0;        ///< Element count for fixed-size dimensions (`0`=dyn).
  int64_t fixed_lo = 0;           ///< Lowest declared index for fixed-size dimensions.
  bool fixed_descending = false;  ///< True when fixed-size range is descending.
  uint32_t queue_capacity = 0;    ///< Bounded queue capacity (`bound + 1`, `0`=inf).
  bool key_is_string = false;     ///< For `kAssocArray`: true if keyed by `string`.
  uint32_t key_width = 0;         ///< For `kAssocArray`: integral key width (`0` = `[*]`).
  bool key_signed = true;         ///< For `kAssocArray`: integral key signedness.
  ClassId key_class_id = ClassId::Invalid();  ///< For `kAssocArray`: class key type.
  std::optional<uint32_t> key_enum_id;        ///< For `kAssocArray`: enum key type.
};

/// @brief Automatic/static local variable slot metadata inside a process, subprogram, or SVA.
struct LocalSlotMeta {
  std::string name;                               ///< Local variable name.
  uint32_t width = 32;                            ///< Bit width of scalar/vector storage.
  bool is_signed = true;                          ///< Signedness flag.
  bool four_state = false;                        ///< True for 4-state locals.
  bool is_real = false;                           ///< True for `real`/`shortreal` locals.
  HvlKind hvl_kind = HvlKind::kNone;              ///< Dynamic HVL container/handle category.
  ClassId class_id = ClassId::Invalid();          ///< Target class ID for class-handle locals.
  std::optional<uint32_t> covergroup_id;          ///< Covergroup ID for covergroup locals.
  std::optional<uint32_t> enum_id;                ///< Enum type ID if typed as an enum.
  uint32_t hvl_elem_width = 32;                   ///< Element bit width for HVL container locals.
  bool hvl_elem_signed = true;                    ///< Element signedness for HVL container locals.
  bool hvl_elem_four_state = false;               ///< Element 4-state flag for container locals.
  bool hvl_key_is_string = false;                 ///< True for string-keyed associative arrays.
  uint32_t hvl_key_width = 0;                     ///< Integral assoc key width (`0` = `[*]`).
  bool hvl_key_signed = true;                     ///< Integral assoc key signedness.
  ClassId hvl_key_class_id = ClassId::Invalid();  ///< Class key type for class-keyed assoc arrays.
  std::optional<uint32_t> hvl_key_enum_id;        ///< Enum key type for enum-keyed assoc arrays.
  bool hvl_elem_is_string = false;                ///< True when container elements are `string`.
  bool hvl_elem_is_real = false;                  ///< True when container elements are `real`.
  HvlKind hvl_elem_kind = HvlKind::kNone;         ///< Inner collection kind for nested containers.
  uint32_t queue_capacity = 0;                    ///< Queue upper bound + 1 (`0` = unbounded).
  uint32_t elem_queue_capacity = 0;               ///< Inner queue bound + 1 for nested queues.
  uint32_t fixed_array_size = 0;                  ///< Element count for local fixed arrays.
  int64_t fixed_array_lo = 0;                     ///< Lowest declared index for local fixed arrays.
  bool fixed_array_descending = false;            ///< True when fixed array range is descending.
  Logic4 init_val = Logic4::Zero(32, true);       ///< Default initialization value.
  std::string init_str;                           ///< Default string initializer for `kString`.
  std::vector<uint32_t> embedded_handle_offsets;  ///< Bit LSBs of 64-bit string/handle fields.
  std::vector<HvlKind> embedded_handle_kinds;     ///< Container kinds parallel to handle offsets.
  std::vector<ClassFieldDim> unpacked_dims;       ///< Unpacked dimension descriptors (outer first).
};

/// @brief IEEE 1800-2023 §8.18 / §8.19 access control qualifiers on a class member.
struct ClassMemberAccess {
  bool is_local = false;        ///< True for `local` class members.
  bool is_protected = false;    ///< True for `protected` class members.
  bool is_const = false;        ///< True for IEEE 1800-2023 §8.19 `const` class property.
  bool has_const_init = false;  ///< True for global `const` with declaration initializer.
  bool is_virtual = false;      ///< True for `virtual` (or inherited virtual) methods (§8.20).
  ClassId owner_class = ClassId::Invalid();  ///< Declaring class that owns access visibility.
};

/// @brief Instance property layout and type metadata inside a `SimClassDef`.
struct ClassFieldMeta {
  std::string name;                                ///< Member field name.
  uint32_t field_index = 0;                        ///< Zero-based slot index inside object payload.
  uint32_t width = 32;                             ///< Bit width of scalar/vector field.
  bool is_signed = true;                           ///< Signedness flag.
  bool four_state = false;                         ///< True for 4-state fields.
  bool is_real = false;                            ///< True for `real`/`shortreal` fields.
  HvlKind hvl_kind = HvlKind::kNone;               ///< Dynamic HVL container/handle category.
  ClassId class_id = ClassId::Invalid();           ///< Target class ID for class-handle fields.
  std::optional<uint32_t> enum_id;                 ///< Enum type ID if typed as an enum.
  std::optional<uint32_t> covergroup_id;           ///< Covergroup ID for embedded covergroups.
  RandQualifier rand_qual = RandQualifier::kNone;  ///< `rand`/`randc` randomization qualifier.
  bool is_array = false;                           ///< True for array-valued fields.
  bool is_dynamic_array = false;                   ///< True for dynamic/queue array fields.
  uint32_t queue_capacity = 0;                     ///< Bounded queue capacity (`bound + 1`, 0=inf).
  uint32_t elem_queue_capacity = 0;                ///< Inner queue capacity for nested queues.
  uint32_t fixed_array_size = 0;                   ///< Element count for fixed array fields.
  int64_t fixed_array_lo = 0;                     ///< Lowest declared index for fixed array fields.
  bool fixed_array_descending = false;            ///< True when fixed array range is descending.
  uint32_t elem_width = 32;                       ///< Element bit width for array fields.
  bool elem_signed = true;                        ///< Element signedness for array fields.
  bool hvl_key_is_string = false;                 ///< True for string-keyed assoc array fields.
  uint32_t hvl_key_width = 0;                     ///< Integral assoc key width (`0` = `[*]`).
  bool hvl_key_signed = true;                     ///< Integral assoc key signedness.
  ClassId hvl_key_class_id = ClassId::Invalid();  ///< Class key type for assoc array fields.
  std::optional<uint32_t> hvl_key_enum_id;        ///< Enum key type for assoc array fields.
  bool hvl_elem_is_string = false;                ///< True when container elements are `string`.
  HvlKind hvl_elem_kind = HvlKind::kNone;         ///< Inner collection kind for nested containers.
  bool is_local = false;                          ///< True for `local` field visibility.
  bool is_protected = false;                      ///< True for `protected` field visibility.
  bool is_const = false;                          ///< True for IEEE 1800-2023 §8.19 `const` field.
  bool has_const_init = false;                    ///< True for global `const` with initializer.
  ClassId owner_class = ClassId::Invalid();       ///< Declaring class for visibility checks.
  Logic4 init_val = Logic4::Zero(32, true);       ///< Default value written at construction.
  std::string init_str;                           ///< Default string initializer for `kString`.
  bool init_new = false;                          ///< True for inline `= new(...)` field init.
  std::vector<uint32_t> embedded_handle_offsets;  ///< Bit LSBs of 64-bit string/handle fields.
  std::vector<HvlKind> embedded_handle_kinds;     ///< Container kinds parallel to handle offsets.
  std::vector<ClassFieldDim> unpacked_dims;       ///< Unpacked dimension descriptors (outer first).
  uint32_t packed_dim_count = 0;                  ///< Explicit packed dims of leaf element type.
  int32_t elem_msb = 0;                           ///< Declared left/MSB bound of packed element.
  int32_t elem_lsb = 0;                           ///< Declared right/LSB bound of packed element.
  bool hvl_elem_is_real = false;                  ///< True when container leaf elements are `real`.
  bool hvl_elem_is_handle = false;  ///< True when container leaf elements are handles.
};

/// @brief Elaborated SystemVerilog OOP `class` / `interface class` descriptor.
struct SimClassDef {
  ClassId id = ClassId::Invalid();                          ///< Dense class identifier.
  std::string name;                                         ///< Qualified class type name.
  bool is_virtual = false;                                  ///< True for `virtual class`.
  bool is_interface_class = false;                          ///< True for `interface class`.
  ClassId base_class = ClassId::Invalid();                  ///< Single inheritance parent.
  std::vector<ClassId> implemented_interfaces;              ///< Implemented interface classes.
  std::vector<ClassFieldMeta> fields;                       ///< Flattened field layout table.
  std::unordered_map<std::string, uint32_t> field_index;    ///< Field name -> slot index.
  std::unordered_map<std::string, SignalId> static_fields;  ///< Static property -> SignalId.
  std::unordered_map<std::string, ClassMemberAccess> static_field_access;  ///< Static field access.
  std::unordered_map<std::string, uint32_t> static_methods;  ///< Static method -> subprog ID.
  std::unordered_map<std::string, ClassMemberAccess> static_method_access;  ///< Static method ACL.
  std::unordered_map<std::string, uint32_t> vtable;                  ///< Method name -> subprog ID.
  std::unordered_map<std::string, ClassMemberAccess> method_access;  ///< Instance method ACL.
  std::vector<std::string> unimplemented_pure_virtuals;              ///< Remaining pure virtuals.
  std::optional<uint32_t> constructor_id;                            ///< Subprogram ID of `new()`.
};

}  // namespace svpp::ir
