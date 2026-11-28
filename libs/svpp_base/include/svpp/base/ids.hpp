// =============================================================================
// svpp/base/ids.hpp — Strong Dense Index Types for Zero-Pointer-Chasing Internals
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Rather than passing raw `uint32_t` indices or pointer graphs across compiler
// and simulator layers, `svl` wraps every dense table index in a distinct,
// zero-overhead `struct` tag (`SignalId`, `ScopeId`, `ProcessId`, etc.).
//
// Benefits for readers and performance:
//   1. Self-documenting signatures: you cannot accidentally swap a `SignalId`
//      and a `ProcessId` at a call site — the C++23 type system rejects it.
//   2. Cache-friendly SoA storage: every ID is a compact 4-byte dense index
//      into flat contiguous vectors (`StateBuffer`, `SimDesign`), making
//      snapshots (`what_if`) and Apple Silicon UMA GPU sharing trivial.
//   3. Zero runtime overhead: trivially copyable, standard layout, `constexpr`.
// =============================================================================

#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>

namespace svpp {

/// CRTP-free strong 32-bit dense index wrapper parameterized by a phantom tag.
template <typename Tag>
struct StrongId {
  static constexpr uint32_t kInvalid = std::numeric_limits<uint32_t>::max();

  uint32_t raw = kInvalid;

  constexpr StrongId() noexcept = default;
  constexpr explicit StrongId(uint32_t index) noexcept : raw(index) {}

  [[nodiscard]] static constexpr StrongId Invalid() noexcept { return StrongId{}; }
  [[nodiscard]] constexpr bool IsValid() const noexcept { return raw != kInvalid; }
  [[nodiscard]] constexpr size_t Index() const noexcept { return static_cast<size_t>(raw); }

  constexpr bool operator==(const StrongId&) const noexcept = default;
  constexpr auto operator<=>(const StrongId&) const noexcept = default;
};

struct FileIdTag {};
struct ScopeIdTag {};
struct SignalIdTag {};
struct ArrayIdTag {};
struct ProcessIdTag {};
struct StmtIdTag {};
struct PartitionIdTag {};
struct ClassIdTag {};
struct ObjectIdTag {};
struct NetIdTag {};
struct DriverIdTag {};

/// 1-based source file identifier (`0` is reserved for `SourceLoc::Unknown()`).
using FileId = StrongId<FileIdTag>;
/// Dense 0-based hierarchical scope identifier (module, interface, generate block).
using ScopeId = StrongId<ScopeIdTag>;
/// Dense 0-based packed signal/net/variable identifier in `StateBuffer`.
using SignalId = StrongId<SignalIdTag>;
/// Dense 0-based unpacked array identifier in `StateBuffer`.
using ArrayId = StrongId<ArrayIdTag>;
/// Dense 0-based behavioral or continuous-assignment process identifier.
using ProcessId = StrongId<ProcessIdTag>;
/// Dense 0-based IR statement identifier for `file:line` write attribution.
using StmtId = StrongId<StmtIdTag>;
/// Dense 0-based write-disjoint partition identifier in `PartitionPlan`.
using PartitionId = StrongId<PartitionIdTag>;
/// Dense 0-based elaborated SystemVerilog `class` type identifier.
using ClassId = StrongId<ClassIdTag>;
/// Dense 0-based heap-allocated SystemVerilog class instance handle (`0` == `null`).
using ObjectId = StrongId<ObjectIdTag>;
/// Dense 0-based multi-driver resolved net (`wire`/`tri`/`tri0`/`tri1`) identifier.
using NetId = StrongId<NetIdTag>;
/// Dense 0-based driver slot index within a multi-driver `SimNet`.
using DriverId = StrongId<DriverIdTag>;

}  // namespace svpp

template <typename Tag>
struct std::hash<svpp::StrongId<Tag>> {
  size_t operator()(svpp::StrongId<Tag> id) const noexcept { return std::hash<uint32_t>{}(id.raw); }
};
