/**
 * @file normalize_sva_let.cpp
 * @brief IEEE 1800-2023 §11.12 untyped `let` declaration collection and lexical token expansion.
 */
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "normalize_sva_internal.hpp"

namespace svpp::frontend::detail::sva_tok {

namespace {

using lang::Token;
using lang::TokenKind;

bool IsDeclBoundaryPrev(const std::vector<Token>& out) noexcept {
  if (out.empty()) {
    return true;
  }
  const Token& p = out.back();
  switch (p.kind) {
    case TokenKind::kSemicolon:
    case TokenKind::kKwBegin:
    case TokenKind::kKwEnd:
    case TokenKind::kKwFork:
    case TokenKind::kKwJoin:
    case TokenKind::kKwJoinAny:
    case TokenKind::kKwJoinNone:
    case TokenKind::kKwGenerate:
    case TokenKind::kKwEndgenerate:
    case TokenKind::kKwEndmodule:
    case TokenKind::kKwEndinterface:
    case TokenKind::kKwEndprogram:
    case TokenKind::kKwEndpackage:
    case TokenKind::kKwEndclass:
    case TokenKind::kKwEndfunction:
    case TokenKind::kKwEndtask:
    case TokenKind::kKwEndproperty:
    case TokenKind::kKwEndsequence:
    case TokenKind::kKwEndclocking:
    case TokenKind::kKwEndgroup:
    case TokenKind::kKwEndcase:
    case TokenKind::kKwElse:
    case TokenKind::kColon:
      return true;
    default:
      return IsIdentKw(p, "endchecker");
  }
}

bool IsScopeOpenToken(const Token& t) noexcept {
  return t.kind == TokenKind::kKwModule || t.kind == TokenKind::kKwProgram ||
         t.kind == TokenKind::kKwInterface || t.kind == TokenKind::kKwPackage ||
         t.kind == TokenKind::kKwBegin || t.kind == TokenKind::kKwGenerate ||
         IsIdentKw(t, "checker") || IsIdentKw(t, "macromodule");
}

bool IsScopeCloseToken(const Token& t) noexcept {
  return t.kind == TokenKind::kKwEndmodule || t.kind == TokenKind::kKwEndprogram ||
         t.kind == TokenKind::kKwEndinterface || t.kind == TokenKind::kKwEndpackage ||
         t.kind == TokenKind::kKwEnd || t.kind == TokenKind::kKwEndgenerate ||
         IsIdentKw(t, "endchecker");
}

// =============================================================================
// Pass 1: IEEE 1800-2023 §11.12 Untyped `let` Macro-Like Expansion
// =============================================================================

struct LetParam {
  std::string name;
  std::vector<Token> default_tokens;
  bool has_default = false;
};

struct LetDef {
  std::string name;
  bool has_parens = false;
  std::vector<LetParam> params;
  std::vector<Token> body;
};

using LetScope = std::unordered_map<std::string, LetDef>;

const LetDef* LookupLet(const std::vector<LetScope>& stack, std::string_view name) noexcept {
  for (size_t i = stack.size(); i-- > 0;) {
    if (const auto it = stack[i].find(std::string(name)); it != stack[i].end()) {
      return &it->second;
    }
  }
  return nullptr;
}

bool IsLabelOrPatternKeyColon(const std::vector<Token>& out) noexcept {
  if (out.empty()) {
    return true;
  }
  if (IsDeclBoundaryPrev(out)) {
    return true;
  }
  const TokenKind prev = out.back().kind;
  return prev == TokenKind::kTickLBrace || prev == TokenKind::kLBrace || prev == TokenKind::kComma;
}

std::vector<Token> ExpandLetTokens(const std::vector<Token>& in,
                                   const std::vector<LetScope>& scope_stack,
                                   const std::unordered_map<std::string, LetScope>& pkg_lets,
                                   uint32_t depth);

std::vector<Token> InstantiateLet(const LetDef& def,
                                  const std::vector<std::vector<Token>>& raw_args,
                                  const std::vector<LetScope>& scope_stack,
                                  const std::unordered_map<std::string, LetScope>& pkg_lets,
                                  SourceLoc call_loc, uint32_t depth) {
  std::unordered_map<std::string, std::vector<Token>> bindings;
  size_t pos_idx = 0;
  for (const auto& arg : raw_args) {
    if (arg.size() >= 4u && arg[0].kind == TokenKind::kDot && arg[1].kind == TokenKind::kIdent &&
        arg[2].kind == TokenKind::kLParen && arg.back().kind == TokenKind::kRParen) {
      std::vector<Token> val(arg.begin() + 3, arg.end() - 1);
      if (!val.empty()) {
        bindings[arg[1].text] = ExpandLetTokens(val, scope_stack, pkg_lets, depth + 1u);
      }
    } else {
      if (pos_idx < def.params.size() && !arg.empty()) {
        bindings[def.params[pos_idx].name] =
            ExpandLetTokens(arg, scope_stack, pkg_lets, depth + 1u);
      }
      ++pos_idx;
    }
  }
  for (const LetParam& param : def.params) {
    if (!bindings.contains(param.name) && param.has_default) {
      bindings[param.name] =
          ExpandLetTokens(param.default_tokens, scope_stack, pkg_lets, depth + 1u);
    }
  }

  std::vector<Token> subst;
  subst.reserve(def.body.size() + 8u);
  for (size_t i = 0; i < def.body.size(); ++i) {
    const Token& tok = def.body[i];
    const bool after_dot = (i > 0u && def.body[i - 1u].kind == TokenKind::kDot);
    if (!after_dot && tok.kind == TokenKind::kIdent) {
      if (const auto bit = bindings.find(tok.text); bit != bindings.end()) {
        const auto& repl = bit->second;
        const bool wrap = NeedsParenWrap(repl);
        if (wrap) {
          subst.push_back(MakeTok(TokenKind::kLParen, "(", call_loc));
        }
        for (Token rt : repl) {
          subst.push_back(std::move(rt));
        }
        if (wrap) {
          subst.push_back(MakeTok(TokenKind::kRParen, ")", call_loc));
        }
        continue;
      }
    }
    subst.push_back(tok);
  }

  std::vector<Token> expanded = ExpandLetTokens(subst, scope_stack, pkg_lets, depth + 1u);
  if (NeedsParenWrap(expanded)) {
    std::vector<Token> wrapped;
    wrapped.reserve(expanded.size() + 2u);
    wrapped.push_back(MakeTok(TokenKind::kLParen, "(", call_loc));
    for (Token& t : expanded) {
      wrapped.push_back(std::move(t));
    }
    wrapped.push_back(MakeTok(TokenKind::kRParen, ")", call_loc));
    return wrapped;
  }
  return expanded;
}

std::vector<Token> ExpandLetTokens(const std::vector<Token>& in,
                                   const std::vector<LetScope>& scope_stack,
                                   const std::unordered_map<std::string, LetScope>& pkg_lets,
                                   uint32_t depth) {
  if (depth > 16u) {
    return in;
  }
  std::vector<Token> out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size();) {
    const bool after_dot = (!out.empty() && out.back().kind == TokenKind::kDot);
    // Package-qualified `pkg::let_name(...)`
    if (!after_dot && in[i].kind == TokenKind::kIdent && i + 2u < in.size() &&
        in[i + 1u].kind == TokenKind::kDoubleColon && in[i + 2u].kind == TokenKind::kIdent) {
      if (const auto pit = pkg_lets.find(in[i].text); pit != pkg_lets.end()) {
        if (const auto lit = pit->second.find(in[i + 2u].text); lit != pit->second.end()) {
          const LetDef& def = lit->second;
          const SourceLoc loc = in[i].loc;
          size_t next_i = i + 3u;
          std::vector<std::vector<Token>> args;
          if (next_i < in.size() && in[next_i].kind == TokenKind::kLParen) {
            const size_t rp = FindMatchingDelim(in, next_i);
            if (rp < in.size()) {
              args = SplitArgList(in, next_i, rp);
              next_i = rp + 1u;
            }
          }
          auto repl = InstantiateLet(def, args, scope_stack, pkg_lets, loc, depth);
          for (Token& rt : repl) {
            out.push_back(std::move(rt));
          }
          i = next_i;
          continue;
        }
      }
    }
    if (!after_dot && in[i].kind == TokenKind::kIdent) {
      const bool is_label = (i + 1u < in.size() && in[i + 1u].kind == TokenKind::kColon &&
                             !out.empty() && IsLabelOrPatternKeyColon(out));
      if (!is_label) {
        if (const LetDef* def = LookupLet(scope_stack, in[i].text); def != nullptr) {
          const bool has_call = (i + 1u < in.size() && in[i + 1u].kind == TokenKind::kLParen);
          if (!def->has_parens || has_call) {
            const SourceLoc loc = in[i].loc;
            size_t next_i = i + 1u;
            std::vector<std::vector<Token>> args;
            if (has_call) {
              const size_t rp = FindMatchingDelim(in, i + 1u);
              if (rp < in.size()) {
                args = SplitArgList(in, i + 1u, rp);
                next_i = rp + 1u;
              }
            }
            auto repl = InstantiateLet(*def, args, scope_stack, pkg_lets, loc, depth);
            for (Token& rt : repl) {
              out.push_back(std::move(rt));
            }
            i = next_i;
            continue;
          }
        }
      }
    }
    out.push_back(in[i++]);
  }
  return out;
}

}  // namespace

void ExpandAllLetDecls(std::vector<Token>& toks) {
  bool any_let = false;
  for (size_t i = 0; i + 2u < toks.size(); ++i) {
    if (IsIdentKw(toks[i], "let") && toks[i + 1u].kind == TokenKind::kIdent) {
      any_let = true;
      break;
    }
  }
  if (!any_let) {
    return;
  }

  std::vector<LetScope> scopes(1);
  std::unordered_map<std::string, LetScope> pkg_lets;
  std::string current_pkg;
  std::vector<Token> out;
  out.reserve(toks.size());

  for (size_t i = 0; i < toks.size();) {
    const Token& t = toks[i];

    // Track package name & `import pkg::*;`
    if (t.kind == TokenKind::kKwPackage && i + 1u < toks.size() &&
        toks[i + 1u].kind == TokenKind::kIdent) {
      current_pkg = toks[i + 1u].text;
    } else if (t.kind == TokenKind::kKwEndpackage) {
      current_pkg.clear();
    }
    if (t.kind == TokenKind::kKwImport && i + 3u < toks.size() &&
        toks[i + 1u].kind == TokenKind::kIdent && toks[i + 2u].kind == TokenKind::kDoubleColon) {
      const std::string& pname = toks[i + 1u].text;
      if (const auto pit = pkg_lets.find(pname); pit != pkg_lets.end()) {
        if (toks[i + 3u].kind == TokenKind::kStar) {
          for (const auto& [lname, ldef] : pit->second) {
            scopes.back()[lname] = ldef;
          }
        } else if (toks[i + 3u].kind == TokenKind::kIdent) {
          if (const auto lit = pit->second.find(toks[i + 3u].text); lit != pit->second.end()) {
            scopes.back()[lit->first] = lit->second;
          }
        }
      }
    }

    if (IsScopeOpenToken(t)) {
      scopes.emplace_back();
      out.push_back(toks[i++]);
      continue;
    }
    if (IsScopeCloseToken(t)) {
      if (scopes.size() > 1u) {
        scopes.pop_back();
      }
      out.push_back(toks[i++]);
      continue;
    }

    // Parse `let name [(params)] = expr;`
    if (IsIdentKw(t, "let") && i + 2u < toks.size() && toks[i + 1u].kind == TokenKind::kIdent &&
        IsDeclBoundaryPrev(out)) {
      size_t j = i + 2u;
      LetDef def;
      def.name = toks[i + 1u].text;
      if (j < toks.size() && toks[j].kind == TokenKind::kLParen) {
        def.has_parens = true;
        const size_t rp = FindMatchingDelim(toks, j);
        if (rp < toks.size()) {
          const auto raw_params = SplitArgList(toks, j, rp);
          for (const auto& rp_toks : raw_params) {
            if (rp_toks.empty()) {
              continue;
            }
            // Find `=` at top level for default value.
            size_t eq_pos = rp_toks.size();
            int p = 0;
            int b = 0;
            for (size_t k = 0; k < rp_toks.size(); ++k) {
              if (rp_toks[k].kind == TokenKind::kLParen) {
                ++p;
              } else if (rp_toks[k].kind == TokenKind::kRParen && p > 0) {
                --p;
              } else if (rp_toks[k].kind == TokenKind::kLBracket) {
                ++b;
              } else if (rp_toks[k].kind == TokenKind::kRBracket && b > 0) {
                --b;
              } else if (rp_toks[k].kind == TokenKind::kAssign && p == 0 && b == 0) {
                eq_pos = k;
                break;
              }
            }
            if (eq_pos == 0u) {
              continue;
            }
            LetParam lp;
            lp.name = rp_toks[eq_pos - 1u].text;
            if (eq_pos < rp_toks.size()) {
              lp.has_default = true;
              lp.default_tokens.assign(rp_toks.begin() + static_cast<std::ptrdiff_t>(eq_pos + 1u),
                                       rp_toks.end());
            }
            def.params.push_back(std::move(lp));
          }
          j = rp + 1u;
        }
      }
      if (j < toks.size() && toks[j].kind == TokenKind::kAssign) {
        ++j;
        int p = 0;
        int b = 0;
        int c = 0;
        size_t body_start = j;
        while (j < toks.size()) {
          const TokenKind k = toks[j].kind;
          if (k == TokenKind::kLParen) {
            ++p;
          } else if (k == TokenKind::kRParen && p > 0) {
            --p;
          } else if (k == TokenKind::kLBracket) {
            ++b;
          } else if (k == TokenKind::kRBracket && b > 0) {
            --b;
          } else if (k == TokenKind::kLBrace || k == TokenKind::kTickLBrace) {
            ++c;
          } else if (k == TokenKind::kRBrace && c > 0) {
            --c;
          } else if (k == TokenKind::kSemicolon && p == 0 && b == 0 && c == 0) {
            break;
          }
          ++j;
        }
        if (j < toks.size() && toks[j].kind == TokenKind::kSemicolon) {
          def.body.assign(toks.begin() + static_cast<std::ptrdiff_t>(body_start),
                          toks.begin() + static_cast<std::ptrdiff_t>(j));
          // Pre-expand any already-in-scope `let` references inside the body (lexical capture).
          def.body = ExpandLetTokens(def.body, scopes, pkg_lets, 0u);
          scopes.back()[def.name] = def;
          if (!current_pkg.empty()) {
            pkg_lets[current_pkg][def.name] = def;
          }
          i = j + 1u;
          continue;
        }
      }
    }

    // Expand `pkg::let_name` or unqualified `let_name` if in scope!
    const bool after_dot = (!out.empty() && out.back().kind == TokenKind::kDot);
    if (!after_dot && t.kind == TokenKind::kIdent && i + 2u < toks.size() &&
        toks[i + 1u].kind == TokenKind::kDoubleColon && toks[i + 2u].kind == TokenKind::kIdent) {
      if (const auto pit = pkg_lets.find(t.text); pit != pkg_lets.end()) {
        if (const auto lit = pit->second.find(toks[i + 2u].text); lit != pit->second.end()) {
          const LetDef& def = lit->second;
          size_t next_i = i + 3u;
          std::vector<std::vector<Token>> args;
          if (next_i < toks.size() && toks[next_i].kind == TokenKind::kLParen) {
            const size_t rp = FindMatchingDelim(toks, next_i);
            if (rp < toks.size()) {
              args = SplitArgList(toks, next_i, rp);
              next_i = rp + 1u;
            }
          }
          auto repl = InstantiateLet(def, args, scopes, pkg_lets, t.loc, 0u);
          for (Token& rt : repl) {
            out.push_back(std::move(rt));
          }
          i = next_i;
          continue;
        }
      }
    }
    if (!after_dot && t.kind == TokenKind::kIdent) {
      const bool is_label = (i + 1u < toks.size() && toks[i + 1u].kind == TokenKind::kColon &&
                             IsLabelOrPatternKeyColon(out));
      if (!is_label) {
        if (const LetDef* def = LookupLet(scopes, t.text); def != nullptr) {
          const bool has_call = (i + 1u < toks.size() && toks[i + 1u].kind == TokenKind::kLParen);
          if (!def->has_parens || has_call) {
            size_t next_i = i + 1u;
            std::vector<std::vector<Token>> args;
            if (has_call) {
              const size_t rp = FindMatchingDelim(toks, i + 1u);
              if (rp < toks.size()) {
                args = SplitArgList(toks, i + 1u, rp);
                next_i = rp + 1u;
              }
            }
            auto repl = InstantiateLet(*def, args, scopes, pkg_lets, t.loc, 0u);
            for (Token& rt : repl) {
              out.push_back(std::move(rt));
            }
            i = next_i;
            continue;
          }
        }
      }
    }

    out.push_back(toks[i++]);
  }
  toks = std::move(out);
}

// =============================================================================
// Pass 4: IEEE 1800-2023 §16.17 Procedural Blocking `expect (property_spec)`
// =============================================================================

}  // namespace svpp::frontend::detail::sva_tok
