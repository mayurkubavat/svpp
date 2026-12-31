/// @file dev_mcp_internal.hpp
/// @brief Internal session state, bounded JSON helpers, diagnostic clustering, and rung dispatch
///        declarations for `libs/svpp_dev_mcp`.

#pragma once

#include <yyjson.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/dev_mcp/server.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::dev_mcp {

inline constexpr size_t kMaxStdioMessageBytes = 16u * 1024u * 1024u;
inline constexpr size_t kMaxStdioHeaderLineBytes = 8192u;
inline constexpr size_t kMaxStdioHeaders = 64u;
inline constexpr size_t kMaxReadFileBytes = 64u * 1024u * 1024u;
inline constexpr size_t kMaxSessions = 32u;
inline constexpr size_t kMaxSnapshotsPerSession = 16u;
inline constexpr uint32_t kMaxThreads = 256u;

class ScopedTempFile {
 public:
  ScopedTempFile() = default;
  explicit ScopedTempFile(std::filesystem::path path) : path_(std::move(path)) {}
  ~ScopedTempFile() { Cleanup(); }
  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;

  void Reset(std::filesystem::path path) {
    Cleanup();
    path_ = std::move(path);
  }

  void Cleanup() noexcept {
    if (!path_.empty()) {
      std::error_code ec;
      (void)std::filesystem::remove(path_, ec);
      path_.clear();
    }
  }

 private:
  std::filesystem::path path_;
};

enum class StdioReadStatus : uint8_t {
  kMessage,
  kEof,
  kLineTooLong,
  kInvalidFrame,
  kOversizedFrame,
};

struct StdioFrame {
  StdioReadStatus status = StdioReadStatus::kEof;
  bool content_length_framed = false;
  std::string payload;
  std::string error_message;
};

struct SourceFileStamp {
  std::filesystem::path path;
  int64_t mtime_ns = 0;
  uint64_t fnv1a_hash = 0;
  size_t byte_size = 0;
};

struct DevSession {
  std::string id;
  bool is_inline = true;
  std::string virtual_path = "dev_inline.sv";
  std::string inline_source;
  uint64_t inline_hash = 0;
  std::vector<std::filesystem::path> files;
  std::vector<SourceFileStamp> file_stamps;
  std::vector<std::filesystem::path> includes;
  std::unordered_map<std::string, std::string> defines;
  std::optional<std::string> top;
  uint64_t reload_count = 0;

  bool compiled_valid = false;
  frontend::CompileResult compile_result;
  std::optional<ir::SimDesign> design;

  // Declaration order invariant: `kernel` depends on `design` and is destroyed before `design`.
  sim::RunOptions kernel_opts;
  std::unordered_map<std::string, sim::KernelSnapshot> snapshots;
  sim::RunResult last_run;
  bool has_run = false;
  std::unique_ptr<sim::Kernel> kernel;

  [[nodiscard]] frontend::CompileOptions BuildCompileOptions() const;
  [[nodiscard]] Result<bool> RefreshIfStale();
  [[nodiscard]] Status EnsureCompiled(bool& reloaded_out);
  [[nodiscard]] Status EnsureKernel(const sim::RunOptions& opts, bool force_reset);
  [[nodiscard]] Result<std::string> ReadCombinedSource() const;
  [[nodiscard]] Status LoadIntoSourceManager(sv::syntax::SourceManager& sm,
                                             std::vector<uint32_t>& file_ids) const;
};

struct DevMcpState {
  DevMcpOptions options;
  std::unordered_map<std::string, std::unique_ptr<DevSession>> sessions;
  std::string active_session_id;
  uint64_t next_session_seq = 1;
};

struct DiagCluster {
  std::string code;
  std::string severity;
  std::string message;
  uint64_t count = 0;
  std::vector<std::string> samples;
};

struct ToolDescriptor {
  const char* name;
  const char* rung;
  const char* summary;
  const char* params_schema_json;
  const char* example_args_json;
};

// Shared JSON, option parsing, pagination, glob, and session helpers (dev_mcp_server.cpp).
[[nodiscard]] std::string WriteMutDoc(yyjson_mut_doc* doc);
[[nodiscard]] std::optional<std::string> GetOptStr(yyjson_val* obj, const char* key);
[[nodiscard]] std::optional<bool> GetOptBool(yyjson_val* obj, const char* key);
[[nodiscard]] std::optional<uint64_t> GetOptU64(yyjson_val* obj, const char* key);
[[nodiscard]] std::vector<std::string> GetStrArray(yyjson_val* obj, const char* key);
[[nodiscard]] std::unordered_map<std::string, std::string> GetStrMap(yyjson_val* obj,
                                                                     const char* key);

[[nodiscard]] size_t ResolveBudgetBytes(yyjson_val* args, const DevMcpOptions& opts) noexcept;
[[nodiscard]] Result<uint32_t> ResolveThreads(yyjson_val* args, uint32_t default_threads);
[[nodiscard]] std::string_view Utf8SafePrefix(std::string_view text, size_t max_bytes) noexcept;
[[nodiscard]] std::string_view Utf8SafeSuffix(std::string_view text, size_t max_bytes) noexcept;
[[nodiscard]] std::string_view NetKindName(NetKind k) noexcept;
[[nodiscard]] std::string_view HvlKindName(ir::HvlKind k) noexcept;
[[nodiscard]] std::string_view SimProcKindName(ir::SimProcessKind kind) noexcept;
[[nodiscard]] StdioFrame ReadNextStdioFrame(std::istream& in);
void WriteStdioFrame(std::ostream& out, std::string_view payload, bool content_length_framed);
[[nodiscard]] bool MatchGlob(std::string_view pattern, std::string_view text) noexcept;
[[nodiscard]] Result<SourceFileStamp> ComputeFileStamp(const std::filesystem::path& path);
[[nodiscard]] Result<std::string> ReadFileBytes(const std::filesystem::path& path);
[[nodiscard]] Result<DevSession*> ResolveSession(DevMcpState& state, yyjson_val* args);
[[nodiscard]] std::vector<DiagCluster> ClusterDiagnostics(const DiagnosticBag& bag,
                                                          const sv::syntax::SourceManager* sources,
                                                          size_t top_k = 10u);
void AppendDiagClusters(yyjson_mut_doc* doc, yyjson_mut_val* parent, const char* key,
                        const std::vector<DiagCluster>& clusters);

/// Enforces `budget_bytes` on a finalized JSON payload, producing a deterministic truncated
/// wrapper when the serialized bytes exceed `budget_bytes`.
[[nodiscard]] std::string EnforceBudgetJson(std::string payload, size_t budget_bytes);

/// Builds a bounded paginated JSON envelope for an array of pre-serialized JSON element strings.
[[nodiscard]] std::string BuildBoundedListJson(
    std::string_view array_key, const std::vector<std::string>& items, size_t cursor, size_t limit,
    size_t budget_bytes,
    const std::function<void(yyjson_mut_doc*, yyjson_mut_val*)>& add_extra_fields = {});

/// Progressive disclosure catalog helper shared between `DevMcpServer` and `svdev_discover_tools`.
[[nodiscard]] std::string BuildToolCatalogJson(std::string_view rung_filter, size_t budget_bytes);
[[nodiscard]] std::string BuildCompactToolsListJson();

// Rung dispatchers.
[[nodiscard]] Result<std::string> DispatchRung012(DevMcpState& state, std::string_view tool,
                                                  yyjson_val* args, size_t budget_bytes);
[[nodiscard]] Result<std::string> DispatchRung2(DevMcpState& state, std::string_view tool,
                                                yyjson_val* args, size_t budget_bytes);
[[nodiscard]] Result<std::string> DispatchRung35(DevMcpState& state, std::string_view tool,
                                                 yyjson_val* args, size_t budget_bytes);
[[nodiscard]] Result<std::string> DispatchRung6(DevMcpState& state, std::string_view tool,
                                                yyjson_val* args, size_t budget_bytes);
[[nodiscard]] Result<std::string> HandleAnonymizeSv(DevMcpState& state, yyjson_val* args,
                                                    size_t budget_bytes);

}  // namespace svpp::dev_mcp
