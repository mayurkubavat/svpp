/**
 * @file lower_expr.cpp
 * @brief Core SystemVerilog expression AST-to-IR lowering dispatcher (`Lowerer::LowerExpr`).
 */
#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_set>

#include "lower_internal.hpp"
#include "lower_pattern.hpp"

namespace svpp::frontend::detail {

Result<ir::IrExprPtr> Lowerer::LowerExpr(const lang::Expr& expr, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb,
                                         const lang::ResolvedType* struct_hint,
                                         const std::string& pkg_ctx) {
  auto lookup_class_param = [&](ClassId cid, const std::string& name,
                                SourceLoc loc) -> ir::IrExprPtr {
    if (auto param = ClassParameter(cid, name, loc)) {
      return param;
    }
    for (size_t depth = 0; cid.IsValid() && depth < class_param_envs_.size(); ++depth) {
      const ClassParamEnv& env = class_param_envs_[cid.Index()];
      if (const auto rit = env.real_params.find(name); rit != env.real_params.end()) {
        return std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromU64(
                                                 64u, std::bit_cast<uint64_t>(rit->second), false),
                                             .is_real = true},
                       .loc = loc});
      }
      if (const auto ait = env.array_params.find(name); ait != env.array_params.end()) {
        return LowerClassConstArrayToCollection(ait->second, loc);
      }
      const ir::SimClassDef& cls = design_.classes[cid.Index()];
      if (cls.field_index.contains(name) || cls.static_fields.contains(name)) {
        break;
      }
      cid = cls.base_class;
    }
    return nullptr;
  };
  return std::visit(
      [&](const auto& node) -> Result<ir::IrExprPtr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, lang::IntLiteralExpr>) {
          // Preserve unbased unsized fill literals (`'0`, `'1`, `'x`, `'z`).
          if (node.raw == "'0" || node.raw == "'1" || node.raw == "'x" || node.raw == "'X" ||
              node.raw == "'z" || node.raw == "'Z") {
            Bit4 fb4 = Bit4::kZero;
            if (node.raw[1] == '1')
              fb4 = Bit4::kOne;
            else if (node.raw[1] == 'x' || node.raw[1] == 'X')
              fb4 = Bit4::kX;
            else if (node.raw[1] == 'z' || node.raw[1] == 'Z')
              fb4 = Bit4::kZ;
            Logic4 v(1, false);
            v.SetBit(0, fb4);
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::ConstExpr{.value = std::move(v), .is_unsized_fill = true, .fill_bit = fb4},
                .loc = expr.loc,
            });
          }
          auto parsed = Logic4::ParseSvLiteral(node.raw);
          if (!parsed.has_value()) {
            return std::unexpected(
                Error::Make(ErrorCode::kCompile,
                            fmt::format("invalid SV integer literal '{}'", node.raw), expr.loc));
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = std::move(*parsed)},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::RealLiteralExpr>) {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::ConstExpr{
                      .value = Logic4::FromU64(64, std::bit_cast<uint64_t>(node.value), false),
                      .is_real = true,
                  },
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::StringLiteralExpr>) {
          return LowerStringLiteralExpr(node, sidx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::TimeLiteralExpr>) {
          const ParsedTimeLiteral tl = EvalTimeLiteral(node.raw, sidx);
          const uint64_t bits = tl.is_real ? std::bit_cast<uint64_t>(tl.real_units) : tl.int_units;
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::ConstExpr{.value = Logic4::FromU64(64, bits, false), .is_real = tl.is_real},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::ThisExpr>) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::NullExpr>) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::NullIrExpr{}, .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::DollarExpr>) {
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::DollarIrExpr{}, .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::IdentExpr>) {
          if (node.name == "$time") {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kTime}, .loc = expr.loc});
          }
          if (node.name == "$realtime") {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kRealtime}, .loc = expr.loc});
          }
          if (node.name == "$stime") {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kStime}, .loc = expr.loc});
          }
          if (node.name == "$random") {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kRandom}, .loc = expr.loc});
          }
          if (node.name == "$urandom") {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kUrandom}, .loc = expr.loc});
          }
          // Class-scoped static field or class parameter (`Class#(T)::field`, `Class::param`).
          if (!node.scope_chain.empty() || !node.package_scope.empty()) {
            SVPP_RETURN_IF_ERROR(CheckClassScope(node, sidx, expr.loc));
            if (auto se = TryLowerScopedStaticExpr(node, sidx, expr.loc); se.has_value()) {
              if (const auto cid = ResolveScopedClassTarget(node, sidx, expr.loc); cid.has_value())
                SVPP_RETURN_IF_ERROR(
                    CheckFieldAccess(design_.classes[cid->Index()], node.name, expr.loc));
              if (*se != nullptr && std::holds_alternative<ir::SignalReadExpr>((*se)->node))
                MarkNonLocalRef();
              return std::move(*se);
            }
          }
          // Local `localparam`s, variables, arguments, and static locals in function/task/block.
          if (fb != nullptr && node.package_scope.empty() && node.scope_chain.empty()) {
            if (const auto pit = fb->local_val_params.find(node.name);
                pit != fb->local_val_params.end())
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::ConstExpr{.value = pit->second}, .loc = expr.loc});
            if (const auto rit = fb->local_real_params.find(node.name);
                rit != fb->local_real_params.end())
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ConstExpr{.value = Logic4::FromU64(
                                            64u, std::bit_cast<uint64_t>(rit->second), false),
                                        .is_real = true},
                  .loc = expr.loc});
            if (const auto sit = fb->local_str_params.find(node.name);
                sit != fb->local_str_params.end())
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::StringConstExpr{.value = sit->second}, .loc = expr.loc});
            if (const auto ait = fb->local_array_params.find(node.name);
                ait != fb->local_array_params.end())
              return LowerClassConstArrayToCollection(ait->second, expr.loc);
            if (const auto lit = fb->slot_by_name.find(node.name); lit != fb->slot_by_name.end()) {
              const ir::LocalSlotMeta& meta = (*fb->slots)[lit->second];
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::LocalReadExpr{.slot = lit->second,
                                            .width = meta.width,
                                            .is_signed = meta.is_signed,
                                            .four_state = meta.four_state},
                  .loc = expr.loc,
              });
            }
            if (const auto stit = fb->static_signals.find(node.name);
                stit != fb->static_signals.end()) {
              MarkNonLocalRef();
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SignalReadExpr{.signal = stit->second},
                  .loc = expr.loc,
              });
            }
            if (const auto sait = fb->static_arrays.find(node.name);
                sait != fb->static_arrays.end()) {
              MarkNonLocalRef();
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ArrayReadExpr{.array = sait->second, .indices = {}},
                  .loc = expr.loc,
              });
            }
          }
          if (auto le = TryLowerLocalImportIdent(node, sidx, fb, pkg_ctx, expr.loc)) {
            return le;
          }
          // IEEE 1800-2023 §8.14 / §23.9: Bare field, static field, or class value/string
          // parameter read inside a class method MUST shadow enclosing interface/module/package
          // declarations (while method locals/args above still shadow class properties).
          if (current_class_.IsValid() && node.package_scope.empty() && node.scope_chain.empty()) {
            if (auto param = lookup_class_param(current_class_, node.name, expr.loc)) {
              return param;
            }
            const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
            if (const auto sfit = cdef.static_fields.find(node.name);
                sfit != cdef.static_fields.end()) {
              SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, node.name, expr.loc));
              MarkNonLocalRef();
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SignalReadExpr{.signal = sfit->second},
                  .loc = expr.loc,
              });
            }
            if (cdef.field_index.contains(node.name)) {
              SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, node.name, expr.loc));
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node =
                      ir::ObjFieldReadIrExpr{.obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                                 .node = ir::ThisIrExpr{}, .loc = expr.loc}),
                                             .field_name = node.name,
                                             .preponed_sample = false},
                  .loc = expr.loc,
              });
            }
            if (auto bare_m = TryLowerBareClassMethodIdent(node.name, fb, expr.loc)) {
              return std::move(*bare_m);
            }
            if (auto enc_param =
                    LookupEnclosingClassParamExpr(current_class_, node.name, expr.loc)) {
              return enc_param;
            }
            if (const auto enc_sf = LookupEnclosingStaticField(current_class_, node.name);
                enc_sf.has_value()) {
              SVPP_RETURN_IF_ERROR(
                  CheckFieldAccess(design_.classes[enc_sf->first.Index()], node.name, expr.loc));
              MarkNonLocalRef();
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SignalReadExpr{.signal = enc_sf->second},
                  .loc = expr.loc,
              });
            }
          }
          if (sidx.has_value() && node.package_scope.empty()) {
            const ScopeContext& ctx = scopes_[*sidx];
            // `inout` aliased port -> read directly from parent physical net(s)!
            if (const auto ait = ctx.inout_aliases.find(node.name);
                ait != ctx.inout_aliases.end()) {
              return BuildInoutReadExpr(ait->second, expr.loc);
            }
            if (const auto sig = LookupScopeSignal(*sidx, node.name); sig.has_value()) {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SignalReadExpr{.signal = *sig},
                  .loc = expr.loc,
              });
            }
            // Whole unpacked array handle (e.g., DPI-C open array actual `c_func(arr)`).
            if (const auto arr_id = LookupScopeArray(*sidx, node.name); arr_id.has_value()) {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ArrayReadExpr{.array = *arr_id, .indices = {}},
                  .loc = expr.loc,
              });
            }
            // Interface instance handle (`vif = u_if;` or `new(u_if)`), including generate-scoped
            // interface instances (`gen_blk[0].u_if`).
            std::optional<size_t> child_scope_idx;
            if (active_gen_ctx_ != nullptr && !active_gen_ctx_->prefix.empty()) {
              std::string_view pfx = active_gen_ctx_->prefix;
              while (!pfx.empty()) {
                std::string qualified;
                qualified.reserve(pfx.size() + 1u + node.name.size());
                qualified.append(pfx);
                qualified.push_back('.');
                qualified.append(node.name);
                if (const auto cit = ctx.child_scopes.find(qualified);
                    cit != ctx.child_scopes.end()) {
                  child_scope_idx = cit->second;
                  break;
                }
                const size_t dot = pfx.rfind('.');
                if (dot == std::string_view::npos) {
                  break;
                }
                pfx = pfx.substr(0, dot);
              }
            }
            if (!child_scope_idx.has_value()) {
              if (const auto cit = ctx.child_scopes.find(node.name);
                  cit != ctx.child_scopes.end()) {
                child_scope_idx = cit->second;
              }
            }
            if (child_scope_idx.has_value()) {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node =
                      ir::ScopeHandleIrExpr{.interface_scope = scopes_[*child_scope_idx].scope_id},
                  .loc = expr.loc,
              });
            }
            if (const lang::ConstValue* pv = LookupScopeParam(*sidx, node.name); pv != nullptr) {
              if (const auto* lv = std::get_if<Logic4>(pv)) {
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = expr.loc});
              }
              if (const auto* sv = std::get_if<std::string>(pv)) {
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = expr.loc});
              }
              if (const auto* rv = std::get_if<double>(pv)) {
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::FromU64(
                                                         64, std::bit_cast<uint64_t>(*rv), false),
                                                     .is_real = true},
                               .loc = expr.loc});
              }
            }
            if (const auto* ev = ctx.elab->FindEnumConstant(node.name); ev != nullptr) {
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::ConstExpr{.value = *ev}, .loc = expr.loc});
            }
            if (node.scope_chain.empty()) {
              if (auto mod_ca = LookupModuleScopeConstArrayParam(*sidx, node.name);
                  mod_ca.has_value()) {
                return LowerClassConstArrayToCollection(*mod_ca, expr.loc);
              }
            }
          }
          // Package-scoped or imported parameter/enum lookup (e.g. `ibex_pkg::IbexMuBiOff`,
          // `UVM_LOW`).
          if (auto pkg_c = TryLowerPackageConstIdent(node, sidx, pkg_ctx, expr.loc);
              pkg_c != nullptr) {
            return pkg_c;
          }
          // Compilation-unit (`$unit`) enum literal lookup (IEEE 1800-2023 §3.12.1).
          if (node.package_scope.empty() && node.scope_chain.empty()) {
            if (const auto ueit = elab_.unit_enums.find(node.name);
                ueit != elab_.unit_enums.end()) {
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::ConstExpr{.value = ueit->second}, .loc = expr.loc});
            }
          }
          // Package-scoped or imported enum literal lookup (e.g. `FULL_ON`, `UVM_LOW`).
          {
            auto search_pkg_enums = [&](const std::string& pname) -> ir::IrExprPtr {
              const auto pit = elab_.packages.find(pname);
              if (pit == elab_.packages.end()) {
                return nullptr;
              }
              for (const lang::ModuleItem& pitem : pit->second->items) {
                if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
                    td != nullptr && td->type.kind == lang::BaseTypeKind::kEnum) {
                  int64_t next_val = 0;
                  for (const auto& em : td->type.enum_members) {
                    int64_t cur_val = next_val;
                    if (em.value != nullptr) {
                      if (auto ev = EvalStaticI64(*em.value, sidx.value_or(scopes_.size()));
                          ev.has_value()) {
                        cur_val = *ev;
                      }
                    }
                    if (em.name == node.name) {
                      return std::make_unique<ir::IrExpr>(ir::IrExpr{
                          .node = ir::ConstExpr{.value = Logic4::FromI64(32u, cur_val, true)},
                          .loc = expr.loc,
                      });
                    }
                    next_val = cur_val + 1;
                  }
                }
              }
              return nullptr;
            };
            if (!node.package_scope.empty()) {
              if (auto found = search_pkg_enums(node.package_scope); found != nullptr) {
                return found;
              }
            } else {
              const std::string eff_pkg =
                  !pkg_ctx.empty() ? pkg_ctx
                                   : (!current_pkg_ctx_.empty()
                                          ? current_pkg_ctx_
                                          : ((current_class_.IsValid() &&
                                              current_class_.Index() < class_pkg_by_id_.size())
                                                 ? class_pkg_by_id_[current_class_.Index()]
                                                 : std::string{}));
              if (!eff_pkg.empty()) {
                if (auto found = search_pkg_enums(eff_pkg); found != nullptr) {
                  return found;
                }
                if (const auto iit = pkg_imports_by_pkg_.find(eff_pkg);
                    iit != pkg_imports_by_pkg_.end()) {
                  for (const lang::ImportDecl* imp : iit->second.imports) {
                    if (imp->symbol_name == "*" || imp->symbol_name == node.name) {
                      if (auto found = search_pkg_enums(imp->package_name); found != nullptr) {
                        return found;
                      }
                    }
                  }
                }
              }
              for (const lang::ImportDecl& imp : elab_.unit_imports) {
                if (imp.symbol_name == "*" || imp.symbol_name == node.name) {
                  if (auto found = search_pkg_enums(imp.package_name); found != nullptr) {
                    return found;
                  }
                }
              }
            }
          }
          if (const auto pv = LookupProcessStateEnum(node); pv.has_value()) {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = Logic4::FromI64(32, *pv, true)},
                .loc = expr.loc,
            });
          }
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             fmt::format("unknown identifier '{}'", node.name),
                                             expr.loc)
                                     .WithSuggestions(SuggestIdentifier(node.name, sidx, fb)));
        } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
          // §7.12 `item.index` inside `with (expr)` array method clause!
          if (node.member == "index" && fb != nullptr && !fb->array_with_index_slots.empty()) {
            if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
                bid != nullptr && bid->package_scope.empty() && bid->scope_chain.empty()) {
              if (const auto iit = fb->array_with_index_slots.find(bid->name);
                  iit != fb->array_with_index_slots.end()) {
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::LocalReadExpr{.slot = iit->second,
                                              .width = 32,
                                              .is_signed = true,
                                              .four_state = false},
                    .loc = expr.loc,
                });
              }
            }
          }
          // Bare §7.12 array locator/reduction method (`arr.min`, `arr.sum`, `arr.unique`).
          if (auto bare_am = TryLowerBareArrayMethodExpr(node, sidx, fb, pkg_ctx, expr.loc);
              bare_am.has_value()) {
            return std::move(*bare_am);
          }
          // Constant unpacked-struct/aggregate parameter member read (`cfg.address`,
          // `my_cfg.limit`).
          if (auto agg_e = TryLowerAggregateParamMember(expr, sidx, fb, expr.loc);
              agg_e != nullptr) {
            return agg_e;
          }
          // Packed/unpacked struct / union member read (`p1.s8`, `o2.inner.tag`, `s.attr[i][j].x`).
          if (auto chain = TryResolveStructMemberChain(expr, sidx, fb); chain.has_value()) {
            return LowerStructMemberChainRead(std::move(*chain), sidx, fb, pkg_ctx, expr.loc);
          }
          // Sequence `.triggered` endpoint (IEEE 1800-2023 §16.9.11 / §9.4.2.4) or named event
          // `.triggered`!
          if (node.member == "triggered") {
            if (sidx.has_value()) {
              SVPP_ASSIGN_OR_RETURN(const auto seq_mon, LowerSequenceEvent(*node.base, *sidx, fb));
              if (seq_mon.has_value()) {
                ir::SysFuncIrExpr sf;
                sf.kind = ir::SysFuncKind::kSeqTriggered;
                sf.args.push_back(MakeConstU32(*seq_mon, expr.loc));
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = std::move(sf), .loc = expr.loc});
              }
            }
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                                  LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = std::make_unique<ir::HvlMethodCallIrExpr>(
                    ir::HvlMethodCallIrExpr{.receiver = std::move(recv),
                                            .method = "triggered",
                                            .args = {},
                                            .arg_lvals = {}}),
                .loc = expr.loc,
            });
          }
          // Clocking reads (`cb.sig`, `bus.cb.sig`, `vif.cb.sig`, `ifs[i].cb.sig`),
          // interface-array signal reads (`ifs[i].sig`), and modport validation.
          if (auto cb_or_arr = TryLowerClockingOrArrayExpr(expr, sidx, fb, pkg_ctx);
              cb_or_arr.has_value()) {
            return std::move(*cb_or_arr);
          }
          // Hierarchical signal/param/array read (downward, upward §23.8, `$root`, generate `[i]`).
          if (auto xmr = TryLowerHierarchicalXmrExpr(node, sidx, fb, expr.loc); xmr.has_value()) {
            return std::move(*xmr);
          }
          // OOP object field / virtual interface signal read (`this.x`, `obj.x`, `vif.data`).
          if (current_class_.IsValid()) {
            if (const auto* mid = std::get_if<lang::IdentExpr>(&node.base->node);
                mid != nullptr && mid->scope_chain.empty() && mid->package_scope.empty()) {
              const std::string key = mid->name + "." + node.member;
              ClassId walk = current_class_;
              for (uint32_t g = 0; g < 32u && walk.IsValid(); ++g) {
                const ir::SimClassDef& wc = design_.classes[walk.Index()];
                if (const auto sfit = wc.static_fields.find(key); sfit != wc.static_fields.end()) {
                  MarkNonLocalRef();
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::SignalReadExpr{.signal = sfit->second}, .loc = expr.loc});
                }
                walk = wc.base_class;
              }
            }
          }
          if (const ir::SimClassDef* cdef = ResolveExprClassDef(*node.base, sidx, fb);
              cdef != nullptr) {
            SVPP_RETURN_IF_ERROR(CheckFieldAccess(*cdef, node.member, expr.loc));
            if (auto param = lookup_class_param(cdef->id, node.member, expr.loc)) {
              return param;
            }
            // IEEE 1800-2023 §8.9: Static property read via an object handle (`obj.static_prop`).
            if (const auto sfit = cdef->static_fields.find(node.member);
                sfit != cdef->static_fields.end()) {
              MarkNonLocalRef();
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::SignalReadExpr{.signal = sfit->second}, .loc = expr.loc});
            }
            if (!cdef->field_index.contains(node.member)) {
              const std::vector<lang::ExprPtr> no_args;
              const std::vector<std::string> no_names;
              SVPP_ASSIGN_OR_RETURN(const std::optional<uint32_t> static_id,
                                    TryResolveStaticMethodOnHandle(node, sidx, fb, expr.loc));
              if (static_id.has_value()) {
                ir::FuncCallIrExpr fc{.subprogram_id = *static_id};
                SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*static_id, no_args, no_names, sidx, fb,
                                                          pkg_ctx, expr.loc, fc.args,
                                                          fc.arg_lvals));
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = std::move(fc), .loc = expr.loc});
              }
              if (const auto nv_id = ResolveStaticMethodTarget(*cdef, node.member); nv_id) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr obj_e,
                                      LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
                ir::HvlMethodCallIrExpr mc{.receiver = std::move(obj_e),
                                           .method = node.member,
                                           .static_subprogram_id = *nv_id};
                SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(*nv_id, no_args, no_names, sidx, fb,
                                                          pkg_ctx, expr.loc, mc.args, mc.arg_lvals,
                                                          &mc.default_arg_mask));
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = std::make_unique<ir::HvlMethodCallIrExpr>(std::move(mc)),
                               .loc = expr.loc});
              }
            }
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr obj_e,
                                LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(obj_e),
                                             .field_name = node.member,
                                             .preponed_sample = false},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
          return LowerExprIndex(expr, node, sidx, fb, pkg_ctx);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          return LowerPackedSliceExpr(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          // Lower `'{...}` / `T'{...}` packed struct assignment pattern to a bit-exact
          // `ConcatIrExpr`!
          const lang::ResolvedType* target_rt = struct_hint;
          lang::ResolvedType resolved_pat_rt;
          if ((target_rt == nullptr ||
               (target_rt->struct_fields.empty() &&
                (!target_rt->is_packed || target_rt->packed_dims.empty()))) &&
              !node.target_type.empty()) {
            lang::DataType pdt;
            pdt.kind = lang::BaseTypeKind::kNamed;
            pdt.type_name = node.target_type;
            pdt.package_name = node.package_scope;
            resolved_pat_rt = ResolveDataTypeFull(pdt, sidx);
            if (!resolved_pat_rt.struct_fields.empty() || !resolved_pat_rt.unpacked_dims.empty() ||
                (resolved_pat_rt.is_packed && !resolved_pat_rt.packed_dims.empty())) {
              target_rt = &resolved_pat_rt;
            }
          }
          const bool is_agg_pattern_target =
              target_rt != nullptr && target_rt->unpacked_dims.empty() &&
              (!target_rt->struct_fields.empty() ||
               (target_rt->is_packed && !target_rt->packed_dims.empty()));
          if (!is_agg_pattern_target) {
            // Queue, dynamic array, or unpacked struct assignment pattern (`'{}`, `'{a, b}`).
            ir::CollectionLitIrExpr clit;
            clit.kind = ir::HvlKind::kQueue;
            clit.elem_width =
                (target_rt != nullptr && target_rt->width > 0u) ? target_rt->width : 64u;
            clit.elem_signed = (target_rt != nullptr) ? target_rt->is_signed : false;
            clit.elem_is_string =
                (target_rt != nullptr && target_rt->kind == lang::BaseTypeKind::kString);
            if (target_rt != nullptr) {
              const ir::HvlKind leaf_hk = ClassifyHvlKind(*target_rt, {}, sidx);
              clit.elem_is_handle = IsGcTracedHvlKind(leaf_hk) && leaf_hk != ir::HvlKind::kString;
              if (!target_rt->struct_fields.empty()) {
                CollectEmbeddedStructHandles(target_rt->struct_fields, 0u,
                                             clit.elem_handle_offsets, clit.elem_handle_kinds);
              }
            }
            lang::ResolvedType elem_hint_storage;
            const lang::ResolvedType* item_hint = nullptr;
            if (target_rt != nullptr &&
                (!target_rt->struct_fields.empty() ||
                 (target_rt->is_packed && !target_rt->packed_dims.empty()))) {
              elem_hint_storage = *target_rt;
              if (!elem_hint_storage.unpacked_dims.empty()) {
                elem_hint_storage.unpacked_dims.erase(elem_hint_storage.unpacked_dims.begin());
              }
              item_hint = &elem_hint_storage;
            }
            for (const lang::PatternItem& it : node.items) {
              if (it.value != nullptr) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ev,
                                      LowerExpr(*it.value, sidx, fb, item_hint, pkg_ctx));
                clit.elems.push_back(std::move(ev));
              }
            }
            return std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = std::make_unique<ir::CollectionLitIrExpr>(std::move(clit)),
                           .loc = expr.loc});
          }
          return LowerStructAssignPattern(node, *target_rt, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
          ir::ConcatIrExpr cat;
          for (const lang::ExprPtr& el : node.elements) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*el, sidx, fb, nullptr, pkg_ctx));
            cat.parts.push_back(std::move(ie));
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
          ir::ReplicateIrExpr rep;
          if (auto cnt = EvalStaticI64(*node.count, sidx.value_or(scopes_.size()));
              cnt.has_value()) {
            constexpr int64_t kMaxRepCount = 16'777'216;
            if (*cnt < 0 || *cnt > kMaxRepCount) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration,
                  fmt::format("replication multiplier {} is negative or exceeds limit {}", *cnt,
                              kMaxRepCount),
                  expr.loc));
            }
            rep.count = static_cast<uint32_t>(*cnt);
          } else {
            // IEEE 1800-2023 §6.16.1: string replication allows non-constant multiplier `{m{"-"}}`.
            SVPP_ASSIGN_OR_RETURN(rep.dyn_count,
                                  LowerExpr(*node.count, sidx, fb, nullptr, pkg_ctx));
            rep.count = 0;
          }
          for (const lang::ExprPtr& el : node.elements) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*el, sidx, fb, nullptr, pkg_ctx));
            rep.parts.push_back(std::move(ie));
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(rep), .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::AssignExpr>) {
          return LowerAssignmentExpr(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr op,
                                LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx));
          std::unique_ptr<ir::IrLvalue> incdec_lv;
          if (node.op == lang::UnaryOp::kPostInc || node.op == lang::UnaryOp::kPreInc ||
              node.op == lang::UnaryOp::kPostDec || node.op == lang::UnaryOp::kPreDec) {
            SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*node.operand, fb, node.operand->loc));
            SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*node.operand, sidx, fb));
            SVPP_RETURN_IF_ERROR(CheckProceduralTarget(lv, node.operand->loc));
            SVPP_RETURN_IF_ERROR(CheckEnumAssignment(lv, expr, true, sidx, fb));
            incdec_lv = std::make_unique<ir::IrLvalue>(std::move(lv));
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::UnaryIrExpr{.op = ConvertUnaryOp(node.op),
                                      .operand = std::move(op),
                                      .incdec_lval = std::move(incdec_lv)},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
          const auto op = ConvertBinaryOp(node.op);
          if (op == ir::IrBinaryOp::kEq || op == ir::IrBinaryOp::kNeq ||
              op == ir::IrBinaryOp::kCaseEq || op == ir::IrBinaryOp::kCaseNeq) {
            if (auto pair = TryLowerArrayPair(*node.lhs, *node.rhs, false, sidx, fb, pkg_ctx)) {
              SVPP_ASSIGN_OR_RETURN(auto arrays, std::move(*pair));
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node =
                      ir::BinaryIrExpr{
                          .op = op, .lhs = std::move(arrays.left), .rhs = std::move(arrays.right)},
                  .loc = expr.loc});
            }
          }
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr l, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr r, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::BinaryIrExpr{
                      .op = ConvertBinaryOp(node.op), .lhs = std::move(l), .rhs = std::move(r)},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr c, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr t,
                                LowerExpr(*node.then_expr, sidx, fb, struct_hint, pkg_ctx));
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr e,
                                LowerExpr(*node.else_expr, sidx, fb, struct_hint, pkg_ctx));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node =
                  ir::TernaryIrExpr{
                      .cond = std::move(c), .then_expr = std::move(t), .else_expr = std::move(e)},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
          return LowerCastExprExt(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::TaggedExpr>) {
          return LowerTaggedExpr(node, struct_hint, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::MatchesExpr>) {
          return LowerMatchesExpr(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::StreamExpr>) {
          return LowerStreamExpr(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::InsideExpr>) {
          return LowerInsideExpr(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
          return LowerExprCall(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::NewExpr>) {
          return std::unexpected(Error::Make(
              ErrorCode::kCompile,
              "'new(...)' is only legal on the RHS of a variable declaration or blocking "
              "assignment (IEEE 1800-2023 §8.7 / Annex A.2.4, A.6.2); assign to a typed local "
              "variable first",
              expr.loc));
        } else {
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::ConstExpr{.value = Logic4::Zero(32)},
              .loc = expr.loc,
          });
        }
      },
      expr.node);
}

uint32_t Lowerer::InferAstExprWidth(const lang::Expr& e, size_t sidx,
                                    const LocalFrameBuilder* fb) const {
  if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
    if (sidx < scopes_.size()) {
      if (const auto sig = LookupScopeSignal(sidx, id->name); sig.has_value()) {
        return design_.signals[sig->Index()].width;
      }
      if (const auto ait = scopes_[sidx].inout_aliases.find(id->name);
          ait != scopes_[sidx].inout_aliases.end()) {
        uint32_t w = 0;
        for (const InoutSlice& sl : ait->second) {
          w += sl.width;
        }
        return w;
      }
    }
    if (fb != nullptr) {
      if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
        return (*fb->slots)[lit->second].width;
      }
    }
  }
  if (const auto* sl = std::get_if<lang::SliceExpr>(&e.node); sl != nullptr) {
    const std::optional<size_t> opt_sidx =
        (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
    const uint64_t elem_w =
        sl->base != nullptr
            ? static_cast<uint64_t>(
                  ResolveOuterPackedDim(*sl->base, opt_sidx, fb, current_pkg_ctx_).elem_width)
            : 1u;
    if (sl->kind == lang::SliceKind::kConstRange) {
      if (sl->lhs != nullptr && sl->rhs != nullptr) {
        const auto a = EvalStaticI64(*sl->lhs, sidx, fb);
        const auto b = EvalStaticI64(*sl->rhs, sidx, fb);
        if (a.has_value() && b.has_value()) {
          const uint64_t diff = (*a >= *b)
                                    ? (static_cast<uint64_t>(*a) - static_cast<uint64_t>(*b))
                                    : (static_cast<uint64_t>(*b) - static_cast<uint64_t>(*a));
          const uint64_t span = (diff == std::numeric_limits<uint64_t>::max())
                                    ? (1u << 24u)
                                    : std::min<uint64_t>(diff + 1u, 1u << 24u);
          return static_cast<uint32_t>(std::min<uint64_t>(span * elem_w, 1u << 24u));
        }
      }
    } else if (sl->rhs != nullptr) {
      if (const auto b = EvalStaticI64(*sl->rhs, sidx, fb); b.has_value()) {
        const uint64_t span =
            std::min<uint64_t>(static_cast<uint64_t>(std::max<int64_t>(1, *b)), 1u << 24u);
        return static_cast<uint32_t>(std::min<uint64_t>(span * elem_w, 1u << 24u));
      }
    }
  }
  if (std::holds_alternative<lang::MemberExpr>(e.node)) {
    const std::optional<size_t> opt_sidx =
        (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
    if (const auto chain = TryResolveStructMemberChain(e, opt_sidx, fb); chain.has_value()) {
      return chain->width;
    }
  }
  if (const auto* ix = std::get_if<lang::IndexExpr>(&e.node);
      ix != nullptr && ix->base != nullptr) {
    const std::optional<size_t> opt_sidx =
        (sidx < scopes_.size()) ? std::optional<size_t>{sidx} : std::nullopt;
    return ResolveOuterPackedDim(*ix->base, opt_sidx, fb, current_pkg_ctx_).elem_width;
  }
  return 1;
}

uint32_t Lowerer::LookupPackedElemWidth(const lang::Expr& base, std::optional<size_t> sidx,
                                        const LocalFrameBuilder* fb) const {
  const uint32_t ew = ResolveOuterPackedDim(base, sidx, fb, current_pkg_ctx_).elem_width;
  return ew > 1u ? ew : 0u;
}

ir::IrExprPtr Lowerer::MakeConstI64(int64_t v, SourceLoc loc) {
  return std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::FromI64(64, v, true)},
      .loc = loc,
  });
}

}  // namespace svpp::frontend::detail
