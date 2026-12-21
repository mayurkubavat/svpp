/**
 * @file directive_check.cpp
 * @brief IEEE 1800-2023 Clause 22 compiler-directive legality checks (`default_nettype`,
 * `unconnected_drive`, etc.).
 */
#include "directive_check.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <span>
#include <string_view>

#include "sv/base/vfs.hpp"
#include "sv/syntax/lexer.hpp"

namespace svpp::frontend::detail {
namespace {

constexpr std::string_view kReset = "`resetall";

constexpr std::string_view kDefault = "`default_nettype";

lang::NetKind DefaultKind(std::string_view name) {
  using enum lang::NetKind;
  if (name == "none")
    return kNone;
  if (name == "tri0")
    return kTri0;
  if (name == "tri1")
    return kTri1;
  if (name == "tri")
    return kTri;
  if (name == "trireg")
    return kTrireg;
  if (name == "triand")
    return kTriand;
  if (name == "trior")
    return kTrior;
  if (name == "wand")
    return kWand;
  if (name == "wor")
    return kWor;
  if (name == "uwire")
    return kUwire;
  return kWire;
}

// §3.2. Only a declaration opens a design element. In particular, a virtual
// interface variable or interface class does not open an interface body.
std::string_view ClosingKeyword(std::span<const lang::Token> tokens, size_t index) {
  using K = lang::TokenKind;
  const auto prev = index == 0 ? K::kEof : tokens[index - 1].kind;
  const auto next = index + 1 == tokens.size() ? K::kEof : tokens[index + 1].kind;
  if (prev == K::kKwExtern || prev == K::kKwVirtual) {
    return {};
  }
  const auto& token = tokens[index];
  switch (token.kind) {
    case K::kKwModule:
      return "endmodule";
    case K::kKwPackage:
      return "endpackage";
    case K::kKwProgram:
      return "endprogram";
    case K::kKwInterface:
      return next == K::kKwClass || prev == K::kLParen || prev == K::kComma ? "" : "endinterface";
    case K::kIdent:
      // Escaped identifiers omit the leading backslash in text but retain it in byte_length.
      // In older keyword sets, e.g. 1800-2005, checker can also be a variable.
      // A declaration needs a name (or the directive marker before its name).
      if (token.byte_length != token.text.size() ||
          (next != K::kIdent && next != K::kSystemIdent)) {
        return {};
      }
      if (token.text == "macromodule")
        return "endmodule";
      if (token.text == "primitive")
        return "endprimitive";
      if (token.text == "checker")
        return "endchecker";
      if (token.text == "config")
        return "endconfig";
      break;
    default:
      break;
  }
  return {};
}

}  // namespace

void CheckResetallPlacement(CompileResult& result, const std::vector<uint32_t>& inputs,
                            const CompileOptions& options, const lang::PreprocessOptions& policy,
                            const lang::PreprocessOutput& original,
                            std::unordered_map<std::string, lang::NetKind>& net_types) {
  const auto& sources = *result.sources;
  const auto& files = sources.Files();
  if (std::ranges::none_of(files, [](const auto& file) {
        return file.content.contains(kReset) || file.content.contains(kDefault);
      })) {
    return;
  }

  // The SDK consumes these directives without recording positions. Replay only
  // units containing it, using an in-memory token in place of the directive.
  // The SDK decides which includes, conditional arms and macro bodies expand.
  // The real compilation already applied resetall and keeps its own tokens.
  // Use the same byte width so following source columns stay unchanged.
  // Token pasting can generate a name that never appears in a source file.
  std::string marker;
  std::string net_marker;
  uint32_t id = 0;
  do {
    marker = fmt::format("$s{:07x}", id);
    net_marker = fmt::format("$n{:014x}", id++);
  } while (std::ranges::any_of(files,
                               [&](const auto& file) {
                                 return file.content.contains(marker) ||
                                        file.content.contains(net_marker);
                               }) ||
           std::ranges::any_of(original.tokens, [&](const auto& token) {
             return token.text == marker || token.text == net_marker;
           }));
  lang::SourceManager replay;
  for (const auto& dir : options.include_dirs) {
    replay.AddIncludeDir(dir);
  }
  sv::VfsOverlay overlay;
  bool found = false;
  for (const auto& file : files) {
    std::string text = file.content;
    if (text.contains(kReset) || text.contains(kDefault)) {
      DiagnosticBag ignored;
      auto raw = lang::LexBuffer(sources, file.id, 0, 0, &ignored);
      if (raw) {
        for (const auto& token : *raw) {
          if (token.Is(lang::TokenKind::kDirective) && token.text == kReset) {
            text.replace(token.byte_offset, kReset.size(), marker);
            found = true;
          } else if (token.Is(lang::TokenKind::kDirective) && token.text == kDefault) {
            text.replace(token.byte_offset, kDefault.size(), net_marker);
            found = true;
          }
        }
      }
    }
    overlay.SetFile(file.path, text);
    (void)replay.AddBuffer(file.path, std::move(text));
  }
  if (!found) {
    return;
  }
  auto settings = policy;
  settings.diagnostics = nullptr;
  settings.vfs = overlay.Freeze(0);
  lang::Preprocessor pp(replay, std::move(settings));
  auto expanded = pp.PreprocessFiles(inputs);
  if (!expanded) {
    return;
  }
  const auto& tokens = expanded->tokens;
  lang::NetKind current = lang::NetKind::kWire;
  std::string_view end;
  size_t depth = 0;
  for (size_t i = 0; i < tokens.size(); ++i) {
    const auto& token = tokens[i];
    // Only nested declarations of the same kind can close the outer
    // element early. Match token kinds to ignore strings and escaped names.
    if (depth == 0) {
      if (token.Is(lang::TokenKind::kSystemIdent) && token.text == marker) {
        current = lang::NetKind::kWire;
        continue;
      }
      if (token.Is(lang::TokenKind::kSystemIdent) && token.text == net_marker &&
          i + 1 < tokens.size()) {
        current = DefaultKind(tokens[++i].text);
        continue;
      }
      end = ClosingKeyword(tokens, i);
      if (!end.empty() && end != "endpackage") {
        size_t j = i + 1;
        if (j < tokens.size() && (tokens[j].Is(lang::TokenKind::kKwStatic) ||
                                  tokens[j].Is(lang::TokenKind::kKwAutomatic)))
          ++j;
        if (j < tokens.size())
          net_types.emplace(tokens[j].text, current);
      }
      depth = end.empty() ? 0u : 1u;
    } else if (token.text == end && token.byte_length == token.text.size() &&
               token.Is(lang::LookupKeyword(end))) {
      --depth;
    } else if (ClosingKeyword(tokens, i) == end) {
      ++depth;
    } else if (token.Is(lang::TokenKind::kSystemIdent) && token.text == marker) {
      auto loc = replay.ResolveCallSiteLoc(token.loc);
      const auto* origin = replay.GetFile(loc.file);
      if (origin) {
        const auto it = std::ranges::find(files, origin->path, &lang::SourceFile::path);
        if (it != files.end()) {
          loc.file = it->id;
        }
      }
      auto diag = Diagnostic::MakeError(
          DiagnosticCode::kPpDirectiveSyntax,
          "`resetall is not permitted inside a design element (IEEE 1800-2023 §22.3)",
          sources.MakeSpan(loc, static_cast<uint32_t>(kReset.size())));
      sources.EnrichDiagnostic(diag, loc);
      result.diagnostics.Emit(std::move(diag));
      return;
    }
  }
}

}  // namespace svpp::frontend::detail
