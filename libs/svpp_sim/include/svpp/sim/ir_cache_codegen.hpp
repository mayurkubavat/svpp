// =============================================================================
// svpp/sim/ir_cache_codegen.hpp — Compiled SimDesign IR Cache, Native Fused
// C++20 Codegen Tier, Standalone C/DPI-C Library Export & SEC Validation
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim {

/// Integrity metadata for a serialized `svpp::ir::SimDesign` binary cache.
struct IrCacheMetadata {
  uint32_t schema_version = 1u;
  uint64_t payload_bytes = 0u;
  std::string content_sha256;
  std::string source_fingerprint;
};

/// Computes a lowercase 64-character FIPS 180-4 SHA-256 hex digest.
[[nodiscard]] std::string ComputeSha256Hex(std::span<const uint8_t> data);
[[nodiscard]] std::string ComputeSha256Hex(std::string_view text);

/// Serializes an elaborated `ir::SimDesign` to a binary IR cache with SHA-256
/// content and schema fingerprinting.
[[nodiscard]] Result<IrCacheMetadata> SaveSimDesignCache(const ir::SimDesign& design,
                                                         const std::filesystem::path& path,
                                                         std::string_view source_fingerprint = {});

/// Loads and validates a binary `ir::SimDesign` cache, rejecting corrupted
/// digests, schema mismatches, or stale source fingerprints.
[[nodiscard]] Result<ir::SimDesign> LoadSimDesignCache(
    const std::filesystem::path& path, std::string_view expected_source_fingerprint = {},
    IrCacheMetadata* out_meta = nullptr);

/// Native C++20 codegen tier specialization mode.
enum class NativeCodegenMode : uint8_t {
  kFused4State = 0,  ///< Full IEEE 1800 4-state `(aval, bval)` fused combinational + FF tier.
  kFused2State = 1,  ///< Specialized 2-state `uint64_t` fused tier (when proved `bval == 0`).
};

struct NativeCodegenOptions {
  NativeCodegenMode mode = NativeCodegenMode::kFused4State;
  std::string model_prefix = "svpp_model";
  bool enable_dpi_c_helpers = true;
};

/// Generated standalone C/C++20 artifacts for native execution or external embedding.
struct NativeExportArtifacts {
  std::filesystem::path header_path;
  std::filesystem::path source_path;
  NativeCodegenMode mode = NativeCodegenMode::kFused4State;
  bool proved_two_state = false;
  std::vector<std::string> exported_signals;
};

/// Static soundness check: returns true iff every non-HVL signal in `design` is
/// 2-state (`!four_state`), `<= 64` bits, single-driver, and force-free.
[[nodiscard]] bool CanSpecializeDesignTwoState(const ir::SimDesign& design) noexcept;

/// Emits a standalone C ABI header + fused C++20 implementation for `design`
/// (zero dependency on `svpp` headers; compiles with `-std=c++20 -O2 -ffp-contract=off`).
[[nodiscard]] Result<NativeExportArtifacts> EmitNativeFusedModel(
    const ir::SimDesign& design, const std::filesystem::path& output_dir,
    const NativeCodegenOptions& opts = {});

/// Compiles generated standalone C++20 export artifacts into a loadable shared library
/// (`.dylib` / `.so`) using `-std=c++20 -O2 -ffp-contract=off`.
[[nodiscard]] Result<std::filesystem::path> CompileNativeEmbedLibrary(
    const NativeExportArtifacts& artifacts, const std::filesystem::path& output_lib);

/// RAII handle driving a dynamically loaded standalone C ABI exported model.
class NativeModelHandle {
 public:
  NativeModelHandle() = default;
  ~NativeModelHandle();
  NativeModelHandle(const NativeModelHandle&) = delete;
  NativeModelHandle& operator=(const NativeModelHandle&) = delete;
  NativeModelHandle(NativeModelHandle&& other) noexcept;
  NativeModelHandle& operator=(NativeModelHandle&& other) noexcept;

  [[nodiscard]] static Result<NativeModelHandle> Load(const std::filesystem::path& lib_path,
                                                      std::string_view model_prefix = "svpp_model");

  void Reset() noexcept;
  void SetU64(uint32_t sig_idx, uint64_t val) noexcept;
  void Set4State(uint32_t sig_idx, uint64_t aval, uint64_t bval) noexcept;
  void Eval() noexcept;
  void Step() noexcept;
  [[nodiscard]] uint64_t GetU64(uint32_t sig_idx) const noexcept;
  [[nodiscard]] std::pair<uint64_t, uint64_t> Get4State(uint32_t sig_idx) const noexcept;
  [[nodiscard]] uint32_t SignalCount() const noexcept;
  [[nodiscard]] std::string_view SignalName(uint32_t sig_idx) const noexcept;
  [[nodiscard]] bool IsTwoState() const noexcept;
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

/// Result of formal sequential equivalence translation validation via `informal`.
struct SecValidationResult {
  bool equivalent = false;
  bool counterexample_found = false;
  std::string solver_used;
  std::string solver_output;
  std::filesystem::path miter_path;
};

/// Emits a Btor2 sequential equivalence miter comparing the reference RTL of `design`
/// against its fused (and optionally 2-state specialized) transformation.
/// Setting `inject_mutant = true` injects a deliberate fault into the fused cone to
/// verify counterexample detection.
[[nodiscard]] Result<std::string> EmitBtor2SecMiter(const ir::SimDesign& design,
                                                    bool specialize_two_state,
                                                    bool inject_mutant = false);

/// Runs formal SEC translation validation on `design` using `informal` (or Btor2 solver).
[[nodiscard]] Result<SecValidationResult> RunInformalSecValidation(
    const ir::SimDesign& design, const std::filesystem::path& work_dir, bool specialize_two_state,
    bool inject_mutant = false, const std::filesystem::path& informal_bin = {});

}  // namespace svpp::sim
