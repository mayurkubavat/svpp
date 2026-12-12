#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

Result<ir::IrExprPtr> Lowerer::LowerExpr(const lang::Expr& expr, std::optional<size_t> sidx,
                                         LocalFrameBuilder* fb,
                                         const lang::ResolvedType* struct_hint,
                                         const std::string& pkg_ctx) {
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
          std::string val = node.value;
          if (val.starts_with("__svpp_type__:")) {
            const std::string tname = val.substr(14u);
            if (sidx.has_value()) {
              if (const auto tit = scopes_[*sidx].elab->typedefs.find(tname);
                  tit != scopes_[*sidx].elab->typedefs.end()) {
                const lang::ResolvedType& rt = tit->second;
                std::string canon;
                switch (rt.kind) {
                  case lang::BaseTypeKind::kLogic:
                    canon = "logic";
                    break;
                  case lang::BaseTypeKind::kBit:
                    canon = "bit";
                    break;
                  case lang::BaseTypeKind::kInt:
                    canon = "int";
                    break;
                  case lang::BaseTypeKind::kReal:
                    canon = "real";
                    break;
                  case lang::BaseTypeKind::kString:
                    canon = "string";
                    break;
                  default:
                    canon = rt.type_name.empty() ? tname : rt.type_name;
                    break;
                }
                if (rt.kind == lang::BaseTypeKind::kLogic || rt.kind == lang::BaseTypeKind::kBit) {
                  if (rt.width > 1u || rt.msb != 0 || rt.lsb != 0) {
                    canon += fmt::format("[{}:{}]", rt.msb, rt.lsb);
                  }
                }
                val = "__svpp_type__:" + canon;
              }
            }
          }
          return std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::StringConstExpr{.value = std::move(val)}, .loc = expr.loc});
        } else if constexpr (std::is_same_v<T, lang::TimeLiteralExpr>) {
          const ParsedTimeLiteral tl = EvalTimeLiteral(node.raw);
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
            if (auto se = TryLowerScopedStaticExpr(node, sidx, expr.loc); se.has_value()) {
              if (const auto cid = ResolveScopedClassTarget(node, sidx); cid.has_value()) {
                SVPP_RETURN_IF_ERROR(
                    CheckFieldAccess(design_.classes[cid->Index()], node.name, expr.loc));
              }
              return std::move(*se);
            }
          }
          // Local variable / argument / static local in function/task/block.
          if (fb != nullptr && node.package_scope.empty()) {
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
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SignalReadExpr{.signal = stit->second},
                  .loc = expr.loc,
              });
            }
          }
          // IEEE 1800-2023 §8.14 / §23.9: Bare field, static field, or class value/string
          // parameter read inside a class method MUST shadow enclosing interface/module/package
          // declarations (while method locals/args above still shadow class properties).
          if (current_class_.IsValid() && node.package_scope.empty() && node.scope_chain.empty()) {
            // Walk current class and base chain for parameters, localparams, and class-scoped
            // enum literals (IEEE 1800-2023 §8.13 / §8.23, e.g. `uvm_report_catcher::THROW`).
            ClassId cur_cid = current_class_;
            for (int depth = 0; cur_cid.IsValid() && depth < 64; ++depth) {
              if (cur_cid.Index() < class_param_envs_.size()) {
                const auto& penv = class_param_envs_[cur_cid.Index()];
                if (const auto vpit = penv.val_params.find(node.name);
                    vpit != penv.val_params.end()) {
                  return std::make_unique<ir::IrExpr>(
                      ir::IrExpr{.node = ir::ConstExpr{.value = vpit->second}, .loc = expr.loc});
                }
                if (const auto spit = penv.str_params.find(node.name);
                    spit != penv.str_params.end()) {
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::StringConstExpr{.value = spit->second}, .loc = expr.loc});
                }
              }
              cur_cid = design_.classes[cur_cid.Index()].base_class;
            }
            const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
            if (const auto sfit = cdef.static_fields.find(node.name);
                sfit != cdef.static_fields.end()) {
              SVPP_RETURN_IF_ERROR(CheckFieldAccess(cdef, node.name, expr.loc));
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
            if (const auto ait = ctx.arrays.find(node.name); ait != ctx.arrays.end()) {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ArrayReadExpr{.array = ait->second, .indices = {}},
                  .loc = expr.loc,
              });
            }
            // Interface instance handle (`vif = u_if;` or `new(u_if)`)!
            if (const auto cit = ctx.child_scopes.find(node.name); cit != ctx.child_scopes.end()) {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ScopeHandleIrExpr{.interface_scope = scopes_[cit->second].scope_id},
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
            if (const auto eit = ctx.elab->enum_constants.find(node.name);
                eit != ctx.elab->enum_constants.end()) {
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::ConstExpr{.value = eit->second}, .loc = expr.loc});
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
                      if (auto ev = EvalStaticI64(*em.value, sidx.value_or(0)); ev.has_value()) {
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
              if (!pkg_ctx.empty()) {
                if (auto found = search_pkg_enums(pkg_ctx); found != nullptr) {
                  return found;
                }
                if (const auto pit = elab_.packages.find(pkg_ctx);
                    pit != elab_.packages.end() && pit->second != nullptr) {
                  for (const lang::ModuleItem& pitem : pit->second->items) {
                    if (const auto* imp = std::get_if<lang::ImportDecl>(&pitem.node);
                        imp != nullptr &&
                        (imp->symbol_name == "*" || imp->symbol_name == node.name)) {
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
          // Built-in `process::state` enum constants (IEEE 1800-2023 §9.7).
          if (node.package_scope == "process") {
            int64_t val = -1;
            if (node.name == "FINISHED")
              val = 0;
            else if (node.name == "RUNNING")
              val = 1;
            else if (node.name == "WAITING")
              val = 2;
            else if (node.name == "SUSPENDED")
              val = 3;
            else if (node.name == "KILLED")
              val = 4;
            if (val >= 0) {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::ConstExpr{.value = Logic4::FromI64(32, val, true)},
                  .loc = expr.loc,
              });
            }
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
          // Packed struct / union member read (`p1.s8`, `o2.inner.tag`, `tbl[2].data`)!
          if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb); chain.has_value()) {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr base_e,
                                  LowerExpr(*chain->root_expr, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SliceIrExpr{.base = std::move(base_e),
                                        .lsb_expr = MakeConstU32(chain->lsb_offset, expr.loc),
                                        .width = chain->width,
                                        .result_signed = chain->is_signed,
                                        .base_lsb = 0,
                                        .base_descending = true,
                                        .raw_zero_based = true,
                                        .is_real = (chain->leaf_field != nullptr &&
                                                    chain->leaf_field->is_real)},
                .loc = expr.loc,
            });
          }
          // Named event `.triggered` property!
          if (node.member == "triggered") {
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                                  LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::HvlMethodCallIrExpr{.receiver = std::move(recv),
                                                .method = "triggered",
                                                .args = {},
                                                .arg_lvals = {}},
                .loc = expr.loc,
            });
          }
          // Clocking reads (`cb.sig`, `bus.cb.sig`, `vif.cb.sig`, `ifs[i].cb.sig`),
          // interface-array signal reads (`ifs[i].sig`), and modport validation.
          if (auto cb_or_arr = TryLowerClockingOrArrayExpr(expr, sidx, fb, pkg_ctx);
              cb_or_arr.has_value()) {
            return std::move(*cb_or_arr);
          }
          // Hierarchical signal read (`u_if.data`, `gen_blk.u_sub.sig`, upward `top_mod.sig`).
          if (sidx.has_value()) {
            std::vector<std::string> hsegs;
            const lang::Expr* cur_base = node.base.get();
            bool dotted_ok = true;
            while (const auto* inner_m = std::get_if<lang::MemberExpr>(&cur_base->node)) {
              hsegs.push_back(inner_m->member);
              cur_base = inner_m->base.get();
            }
            if (const auto* root_id = std::get_if<lang::IdentExpr>(&cur_base->node);
                root_id != nullptr && root_id->package_scope.empty() &&
                root_id->scope_chain.empty()) {
              hsegs.push_back(root_id->name);
              std::ranges::reverse(hsegs);
            } else {
              dotted_ok = false;
            }
            if (dotted_ok && !hsegs.empty()) {
              // 1. Walk downward through child_scopes (supporting generate-prefixed child keys).
              auto walk_down = [&](size_t start_sidx, size_t seg_idx) -> std::optional<size_t> {
                size_t cur_s = start_sidx;
                while (seg_idx < hsegs.size()) {
                  bool matched = false;
                  std::string acc;
                  for (size_t k = seg_idx; k < hsegs.size(); ++k) {
                    if (!acc.empty()) {
                      acc.push_back('.');
                    }
                    acc += hsegs[k];
                    if (const auto cit = scopes_[cur_s].child_scopes.find(acc);
                        cit != scopes_[cur_s].child_scopes.end()) {
                      cur_s = cit->second;
                      seg_idx = k + 1u;
                      matched = true;
                      break;
                    }
                  }
                  if (!matched) {
                    return std::nullopt;
                  }
                }
                return cur_s;
              };
              auto resolve_in_scope = [&](size_t target_s) -> std::optional<ir::IrExprPtr> {
                const ScopeContext& tctx = scopes_[target_s];
                if (const auto sit = tctx.signals.find(node.member); sit != tctx.signals.end()) {
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::SignalReadExpr{.signal = sit->second},
                      .loc = expr.loc,
                  });
                }
                if (const auto ait = tctx.arrays.find(node.member); ait != tctx.arrays.end()) {
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::ArrayReadExpr{.array = ait->second, .indices = {}},
                      .loc = expr.loc,
                  });
                }
                return std::nullopt;
              };
              if (const auto down = walk_down(*sidx, 0); down.has_value()) {
                if (auto found = resolve_in_scope(*down); found.has_value()) {
                  return std::move(*found);
                }
              }
              // 2. IEEE 1800 §23.8 upward hierarchical reference (`ibex_core.hart_id_i`).
              ScopeId anc_id = design_.scopes[scopes_[*sidx].scope_id.Index()].parent;
              for (uint32_t guard = 0; guard < 64u && anc_id.IsValid(); ++guard) {
                const size_t anc_sidx = anc_id.Index();
                if (anc_sidx < scopes_.size() && scopes_[anc_sidx].elab != nullptr) {
                  const lang::ElaboratedInstance& aelab = *scopes_[anc_sidx].elab;
                  if (aelab.module_name == hsegs[0] || aelab.inst_name == hsegs[0]) {
                    if (const auto target = walk_down(anc_sidx, 1); target.has_value()) {
                      if (auto found = resolve_in_scope(*target); found.has_value()) {
                        return std::move(*found);
                      }
                    }
                  }
                }
                anc_id = design_.scopes[anc_id.Index()].parent;
              }
            }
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
            // IEEE 1800-2023 §8.9: Static property read via an object handle (`obj.static_prop`).
            if (const auto sfit = cdef->static_fields.find(node.member);
                sfit != cdef->static_fields.end()) {
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::SignalReadExpr{.signal = sfit->second}, .loc = expr.loc});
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
          if (auto arr_h = TryLowerClockingOrArrayExpr(expr, sidx, fb, pkg_ctx);
              arr_h.has_value()) {
            return std::move(*arr_h);
          }
          auto is_hvl_coll = [](ir::HvlKind hk) {
            return hk == ir::HvlKind::kQueue || hk == ir::HvlKind::kDynArray ||
                   hk == ir::HvlKind::kAssocArray || hk == ir::HvlKind::kFixedArrayRef ||
                   hk == ir::HvlKind::kString;
          };
          // Index into locator result queue (`arr.min()[0]`, `arr.find(x) with (x>5)[0]`).
          if (std::holds_alternative<lang::CallExpr>(node.base->node) ||
              std::holds_alternative<lang::MemberExpr>(node.base->node)) {
            if (const auto* ce = std::get_if<lang::CallExpr>(&node.base->node); ce != nullptr) {
              if (auto am = TryLowerArrayMethodExpr(*ce, sidx, fb, pkg_ctx, node.base->loc);
                  am.has_value()) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he, std::move(*am));
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                      LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                                   .local_slot = std::nullopt,
                                                   .handle_expr = std::move(he),
                                                   .kind = ir::HvlKind::kQueue,
                                                   .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
            }
          }
          // 2D packed array indexing inside struct/union (`u.bytes[i]` where `bytes` is
          // `[3:0][7:0]`).
          if (const auto chain = TryResolveStructMemberChain(*node.base, sidx, fb);
              chain.has_value() && chain->leaf_field != nullptr &&
              chain->leaf_field->packed_elem_width > 0u) {
            const uint32_t ew = chain->leaf_field->packed_elem_width;
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr root_e,
                                  LowerExpr(*chain->root_expr, sidx, fb, nullptr, pkg_ctx));
            SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr idx_e,
                                  LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
            ir::IrExprPtr scaled = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kMul,
                                         .lhs = std::move(idx_e),
                                         .rhs = MakeConstU32(ew, expr.loc)},
                .loc = expr.loc,
            });
            if (chain->lsb_offset > 0u) {
              scaled = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kAdd,
                                           .lhs = std::move(scaled),
                                           .rhs = MakeConstU32(chain->lsb_offset, expr.loc)},
                  .loc = expr.loc,
              });
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SliceIrExpr{.base = std::move(root_e),
                                        .lsb_expr = std::move(scaled),
                                        .width = ew,
                                        .result_signed = false,
                                        .base_lsb = 0,
                                        .base_descending = true,
                                        .raw_zero_based = true},
                .loc = expr.loc,
            });
          }
          // Class collection field read (`obj.arr[i]`, `obj.q[i]`, `obj.map[k]`).
          if (const auto* mem = std::get_if<lang::MemberExpr>(&node.base->node); mem != nullptr) {
            if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
                cdef != nullptr) {
              if (const auto fit = cdef->field_index.find(mem->member);
                  fit != cdef->field_index.end() &&
                  (cdef->fields[fit->second].is_array ||
                   is_hvl_coll(cdef->fields[fit->second].hvl_kind))) {
                const ir::HvlKind hk = is_hvl_coll(cdef->fields[fit->second].hvl_kind)
                                           ? cdef->fields[fit->second].hvl_kind
                                           : ir::HvlKind::kDynArray;
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he,
                                      LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                      LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                                   .local_slot = std::nullopt,
                                                   .handle_expr = std::move(he),
                                                   .kind = hk,
                                                   .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
            }
          }
          if (const auto* aid = std::get_if<lang::IdentExpr>(&node.base->node); aid != nullptr) {
            // Class-scoped static collection read (`Class#(T)::m_db[key]`).
            if (!aid->scope_chain.empty() || !aid->package_scope.empty()) {
              if (auto slv = TryLowerScopedStaticLval(*aid, sidx); slv.has_value()) {
                if (const auto* sl = std::get_if<ir::SignalLval>(&slv->target);
                    sl != nullptr && is_hvl_coll(design_.signals[sl->signal.Index()].hvl_kind)) {
                  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                        LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node =
                          ir::HvlIndexReadIrExpr{
                              .handle_sig = sl->signal,
                              .local_slot = std::nullopt,
                              .kind = design_.signals[sl->signal.Index()].hvl_kind,
                              .key_expr = std::move(ke)},
                      .loc = expr.loc,
                  });
                }
              }
            }
            if (current_class_.IsValid()) {
              const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
              if (const auto sfit = cdef.static_fields.find(aid->name);
                  sfit != cdef.static_fields.end() &&
                  is_hvl_coll(design_.signals[sfit->second.Index()].hvl_kind)) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                      LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node =
                        ir::HvlIndexReadIrExpr{
                            .handle_sig = sfit->second,
                            .local_slot = std::nullopt,
                            .kind = design_.signals[sfit->second.Index()].hvl_kind,
                            .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
              if (const auto fit = cdef.field_index.find(aid->name);
                  fit != cdef.field_index.end() &&
                  (cdef.fields[fit->second].is_array ||
                   is_hvl_coll(cdef.fields[fit->second].hvl_kind))) {
                const ir::HvlKind hk = is_hvl_coll(cdef.fields[fit->second].hvl_kind)
                                           ? cdef.fields[fit->second].hvl_kind
                                           : ir::HvlKind::kDynArray;
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr he,
                                      LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                      LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                                   .local_slot = std::nullopt,
                                                   .handle_expr = std::move(he),
                                                   .kind = hk,
                                                   .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
            }
          }
          // Local HVL collection read (`q[i]`, `q[$]`, `dyn[i]`, `map[k]`).
          if (const auto* hid = std::get_if<lang::IdentExpr>(&node.base->node);
              hid != nullptr && fb != nullptr && hid->scope_chain.empty() &&
              hid->package_scope.empty()) {
            if (const auto lit = fb->slot_by_name.find(hid->name); lit != fb->slot_by_name.end()) {
              const ir::LocalSlotMeta& lmeta = (*fb->slots)[lit->second];
              if (is_hvl_coll(lmeta.hvl_kind)) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                      LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                                   .local_slot = lit->second,
                                                   .kind = lmeta.hvl_kind,
                                                   .elem_is_real = lmeta.hvl_elem_is_real,
                                                   .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
            }
          }
          // HVL collection read (`q[i]`, `q[$]`, `dyn[i]`, `map[k]`).
          if (const auto* hid = std::get_if<lang::IdentExpr>(&node.base->node);
              hid != nullptr && sidx.has_value()) {
            if (const auto sit = scopes_[*sidx].signals.find(hid->name);
                sit != scopes_[*sidx].signals.end()) {
              const ir::SimSignal& sig = design_.signals[sit->second.Index()];
              if (sig.hvl_kind == ir::HvlKind::kQueue || sig.hvl_kind == ir::HvlKind::kDynArray ||
                  sig.hvl_kind == ir::HvlKind::kAssocArray ||
                  sig.hvl_kind == ir::HvlKind::kString) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                      LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_sig = sit->second,
                                                   .local_slot = std::nullopt,
                                                   .kind = sig.hvl_kind,
                                                   .elem_is_real = sig.hvl_elem_is_real,
                                                   .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
            }
          }
          // Collect chained indices for multi-dim unpacked arrays `grid[r][c]`.
          std::vector<const lang::Expr*> idxs;
          const lang::Expr* base = &expr;
          while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
            idxs.push_back(inner->index.get());
            base = inner->base.get();
          }
          std::ranges::reverse(idxs);
          if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node);
              bid != nullptr && sidx.has_value()) {
            if (const auto arr_id = LookupScopeArray(*sidx, bid->name); arr_id.has_value()) {
              const ir::SimArray& arr = design_.arrays[arr_id->Index()];
              const size_t ndims = arr.dims.size();
              if (idxs.size() >= ndims) {
                std::vector<ir::IrExprPtr> ir_idxs;
                for (size_t d = 0; d < ndims; ++d) {
                  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                        LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
                  ir_idxs.push_back(std::move(ie));
                }
                ir::IrExprPtr arr_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::ArrayReadExpr{.array = *arr_id, .indices = std::move(ir_idxs)},
                    .loc = expr.loc,
                });
                if (idxs.size() > ndims) {
                  SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e,
                                        LowerExpr(*idxs[ndims], sidx, fb, nullptr, pkg_ctx));
                  arr_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::SliceIrExpr{.base = std::move(arr_e),
                                              .lsb_expr = std::move(bit_e),
                                              .width = 1,
                                              .result_signed = false,
                                              .base_lsb = 0,
                                              .base_descending = true,
                                              .raw_zero_based = true},
                      .loc = expr.loc,
                  });
                }
                return arr_e;
              }
            }
          }
          if (auto p2d = TryLower2dPackedOrArrayParamRval(node, sidx, fb, pkg_ctx, expr.loc);
              p2d.has_value()) {
            return std::move(*p2d);
          }
          // Bit-select on a packed vector (`target[i]`, `r[0]`, `gnt[0]`).
          return LowerPackedBitSelect(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
          return LowerPackedSliceExpr(node, sidx, fb, pkg_ctx, expr.loc);
        } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
          // Lower `'{...}` / `T'{...}` packed struct assignment pattern to a bit-exact
          // `ConcatIrExpr`!
          const lang::ResolvedType* target_rt = struct_hint;
          lang::ResolvedType resolved_pat_rt;
          if ((target_rt == nullptr || target_rt->struct_fields.empty()) &&
              !node.target_type.empty()) {
            lang::DataType pdt;
            pdt.kind = lang::BaseTypeKind::kNamed;
            pdt.type_name = node.target_type;
            pdt.package_name = node.package_scope;
            resolved_pat_rt = ResolveDataTypeFull(pdt, sidx);
            if (!resolved_pat_rt.struct_fields.empty()) {
              target_rt = &resolved_pat_rt;
            }
          }
          if (target_rt == nullptr || target_rt->struct_fields.empty()) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                "assignment pattern `'{...}` requires a known packed struct target type",
                expr.loc));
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
          if (auto cnt = EvalStaticI64(*node.count, sidx.value_or(0)); cnt.has_value()) {
            rep.count = static_cast<uint32_t>(std::max<int64_t>(0, *cnt));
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
        } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
          SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr op,
                                LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx));
          std::unique_ptr<ir::IrLvalue> incdec_lv;
          if (node.op == lang::UnaryOp::kPostInc || node.op == lang::UnaryOp::kPreInc ||
              node.op == lang::UnaryOp::kPostDec || node.op == lang::UnaryOp::kPreDec) {
            if (auto lv = LowerLvalue(*node.operand, sidx, fb); lv.has_value()) {
              incdec_lv = std::make_unique<ir::IrLvalue>(std::move(*lv));
            }
          }
          return std::make_unique<ir::IrExpr>(ir::IrExpr{
              .node = ir::UnaryIrExpr{.op = ConvertUnaryOp(node.op),
                                      .operand = std::move(op),
                                      .incdec_lval = std::move(incdec_lv)},
              .loc = expr.loc,
          });
        } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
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
          // §7.12 `item.index(1)` inside `with (expr)` array method clause!
          if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
              mem != nullptr && mem->member == "index" && fb != nullptr &&
              !fb->array_with_index_slots.empty()) {
            if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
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
          // IEEE 1800-2023 §20.6.1: `$typename(type_or_expr)` returns canonical type name string.
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && cid->name == "$typename") {
            std::string tname = "int";
            if (!node.args.empty() && node.args[0] != nullptr) {
              if (const auto* ta = std::get_if<lang::TypeArgExpr>(&node.args[0]->node);
                  ta != nullptr && ta->type != nullptr) {
                const lang::ResolvedType rt = ResolveDataTypeFull(*ta->type, sidx);
                tname = !rt.type_name.empty() ? rt.type_name : ta->type->type_name;
              } else if (const auto* aid = std::get_if<lang::IdentExpr>(&node.args[0]->node);
                         aid != nullptr) {
                tname = aid->name;
                if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
                  const auto& penv = class_param_envs_[current_class_.Index()];
                  if (const auto tpit = penv.type_params.find(aid->name);
                      tpit != penv.type_params.end() && !tpit->second.type_name.empty()) {
                    tname = tpit->second.type_name;
                  }
                }
              }
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::StringConstExpr{.value = std::move(tname)}, .loc = expr.loc});
          }
          // `$bits(type)` / `$bits(typedef)` / `$bits(fixed_array)` & §20.7 array query functions.
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && cid->name == "$bits") {
            if (auto bits_e = TryLowerBitsCall(node, sidx, fb, pkg_ctx, expr.loc);
                bits_e.has_value()) {
              return std::move(*bits_e);
            }
          }
          if (auto aq_e = TryLowerArrayQueryCall(node, sidx, fb, pkg_ctx, expr.loc);
              aq_e.has_value()) {
            return std::move(*aq_e);
          }
          // §7.12 array locator / reduction method call (`arr.find(...) with (...)`, `arr.sum()`).
          if (auto am_e = TryLowerArrayMethodExpr(node, sidx, fb, pkg_ctx, expr.loc);
              am_e.has_value()) {
            return std::move(*am_e);
          }
          // `process::self()` fine-grained process handle (IEEE 1800-2023 §9.7).
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && cid->package_scope == "process" && cid->name == "self") {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::SysFuncIrExpr{
                        .kind = ir::SysFuncKind::kProcessSelf, .args = {}, .arg_lvals = {}},
                .loc = expr.loc,
            });
          }
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && !cid->name.empty() && cid->name[0] == '$') {
            ir::SysFuncIrExpr sf;
            if (cid->name == "$signed")
              sf.kind = ir::SysFuncKind::kSigned;
            else if (cid->name == "$unsigned")
              sf.kind = ir::SysFuncKind::kUnsigned;
            else if (cid->name == "$clog2")
              sf.kind = ir::SysFuncKind::kClog2;
            else if (cid->name == "$bits")
              sf.kind = ir::SysFuncKind::kBits;
            else if (cid->name == "$onehot")
              sf.kind = ir::SysFuncKind::kOneHot;
            else if (cid->name == "$onehot0")
              sf.kind = ir::SysFuncKind::kOneHot0;
            else if (cid->name == "$countones")
              sf.kind = ir::SysFuncKind::kCountOnes;
            else if (cid->name == "$countbits")
              sf.kind = ir::SysFuncKind::kCountBits;
            else if (cid->name == "$isunknown")
              sf.kind = ir::SysFuncKind::kIsUnknown;
            else if (cid->name == "$stime")
              sf.kind = ir::SysFuncKind::kStime;
            else if (cid->name == "$sformatf")
              sf.kind = ir::SysFuncKind::kSformatf;
            else if (cid->name == "$cast")
              sf.kind = ir::SysFuncKind::kCast;
            else if (cid->name == "$past")
              sf.kind = ir::SysFuncKind::kPast;
            else if (cid->name == "$rose")
              sf.kind = ir::SysFuncKind::kRose;
            else if (cid->name == "$fell")
              sf.kind = ir::SysFuncKind::kFell;
            else if (cid->name == "$stable")
              sf.kind = ir::SysFuncKind::kStable;
            else if (cid->name == "$changed")
              sf.kind = ir::SysFuncKind::kChanged;
            else if (cid->name == "$fopen")
              sf.kind = ir::SysFuncKind::kFopen;
            else if (cid->name == "$feof")
              sf.kind = ir::SysFuncKind::kFeof;
            else if (cid->name == "$fgets")
              sf.kind = ir::SysFuncKind::kFgets;
            else if (cid->name == "$fscanf")
              sf.kind = ir::SysFuncKind::kFscanf;
            else if (cid->name == "$get_coverage")
              sf.kind = ir::SysFuncKind::kGetCoverage;
            else if (cid->name == "$test$plusargs")
              sf.kind = ir::SysFuncKind::kTestPlusargs;
            else if (cid->name == "$value$plusargs")
              sf.kind = ir::SysFuncKind::kValuePlusargs;
            else if (cid->name == "$random")
              sf.kind = ir::SysFuncKind::kRandom;
            else if (cid->name == "$urandom")
              sf.kind = ir::SysFuncKind::kUrandom;
            else if (cid->name == "$urandom_range")
              sf.kind = ir::SysFuncKind::kUrandomRange;
            else if (const auto rnm_k = TryClassifyRnmSysFunc(cid->name); rnm_k.has_value())
              sf.kind = *rnm_k;
            else
              sf.kind = ir::SysFuncKind::kTime;
            if (sf.kind == ir::SysFuncKind::kPast || sf.kind == ir::SysFuncKind::kRose ||
                sf.kind == ir::SysFuncKind::kFell || sf.kind == ir::SysFuncKind::kStable ||
                sf.kind == ir::SysFuncKind::kChanged) {
              if (const auto clk = ResolveSampledFuncClock(node.clocking_arg.get(), sidx);
                  clk.has_value()) {
                sf.clock_sig = clk->first;
                sf.clock_edge = clk->second;
              }
            }
            for (const lang::ExprPtr& a : node.args) {
              if (a == nullptr) {
                sf.args.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::ConstExpr{.value = Logic4::FromU64(1, 1, false)},
                    .loc = expr.loc,
                }));
                continue;
              }
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
              sf.args.push_back(std::move(ia));
              if (sf.kind == ir::SysFuncKind::kCast || sf.kind == ir::SysFuncKind::kFgets ||
                  sf.kind == ir::SysFuncKind::kFscanf ||
                  sf.kind == ir::SysFuncKind::kValuePlusargs ||
                  (sf.kind >= ir::SysFuncKind::kDistUniform &&
                   sf.kind <= ir::SysFuncKind::kDistErlang)) {
                if (auto lv = LowerLvalue(*a, sidx, fb); lv.has_value()) {
                  sf.arg_lvals.emplace_back(std::move(*lv));
                } else {
                  sf.arg_lvals.emplace_back(std::nullopt);
                }
              }
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(sf), .loc = expr.loc});
          }

          // IEEE 1800-2023 §18.14.2: built-in `get_randstate()` on any class object.
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && current_class_.IsValid() && cid->name == "get_randstate" &&
              cid->package_scope.empty() && cid->scope_chain.empty()) {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::StringConstExpr{.value = "SVPP000000000001"}, .loc = expr.loc});
          }

          // `super.method(...)` expression call (direct base-class dispatch preserving `this`).
          if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
              mem != nullptr && std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
            if (!current_class_.IsValid()) {
              return std::unexpected(
                  Error::Make(ErrorCode::kElaboration, "'super' used outside of class", expr.loc));
            }
            const ClassId base_cid = design_.classes[current_class_.Index()].base_class;
            if (!base_cid.IsValid()) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration, "'super' used in class with no base class", expr.loc));
            }
            const ir::SimClassDef& base_def = design_.classes[base_cid.Index()];
            const auto mit = base_def.vtable.find(mem->member);
            if (mit == base_def.vtable.end()) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration,
                  fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member),
                  expr.loc));
            }
            SVPP_RETURN_IF_ERROR(CheckMethodAccess(base_def, mem->member, expr.loc));
            const ir::SimSubprogram& callee_sub = design_.subprograms[mit->second];
            ir::FuncCallIrExpr fc;
            fc.subprogram_id = mit->second;
            fc.preserve_this = true;
            for (size_t i = 0; i < node.args.size(); ++i) {
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                                    LowerExpr(*node.args[i], sidx, fb, nullptr, pkg_ctx));
              fc.args.push_back(std::move(ae));
              if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
                SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*node.args[i], sidx, fb));
                fc.arg_lvals.emplace_back(std::move(lv));
              } else {
                fc.arg_lvals.emplace_back(std::nullopt);
              }
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = expr.loc});
          }

          // `std::randomize(...) [with { ... }]` or bare class `randomize()` expression
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && cid->name == "randomize") {
            SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re,
                                  LowerRandomizeCall(node, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(re), .loc = expr.loc});
          }
          // Static `cg_type::get_coverage()` query (IEEE 1800 §19.8)
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && cid->name == "get_coverage" && !cid->package_scope.empty() &&
              design_.covergroup_by_name.contains(cid->package_scope)) {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::CovTypeQueryIrExpr{.covergroup_type = cid->package_scope},
                .loc = expr.loc,
            });
          }

          // HVL method call expression (`sem.try_get()`, `q.size()`, `q.pop_front()`,
          // `map.exists()`, `s.toupper()`, `obj.compute()`).
          if (auto mode_expr = TryLowerCrvModeExpr(node, sidx, fb, pkg_ctx, expr.loc);
              mode_expr.has_value()) {
            return std::move(*mode_expr);
          }
          if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node); mem != nullptr) {
            if (mem->member == "randomize") {
              SVPP_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re,
                                    LowerRandomizeCall(node, sidx, fb, pkg_ctx));
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(re), .loc = expr.loc});
            }
            const bool is_hier_scope_call =
                ResolveHierarchicalScopeTarget(*mem->base, sidx, fb).has_value();
            if (!is_hier_scope_call) {
              if (mem->member == "pop_front" || mem->member == "pop_back") {
                SVPP_RETURN_IF_ERROR(CheckNotConstRefWrite(*mem->base, fb, expr.loc));
              }
              if (const ir::SimClassDef* cdef = ResolveExprClassDef(*mem->base, sidx, fb);
                  cdef != nullptr) {
                SVPP_RETURN_IF_ERROR(CheckMethodAccess(*cdef, mem->member, expr.loc));
              }
              SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                                    LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
              ir::HvlMethodCallIrExpr mc;
              mc.receiver = std::move(recv);
              mc.method = mem->member;
              SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(node.args, sidx, fb, pkg_ctx, nullptr, false,
                                                    expr.loc, mc.args, mc.arg_lvals));
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(mc), .loc = expr.loc});
            }
          }

          // Bare class method call inside a class (`get_name()`, `get()`, `create(...)`).
          if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
              cid != nullptr && cid->package_scope.empty() && cid->scope_chain.empty() &&
              current_class_.IsValid()) {
            const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
            if (const auto smit = cdef.static_methods.find(cid->name);
                smit != cdef.static_methods.end()) {
              SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
              const ir::SimSubprogram& callee_sub = design_.subprograms[smit->second];
              ir::FuncCallIrExpr fc;
              fc.subprogram_id = smit->second;
              for (size_t i = 0; i < node.args.size(); ++i) {
                SVPP_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                                      LowerExpr(*node.args[i], sidx, fb, nullptr, pkg_ctx));
                fc.args.push_back(std::move(ae));
                if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
                  SVPP_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*node.args[i], sidx, fb));
                  fc.arg_lvals.emplace_back(std::move(lv));
                } else {
                  fc.arg_lvals.emplace_back(std::nullopt);
                }
              }
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(fc), .loc = expr.loc});
            }
            if (cdef.vtable.contains(cid->name)) {
              SVPP_RETURN_IF_ERROR(CheckMethodAccess(cdef, cid->name, expr.loc));
              ir::HvlMethodCallIrExpr mc;
              mc.receiver = std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc});
              mc.method = cid->name;
              SVPP_RETURN_IF_ERROR(LowerHvlCallArgs(node.args, sidx, fb, pkg_ctx, nullptr, false,
                                                    expr.loc, mc.args, mc.arg_lvals));
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(mc), .loc = expr.loc});
            }
          }

          auto sub_res = ResolveCallee(*node.callee, sidx, pkg_ctx);
          if (!sub_res.has_value()) {
            // Dependent static call on an unspecialized class type parameter
            // (e.g. `BUSTYPE::type_id::create("t")` inside `uvm_reg_predictor #(type
            // BUSTYPE=int)`).
            if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
                cid != nullptr && current_class_.IsValid() &&
                current_class_.Index() < class_ast_by_id_.size() &&
                current_class_.Index() < class_param_envs_.size()) {
              const lang::ClassDecl* cls = class_ast_by_id_[current_class_.Index()];
              const std::string& head =
                  !cid->scope_chain.empty() ? cid->scope_chain[0].name : cid->package_scope;
              if (cls != nullptr && design_.classes[current_class_.Index()].name == cls->name &&
                  !head.empty() &&
                  class_param_envs_[current_class_.Index()].type_params.contains(head)) {
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = ir::NullIrExpr{}, .loc = expr.loc});
              }
            }
            return std::unexpected(std::move(sub_res).error());
          }
          const uint32_t sub_id = *sub_res;
          ir::FuncCallIrExpr fc;
          fc.subprogram_id = sub_id;
          SVPP_RETURN_IF_ERROR(LowerOrderedCallArgs(sub_id, node.args, node.arg_names, sidx, fb,
                                                    pkg_ctx, expr.loc, fc.args, fc.arg_lvals));
          return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = expr.loc});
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

}  // namespace svpp::frontend::detail
