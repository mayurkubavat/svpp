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
/// - Zero-copy `mmap` BLAKE3-verified FlatBuffers SoA binary caching (`SVPK`) of `ir::SimDesign`.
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
#include "svpp/ir/codec.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

// Re-exported from `svpp::ir` so callers in `svpp::sim` and files using both
// `svpp::ir` and `svpp::sim` resolve to one canonical entity without ambiguity.
using ir::ComputeIrCacheStructuralFingerprint;
using ir::kIrCacheLayoutFingerprint;
using ir::kIrCacheSchemaVersion;
using ir::kMaxDpiTypeKind;
using ir::kMaxHvlKind;
using ir::kMaxSysFuncKind;

/// @brief Integrity metadata for a serialized `svpp::ir::SimDesign` binary `SVPK` IR pack cache.
struct IrCacheMetadata {
  uint32_t schema_version = kIrCacheSchemaVersion;  ///< Binary IR pack schema version number.
  uint64_t layout_fingerprint =
      kIrCacheLayoutFingerprint;   ///< Compile-time 64-bit wire-schema compatibility fingerprint.
  uint64_t payload_bytes = 0u;     ///< Size of the serialized FlatBuffers IR payload in bytes.
  std::string content_sha256;      ///< Lowercase 64-char BLAKE3 hex digest from the SVPK envelope.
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

/// @brief Serializes an elaborated `ir::SimDesign` to a 16-byte-aligned `SVPK` FlatBuffers SoA
///        binary IR pack with BLAKE3 integrity verification and schema fingerprinting.
/// @param design Elaborated simulation design IR to serialize.
/// @param path Destination filesystem path for the cache file.
/// @param source_fingerprint Optional caller-computed source fingerprint embedded for staleness
///                           detection.
/// @return Populated `IrCacheMetadata` on success, or an I/O / serialization error.
[[nodiscard]] Result<IrCacheMetadata> SaveSimDesignCache(const ir::SimDesign& design,
                                                         const std::filesystem::path& path,
                                                         std::string_view source_fingerprint = {});

/// @brief Memory-maps, verifies, and hydrates a binary `SVPK` `ir::SimDesign` cache, rejecting
///        corrupted BLAKE3 digests, schema/section mismatches, or stale source fingerprints.
/// @param path Source filesystem path of the binary cache file.
/// @param expected_source_fingerprint Optional expected source fingerprint; when non-empty, a
///                                    mismatch causes loading to fail.
/// @param out_meta Optional pointer receiving decoded `IrCacheMetadata` on success.
/// @return Deserialized `ir::SimDesign`, or an error status on corruption or staleness.
[[nodiscard]] Result<ir::SimDesign> LoadSimDesignCache(
    const std::filesystem::path& path, std::string_view expected_source_fingerprint = {},
    IrCacheMetadata* out_meta = nullptr);

// Re-exported from `svpp::ir` for backward compatibility without ADL ambiguity.
using ir::DeserializeSimDesignFromBuffer;
using ir::SerializeSimDesignToBuffer;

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

/// @brief Single translation unit produced by `EmitNativeSplitModel()`.
struct NativePartitionUnit {
  std::string unit_id;                ///< Stable unit identifier (e.g. `"tmpl_0"`, `"driver"`).
  std::filesystem::path source_path;  ///< Generated C++20 translation unit source path.
  bool is_driver = false;             ///< True for the top-level C ABI driver translation unit.
};

/// @brief Multi-translation-unit standalone C/C++20 artifacts for incremental cached native builds.
struct NativeSplitExportArtifacts {
  std::filesystem::path header_path;          ///< Generated public C ABI header path.
  std::filesystem::path runtime_header_path;  ///< Generated shared inline runtime header path.
  std::vector<NativePartitionUnit> units;     ///< Ordered list of independent C++20 units.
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

/// @brief Emits a standalone C ABI header, shared runtime header, and split multi-TU C++20
///        sources for @p design to enable per-template object caching.
///
/// Each `ProcessTemplate` is emitted into an independent `<pfx>_tmpl_<tid>.cpp` translation unit
/// parameterized by `(StateView*, const uint32_t*)` so template units remain byte-invariant to
/// wrapper edits and signal renumbering. Emitted sources have zero dependency on `svpp` headers.
/// @param design Elaborated simulation design IR to emit.
/// @param output_dir Output directory where headers and split `.cpp` units are written.
/// @param opts Native code generation options.
/// @return `NativeSplitExportArtifacts` describing generated paths, units, and signals, or an
///         error status.
[[nodiscard]] Result<NativeSplitExportArtifacts> EmitNativeSplitModel(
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
