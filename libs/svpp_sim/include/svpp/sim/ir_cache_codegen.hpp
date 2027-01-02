// =============================================================================
// svpp/sim/ir_cache_codegen.hpp — Compiled SimDesign IR Cache, Native Fused
// C++20 Codegen Tier, Standalone C/DPI-C Library Export & SEC Validation
// =============================================================================

/// @file ir_cache_codegen.hpp
/// @brief Compiled `SimDesign` binary IR caching, native fused C++20 code
///        generation, standalone C ABI shared-library export, and formal
///        sequential equivalence checking (SEC) miter generation.
///
/// Provides four related compilation and verification services:
/// - SHA-256 content/schema-fingerprinted binary caching of `ir::SimDesign`.
/// - Static 2-state soundness checking and fused 4-state/2-state C++20 model
///   emission with zero `svpp` header dependencies.
/// - Standalone shared-library compilation and RAII dynamic loading
///   (`NativeModelHandle`).
/// - Btor2 sequential equivalence miter emission and formal SEC validation.

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// @brief Canonical binary `.ircache` format schema version shared by the core
///        serializer/deserializer and CLI cache key computation.
inline constexpr uint32_t kIrCacheSchemaVersion = 19u;

/// @brief Highest valid `ir::HvlKind` enumerator for `.ircache` codec bounds and fingerprinting.
inline constexpr ir::HvlKind kMaxHvlKind = ir::HvlKind::kFixedArrayRef;

/// @brief Highest valid `ir::SysFuncKind` enumerator for `.ircache` codec bounds and fingerprinting.
inline constexpr ir::SysFuncKind kMaxSysFuncKind = ir::SysFuncKind::kSystem;

/// @brief Highest valid `ir::DpiTypeKind` enumerator for `.ircache` codec bounds and
///        fingerprinting.
inline constexpr ir::DpiTypeKind kMaxDpiTypeKind = ir::DpiTypeKind::kUnpackedStruct;

/// @brief Computes the compile-time 64-bit FNV-1a structural layout fingerprint for `.ircache`.
///
/// Folds `kIrCacheSchemaVersion`, core IR structure sizes (`SimSignal`, `SimArray`,
/// `SimClockingBlock`, `LocalSlotMeta`, `SubprogramArgMeta`, `IrExpr`, `IrStmt`, `GlsTimingIR`, `UdpDefIR`,
/// `UdpInstanceIR`, `SpecifyPathIR`, `TimingCheckIR`, `GateSwitchIR`, `SwitchPrimitiveIR`,
/// `PullPrimitiveIR`, `NetAliasIR`, `NetStrengthDelayIR`, `DriverStrengthDelayIR`,
/// `ArrayElemNetBridgeIR`, `CIndexedPathHop`, `CArrayIndexExpr`, `CArraySizeExpr`,
/// `ForeachConstraintItem`), maximum enum enumerators (`HvlKind`, `SysFuncKind`, `DpiTypeKind`,
/// `GlsEdgeKind`, `TimingCheckKind`, `SwitchPrimKind`, `StrengthLevel`), `IrExpr::node` and
/// `IrStmt::node` variant alternative counts, and `SVPP_VERSION` (when defined) so any ABI or IR
/// layout change automatically invalidates stale `.ircache` artifacts.
/// @return Deterministic 64-bit structural layout fingerprint for the current build.
[[nodiscard]] constexpr uint64_t ComputeIrCacheStructuralFingerprint() noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix_u64 = [&](uint64_t v) noexcept {
    for (uint32_t i = 0; i < 8u; ++i) {
      h ^= (v >> (i * 8u)) & 0xFFu;
      h *= 1099511628211ULL;
    }
  };
  mix_u64(static_cast<uint64_t>(kIrCacheSchemaVersion));
  mix_u64(static_cast<uint64_t>(sizeof(ir::SimSignal)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::SimArray)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::SimClockingBlock)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::LocalSlotMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::SubprogramArgMeta)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::IrExpr)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::IrStmt)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::GlsTimingIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::UdpDefIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::UdpInstanceIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::SpecifyPathIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::TimingCheckIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::GateSwitchIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::SwitchPrimitiveIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::PullPrimitiveIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::NetAliasIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::NetStrengthDelayIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::DriverStrengthDelayIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::ArrayElemNetBridgeIR)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::CIndexedPathHop)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::CArrayIndexExpr)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::CArraySizeExpr)));
  mix_u64(static_cast<uint64_t>(sizeof(ir::ForeachConstraintItem)));
  mix_u64(static_cast<uint64_t>(kMaxHvlKind));
  mix_u64(static_cast<uint64_t>(kMaxSysFuncKind));
  mix_u64(static_cast<uint64_t>(kMaxDpiTypeKind));
  mix_u64(static_cast<uint64_t>(ir::GlsEdgeKind::kEdgex0));
  mix_u64(static_cast<uint64_t>(ir::TimingCheckKind::kFullSkew));
  mix_u64(static_cast<uint64_t>(ir::SwitchPrimKind::kRtranif1));
  mix_u64(static_cast<uint64_t>(ir::StrengthLevel::kSupply));
  mix_u64(static_cast<uint64_t>(std::variant_size_v<decltype(ir::IrExpr::node)>));
  mix_u64(static_cast<uint64_t>(std::variant_size_v<decltype(ir::IrStmt::node)>));
#ifdef SVPP_VERSION
  constexpr std::string_view kVer = SVPP_VERSION;
  mix_u64(static_cast<uint64_t>(kVer.size()));
  for (const char c : kVer) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(c));
    h *= 1099511628211ULL;
  }
#endif
  return h;
}

/// @brief Compile-time structural layout fingerprint folded into `.ircache` digests and CLI keys.
inline constexpr uint64_t kIrCacheLayoutFingerprint = ComputeIrCacheStructuralFingerprint();

/// @brief Integrity metadata for a serialized `svpp::ir::SimDesign` binary cache.
struct IrCacheMetadata {
  uint32_t schema_version = kIrCacheSchemaVersion;  ///< Binary IR cache format version number.
  uint64_t layout_fingerprint =
      kIrCacheLayoutFingerprint;   ///< Compile-time 64-bit structural layout fingerprint.
  uint64_t payload_bytes = 0u;     ///< Size of the serialized IR payload in bytes.
  std::string content_sha256;      ///< Lowercase 64-char SHA-256 hex digest of the payload.
  std::string source_fingerprint;  ///< Caller-supplied source fingerprint stored in the cache.
};

/// @brief Computes a lowercase 64-character FIPS 180-4 SHA-256 hex digest over raw bytes.
/// @param data Input byte span to hash.
/// @return Lowercase 64-character hexadecimal SHA-256 digest string.
[[nodiscard]] std::string ComputeSha256Hex(std::span<const uint8_t> data);

/// @brief Computes a lowercase 64-character FIPS 180-4 SHA-256 hex digest over a string view.
/// @param text Input character sequence to hash.
/// @return Lowercase 64-character hexadecimal SHA-256 digest string.
[[nodiscard]] std::string ComputeSha256Hex(std::string_view text);

/// @brief Serializes an elaborated `ir::SimDesign` to a binary IR cache with SHA-256 content and
///        schema fingerprinting.
/// @param design Elaborated simulation design IR to serialize.
/// @param path Destination filesystem path for the cache file.
/// @param source_fingerprint Optional caller-computed source fingerprint embedded for staleness
///                           detection.
/// @return Populated `IrCacheMetadata` on success, or an I/O / serialization error.
[[nodiscard]] Result<IrCacheMetadata> SaveSimDesignCache(const ir::SimDesign& design,
                                                         const std::filesystem::path& path,
                                                         std::string_view source_fingerprint = {});

/// @brief Loads and validates a binary `ir::SimDesign` cache, rejecting corrupted digests, schema
///        mismatches, or stale source fingerprints.
/// @param path Source filesystem path of the binary cache file.
/// @param expected_source_fingerprint Optional expected source fingerprint; when non-empty, a
///                                    mismatch causes loading to fail.
/// @param out_meta Optional pointer receiving decoded `IrCacheMetadata` on success.
/// @return Deserialized `ir::SimDesign`, or an error status on corruption or staleness.
[[nodiscard]] Result<ir::SimDesign> LoadSimDesignCache(
    const std::filesystem::path& path, std::string_view expected_source_fingerprint = {},
    IrCacheMetadata* out_meta = nullptr);

/// @brief Serializes an elaborated `ir::SimDesign` into an in-memory binary buffer prefixed with
///        `kIrCacheSchemaVersion` and `kIrCacheLayoutFingerprint`.
/// @param design Elaborated simulation design IR to serialize.
/// @return Encoded binary payload buffer, or an error status on serialization failure.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeSimDesignToBuffer(const ir::SimDesign& design);

/// @brief Deserializes and validates an `ir::SimDesign` from an in-memory binary buffer produced
///        by `SerializeSimDesignToBuffer()`.
/// @param payload Encoded binary buffer including schema version and layout fingerprint prefix.
/// @return Validated `ir::SimDesign` with rebuilt path indices and precomputed expression types,
///         or an error status on corruption or schema/fingerprint mismatch.
[[nodiscard]] Result<ir::SimDesign> DeserializeSimDesignFromBuffer(
    std::span<const uint8_t> payload);

/// @brief Native C++20 codegen tier specialization mode.
enum class NativeCodegenMode : uint8_t {
  kFused4State = 0,  ///< Full IEEE 1800 4-state `(aval, bval)` fused combinational + FF tier.
  kFused2State = 1,  ///< Specialized 2-state `uint64_t` fused tier (when proved `bval == 0`).
};

/// @brief Configuration options controlling standalone native C++20 model emission.
struct NativeCodegenOptions {
  NativeCodegenMode mode = NativeCodegenMode::kFused4State;  ///< Target 4-state or 2-state tier.
  std::string model_prefix = "svpp_model";  ///< C symbol prefix for exported ABI functions.
  bool enable_dpi_c_helpers = true;         ///< Emit optional C/DPI-C wrapper helpers.
};

/// @brief Generated standalone C/C++20 artifacts for native execution or external embedding.
struct NativeExportArtifacts {
  std::filesystem::path header_path;  ///< Generated C ABI header path.
  std::filesystem::path source_path;  ///< Generated fused C++20 implementation path.
  NativeCodegenMode mode =
      NativeCodegenMode::kFused4State;        ///< Actual emitted specialization mode.
  bool proved_two_state = false;              ///< True when static analysis proved 2-state safety.
  std::vector<std::string> exported_signals;  ///< Ordered hierarchical names of exported signals.
};

/// @brief Static soundness check for 2-state native codegen specialization.
///
/// Returns true if and only if every non-HVL signal in @p design is 2-state
/// (`!four_state`), `<= 64` bits wide, single-driver, and force-free.
/// @param design Elaborated simulation design IR to inspect.
/// @return True when 2-state specialization is statically sound.
[[nodiscard]] bool CanSpecializeDesignTwoState(const ir::SimDesign& design) noexcept;

/// @brief Emits a standalone C ABI header and fused C++20 implementation for @p design.
///
/// Emitted sources have zero dependency on `svpp` headers and compile with
/// `-std=c++20 -O2 -ffp-contract=off`.
/// @param design Elaborated simulation design IR to emit.
/// @param output_dir Output directory where header and source files are written.
/// @param opts Native code generation options.
/// @return `NativeExportArtifacts` describing generated paths and signals, or an error status.
[[nodiscard]] Result<NativeExportArtifacts> EmitNativeFusedModel(
    const ir::SimDesign& design, const std::filesystem::path& output_dir,
    const NativeCodegenOptions& opts = {});

/// @brief Compiles generated standalone C++20 export artifacts into a loadable shared library
///        (`.dylib` / `.so`) using `-std=c++20 -O2 -ffp-contract=off`.
/// @param artifacts Generated source and header artifact paths from `EmitNativeFusedModel()`.
/// @param output_lib Destination path for the compiled shared library.
/// @return Path to the compiled shared library on success, or a compiler/I/O error status.
[[nodiscard]] Result<std::filesystem::path> CompileNativeEmbedLibrary(
    const NativeExportArtifacts& artifacts, const std::filesystem::path& output_lib);

/// @brief RAII handle driving a dynamically loaded standalone C ABI exported model.
class NativeModelHandle {
 public:
  /// @brief Default constructor creating an unloaded handle.
  NativeModelHandle() = default;

  /// @brief Destructor destroying the model instance and unloading its shared library.
  ~NativeModelHandle();

  /// @brief Deleted copy constructor.
  NativeModelHandle(const NativeModelHandle&) = delete;

  /// @brief Deleted copy assignment operator.
  NativeModelHandle& operator=(const NativeModelHandle&) = delete;

  /// @brief Move constructor transferring ownership of the loaded library and model instance.
  /// @param other Source handle to move from (left unloaded).
  NativeModelHandle(NativeModelHandle&& other) noexcept;

  /// @brief Move assignment operator transferring ownership of the loaded library and model.
  /// @param other Source handle to move from (left unloaded).
  /// @return Reference to `*this`.
  NativeModelHandle& operator=(NativeModelHandle&& other) noexcept;

  /// @brief Dynamically loads a compiled standalone model library and constructs an instance.
  /// @param lib_path Path to the compiled shared library (`.dylib` / `.so`).
  /// @param model_prefix Symbol prefix used when the model was emitted.
  /// @return Loaded `NativeModelHandle` on success, or a dynamic-loader error status.
  [[nodiscard]] static Result<NativeModelHandle> Load(const std::filesystem::path& lib_path,
                                                      std::string_view model_prefix = "svpp_model");

  /// @brief Resets all model signals and state elements to initial elaboration values.
  void Reset() noexcept;

  /// @brief Drives a 2-state 64-bit value onto signal @p sig_idx.
  /// @param sig_idx Zero-based exported signal index.
  /// @param val 64-bit value to assign.
  void SetU64(uint32_t sig_idx, uint64_t val) noexcept;

  /// @brief Drives a 4-state `(aval, bval)` value onto signal @p sig_idx.
  /// @param sig_idx Zero-based exported signal index.
  /// @param aval Value-plane bits (`a`-plane).
  /// @param bval Unknown-plane bits (`b`-plane).
  void Set4State(uint32_t sig_idx, uint64_t aval, uint64_t bval) noexcept;

  /// @brief Evaluates combinational logic to quiescence without advancing sequential elements.
  void Eval() noexcept;

  /// @brief Evaluates one sequential step (clocked updates plus combinational settle).
  void Step() noexcept;

  /// @brief Reads the 2-state 64-bit value of signal @p sig_idx.
  /// @param sig_idx Zero-based exported signal index.
  /// @return Current 64-bit value (`0` if out of range or unloaded).
  [[nodiscard]] uint64_t GetU64(uint32_t sig_idx) const noexcept;

  /// @brief Reads the 4-state `(aval, bval)` pair of signal @p sig_idx.
  /// @param sig_idx Zero-based exported signal index.
  /// @return Pair of `{aval, bval}` words.
  [[nodiscard]] std::pair<uint64_t, uint64_t> Get4State(uint32_t sig_idx) const noexcept;

  /// @brief Returns the total number of exported signals in the loaded model.
  /// @return Exported signal count.
  [[nodiscard]] uint32_t SignalCount() const noexcept;

  /// @brief Returns the hierarchical path name of exported signal @p sig_idx.
  /// @param sig_idx Zero-based exported signal index.
  /// @return Signal name string view (empty if out of range).
  [[nodiscard]] std::string_view SignalName(uint32_t sig_idx) const noexcept;

  /// @brief Returns true if the loaded model was compiled in specialized 2-state mode.
  /// @return True for 2-state tier; false for 4-state tier.
  [[nodiscard]] bool IsTwoState() const noexcept;

  /// @brief Searches exported signals for an exact match to @p full_path.
  /// @param full_path Hierarchical signal path to locate.
  /// @return Zero-based signal index if found, or `std::nullopt`.
  [[nodiscard]] std::optional<uint32_t> FindSignal(std::string_view full_path) const noexcept;

 private:
  void Close() noexcept;

  void* dl_handle_ = nullptr;
  void* model_ptr_ = nullptr;
  void (*fn_destroy_)(void*) = nullptr;
  void (*fn_reset_)(void*) = nullptr;
  void (*fn_set_u64_)(void*, uint32_t, uint64_t) = nullptr;
  void (*fn_set_4s_)(void*, uint32_t, uint64_t, uint64_t) = nullptr;
  void (*fn_eval_)(void*) = nullptr;
  void (*fn_step_)(void*) = nullptr;
  uint64_t (*fn_get_u64_)(const void*, uint32_t) = nullptr;
  void (*fn_get_4s_)(const void*, uint32_t, uint64_t*, uint64_t*) = nullptr;
  uint32_t (*fn_sig_count_)(const void*) = nullptr;
  const char* (*fn_sig_name_)(const void*, uint32_t) = nullptr;
  int (*fn_is_2s_)(const void*) = nullptr;
};

/// @brief Result of formal sequential equivalence translation validation.
struct SecValidationResult {
  bool equivalent = false;            ///< True when the formal engine proved equivalence.
  bool counterexample_found = false;  ///< True when a distinguishing counterexample was found.
  std::string solver_used;            ///< Identifier or path of the formal engine invoked.
  std::string solver_output;          ///< Captured solver stdout/stderr transcript.
  std::filesystem::path miter_path;   ///< Path to the generated Btor2 miter file.
};

/// @brief Emits a Btor2 sequential equivalence miter comparing the reference RTL of @p design
///        against its fused (and optionally 2-state specialized) transformation.
///
/// Setting @p inject_mutant to `true` injects a deliberate fault into the fused cone
/// to verify counterexample detection.
/// @param design Elaborated simulation design IR to validate.
/// @param specialize_two_state If true, builds the miter for 2-state specialization.
/// @param inject_mutant If true, injects a deliberate mismatch fault for negative testing.
/// @return Generated Btor2 miter source text, or an error status.
[[nodiscard]] Result<std::string> EmitBtor2SecMiter(const ir::SimDesign& design,
                                                    bool specialize_two_state,
                                                    bool inject_mutant = false);

/// @brief Runs formal SEC translation validation on @p design using a Btor2 formal equivalence
///        checker binary.
/// @param design Elaborated simulation design IR to validate.
/// @param work_dir Working directory for emitting the miter file and temporary logs.
/// @param specialize_two_state If true, validates the 2-state specialized transformation.
/// @param inject_mutant If true, injects a deliberate mismatch fault for negative testing.
/// @param informal_bin Optional explicit path to the formal equivalence checker binary.
/// @return `SecValidationResult` capturing equivalence proof or counterexample details, or an
///         error status.
[[nodiscard]] Result<SecValidationResult> RunInformalSecValidation(
    const ir::SimDesign& design, const std::filesystem::path& work_dir, bool specialize_two_state,
    bool inject_mutant = false, const std::filesystem::path& informal_bin = {});

}  // namespace svpp::sim
