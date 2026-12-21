// =============================================================================
// svpp/base/ui.hpp — Semantic UI Bridge & Atomic Filesystem Mailbox
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Decouples `sv++`'s simulation and MCP control plane from any concrete GUI host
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
//     `sv++ mcp` directly to a running `SV++.app` with ZERO HTTP / socket deps.
// =============================================================================

/// @file ui.hpp
/// @brief Semantic UI state snapshots, typed command variants, atomic file writer,
///        and POSIX filesystem mailbox bridge (`svpp.ui_state/1`).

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

/// @brief Severity level attached to a timeline annotation marker.
enum class AnnotationSeverity : uint8_t {
  kInfo,     ///< Informational note marker.
  kWarning,  ///< Warning marker.
  kError,    ///< Error / failure marker.
};

/// @brief Returns the lowercase wire name (`"info"`, `"warning"`, `"error"`) for @p sev.
/// @param sev Annotation severity enumerator.
/// @return Wire-format string view.
[[nodiscard]] std::string_view AnnotationSeverityName(AnnotationSeverity sev) noexcept;

/// @brief Visible simulation time window and primary/secondary cursors in `svWave`.
struct UiViewport {
  uint64_t t_start = 0;                      ///< Start of the visible time range.
  uint64_t t_end = 100;                      ///< End of the visible time range.
  std::optional<uint64_t> cursor_primary;    ///< Optional primary cursor (`C1`) timestamp.
  std::optional<uint64_t> cursor_secondary;  ///< Optional secondary cursor (`C2`) timestamp.

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const UiViewport&) const noexcept = default;
};

/// @brief Annotated timestamp marker optionally pinned to a hierarchical signal path.
struct UiAnnotation {
  uint64_t id = 0;                                          ///< Monotonic annotation identifier.
  uint64_t time = 0;                                        ///< Simulation timestamp of the marker.
  std::optional<std::string> signal_path;                   ///< Optional hierarchical signal path.
  std::string label;                                        ///< Human-readable annotation label.
  AnnotationSeverity severity = AnnotationSeverity::kInfo;  ///< Visual severity classification.

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const UiAnnotation&) const noexcept = default;
};

/// @brief Lifecycle state of a human-in-the-loop (HITL) decision card.
enum class DecisionStateKind : uint8_t {
  kPending,    ///< Awaiting user choice.
  kResolved,   ///< User selected one of the proposed options.
  kDismissed,  ///< User dismissed the decision without choosing an option.
};

/// @brief Single selectable choice inside a `UiDecision` card.
struct DecisionOption {
  std::string id;           ///< Stable machine-readable option identifier.
  std::string label;        ///< Concise button label shown to the user.
  std::string description;  ///< Detailed explanation of the option's effect.

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const DecisionOption&) const noexcept = default;
};

/// @brief Human-in-the-loop decision prompt displayed in the UI.
struct UiDecision {
  uint64_t id = 0;                                        ///< Monotonic decision identifier.
  std::string title;                                      ///< Card heading.
  std::string summary;                                    ///< Context summary for the decision.
  std::vector<DecisionOption> options;                    ///< Available user choices.
  DecisionStateKind state = DecisionStateKind::kPending;  ///< Current lifecycle state.
  std::optional<std::string> resolved_option_id;          ///< Chosen option ID when resolved.
  std::optional<std::string> resolved_note;               ///< Optional user note on resolution.

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const UiDecision&) const noexcept = default;
};

/// @brief Structured semantic snapshot of the live UI (`schema: "svpp.ui_state/1"`).
struct UiState {
  std::string active_panel = "waveform";      ///< Currently focused workbench panel name.
  std::optional<std::string> session_id;      ///< Active simulation session identifier.
  UiViewport viewport;                        ///< Waveform viewport window and cursors.
  std::vector<std::string> watched_signals;   ///< Ordered list of watched hierarchical signals.
  std::vector<std::string> highlighted_cone;  ///< Signals highlighted in the causal cone view.
  std::optional<std::string> selected_scope;  ///< Currently selected hierarchy scope path.
  std::vector<UiAnnotation> annotations;      ///< Active timeline annotations.
  std::vector<UiDecision> decisions;          ///< Pending and historical HITL decisions.
  uint64_t revision = 0;                      ///< Monotonic revision counter bumped on mutation.

  /// @brief Serializes this `UiState` into `svpp.ui_state/1` JSON.
  /// @return UTF-8 JSON document string.
  [[nodiscard]] std::string ToJson() const;

  /// @brief Parses a `UiState` snapshot from `svpp.ui_state/1` JSON.
  /// @param json UTF-8 JSON document text.
  /// @return Parsed `UiState`, or `ErrorCode::kInvalidOption` if malformed.
  [[nodiscard]] static Result<UiState> FromJson(std::string_view json);

  /// @brief Defaulted member-wise equality comparison.
  /// @return True iff all fields compare equal.
  bool operator==(const UiState&) const noexcept = default;
};

/// @brief Command switching the active workbench panel.
struct CmdSetPanel {
  std::string panel;  ///< Target panel identifier (e.g. `"waveform"`, `"cone"`, `"source"`).
};

/// @brief Command updating the visible waveform viewport and cursors.
struct CmdFocusTime {
  uint64_t t_start = 0;                      ///< New viewport start time.
  uint64_t t_end = 0;                        ///< New viewport end time (clamped to `>= t_start`).
  std::optional<uint64_t> cursor_primary;    ///< Optional updated primary cursor (`C1`).
  std::optional<uint64_t> cursor_secondary;  ///< Optional updated secondary cursor (`C2`).
};

/// @brief Command appending hierarchical signals to the watch list without duplicates.
struct CmdAddSignals {
  std::vector<std::string> signals;  ///< Signal paths to add.
};

/// @brief Command replacing the entire watched signal list (deduplicated in order).
struct CmdSetWatchedSignals {
  std::vector<std::string> signals;  ///< Replacement list of watched signal paths.
};

/// @brief Command removing specified hierarchical signals from the watch list.
struct CmdRemoveSignals {
  std::vector<std::string> signals;  ///< Signal paths to remove.
};

/// @brief Command replacing the highlighted causal cone signal set.
struct CmdHighlightCone {
  std::vector<std::string> signals;  ///< Hierarchical signal paths in the highlighted cone.
};

/// @brief Command selecting a scope in the hierarchy browser (`svTree`).
struct CmdSelectScope {
  std::string scope;  ///< Hierarchical scope path to select.
};

/// @brief Command adding a new timeline annotation marker.
struct CmdAddAnnotation {
  uint64_t time = 0;                       ///< Simulation timestamp for the marker.
  std::optional<std::string> signal_path;  ///< Optional target signal path.
  std::string label;                       ///< Annotation display text.
  AnnotationSeverity severity = AnnotationSeverity::kInfo;  ///< Severity classification.
};

/// @brief Command removing all existing timeline annotations.
struct CmdClearAnnotations {};

/// @brief Command proposing a new HITL decision card to the user.
struct CmdProposeDecision {
  std::string title;                    ///< Card heading.
  std::string summary;                  ///< Context summary.
  std::vector<DecisionOption> options;  ///< Selectable decision options.
};

/// @brief Command resolving a pending HITL decision card with a chosen option.
struct CmdResolveDecision {
  uint64_t decision_id = 0;         ///< Target `UiDecision::id`.
  std::string option_id;            ///< Selected `DecisionOption::id`.
  std::optional<std::string> note;  ///< Optional accompanying user note.
};

/// @brief Command dismissing a pending HITL decision card.
struct CmdDismissDecision {
  uint64_t decision_id = 0;  ///< Target `UiDecision::id`.
};

/// @brief Strongly-typed sum type of all programmatic UI mutation commands.
using UiCommand =
    std::variant<CmdSetPanel, CmdFocusTime, CmdAddSignals, CmdSetWatchedSignals, CmdRemoveSignals,
                 CmdHighlightCone, CmdSelectScope, CmdAddAnnotation, CmdClearAnnotations,
                 CmdProposeDecision, CmdResolveDecision, CmdDismissDecision>;

/// @brief Serializes a `UiCommand` to wire JSON matching `sv++ mcp` and `SV++.app`.
/// @param cmd Command variant to serialize.
/// @return UTF-8 JSON string.
[[nodiscard]] std::string UiCommandToJson(const UiCommand& cmd);

/// @brief Parses a `UiCommand` from wire JSON.
/// @param json UTF-8 JSON text containing an `"action"` field.
/// @return Parsed `UiCommand`, or `ErrorCode::kInvalidOption` on malformed input or unknown action.
[[nodiscard]] Result<UiCommand> UiCommandFromJson(std::string_view json);

/// @brief Abstract UI bridge implemented by headless state mirrors, mailbox clients, and live GUI
///        hosts.
class UiBridge {
 public:
  /// @brief Virtual destructor.
  virtual ~UiBridge() = default;

  /// @brief Returns the latest semantic UI state snapshot.
  /// @return Current `UiState`.
  [[nodiscard]] virtual UiState Snapshot() const = 0;

  /// @brief Applies @p cmd to the UI and returns the resulting state snapshot.
  /// @param cmd Command to execute.
  /// @return Updated `UiState` after applying @p cmd.
  virtual UiState Apply(const UiCommand& cmd) = 0;
};

/// @brief Deterministic in-memory `UiBridge` used headless and inside `StudioController`.
class HeadlessUiBridge : public UiBridge {
 public:
  /// @brief Constructs a headless bridge optionally bound to @p session_id.
  /// @param session_id Optional initial simulation session identifier.
  explicit HeadlessUiBridge(std::optional<std::string> session_id = std::nullopt);

  /// @brief Binds or clears the active session ID and increments `UiState::revision`.
  /// @param session_id New session identifier or `std::nullopt`.
  void BindSession(std::optional<std::string> session_id);

  /// @brief Replaces the internal state from an authoritative snapshot and advances ID counters.
  /// @param state Authoritative `UiState` to adopt.
  void SyncFrom(UiState state);

  /// @brief Returns a copy of the current in-memory `UiState`.
  /// @return Current `UiState`.
  [[nodiscard]] UiState Snapshot() const override;

  /// @brief Mutates the in-memory `UiState` according to @p cmd and increments `revision`.
  /// @param cmd UI command to apply.
  /// @return Updated `UiState`.
  UiState Apply(const UiCommand& cmd) override;

 private:
  UiState state_;
  uint64_t next_annotation_id_ = 0;
  uint64_t next_decision_id_ = 0;
};

/// @brief Atomically writes @p content to @p target via a sibling temp file + `rename()`.
/// @param target Destination file path (parent directories are created if absent).
/// @param content Raw bytes to write atomically.
/// @return `OkStatus()` on success, or `ErrorCode::kIo` if directory creation, write, or rename
///         fails.
[[nodiscard]] Status WriteAtomicFile(const std::filesystem::path& target, std::string_view content);

/// @brief Pure-POSIX filesystem atomic mailbox client connecting `sv++ mcp` to a live `SV++.app`.
///
/// Falls back transparently to an internal `HeadlessUiBridge` when no live host is present.
class FileMailboxUiBridge : public UiBridge {
 public:
  /// @brief Constructs a mailbox bridge rooted at @p bridge_dir.
  /// @param bridge_dir Directory containing `heartbeat.json`, `ui_state.json`, `inbox/`, and
  ///                   `outbox/`.
  /// @param session_id Optional session identifier for the internal fallback bridge.
  /// @param ack_timeout Maximum duration to poll for a host acknowledgement file.
  explicit FileMailboxUiBridge(std::filesystem::path bridge_dir,
                               std::optional<std::string> session_id = std::nullopt,
                               std::chrono::milliseconds ack_timeout = std::chrono::milliseconds{
                                   1500});

  /// @brief Checks whether a live GUI host has recently refreshed `heartbeat.json`.
  /// @return True if `heartbeat.json` exists and was modified within the last 15 seconds.
  [[nodiscard]] bool IsLiveHostPresent() const;

  /// @brief Reads `ui_state.json` when a live host is present, otherwise returns fallback state.
  /// @return Current `UiState`.
  [[nodiscard]] UiState Snapshot() const override;

  /// @brief Enqueues @p cmd into `inbox/` and waits for `outbox/` acknowledgement, falling back
  ///        to the in-memory bridge if no live host responds in time.
  /// @param cmd Command to apply.
  /// @return Resulting `UiState`.
  UiState Apply(const UiCommand& cmd) override;

 private:
  std::filesystem::path bridge_dir_;
  std::chrono::milliseconds ack_timeout_;
  mutable HeadlessUiBridge fallback_;
  uint64_t seq_ = 0;
};

}  // namespace svpp
