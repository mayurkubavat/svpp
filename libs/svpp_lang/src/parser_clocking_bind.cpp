// =============================================================================
// parser_clocking_bind.cpp — IEEE 1800-2023 §14 Clocking, §23.11 Bind, §25 Modport
// =============================================================================
//
// Modular parser routines for:
//   - `modport` declarations (`input`, `output`, `inout`, `ref`, `clocking`)
//   - `clocking` & `default clocking` declarations/references (`#1step`, `#delay`,
//     dual-skew `inout #in #out`, hierarchical signal aliases `input s = dut.s;`)
//   - `bind target [: inst_list] checker_or_mod [#(params)] inst_name (ports);`
// =============================================================================

#include <fmt/format.h>

#include <string>
#include <utility>
#include <vector>

#include "parser_internal.hpp"

namespace svpp::lang::detail {

namespace {

/// Parses an optional clocking skew (`#1step`, `#0`, `#2`, `#2ns`, `posedge`, `negedge`, `edge`).
[[nodiscard]] std::string ParseOptionalSkewToken(const Token& peek_tok, auto&& match_fn,
                                                 auto&& advance_fn, auto&& check_fn) {
  std::string skew;
  if (match_fn(TokenKind::kKwPosedge) || match_fn(TokenKind::kKwNegedge) ||
      match_fn(TokenKind::kKwEdge)) {
    // Optional edge specifier before optional `#delay`.
  }
  (void)peek_tok;
  if (match_fn(TokenKind::kHash)) {
    if (check_fn(TokenKind::kLParen)) {
      advance_fn();
      std::string inner;
      int depth = 1;
      while (depth > 0 && !check_fn(TokenKind::kEof)) {
        const Token& tk = advance_fn();
        if (tk.Is(TokenKind::kLParen)) {
          ++depth;
        } else if (tk.Is(TokenKind::kRParen)) {
          --depth;
          if (depth == 0) {
            break;
          }
        }
        inner += tk.text;
      }
      skew = "#" + inner;
    } else if (!check_fn(TokenKind::kEof)) {
      skew = "#" + advance_fn().text;
    }
  }
  return skew;
}

}  // namespace

Status Parser::ParseModportDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // 'modport'
  do {
    ModportDecl mp;
    mp.loc = kw.loc;
    SVPP_ASSIGN_OR_RETURN(mp.name, ExpectIdent("modport name"));
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    PortDir sticky = PortDir::kInput;
    bool sticky_clocking = false;
    while (!AtEof() && !Check(TokenKind::kRParen)) {
      if (IsDirectionToken(Peek().kind)) {
        sticky = TokenToPortDir(Advance().kind);
        sticky_clocking = false;
      } else if (Match(TokenKind::kKwClocking)) {
        sticky = PortDir::kNone;
        sticky_clocking = true;
      } else if (Match(TokenKind::kKwImport) || Match(TokenKind::kKwExport)) {
        // Optional modport task/function import/export list (`import task foo();`).
        if (Check(TokenKind::kKwTask) || Check(TokenKind::kKwFunction)) {
          Advance();
          // Skip prototype up to `,` or `)` at paren depth 0.
          int depth = 0;
          while (!AtEof()) {
            if (Check(TokenKind::kLParen)) {
              ++depth;
            } else if (Check(TokenKind::kRParen)) {
              if (depth == 0) {
                break;
              }
              --depth;
            } else if (Check(TokenKind::kComma) && depth == 0) {
              break;
            }
            Advance();
          }
          if (!Match(TokenKind::kComma)) {
            break;
          }
          continue;
        }
      }
      SVPP_ASSIGN_OR_RETURN(std::string pname, ExpectIdent("modport signal"));
      // Optional modport expression port `.port_id(expr)`.
      if (Match(TokenKind::kLParen)) {
        int depth = 1;
        while (!AtEof() && depth > 0) {
          if (Check(TokenKind::kLParen)) {
            ++depth;
          } else if (Check(TokenKind::kRParen)) {
            --depth;
          }
          Advance();
        }
      }
      mp.ports.push_back(
          ModportPort{.dir = sticky, .is_clocking = sticky_clocking, .name = std::move(pname)});
      if (!Match(TokenKind::kComma)) {
        break;
      }
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
    items.push_back(ModuleItem{.node = std::move(mp), .loc = kw.loc});
  } while (Match(TokenKind::kComma));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
  return OkStatus();
}

Status Parser::ParseClockingDecl(std::vector<ModuleItem>& items) {
  const SourceLoc loc = Peek().loc;
  const bool is_default =
      Match(TokenKind::kKwDefault) || (CheckIdentKw("global") && (Advance(), true));
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwClocking, "'clocking'"));

  ClockingDecl cb;
  cb.loc = loc;
  cb.is_default = is_default;

  // Handle `default clocking cb_name;` or `default clocking bus.cb_name;` reference form!
  if (is_default && Check(TokenKind::kIdent) &&
      (Peek(1).Is(TokenKind::kSemicolon) || Peek(1).Is(TokenKind::kDot))) {
    cb.is_default_ref = true;
    std::string first = Advance().text;
    if (Match(TokenKind::kDot)) {
      cb.default_ref_scope = std::move(first);
      SVPP_ASSIGN_OR_RETURN(cb.name, ExpectIdent("default clocking block name"));
    } else {
      cb.name = std::move(first);
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
    items.push_back(ModuleItem{.node = std::move(cb), .loc = loc});
    return OkStatus();
  }

  if (Check(TokenKind::kIdent)) {
    cb.name = Advance().text;
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kAt, "'@'"));
  SVPP_ASSIGN_OR_RETURN(cb.event, ParseEventControl());
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  auto match_fn = [this](TokenKind k) { return Match(k); };
  auto advance_fn = [this]() -> const Token& { return Advance(); };
  auto check_fn = [this](TokenKind k) { return Check(k); };

  while (!AtEof() && !Check(TokenKind::kKwEndclocking)) {
    if (Match(TokenKind::kSemicolon)) {
      continue;
    }
    if (Match(TokenKind::kKwDefault)) {
      while (!AtEof() && !Check(TokenKind::kSemicolon)) {
        if (Match(TokenKind::kKwInput)) {
          std::string sk = ParseOptionalSkewToken(Peek(), match_fn, advance_fn, check_fn);
          if (!sk.empty()) {
            cb.default_input_skew = sk.starts_with('#') ? sk.substr(1) : sk;
          }
        } else if (Match(TokenKind::kKwOutput)) {
          std::string sk = ParseOptionalSkewToken(Peek(), match_fn, advance_fn, check_fn);
          if (!sk.empty()) {
            cb.default_output_skew = sk.starts_with('#') ? sk.substr(1) : sk;
          }
        } else {
          Advance();
        }
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      continue;
    }
    if (IsDirectionToken(Peek().kind)) {
      const PortDir dir = TokenToPortDir(Advance().kind);
      std::string skew = ParseOptionalSkewToken(Peek(), match_fn, advance_fn, check_fn);
      std::string out_skew;
      if (dir == PortDir::kInout && (Check(TokenKind::kHash) || Check(TokenKind::kKwPosedge) ||
                                     Check(TokenKind::kKwNegedge) || Check(TokenKind::kKwEdge))) {
        out_skew = ParseOptionalSkewToken(Peek(), match_fn, advance_fn, check_fn);
      }
      // Handle explicit `input #skew output #skew sig;` shorthand on a single line.
      if (dir == PortDir::kInput && Match(TokenKind::kKwOutput)) {
        out_skew = ParseOptionalSkewToken(Peek(), match_fn, advance_fn, check_fn);
        do {
          SVPP_ASSIGN_OR_RETURN(std::string sname, ExpectIdent("clocking signal"));
          ExprPtr alias_expr;
          if (Match(TokenKind::kAssign)) {
            SVPP_ASSIGN_OR_RETURN(alias_expr, ParseExpr());
          }
          cb.signals.push_back(ClockingSignalDecl{.dir = PortDir::kInout,
                                                  .skew_text = skew,
                                                  .out_skew_text = out_skew,
                                                  .name = std::move(sname),
                                                  .target_expr = std::move(alias_expr)});
        } while (Match(TokenKind::kComma));
        SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
        continue;
      }
      do {
        SVPP_ASSIGN_OR_RETURN(std::string sname, ExpectIdent("clocking signal"));
        ExprPtr alias_expr;
        if (Match(TokenKind::kAssign)) {
          SVPP_ASSIGN_OR_RETURN(alias_expr, ParseExpr());
        }
        cb.signals.push_back(ClockingSignalDecl{.dir = dir,
                                                .skew_text = skew,
                                                .out_skew_text = out_skew,
                                                .name = std::move(sname),
                                                .target_expr = std::move(alias_expr)});
      } while (Match(TokenKind::kComma));
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));
      continue;
    }
    Advance();
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kKwEndclocking, "'endclocking'"));
  ConsumeOptionalEndLabel();
  items.push_back(ModuleItem{.node = std::move(cb), .loc = loc});
  return OkStatus();
}

bool Parser::LooksLikeBindDecl() const noexcept {
  if (!Check(TokenKind::kIdent) || Peek().text != "bind") {
    return false;
  }
  // Must be followed by a target identifier (`bind dut_mod ...` or `bind top.u_dut ...`).
  return Peek(1).Is(TokenKind::kIdent);
}

Status Parser::ParseBindDecl(std::vector<ModuleItem>& items) {
  const Token kw = Advance();  // contextual keyword 'bind'
  BindDecl bd;
  bd.loc = kw.loc;

  // 1. Parse target scope or hierarchical instance path (`dut` or `top.u_sub.u_dut` or `top.u[0]`).
  SVPP_ASSIGN_OR_RETURN(std::string target, ExpectIdent("bind target module or instance"));
  while (true) {
    if (Match(TokenKind::kLBracket)) {
      target += '[';
      while (!AtEof() && !Check(TokenKind::kRBracket)) {
        target += Advance().text;
      }
      SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']'"));
      target += ']';
    } else if (Match(TokenKind::kDot)) {
      SVPP_ASSIGN_OR_RETURN(std::string seg, ExpectIdent("hierarchical bind target segment"));
      target += '.';
      target += seg;
    } else {
      break;
    }
  }
  bd.target_scope = std::move(target);

  // 2. Optional `: instance_name [, instance_name ...]` filter for module-type targets.
  if (Match(TokenKind::kColon)) {
    do {
      SVPP_ASSIGN_OR_RETURN(std::string iname, ExpectIdent("bind target instance name"));
      while (Match(TokenKind::kDot)) {
        SVPP_ASSIGN_OR_RETURN(std::string seg, ExpectIdent("bind target instance segment"));
        iname += '.';
        iname += seg;
      }
      bd.target_instances.push_back(std::move(iname));
    } while (Match(TokenKind::kComma));
  }

  // 3. Parse bound module/checker/interface instantiation (`mod_type [#(params)] inst (ports);`).
  const SourceLoc inst_loc = Peek().loc;
  SVPP_ASSIGN_OR_RETURN(std::string mod_type, ExpectIdent("bound module/checker type"));

  std::vector<NamedConn> param_overrides;
  if (Match(TokenKind::kHash)) {
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
    if (!Check(TokenKind::kRParen)) {
      SVPP_RETURN_IF_ERROR(ParseConnList(param_overrides));
    }
    SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  }

  ModuleInstDecl inst;
  inst.module_type = std::move(mod_type);
  inst.loc = inst_loc;
  SVPP_ASSIGN_OR_RETURN(inst.inst_name, ExpectIdent("bound instance name"));
  if (Check(TokenKind::kLBracket)) {
    SVPP_ASSIGN_OR_RETURN(RangeDim r, ParseSingleDim());
    inst.array_range = std::move(r);
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kLParen, "'('"));
  if (!Check(TokenKind::kRParen)) {
    SVPP_RETURN_IF_ERROR(ParseConnList(inst.port_conns));
  }
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kRParen, "')'"));
  inst.param_overrides = std::move(param_overrides);
  SVPP_RETURN_IF_ERROR(Expect(TokenKind::kSemicolon, "';'"));

  bd.inst = std::move(inst);
  items.push_back(ModuleItem{.node = std::move(bd), .loc = kw.loc});
  return OkStatus();
}

}  // namespace svpp::lang::detail
