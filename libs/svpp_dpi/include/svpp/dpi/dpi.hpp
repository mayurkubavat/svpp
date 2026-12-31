// =============================================================================
// svpp/dpi/dpi.hpp — IEEE 1800-2023 §35 DPI-C Runtime & Dynamic Loader
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Implements the IEEE 1800-2023 §35 Direct Programming Interface (DPI-C):
//   - Bit-exact planar marshaling (`Logic4ToSvLogicVec` / `SvLogicVecToLogic4`
//     using `aval = val ^ xz, bval = xz` per IEEE 1800 §35.5.5, plus 2-state
//     `Logic4ToSvBitVec` / `SvBitVecToLogic4`).
//   - Open-array marshaling (`svOpenArrayHandle`: `svLeft`, `svRight`, `svLow`,
//     `svHigh`, `svIncrement`, `svLength`, `svSize`, `svDimensions`,
//     `svGetArrayPtr`, `svGetArrElemPtr1`..`3`).
//   - Active DPI scope context (`svGetScope`, `svSetScope`, `svGetScopeFromName`,
//     `svGetNameFromScope`, `svPutUserData`, `svGetUserData`).
//   - Portable POSIX `dlopen`/`dlsym`/`dlclose` shared-library loader (macOS &
//     Linux) for compiled C/C++ DPI libraries (`-sv_lib <path>`).
//   - `DpiRuntime`: implements `svpp::sim::DpiDispatcher` so live SV `import "DPI-C"`
//     calls execute directly inside `svpp::sim::Kernel` and scope-aware
//     `export "DPI-C"` functions & tasks dispatch from C back into live SV.
// =============================================================================

/// @file dpi.hpp
/// @brief Public C++23 IEEE 1800-2023 §35 DPI-C marshaling helpers, dynamic
///        library loader, scope registry, and `DpiRuntime` dispatcher.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/dpi/svdpi.h"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

/// @brief IEEE 1800-2023 §35 DPI-C runtime and marshaling namespace.
namespace svpp::dpi {

/// @brief Converts `svpp::Logic4` to IEEE 1800 §35.5.5 `svLogicVecVal` words (`aval`/`bval`).
/// @param v Source 4-state logic value.
/// @return Canonical `svLogicVecVal` word vector matching `v.Width()`.
[[nodiscard]] std::vector<svLogicVecVal> Logic4ToSvLogicVec(const Logic4& v);

/// @brief Converts IEEE 1800 §35.5.5 `svLogicVecVal` words back to `svpp::Logic4`.
/// @param vec Pointer to canonical 4-state vector words (`nullptr` produces all-zero).
/// @param width Target vector width in bits.
/// @param is_signed Signedness flag for the resulting `Logic4`.
/// @return Converted 4-state `Logic4` value.
[[nodiscard]] Logic4 SvLogicVecToLogic4(const svLogicVecVal* vec, uint32_t width,
                                        bool is_signed = false);

/// @brief Converts `svpp::Logic4` to IEEE 1800 §35.5.5 2-state `svBitVecVal` words.
/// @param v Source logic value (unknown `X`/`Z` bits coerce to `0`).
/// @return Canonical `svBitVecVal` word vector.
[[nodiscard]] std::vector<svBitVecVal> Logic4ToSvBitVec(const Logic4& v);

/// @brief Converts IEEE 1800 §35.5.5 2-state `svBitVecVal` words back to `svpp::Logic4`.
/// @param vec Pointer to canonical 2-state vector words (`nullptr` produces all-zero).
/// @param width Target vector width in bits.
/// @param is_signed Signedness flag for the resulting `Logic4`.
/// @return Converted 2-state `Logic4` value.
[[nodiscard]] Logic4 SvBitVecToLogic4(const svBitVecVal* vec, uint32_t width,
                                      bool is_signed = false);

/// @brief RAII handle marshaling `sim::DpiOpenArrayData` to a live IEEE 1800 §35.5.6.1
///        `svOpenArrayHandle`.
class ScopedOpenArrayHandle {
 public:
  /// @brief Marshals @p data into a newly allocated C-ABI `OpenArrayBox`.
  /// @param data Source simulator open-array descriptor and elements.
  explicit ScopedOpenArrayHandle(const sim::DpiOpenArrayData& data);

  /// @brief Releases the backing `OpenArrayBox`.
  ~ScopedOpenArrayHandle();

  ScopedOpenArrayHandle(const ScopedOpenArrayHandle&) = delete;
  ScopedOpenArrayHandle& operator=(const ScopedOpenArrayHandle&) = delete;

  /// @brief Returns the opaque IEEE 1800 `svOpenArrayHandle` pointer.
  /// @return Live `svOpenArrayHandle` suitable for C DPI-C calls.
  [[nodiscard]] svOpenArrayHandle Handle() const noexcept;

  /// @brief Copies potentially mutated C-ABI elements back into @p dst.
  /// @param dst Destination simulator open-array storage.
  void CopyBackTo(sim::DpiOpenArrayData& dst) const;

 private:
  struct BoxDeleter {
    void operator()(void* p) const noexcept;
  };
  std::unique_ptr<void, BoxDeleter> box_;
};

/// @brief RAII wrapper around a dynamically loaded C/C++ DPI-C shared library (`dlopen`).
class DpiLibrary {
 public:
  /// @brief Constructs an empty (unloaded) library handle.
  DpiLibrary() = default;

  /// @brief Closes the underlying shared library handle if open.
  ~DpiLibrary();

  DpiLibrary(const DpiLibrary&) = delete;
  DpiLibrary& operator=(const DpiLibrary&) = delete;

  /// @brief Move-constructs a library handle, transferring ownership.
  /// @param other Source library handle left empty after move.
  DpiLibrary(DpiLibrary&& other) noexcept;

  /// @brief Move-assigns a library handle, closing any previously owned library.
  /// @param other Source library handle left empty after move.
  /// @return Reference to `*this`.
  DpiLibrary& operator=(DpiLibrary&& other) noexcept;

  /// @brief Dynamically opens a compiled DPI-C shared library at @p path.
  /// @param path Filesystem path to `.dylib`, `.so`, or `.dll` (extension optional per IEEE §35.5).
  /// @return Loaded `DpiLibrary` handle, or `ErrorCode::kIo` on load failure.
  [[nodiscard]] static Result<DpiLibrary> Open(const std::filesystem::path& path);

  /// @brief Dynamically opens a compiled DPI-C shared library at @p path, probing IEEE 1800-2023
  ///        §35.5 platform extensions, `lib` prefixes, and @p search_roots (`-sv_root`).
  /// @param path Filesystem path (with or without extension) to the shared library.
  /// @param search_roots Ordered `-sv_root` search directories for relative library paths.
  /// @return Loaded `DpiLibrary` handle, or `ErrorCode::kIo` on load failure.
  [[nodiscard]] static Result<DpiLibrary> Open(const std::filesystem::path& path,
                                               std::span<const std::filesystem::path> search_roots);

  /// @brief Looks up a C symbol by name and casts it to function pointer `Fn`.
  /// @tparam Fn Target C function pointer type.
  /// @param symbol Symbol name to resolve.
  /// @return Resolved function pointer, or `ErrorCode::kRuntime` if missing.
  template <typename Fn>
  [[nodiscard]] Result<Fn> Lookup(std::string_view symbol) const {
    SVPP_ASSIGN_OR_RETURN(void* raw, LookupRaw(symbol));
    return reinterpret_cast<Fn>(raw);
  }

  /// @brief Resolves a raw symbol address from this shared library.
  /// @param symbol Symbol name to resolve.
  /// @return Raw symbol pointer, or `ErrorCode::kRuntime` if not found.
  [[nodiscard]] Result<void*> LookupSymbol(std::string_view symbol) const {
    return LookupRaw(symbol);
  }

  /// @brief Checks whether this wrapper currently holds a loaded shared library.
  /// @return `true` if open, `false` otherwise.
  [[nodiscard]] bool IsOpen() const noexcept { return handle_ != nullptr; }

 private:
  [[nodiscard]] Result<void*> LookupRaw(std::string_view symbol) const;

  void* handle_ = nullptr;
};

/// @brief Registers named hierarchical scopes for `svGetScopeFromName` / `svSetScope` /
/// `svGetScope`.
class DpiScopeTable {
 public:
  /// @brief Constructs an empty scope table.
  DpiScopeTable() = default;

  /// @brief Deactivates and releases all registered scopes.
  ~DpiScopeTable();

  /// @brief Registers a hierarchical scope path and returns its stable `svScope` handle.
  /// @param full_path Full hierarchical instance path (e.g. `"top.u_dut"`).
  /// @return Opaque `svScope` handle valid for the lifetime of this table.
  svScope RegisterScope(std::string full_path);

  /// @brief Installs all scopes in this table into the active thread-local DPI registry.
  void Activate();

  /// @brief Removes all scopes owned by this table from the active thread-local DPI registry.
  void Deactivate();

 private:
  struct ScopeEntry {
    std::string name;
    std::unordered_map<void*, void*> user_data;
  };

  std::vector<std::unique_ptr<ScopeEntry>> scopes_;
};

/// @brief C->SV `export "DPI-C"` scalar callback signature.
using ExportCallback = std::function<int64_t(int64_t)>;

/// @brief Full multi-arg / 4-state / IEEE-754 / output-writeback C->SV export entry metadata.
struct ExportFullEntry {
  uint32_t subprogram_id = 0;              ///< Elaborated `SimDesign::subprograms` index.
  const ir::SimSubprogram* sub = nullptr;  ///< Non-owning subprogram signature metadata.
  std::function<Result<Logic4>(std::vector<Logic4>&)> invoke;  ///< Logic4 invocation adapter.
  std::function<Result<sim::DpiArgVal>(std::vector<sim::DpiArgVal>&)>
      invoke_dpi;  ///< Typed `DpiArgVal` invocation adapter.
};

/// @brief Registers a simple scalar C->SV export callback by C name.
/// @param name Exported C symbol name.
/// @param cb Callback invoked by `InvokeExportCallback()`.
void RegisterExportCallback(std::string name, ExportCallback cb);

/// @brief Registers a full scope-aware C->SV export entry.
/// @param scope Owning `svScope` (or `nullptr` for default scope only).
/// @param name Exported C symbol name.
/// @param entry Subprogram metadata and invocation callbacks.
void RegisterScopedExport(svScope scope, std::string name, ExportFullEntry entry);

/// @brief Invokes a registered scalar or full C->SV export callback by name.
/// @param name Exported C symbol name.
/// @param arg 64-bit integer argument.
/// @return 64-bit integer return value, or `ErrorCode::kRuntime` if unknown.
[[nodiscard]] Result<int64_t> InvokeExportCallback(std::string_view name, int64_t arg);

/// @brief Invokes a registered full C->SV export callback with 4-state vector arguments.
/// @param name Exported C symbol name.
/// @param args In-place vector of 4-state arguments (updated for `output`/`inout`).
/// @return 4-state return value, or `ErrorCode::kRuntime` if unknown.
[[nodiscard]] Result<Logic4> InvokeExportFull(std::string_view name, std::vector<Logic4>& args);

/// @brief Clears all scalar and scoped export callbacks on the active thread.
void ClearExportCallbacks();

/// @brief Live DPI-C runtime attaching one or more `-sv_lib` libraries to a `Kernel`.
class DpiRuntime final : public sim::DpiDispatcher {
 public:
  /// @brief Callback signature for in-process built-in DPI-C handlers.
  using BuiltinHandler = std::function<Result<sim::DpiArgVal>(std::string_view scope_path,
                                                              std::vector<sim::DpiArgVal>& args)>;

  /// @brief Constructs an unattached DPI-C runtime.
  DpiRuntime() = default;

  /// @brief Detaches from any attached kernel and clears registered scopes/exports.
  ~DpiRuntime() override;

  DpiRuntime(const DpiRuntime&) = delete;
  DpiRuntime& operator=(const DpiRuntime&) = delete;

  /// @brief Registers an in-process built-in DPI-C handler (e.g. `sclp_dpi_*` from `svpp_lp`)
  ///        without requiring an external `-sv_lib` dynamic library.
  /// @param c_name Exported C import name intercepted in-process.
  /// @param handler Callable handling invocations of @p c_name.
  void RegisterBuiltinHandler(std::string c_name, BuiltinHandler handler);

  /// @brief Appends a `-sv_root` search directory consulted when loading relative DPI libraries.
  /// @param root Directory path to append to the library search list.
  void AddSearchRoot(std::filesystem::path root);

  /// @brief Loads a compiled C/C++ shared library (`.dylib`/`.so`/`.dll`) for `import "DPI-C"`
  ///        resolution, honoring configured `-sv_root` search directories.
  /// @param path Filesystem path (extension optional per IEEE 1800-2023 §35.5).
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on load failure.
  [[nodiscard]] Status LoadLibrary(const std::filesystem::path& path);

  /// @brief Loads a compiled C/C++ shared library using explicit @p search_roots in addition to
  ///        configured `-sv_root` directories.
  /// @param path Filesystem path (extension optional per IEEE 1800-2023 §35.5).
  /// @param search_roots Extra `-sv_root` search directories probed for relative paths.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on load failure.
  [[nodiscard]] Status LoadLibrary(const std::filesystem::path& path,
                                   std::span<const std::filesystem::path> search_roots);

  /// @brief Explicitly allowlists a trusted directory for dynamic DPI library loading during
  ///        `RestoreMetadata()`. By default, checkpoints may only reference already-loaded
  ///        libraries and never trigger `dlopen` on arbitrary paths.
  /// @param dir Trusted directory whose regular shared-library files may be loaded on restore.
  void AddTrustedCheckpointLibDir(std::filesystem::path dir);

  /// @brief Generates and globally loads native C export trampoline stubs for all
  ///        `export "DPI-C"` declarations in @p design so user `-sv_lib` libraries can invoke
  ///        exported SV functions and tasks via standard C `extern` declarations.
  /// @param design Elaborated simulation design metadata containing `dpi_exports`.
  /// @return `OkStatus()` on success (or when `design.dpi_exports` is empty), or an error on
  ///         invalid export identifier or stub compilation/loading failure.
  [[nodiscard]] Status PrepareExportStubs(const ir::SimDesign& design);

  /// @brief Binds all design scopes, registers `export "DPI-C"` callbacks into @p kernel,
  ///        and installs this runtime as `kernel.SetDpiDispatcher(this)`.
  /// @param design Elaborated simulation design metadata.
  /// @param kernel Live simulation kernel to attach to.
  void Attach(const ir::SimDesign& design, sim::Kernel& kernel);

  /// @brief Detaches from the kernel and clears registered export callbacks and shim slots.
  void Detach();

  /// @brief Dispatches a non-suspending `import "DPI-C"` function or built-in handler call.
  /// @param sub Subprogram signature metadata.
  /// @param scope_path Calling SV hierarchical scope path.
  /// @param args Marshaled arguments updated in place for `output`/`inout` parameters.
  /// @return Marshaled return value, or an error if symbol resolution or execution fails.
  [[nodiscard]] Result<sim::DpiArgVal> CallImport(const ir::SimSubprogram& sub,
                                                  std::string_view scope_path,
                                                  std::vector<sim::DpiArgVal>& args) override;

  /// @brief Starts a cooperative lockstep fiber for an `import "DPI-C" context task`.
  /// @param sub Subprogram signature metadata.
  /// @param scope_path Calling SV hierarchical scope path.
  /// @param args Marshaled input/inout arguments.
  /// @param first_yield Output parameter receiving the fiber's initial yield/completion event.
  /// @return Owning fiber session handle, or `nullptr` on immediate error/builtin fallback.
  [[nodiscard]] std::unique_ptr<sim::DpiTaskFiberSession> StartImportTaskFiber(
      const ir::SimSubprogram& sub, std::string_view scope_path, std::vector<sim::DpiArgVal>& args,
      sim::DpiFiberYield& first_yield) override;

  /// @brief Returns a callable C function pointer shim for an attached `export "DPI-C"` symbol
  ///        (honoring `svSetScope`/`svGetScope` and full IEEE 1800 §35 C ABI types).
  /// @param c_name Exported C symbol name.
  /// @return Callable C function pointer, or `nullptr` if unregistered.
  [[nodiscard]] void* GetExportShim(std::string_view c_name) const noexcept;

  /// @brief Serializes loaded library paths, scopes, and built-in handler names for checkpointing.
  /// @return Binary metadata blob.
  [[nodiscard]] Result<std::vector<uint8_t>> SerializeMetadata() const override;

  /// @brief Restores DPI-C libraries, scopes, and built-in metadata from a checkpoint blob.
  /// @param data Serialized metadata bytes produced by `SerializeMetadata()`.
  /// @return `OkStatus()` on success, or `ErrorCode::kIo` on malformed data or untrusted library.
  [[nodiscard]] Status RestoreMetadata(std::span<const uint8_t> data) override;

  /// @brief Clears the cached kernel pointer when an attached `Kernel` is destroyed first.
  void OnKernelDestroyed() noexcept override { kernel_ = nullptr; }

 private:
  struct ExportStubDeleter {
    void operator()(void* p) const noexcept;
  };

  void DetachKernelAndRegistries();
  [[nodiscard]] Result<void*> ResolveImportSymbol(std::string_view c_name) const;

  std::unique_ptr<void, ExportStubDeleter> export_stub_;
  std::vector<DpiLibrary> libs_;
  std::vector<std::string> lib_paths_;
  std::vector<std::filesystem::path> search_roots_;
  std::vector<std::filesystem::path> trusted_ckpt_lib_dirs_;
  std::unordered_map<std::string, BuiltinHandler> builtins_;
  DpiScopeTable scopes_;
  sim::Kernel* kernel_ = nullptr;
  std::unordered_map<std::string, svScope> scope_handles_;
};

/// @brief Emits portable C source code defining native `extern "C"` export trampoline stubs
///        for all `export "DPI-C"` functions and tasks in @p design.
///
/// The emitted C file is self-contained (zero external include dependencies) and can be
/// compiled ahead of time and linked alongside user DPI-C shared libraries inside hermetic
/// sandboxes without spawning a runtime compiler subprocess.
///
/// @param design Elaborated simulation design containing `dpi_exports` and `subprograms`.
/// @param out Output stream receiving the generated C source text.
/// @return `OkStatus()` on success, or `ErrorCode::kRuntime` if an export identifier is invalid.
[[nodiscard]] Status EmitDpiExportStubSource(const ir::SimDesign& design, std::ostream& out);

/// @brief Writes portable C export trampoline source code for all `export "DPI-C"` declarations
///        in @p design to @p out_path.
///
/// Creates parent directories if needed and overwrites any existing file at @p out_path.
///
/// @param design Elaborated simulation design containing `dpi_exports` and `subprograms`.
/// @param out_path Destination filesystem path for the generated C source file.
/// @return `OkStatus()` on success, or an error on invalid export identifiers or I/O failure.
[[nodiscard]] Status WriteDpiExportStubFile(const ir::SimDesign& design,
                                            const std::filesystem::path& out_path);

/// @brief Ensures all `extern "C"` IEEE 1800 §35 `svdpi.h` symbols are retained in linked binaries.
void RetainDpiAbiSymbols() noexcept;

}  // namespace svpp::dpi
