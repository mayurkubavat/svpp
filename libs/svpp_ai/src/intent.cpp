/// @file intent.cpp
/// @brief Prompt intent classification and high-level `AiCompanion` evidence-grounded workflows
///        (`libs/svpp_ai`).

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>

#include "svpp/ai/ollama.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::ai {

namespace {

std::string TrimPunctAndSpace(std::string_view s) {
  size_t b = 0;
  size_t e = s.size();
  auto is_trim = [](char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isspace(u) != 0 || c == '!' || c == '?' || c == '.' || c == ',';
  };
  while (b < e && is_trim(s[b])) {
    ++b;
  }
  while (e > b && is_trim(s[e - 1u])) {
    --e;
  }
  return std::string(s.substr(b, e - b));
}

bool IsIdentChar(char c) {
  const auto u = static_cast<unsigned char>(c);
  return std::isalnum(u) != 0 || c == '_';
}

bool ContainsWord(std::string_view haystack, std::string_view needle) {
  if (needle.empty() || needle.size() > haystack.size()) {
    return false;
  }
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
    const bool left_ok = (pos == 0u) || !IsIdentChar(haystack[pos - 1u]);
    const bool right_ok =
        (pos + needle.size() == haystack.size()) || !IsIdentChar(haystack[pos + needle.size()]);
    if (left_ok && right_ok) {
      return true;
    }
    ++pos;
  }
  return false;
}

bool ContainsAnyPhrase(std::string_view text, std::initializer_list<std::string_view> phrases) {
  for (std::string_view p : phrases) {
    if (text.find(p) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

std::optional<std::string> MatchMentionedSignal(std::string_view lower_q,
                                                const std::vector<std::string>& known_signals,
                                                bool has_debug_cue) {
  // 1. Prefer exact hierarchical path match (longest first).
  std::optional<std::string> best_full;
  for (const std::string& sig : known_signals) {
    const std::string low_sig = svpp::base::ToLowerAscii(sig);
    if (ContainsWord(lower_q, low_sig)) {
      if (!best_full.has_value() || sig.size() > best_full->size()) {
        best_full = sig;
      }
    }
  }
  if (best_full.has_value()) {
    return best_full;
  }

  // 2. Match leaf signal names. Require >= 2 chars; for very generic English words (no '_' or
  //    digit and <= 5 chars like "bus", "count", "mode", "data"), require a debug cue unless
  //    the prompt is clearly asking about it.
  std::optional<std::string> best_leaf;
  size_t best_leaf_len = 0;
  for (const std::string& sig : known_signals) {
    const size_t dot = sig.rfind('.');
    const std::string_view leaf =
        (dot == std::string::npos) ? std::string_view(sig) : std::string_view(sig).substr(dot + 1u);
    if (leaf.size() < 2u) {
      continue;
    }
    const std::string low_leaf = svpp::base::ToLowerAscii(leaf);
    if (!ContainsWord(lower_q, low_leaf)) {
      continue;
    }
    const bool has_rtl_shape =
        (low_leaf.find('_') != std::string::npos) || std::ranges::any_of(low_leaf, [](char c) {
          return std::isdigit(static_cast<unsigned char>(c)) != 0;
        });
    if (!has_rtl_shape && low_leaf.size() <= 5u && !has_debug_cue) {
      continue;
    }
    if (low_leaf.size() > best_leaf_len) {
      best_leaf_len = low_leaf.size();
      best_leaf = sig;
    }
  }
  return best_leaf;
}

}  // namespace

std::string_view PromptIntentName(PromptIntent intent) noexcept {
  switch (intent) {
    case PromptIntent::kConversational:
      return "conversational";
    case PromptIntent::kGeneralSv:
      return "general_sv";
    case PromptIntent::kSignalDebug:
      return "signal_debug";
    case PromptIntent::kXOriginDebug:
      return "x_origin_debug";
    case PromptIntent::kDriverConeDebug:
      return "driver_cone_debug";
    case PromptIntent::kDiffTriage:
      return "diff_triage";
  }
  return "conversational";
}

IntentClassification ClassifyPromptIntent(std::string_view question, const PromptContext& ctx) {
  const std::string lower = svpp::base::ToLowerAscii(question);
  const std::string trimmed = TrimPunctAndSpace(lower);

  // Explicit greetings / small-talk check (only when evidence wasn't forced).
  if (!ctx.explicit_evidence_requested) {
    static constexpr std::array<std::string_view, 16> kGreetings = {
        "hi",     "hello",     "hey",  "hey there",    "hi there",       "hello there",
        "thanks", "thank you", "thx",  "good morning", "good afternoon", "good evening",
        "yo",     "ping",      "test", "help",
    };
    if (trimmed.empty() || std::ranges::find(kGreetings, trimmed) != kGreetings.end()) {
      return IntentClassification{
          .intent = PromptIntent::kConversational,
          .attach_evidence = false,
          .mentioned_signal = std::nullopt,
          .reason = "conversational greeting",
      };
    }
    if (ContainsAnyPhrase(lower,
                          {"who are you", "what can you do", "what are you", "what is sv++",
                           "what is svpp", "about sv++", "how do i use sv++", "how to use sv++"})) {
      return IntentClassification{
          .intent = PromptIntent::kConversational,
          .attach_evidence = false,
          .mentioned_signal = std::nullopt,
          .reason = "general sv++ question",
      };
    }
  }

  const bool x_cue =
      ContainsAnyPhrase(lower,
                        {"x-origin",      "x origin",  "find_x_origin", "x-prop",  "x prop",
                         "unknown value", "became x",  "is x",          "are x",   "why x",
                         "has x",         "have x",    "8'hxx",         "'hxx",    "uninitialized",
                         "missing reset", "not reset", "x leak",        "x-guard", "x guard"}) ||
      (ContainsWord(lower, "x") &&
       ContainsAnyPhrase(lower, {"why", "where", "trace", "origin", "from", "stuck"}));

  const bool cone_cue =
      ContainsAnyPhrase(lower, {"driver cone", "active_driver_cone", "causal cone", "cone of",
                                "what drives", "who drives", "driven by", "upstream", "fanin",
                                "fan-in", "trace driver", "driver of"});

  const bool diff_cue =
      ContainsAnyPhrase(lower, {"diff_traces", "diff trace", "diverge", "divergence", "t_div",
                                "mismatch", "golden ref", "reference trace"});

  const bool general_debug_cue = x_cue || cone_cue || diff_cue ||
                                 ContainsAnyPhrase(lower, {"waveform",
                                                           "trace",
                                                           "cursor",
                                                           "c1",
                                                           "at t=",
                                                           "t=",
                                                           "inspect",
                                                           "assertion",
                                                           "failure",
                                                           "failed",
                                                           "bug",
                                                           "contention",
                                                           "tri-state",
                                                           "tristate",
                                                           "high-z",
                                                           "high z",
                                                           "value of",
                                                           "current value",
                                                           "why did",
                                                           "why is",
                                                           "this design",
                                                           "this module",
                                                           "this simulation",
                                                           "current workspace",
                                                           "active workspace",
                                                           "evidence",
                                                           "svpp.evidence",
                                                           "diagnose",
                                                           "debug",
                                                           "root cause",
                                                           "reset branch",
                                                           "what-if",
                                                           "what if",
                                                           "force "});

  const auto mentioned = MatchMentionedSignal(lower, ctx.known_signals, general_debug_cue);

  if (diff_cue) {
    return IntentClassification{
        .intent = PromptIntent::kDiffTriage,
        .attach_evidence = true,
        .mentioned_signal = mentioned,
        .reason = "trace divergence query",
    };
  }
  if (x_cue) {
    return IntentClassification{
        .intent = PromptIntent::kXOriginDebug,
        .attach_evidence = true,
        .mentioned_signal = mentioned,
        .reason = "x-origin / unknown-value debug query",
    };
  }
  if (cone_cue) {
    return IntentClassification{
        .intent = PromptIntent::kDriverConeDebug,
        .attach_evidence = true,
        .mentioned_signal = mentioned,
        .reason = "driver cone / causality query",
    };
  }
  if (mentioned.has_value()) {
    return IntentClassification{
        .intent = PromptIntent::kSignalDebug,
        .attach_evidence = true,
        .mentioned_signal = mentioned,
        .reason = fmt::format("mentions workspace signal '{}'", *mentioned),
    };
  }
  if (general_debug_cue || ctx.explicit_evidence_requested) {
    const PromptIntent intent =
        ctx.has_active_x ? PromptIntent::kXOriginDebug : PromptIntent::kSignalDebug;
    return IntentClassification{
        .intent = intent,
        .attach_evidence = true,
        .mentioned_signal = std::nullopt,
        .reason = ctx.explicit_evidence_requested ? "explicit evidence requested"
                                                  : "workspace/waveform debug query",
    };
  }

  // General SystemVerilog / verification question without workspace debug cues.
  if (ContainsAnyPhrase(lower,
                        {"systemverilog", "verilog",     "always_ff", "always_comb", "blocking",
                         "non-blocking",  "nonblocking", "uvm",       "sva",         "systemc",
                         "upf",           "dpi",         "vpi",       "covergroup",  "constraint",
                         "interface",     "clocking",    "latch",     "flip-flop",   "fsm"})) {
    return IntentClassification{
        .intent = PromptIntent::kGeneralSv,
        .attach_evidence = false,
        .mentioned_signal = std::nullopt,
        .reason = "general SystemVerilog / verification question",
    };
  }

  return IntentClassification{
      .intent = PromptIntent::kConversational,
      .attach_evidence = false,
      .mentioned_signal = std::nullopt,
      .reason = "general conversational prompt",
  };
}

AiCompanion::AiCompanion(OllamaEndpoint endpoint, ModelRouter router)
    : client_(std::move(endpoint)), router_(std::move(router)) {}

OllamaHealth AiCompanion::CheckHealth(uint32_t probe_timeout_ms) const {
  return client_.ProbeHealth(router_, probe_timeout_ms);
}

Result<DiagnoseResult> AiCompanion::DiagnoseFromEvidence(const wavedb::EvidencePacket& pkt,
                                                         std::string_view question,
                                                         size_t budget_bytes) const {
  SVPP_ASSIGN_OR_RETURN(ModelSelection sel, router_.Resolve(client_, ModelRole::kCoder));
  const std::string ev_json = pkt.ToJson(budget_bytes);
  const std::string prompt = fmt::format(
      "Evidence Packet (`svpp.evidence/1`):\n{}\n\nQuestion: {}\n"
      "Cite exact signal paths, timestamps, and source_loc from the packet only.",
      ev_json, question.empty() ? "Identify the root cause." : question);
  SVPP_ASSIGN_OR_RETURN(
      std::string text,
      client_.Generate(sel.resolved,
                       "You are an expert IEEE 1800-2023 RTL/DV debugger. Ground every claim in "
                       "the provided svpp.evidence/1 JSON packet.",
                       prompt));
  return DiagnoseResult{
      .selection = std::move(sel),
      .evidence_json = ev_json,
      .analysis = std::move(text),
  };
}

Result<DiagnoseResult> AiCompanion::DiagnoseFromEvidenceStream(const wavedb::EvidencePacket& pkt,
                                                               std::string_view question,
                                                               const StreamCallback& on_chunk,
                                                               const std::atomic<bool>* cancel,
                                                               size_t budget_bytes) const {
  SVPP_ASSIGN_OR_RETURN(ModelSelection sel, router_.Resolve(client_, ModelRole::kCoder, cancel));
  const std::string ev_json = pkt.ToJson(budget_bytes);
  const std::string prompt = fmt::format(
      "Evidence Packet (`svpp.evidence/1`):\n{}\n\nQuestion: {}\n"
      "Cite exact signal paths, timestamps, and source_loc from the packet only.",
      ev_json, question.empty() ? "Identify the root cause." : question);
  SVPP_ASSIGN_OR_RETURN(
      std::string text,
      client_.GenerateStream(
          sel.resolved,
          "You are an expert IEEE 1800-2023 RTL/DV debugger. Ground every claim in "
          "the provided svpp.evidence/1 JSON packet.",
          prompt, on_chunk, cancel));
  return DiagnoseResult{
      .selection = std::move(sel),
      .evidence_json = ev_json,
      .analysis = std::move(text),
  };
}

Result<DiagnoseResult> AiCompanion::ChatStream(std::string_view question,
                                               std::string_view workspace_brief,
                                               const StreamCallback& on_chunk,
                                               const std::atomic<bool>* cancel) const {
  SVPP_ASSIGN_OR_RETURN(ModelSelection sel, router_.Resolve(client_, ModelRole::kFast, cancel));
  const std::string sys_prompt = fmt::format(
      "You are the local AI assistant inside SV++ Studio (a pure C++23 IEEE 1800-2023 "
      "SystemVerilog & IEEE 1666 SystemC simulator and waveform debugger). "
      "Answer clearly and concisely. Do not invent waveform values or file:line citations "
      "unless evidence is provided. Active workspace: {}.",
      workspace_brief.empty() ? "none" : workspace_brief);
  SVPP_ASSIGN_OR_RETURN(std::string text, client_.GenerateStream(sel.resolved, sys_prompt, question,
                                                                 on_chunk, cancel));
  return DiagnoseResult{
      .selection = std::move(sel),
      .evidence_json = {},
      .analysis = std::move(text),
  };
}

Result<DiagnoseResult> AiCompanion::TriageDivergence(const wavedb::EvidencePacket& diff_pkt,
                                                     size_t budget_bytes) const {
  return DiagnoseFromEvidence(
      diff_pkt, "Classify the first divergence (t_div) and explain which signal diverged first.",
      budget_bytes);
}

}  // namespace svpp::ai
