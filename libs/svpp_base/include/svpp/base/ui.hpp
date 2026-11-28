// =============================================================================
// svpp/base/ui.hpp — Chrome-DevTools-Style Semantic UI Bridge & Atomic Mailbox
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Decouples `svl`'s simulation and MCP control plane from any concrete GUI host
// (macOS ObjC++ WKWebView, Linux WebKitGTK, or headless `--web` browser mode):
//
//   * `UiState` (`schema: "svpp.ui_state/1"`): structured semantic UI snapshot
//     (active panel, viewport `[t_start, t_end]` + `C1`/`C2` cursors, watched
//     signals, highlighted causal cone, annotations, HITL decision cards, and
//     monotonic `revision`).
//   * `UiCommand`: programmatic UI action (`SetPanel`, `FocusTime`, `AddSignals`,
//     `HighlightCone`, `AddAnnotation`, `ProposeDecision`, `ResolveDecision`, ...).
//   * `FileMailboxUiBridge`: pure POSIX atomic `rename()` filesystem mailbox
//     (`heartbeat.json`, `ui_state.json`, `inbox/`, `outbox/`) connecting
//     `svl mcp` directly to a running `SV++.app` with ZERO HTTP / socket deps.
// =============================================================================

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"

namespace svpp {

enum class AnnotationSeverity : uint8_t {
  kInfo,
  kWarning,
  kError,
};

[[nodiscard]] std::string_view AnnotationSeverityName(AnnotationSeverity sev) noexcept;

struct UiViewport {
  uint64_t t_start = 0;
  uint64_t t_end = 100;
  std::optional<uint64_t> cursor_primary;
  std::optional<uint64_t> cursor_secondary;

  bool operator==(const UiViewport&) const noexcept = default;
};

struct UiAnnotation {
  uint64_t id = 0;
  uint64_t time = 0;
  std::optional<std::string> signal_path;
  std::string label;
  AnnotationSeverity severity = AnnotationSeverity::kInfo;

  bool operator==(const UiAnnotation&) const noexcept = default;
};

enum class DecisionStateKind : uint8_t {
  kPending,
  kResolved,
  kDismissed,
};

struct DecisionOption {
  std::string id;
  std::string label;
  std::string description;

  bool operator==(const DecisionOption&) const noexcept = default;
};

struct UiDecision {
  uint64_t id = 0;
  std::string title;
  std::string summary;
  std::vector<DecisionOption> options;
  DecisionStateKind state = DecisionStateKind::kPending;
  std::optional<std::string> resolved_option_id;
  std::optional<std::string> resolved_note;

  bool operator==(const UiDecision&) const noexcept = default;
};

/// Structured semantic snapshot of the live UI (`schema: "svpp.ui_state/1"`).
struct UiState {
  std::string active_panel = "waveform";
  std::optional<std::string> session_id;
  UiViewport viewport;
  std::vector<std::string> watched_signals;
  std::vector<std::string> highlighted_cone;
  std::optional<std::string> selected_scope;
  std::vector<UiAnnotation> annotations;
  std::vector<UiDecision> decisions;
  uint64_t revision = 0;

  [[nodiscard]] std::string ToJson() const;
  [[nodiscard]] static Result<UiState> FromJson(std::string_view json);

  bool operator==(const UiState&) const noexcept = default;
};

// Strongly-typed UiCommand variants.
struct CmdSetPanel {
  std::string panel;
};
struct CmdFocusTime {
  uint64_t t_start = 0;
  uint64_t t_end = 0;
  std::optional<uint64_t> cursor_primary;
  std::optional<uint64_t> cursor_secondary;
};
struct CmdAddSignals {
  std::vector<std::string> signals;
};
struct CmdSetWatchedSignals {
  std::vector<std::string> signals;
};
struct CmdRemoveSignals {
  std::vector<std::string> signals;
};
struct CmdHighlightCone {
  std::vector<std::string> signals;
};
struct CmdSelectScope {
  std::string scope;
};
struct CmdAddAnnotation {
  uint64_t time = 0;
  std::optional<std::string> signal_path;
  std::string label;
  AnnotationSeverity severity = AnnotationSeverity::kInfo;
};
struct CmdClearAnnotations {};
struct CmdProposeDecision {
  std::string title;
  std::string summary;
  std::vector<DecisionOption> options;
};
struct CmdResolveDecision {
  uint64_t decision_id = 0;
  std::string option_id;
  std::optional<std::string> note;
};
struct CmdDismissDecision {
  uint64_t decision_id = 0;
};

using UiCommand =
    std::variant<CmdSetPanel, CmdFocusTime, CmdAddSignals, CmdSetWatchedSignals, CmdRemoveSignals,
                 CmdHighlightCone, CmdSelectScope, CmdAddAnnotation, CmdClearAnnotations,
                 CmdProposeDecision, CmdResolveDecision, CmdDismissDecision>;

/// Serializes a `UiCommand` to wire JSON matching `svl mcp` and `SV++.app`.
[[nodiscard]] std::string UiCommandToJson(const UiCommand& cmd);

/// Parses a `UiCommand` from wire JSON.
[[nodiscard]] Result<UiCommand> UiCommandFromJson(std::string_view json);

/// Abstract UI bridge implemented by headless state mirrors, mailbox clients, and live GUI hosts.
class UiBridge {
 public:
  virtual ~UiBridge() = default;
  [[nodiscard]] virtual UiState Snapshot() const = 0;
  virtual UiState Apply(const UiCommand& cmd) = 0;
};

/// Deterministic in-memory `UiBridge` used headless and inside `StudioController`.
class HeadlessUiBridge : public UiBridge {
 public:
  explicit HeadlessUiBridge(std::optional<std::string> session_id = std::nullopt);

  void BindSession(std::optional<std::string> session_id);
  void SyncFrom(UiState state);

  [[nodiscard]] UiState Snapshot() const override;
  UiState Apply(const UiCommand& cmd) override;

 private:
  UiState state_;
  uint64_t next_annotation_id_ = 0;
  uint64_t next_decision_id_ = 0;
};

/// Atomically writes `content` to `target` via a sibling temp file + `rename()`.
[[nodiscard]] Status WriteAtomicFile(const std::filesystem::path& target, std::string_view content);

/// Pure-POSIX filesystem atomic mailbox client connecting `svl mcp` to a live `SV++.app`.
/// Falls back transparently to an internal `HeadlessUiBridge` when no live host is present.
class FileMailboxUiBridge : public UiBridge {
 public:
  explicit FileMailboxUiBridge(std::filesystem::path bridge_dir,
                               std::optional<std::string> session_id = std::nullopt,
                               std::chrono::milliseconds ack_timeout = std::chrono::milliseconds{
                                   1500});

  [[nodiscard]] bool IsLiveHostPresent() const;
  [[nodiscard]] UiState Snapshot() const override;
  UiState Apply(const UiCommand& cmd) override;

 private:
  std::filesystem::path bridge_dir_;
  std::chrono::milliseconds ack_timeout_;
  mutable HeadlessUiBridge fallback_;
  uint64_t seq_ = 0;
};

}  // namespace svpp
