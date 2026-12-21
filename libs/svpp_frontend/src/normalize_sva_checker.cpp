/**
 * @file normalize_sva_checker.cpp
 * @brief IEEE 1800-2023 §17.3 procedural `checker` instantiation and loop-context wrapping.
 */
#include <fmt/format.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "normalize_sva_internal.hpp"

namespace svpp::frontend::detail::sva_tok {

using lang::Token;
using lang::TokenKind;

namespace {

struct CheckerTemplate {
  std::string name;
  std::vector<std::string> port_names;
  std::vector<std::vector<Token>> port_defaults;
  std::vector<Token> body;
};

void PartitionCheckerBody(const std::vector<Token>& body, std::vector<Token>& concurrent_out,
                          std::vector<Token>& procedural_out) {
  for (size_t i = 0; i < body.size();) {
    size_t stmt_start = i;
    size_t kw_pos = i;
    if (body[kw_pos].kind == TokenKind::kIdent && kw_pos + 1u < body.size() &&
        body[kw_pos + 1u].kind == TokenKind::kColon) {
      kw_pos += 2u;
    }
    if (kw_pos < body.size() &&
        (body[kw_pos].kind == TokenKind::kKwAssert || body[kw_pos].kind == TokenKind::kKwAssume ||
         body[kw_pos].kind == TokenKind::kKwCover)) {
      const bool is_conc =
          (kw_pos + 1u < body.size() && body[kw_pos + 1u].kind == TokenKind::kKwProperty);
      // Scan through `[#0|final|property] (...) [pass_stmt] [else fail_stmt]`
      size_t j = kw_pos + 1u;
      if (is_conc) {
        ++j;
      } else if (j + 1u < body.size() && body[j].kind == TokenKind::kHash) {
        j += 2u;
      } else if (j < body.size() && body[j].kind == TokenKind::kKwFinal) {
        ++j;
      }
      if (j < body.size() && body[j].kind == TokenKind::kLParen) {
        j = FindMatchingDelim(body, j) + 1u;
      }
      if (j < body.size() && body[j].kind != TokenKind::kSemicolon &&
          body[j].kind != TokenKind::kKwElse) {
        j = ScanOneStmtEnd(body, j);
      } else if (j < body.size() && body[j].kind == TokenKind::kSemicolon) {
        ++j;
      }
      if (j < body.size() && body[j].kind == TokenKind::kKwElse) {
        j = ScanOneStmtEnd(body, j + 1u);
      }
      auto& dst = is_conc ? concurrent_out : procedural_out;
      for (size_t k = stmt_start; k < j && k < body.size(); ++k) {
        dst.push_back(body[k]);
      }
      i = j;
      continue;
    }

    // `property ... endproperty` or `sequence ... endsequence` -> concurrent
    if (body[i].kind == TokenKind::kKwProperty || body[i].kind == TokenKind::kKwSequence) {
      const TokenKind end_k = (body[i].kind == TokenKind::kKwProperty) ? TokenKind::kKwEndproperty
                                                                       : TokenKind::kKwEndsequence;
      size_t j = i + 1u;
      while (j < body.size() && body[j].kind != end_k) {
        ++j;
      }
      if (j < body.size()) {
        ++j;
        if (j + 1u < body.size() && body[j].kind == TokenKind::kColon &&
            body[j + 1u].kind == TokenKind::kIdent) {
          j += 2u;
        }
      }
      for (size_t k = i; k < j && k < body.size(); ++k) {
        concurrent_out.push_back(body[k]);
      }
      i = j;
      continue;
    }

    // `initial` / `always*` / variable declarations -> concurrent
    if (body[i].kind == TokenKind::kKwInitial || body[i].kind == TokenKind::kKwAlways ||
        body[i].kind == TokenKind::kKwAlwaysFf || body[i].kind == TokenKind::kKwAlwaysComb ||
        body[i].kind == TokenKind::kKwAlwaysLatch) {
      size_t j = ScanOneStmtEnd(body, i + 1u);
      for (size_t k = i; k < j && k < body.size(); ++k) {
        concurrent_out.push_back(body[k]);
      }
      i = j;
      continue;
    }

    size_t j = ScanOneStmtEnd(body, i);
    for (size_t k = i; k < j && k < body.size(); ++k) {
      concurrent_out.push_back(body[k]);
    }
    i = (j > i) ? j : (i + 1u);
  }
}

// Injects an inferred `@(<clk>)` and/or enclosing `(<guard>) |-> (...)` into concurrent
// `assert/assume/cover property (...)` statements inside `body`.
std::vector<Token> WrapConcurrentAssertionsWithContext(
    const std::vector<Token>& body, const std::vector<Token>& inferred_clk,
    const std::vector<std::vector<Token>>& if_guards) {
  if (inferred_clk.empty() && if_guards.empty()) {
    return body;
  }
  std::vector<Token> out;
  out.reserve(body.size() + 32u);
  for (size_t i = 0; i < body.size();) {
    if ((body[i].kind == TokenKind::kKwAssert || body[i].kind == TokenKind::kKwAssume ||
         body[i].kind == TokenKind::kKwCover) &&
        i + 2u < body.size() && body[i + 1u].kind == TokenKind::kKwProperty &&
        body[i + 2u].kind == TokenKind::kLParen) {
      const size_t lp = i + 2u;
      const size_t rp = FindMatchingDelim(body, lp);
      if (rp < body.size()) {
        const SourceLoc loc = body[i].loc;
        out.push_back(body[i]);
        out.push_back(body[i + 1u]);
        out.push_back(body[lp]);  // `(`

        size_t prop_start = lp + 1u;
        // Check if property already starts with `@(...)`
        bool has_clk = (prop_start < rp && body[prop_start].kind == TokenKind::kAt);
        if (has_clk) {
          size_t clk_end = prop_start + 1u;
          if (clk_end < rp && body[clk_end].kind == TokenKind::kLParen) {
            clk_end = FindMatchingDelim(body, clk_end) + 1u;
          }
          for (size_t k = prop_start; k < clk_end && k < rp; ++k) {
            out.push_back(body[k]);
          }
          prop_start = clk_end;
        } else if (!inferred_clk.empty()) {
          for (const Token& ct : inferred_clk) {
            out.push_back(ct);
          }
        }

        // Preserve `disable iff (...)` before applying guard!
        if (prop_start + 2u < rp && body[prop_start].kind == TokenKind::kKwDisable &&
            body[prop_start + 1u].kind == TokenKind::kKwIff &&
            body[prop_start + 2u].kind == TokenKind::kLParen) {
          const size_t dis_end = FindMatchingDelim(body, prop_start + 2u) + 1u;
          for (size_t k = prop_start; k < dis_end && k < rp; ++k) {
            out.push_back(body[k]);
          }
          prop_start = dis_end;
        }

        if (!if_guards.empty()) {
          out.push_back(MakeTok(TokenKind::kLParen, "(", loc));
          for (size_t g = 0; g < if_guards.size(); ++g) {
            if (g > 0u) {
              out.push_back(MakeTok(TokenKind::kAmpAmp, "&&", loc));
            }
            out.push_back(MakeTok(TokenKind::kLParen, "(", loc));
            for (const Token& gt : if_guards[g]) {
              out.push_back(gt);
            }
            out.push_back(MakeTok(TokenKind::kRParen, ")", loc));
          }
          out.push_back(MakeTok(TokenKind::kRParen, ")", loc));
          if (body[i].kind == TokenKind::kKwCover) {
            out.push_back(MakeTok(TokenKind::kAmpAmp, "&&", loc));
          } else {
            out.push_back(MakeTok(TokenKind::kPipeArrow, "|->", loc));
          }
          out.push_back(MakeTok(TokenKind::kLParen, "(", loc));
          for (size_t k = prop_start; k < rp; ++k) {
            out.push_back(body[k]);
          }
          out.push_back(MakeTok(TokenKind::kRParen, ")", loc));
        } else {
          for (size_t k = prop_start; k < rp; ++k) {
            out.push_back(body[k]);
          }
        }
        out.push_back(body[rp]);  // `)`
        i = rp + 1u;
        continue;
      }
    }
    out.push_back(body[i++]);
  }
  return out;
}

}  // namespace

void NormalizeProceduralCheckers(std::vector<Token>& toks) {
  std::unordered_map<std::string, CheckerTemplate> checkers;
  for (size_t i = 0; i + 1u < toks.size(); ++i) {
    if (!IsIdentKw(toks[i], "checker") || toks[i + 1u].kind != TokenKind::kIdent) {
      continue;
    }
    CheckerTemplate tpl;
    tpl.name = toks[i + 1u].text;
    size_t j = i + 2u;
    if (j < toks.size() && toks[j].kind == TokenKind::kLParen) {
      const size_t rp = FindMatchingDelim(toks, j);
      if (rp < toks.size()) {
        for (const auto& ptoks : SplitArgList(toks, j, rp)) {
          if (ptoks.empty()) {
            continue;
          }
          size_t eq = ptoks.size();
          int pd = 0;
          int bd = 0;
          for (size_t k = 0; k < ptoks.size(); ++k) {
            if (ptoks[k].kind == TokenKind::kLParen) {
              ++pd;
            } else if (ptoks[k].kind == TokenKind::kRParen && pd > 0) {
              --pd;
            } else if (ptoks[k].kind == TokenKind::kLBracket) {
              ++bd;
            } else if (ptoks[k].kind == TokenKind::kRBracket && bd > 0) {
              --bd;
            } else if (ptoks[k].kind == TokenKind::kAssign && pd == 0 && bd == 0) {
              eq = k;
              break;
            }
          }
          if (eq == 0u) {
            continue;
          }
          tpl.port_names.push_back(ptoks[eq - 1u].text);
          std::vector<Token> def_toks;
          if (eq < ptoks.size()) {
            def_toks.assign(ptoks.begin() + static_cast<std::ptrdiff_t>(eq + 1u), ptoks.end());
          }
          tpl.port_defaults.push_back(std::move(def_toks));
        }
        j = rp + 1u;
      }
    }
    if (j >= toks.size() || toks[j].kind != TokenKind::kSemicolon) {
      continue;
    }
    const size_t body_start = j + 1u;
    size_t end_idx = body_start;
    int depth = 1;
    while (end_idx < toks.size() && depth > 0) {
      if (IsIdentKw(toks[end_idx], "checker")) {
        ++depth;
      } else if (IsIdentKw(toks[end_idx], "endchecker")) {
        --depth;
        if (depth == 0) {
          break;
        }
      }
      ++end_idx;
    }
    if (end_idx < toks.size()) {
      tpl.body.assign(toks.begin() + static_cast<std::ptrdiff_t>(body_start),
                      toks.begin() + static_cast<std::ptrdiff_t>(end_idx));
      checkers[tpl.name] = std::move(tpl);
      i = end_idx;
    }
  }
  if (checkers.empty()) {
    return;
  }

  std::vector<Token> out;
  out.reserve(toks.size() + 64u);
  std::vector<std::vector<Token>> hoisted_stack;

  // Helper to process a procedural statement subtree recursively.
  struct ProcRewriter {
    const std::unordered_map<std::string, CheckerTemplate>& checkers;
    std::vector<Token>& hoisted;
    std::vector<Token> inferred_clk;
    std::vector<std::vector<Token>> if_guards;
    std::vector<StaticForInfo> for_loops;
    uint32_t& unique_id;

    void RewriteRange(const std::vector<Token>& src, size_t start, size_t end,
                      std::vector<Token>& dst) {
      for (size_t i = start; i < end;) {
        // Track `for (...) body`
        if (src[i].kind == TokenKind::kKwFor && i + 1u < end &&
            src[i + 1u].kind == TokenKind::kLParen) {
          const size_t rp = FindMatchingDelim(src, i + 1u);
          if (rp < end) {
            const size_t body_end = std::min(end, ScanOneStmtEnd(src, rp + 1u));
            auto fi = TryParseStaticForHeader(src, i + 1u, rp);
            for (size_t k = i; k <= rp; ++k) {
              dst.push_back(src[k]);
            }
            if (fi.has_value()) {
              for_loops.push_back(*fi);
            }
            RewriteRange(src, rp + 1u, body_end, dst);
            if (fi.has_value()) {
              for_loops.pop_back();
            }
            i = body_end;
            continue;
          }
        }
        // Track `if (<cond>) then_stmt [else else_stmt]`
        if (src[i].kind == TokenKind::kKwIf && i + 1u < end &&
            src[i + 1u].kind == TokenKind::kLParen) {
          const size_t rp = FindMatchingDelim(src, i + 1u);
          if (rp < end) {
            const size_t then_end = std::min(end, ScanOneStmtEnd(src, rp + 1u));
            std::vector<Token> cond(src.begin() + static_cast<std::ptrdiff_t>(i + 2u),
                                    src.begin() + static_cast<std::ptrdiff_t>(rp));
            for (size_t k = i; k <= rp; ++k) {
              dst.push_back(src[k]);
            }
            if_guards.push_back(cond);
            RewriteRange(src, rp + 1u, then_end, dst);
            if_guards.pop_back();
            size_t next_i = then_end;
            if (next_i < end && src[next_i].kind == TokenKind::kKwElse) {
              dst.push_back(src[next_i]);
              const size_t else_end = std::min(end, ScanOneStmtEnd(src, next_i + 1u));
              std::vector<Token> neg_cond;
              neg_cond.push_back(MakeTok(TokenKind::kBang, "!", src[i].loc));
              neg_cond.push_back(MakeTok(TokenKind::kLParen, "(", src[i].loc));
              for (const Token& ct : cond) {
                neg_cond.push_back(ct);
              }
              neg_cond.push_back(MakeTok(TokenKind::kRParen, ")", src[i].loc));
              if_guards.push_back(std::move(neg_cond));
              RewriteRange(src, next_i + 1u, else_end, dst);
              if_guards.pop_back();
              next_i = else_end;
            }
            i = next_i;
            continue;
          }
        }

        // Detect procedural checker instantiation: `<checker_name> <inst_name> ( <args> );`
        if (src[i].kind == TokenKind::kIdent && i + 3u < end &&
            src[i + 1u].kind == TokenKind::kIdent && src[i + 2u].kind == TokenKind::kLParen) {
          const auto cit = checkers.find(src[i].text);
          if (cit != checkers.end()) {
            const size_t rp = FindMatchingDelim(src, i + 2u);
            if (rp + 1u < end && src[rp + 1u].kind == TokenKind::kSemicolon) {
              const CheckerTemplate& tpl = cit->second;
              const std::string& inst_name = src[i + 1u].text;
              const SourceLoc loc = src[i].loc;
              const auto raw_args = SplitArgList(src, i + 2u, rp);

              // Bind formal ports -> actual argument token lists.
              std::unordered_map<std::string, std::vector<Token>> port_subst;
              size_t pos_idx = 0;
              for (const auto& arg : raw_args) {
                if (arg.size() >= 4u && arg[0].kind == TokenKind::kDot &&
                    arg[1].kind == TokenKind::kIdent && arg[2].kind == TokenKind::kLParen &&
                    arg.back().kind == TokenKind::kRParen) {
                  port_subst[arg[1].text].assign(arg.begin() + 3, arg.end() - 1);
                } else {
                  if (pos_idx < tpl.port_names.size() && !arg.empty()) {
                    port_subst[tpl.port_names[pos_idx]] = arg;
                  }
                  ++pos_idx;
                }
              }
              for (size_t p = 0; p < tpl.port_names.size(); ++p) {
                if (!port_subst.contains(tpl.port_names[p]) && p < tpl.port_defaults.size() &&
                    !tpl.port_defaults[p].empty()) {
                  port_subst[tpl.port_names[p]] = tpl.port_defaults[p];
                }
              }

              std::vector<Token> conc_part;
              std::vector<Token> proc_part;
              PartitionCheckerBody(tpl.body, conc_part, proc_part);

              // Hoist concurrent / `rand` / `property` parts to module level!
              if (!conc_part.empty()) {
                auto emit_hoisted_instance =
                    [&](const std::string& gen_label,
                        const std::unordered_map<std::string, std::vector<Token>>& iter_subst) {
                      std::unordered_map<std::string, std::vector<Token>> full_subst;
                      for (const auto& [pname, pval] : port_subst) {
                        full_subst[pname] = SubstTokenIdents(pval, iter_subst);
                      }
                      std::vector<std::vector<Token>> guards_inst;
                      guards_inst.reserve(if_guards.size());
                      for (const auto& g : if_guards) {
                        guards_inst.push_back(SubstTokenIdents(g, iter_subst));
                      }
                      std::vector<Token> clk_inst = SubstTokenIdents(inferred_clk, iter_subst);
                      std::vector<Token> spec_body = SubstTokenIdents(conc_part, full_subst);
                      spec_body =
                          WrapConcurrentAssertionsWithContext(spec_body, clk_inst, guards_inst);

                      hoisted.push_back(MakeTok(TokenKind::kKwGenerate, "generate", loc));
                      hoisted.push_back(MakeTok(TokenKind::kKwIf, "if", loc));
                      hoisted.push_back(MakeTok(TokenKind::kLParen, "(", loc));
                      hoisted.push_back(MakeTok(TokenKind::kIntLiteral, "1", loc));
                      hoisted.push_back(MakeTok(TokenKind::kRParen, ")", loc));
                      hoisted.push_back(MakeTok(TokenKind::kKwBegin, "begin", loc));
                      hoisted.push_back(MakeTok(TokenKind::kColon, ":", loc));
                      hoisted.push_back(MakeTok(TokenKind::kIdent, gen_label, loc));
                      for (Token& st : spec_body) {
                        hoisted.push_back(std::move(st));
                      }
                      hoisted.push_back(MakeTok(TokenKind::kKwEnd, "end", loc));
                      hoisted.push_back(MakeTok(TokenKind::kKwEndgenerate, "endgenerate", loc));
                    };

                if (for_loops.empty()) {
                  const std::string lbl = inst_name;
                  emit_hoisted_instance(lbl, {});
                } else {
                  // Unroll static `for` loop safely (supporting positive and negative steps).
                  const StaticForInfo& fl = for_loops.back();
                  int64_t v = fl.start;
                  for (uint32_t iter = 0u; iter < 64u && (fl.step > 0 ? (v < fl.end_exclusive)
                                                                      : (v > fl.end_exclusive));
                       ++iter) {
                    std::unordered_map<std::string, std::vector<Token>> isub;
                    isub[fl.var_name] = {MakeTok(TokenKind::kIntLiteral, std::to_string(v), loc)};
                    const std::string lbl = fmt::format("{}_{}", inst_name, v);
                    emit_hoisted_instance(lbl, isub);
                    v = static_cast<int64_t>(static_cast<uint64_t>(v) +
                                             static_cast<uint64_t>(fl.step));
                  }
                }
                ++unique_id;
              }

              // Inline procedural immediate / deferred assertions right inside the loop!
              if (!proc_part.empty()) {
                std::vector<Token> inlined = SubstTokenIdents(proc_part, port_subst);
                dst.push_back(MakeTok(TokenKind::kKwBegin, "begin", loc));
                dst.push_back(MakeTok(TokenKind::kColon, ":", loc));
                dst.push_back(MakeTok(TokenKind::kIdent, inst_name, loc));
                for (Token& pt : inlined) {
                  dst.push_back(std::move(pt));
                }
                dst.push_back(MakeTok(TokenKind::kKwEnd, "end", loc));
              } else {
                dst.push_back(MakeTok(TokenKind::kSemicolon, ";", loc));
              }
              i = rp + 2u;
              continue;
            }
          }
        }

        dst.push_back(src[i++]);
      }
    }
  };

  uint32_t unique_id = 0;
  for (size_t i = 0; i < toks.size();) {
    const Token& t = toks[i];
    if (t.kind == TokenKind::kKwModule || t.kind == TokenKind::kKwProgram ||
        t.kind == TokenKind::kKwInterface || IsIdentKw(t, "macromodule")) {
      hoisted_stack.emplace_back();
      out.push_back(toks[i++]);
      continue;
    }
    if (t.kind == TokenKind::kKwEndmodule || t.kind == TokenKind::kKwEndprogram ||
        t.kind == TokenKind::kKwEndinterface) {
      if (!hoisted_stack.empty()) {
        for (Token& ht : hoisted_stack.back()) {
          out.push_back(std::move(ht));
        }
        hoisted_stack.pop_back();
      }
      out.push_back(toks[i++]);
      continue;
    }
    if (!hoisted_stack.empty() &&
        (t.kind == TokenKind::kKwInitial || t.kind == TokenKind::kKwAlways ||
         t.kind == TokenKind::kKwAlwaysFf || t.kind == TokenKind::kKwAlwaysComb ||
         t.kind == TokenKind::kKwAlwaysLatch)) {
      const size_t proc_end = ScanOneStmtEnd(toks, i + 1u);
      // Extract inferred clock `@(...)` right after `always` / `always_ff` if present.
      std::vector<Token> clk_toks;
      if (i + 2u < proc_end && toks[i + 1u].kind == TokenKind::kAt &&
          toks[i + 2u].kind == TokenKind::kLParen) {
        const size_t crp = FindMatchingDelim(toks, i + 2u);
        if (crp < proc_end) {
          clk_toks.assign(toks.begin() + static_cast<std::ptrdiff_t>(i + 1u),
                          toks.begin() + static_cast<std::ptrdiff_t>(crp + 1u));
        }
      }
      out.push_back(toks[i]);
      ProcRewriter rw{
          .checkers = checkers,
          .hoisted = hoisted_stack.back(),
          .inferred_clk = std::move(clk_toks),
          .if_guards = {},
          .for_loops = {},
          .unique_id = unique_id,
      };
      rw.RewriteRange(toks, i + 1u, proc_end, out);
      i = proc_end;
      continue;
    }
    out.push_back(toks[i++]);
  }
  toks = std::move(out);
}

}  // namespace svpp::frontend::detail::sva_tok
