#include "svl/frontend/lower.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <unordered_set>
#include <utility>

#include "svl/lang/parser.hpp"

namespace svl::frontend {

namespace {

ir::IrUnaryOp ConvertUnaryOp(lang::UnaryOp op) noexcept {
  switch (op) {
    case lang::UnaryOp::kPlus:
      return ir::IrUnaryOp::kPlus;
    case lang::UnaryOp::kMinus:
      return ir::IrUnaryOp::kMinus;
    case lang::UnaryOp::kBitNot:
      return ir::IrUnaryOp::kBitNot;
    case lang::UnaryOp::kLogNot:
      return ir::IrUnaryOp::kLogNot;
    case lang::UnaryOp::kRedAnd:
      return ir::IrUnaryOp::kRedAnd;
    case lang::UnaryOp::kRedNand:
      return ir::IrUnaryOp::kRedNand;
    case lang::UnaryOp::kRedOr:
      return ir::IrUnaryOp::kRedOr;
    case lang::UnaryOp::kRedNor:
      return ir::IrUnaryOp::kRedNor;
    case lang::UnaryOp::kRedXor:
      return ir::IrUnaryOp::kRedXor;
    case lang::UnaryOp::kRedXnor:
      return ir::IrUnaryOp::kRedXnor;
    default:
      return ir::IrUnaryOp::kPlus;
  }
}

ir::IrBinaryOp ConvertBinaryOp(lang::BinaryOp op) noexcept {
  switch (op) {
    case lang::BinaryOp::kAdd:
      return ir::IrBinaryOp::kAdd;
    case lang::BinaryOp::kSub:
      return ir::IrBinaryOp::kSub;
    case lang::BinaryOp::kMul:
      return ir::IrBinaryOp::kMul;
    case lang::BinaryOp::kDiv:
      return ir::IrBinaryOp::kDiv;
    case lang::BinaryOp::kMod:
      return ir::IrBinaryOp::kMod;
    case lang::BinaryOp::kPow:
      return ir::IrBinaryOp::kPow;
    case lang::BinaryOp::kBitAnd:
      return ir::IrBinaryOp::kBitAnd;
    case lang::BinaryOp::kBitOr:
      return ir::IrBinaryOp::kBitOr;
    case lang::BinaryOp::kBitXor:
      return ir::IrBinaryOp::kBitXor;
    case lang::BinaryOp::kBitXnor:
      return ir::IrBinaryOp::kBitXnor;
    case lang::BinaryOp::kLogAnd:
      return ir::IrBinaryOp::kLogAnd;
    case lang::BinaryOp::kLogOr:
      return ir::IrBinaryOp::kLogOr;
    case lang::BinaryOp::kEq:
      return ir::IrBinaryOp::kEq;
    case lang::BinaryOp::kNeq:
      return ir::IrBinaryOp::kNeq;
    case lang::BinaryOp::kCaseEq:
      return ir::IrBinaryOp::kCaseEq;
    case lang::BinaryOp::kCaseNeq:
      return ir::IrBinaryOp::kCaseNeq;
    case lang::BinaryOp::kWildEq:
      return ir::IrBinaryOp::kWildEq;
    case lang::BinaryOp::kWildNeq:
      return ir::IrBinaryOp::kWildNeq;
    case lang::BinaryOp::kLt:
      return ir::IrBinaryOp::kLt;
    case lang::BinaryOp::kLe:
      return ir::IrBinaryOp::kLe;
    case lang::BinaryOp::kGt:
      return ir::IrBinaryOp::kGt;
    case lang::BinaryOp::kGe:
      return ir::IrBinaryOp::kGe;
    case lang::BinaryOp::kShl:
      return ir::IrBinaryOp::kShl;
    case lang::BinaryOp::kShr:
      return ir::IrBinaryOp::kShr;
    case lang::BinaryOp::kAShl:
      return ir::IrBinaryOp::kAShl;
    case lang::BinaryOp::kAShr:
      return ir::IrBinaryOp::kAShr;
    case lang::BinaryOp::kImplies:
      return ir::IrBinaryOp::kImplies;
    case lang::BinaryOp::kIff:
      return ir::IrBinaryOp::kIff;
  }
  return ir::IrBinaryOp::kAdd;
}

ir::SimGateKind ConvertGateKind(lang::GateKind k) noexcept {
  switch (k) {
    case lang::GateKind::kAnd:
      return ir::SimGateKind::kAnd;
    case lang::GateKind::kNand:
      return ir::SimGateKind::kNand;
    case lang::GateKind::kOr:
      return ir::SimGateKind::kOr;
    case lang::GateKind::kNor:
      return ir::SimGateKind::kNor;
    case lang::GateKind::kXor:
      return ir::SimGateKind::kXor;
    case lang::GateKind::kXnor:
      return ir::SimGateKind::kXnor;
    case lang::GateKind::kBuf:
      return ir::SimGateKind::kBuf;
    case lang::GateKind::kNot:
      return ir::SimGateKind::kNot;
    case lang::GateKind::kBufif0:
      return ir::SimGateKind::kBufif0;
    case lang::GateKind::kBufif1:
      return ir::SimGateKind::kBufif1;
    case lang::GateKind::kNotif0:
      return ir::SimGateKind::kNotif0;
    case lang::GateKind::kNotif1:
      return ir::SimGateKind::kNotif1;
  }
  return ir::SimGateKind::kBufif1;
}

NetKind ConvertNetKind(lang::NetKind nk) noexcept {
  switch (nk) {
    case lang::NetKind::kNone:
      return NetKind::kVar;
    case lang::NetKind::kWire:
    case lang::NetKind::kTri:
    case lang::NetKind::kWand:
    case lang::NetKind::kWor:
      return NetKind::kWire;
    case lang::NetKind::kTri0:
    case lang::NetKind::kSupply0:
      return NetKind::kTri0;
    case lang::NetKind::kTri1:
    case lang::NetKind::kSupply1:
      return NetKind::kTri1;
  }
  return NetKind::kVar;
}

/// Merges IEEE 1800 §23.3.3.2 net pull kinds across an `inout` port boundary.
NetKind MergeNetKind(NetKind a, NetKind b) noexcept {
  if (a == NetKind::kTri0 || b == NetKind::kTri0) {
    return NetKind::kTri0;
  }
  if (a == NetKind::kTri1 || b == NetKind::kTri1) {
    return NetKind::kTri1;
  }
  if (a != NetKind::kVar) {
    return a;
  }
  return b != NetKind::kVar ? b : NetKind::kWire;
}

Logic4 DefaultInitForType(const lang::ResolvedType& rt) {
  if (rt.net_kind == lang::NetKind::kTri0) {
    return Logic4::Zero(rt.width, rt.is_signed);
  }
  if (rt.net_kind == lang::NetKind::kTri1) {
    Logic4 v = Logic4::Zero(rt.width, rt.is_signed);
    for (uint32_t b = 0; b < rt.width; ++b) {
      v.SetBit(b, Bit4::kOne);
    }
    return v;
  }
  if (rt.net_kind != lang::NetKind::kNone) {
    return Logic4::AllZ(rt.width, rt.is_signed);
  }
  if (!rt.four_state) {
    return Logic4::Zero(rt.width, rt.is_signed);
  }
  return Logic4::AllX(rt.width, rt.is_signed);
}

/// One physical slice backing a child `inout` port (ordered MSB-first).
struct InoutSlice {
  SignalId phys_sig = SignalId::Invalid();
  uint32_t phys_lsb = 0;   ///< 0-based LSB bit offset in `phys_sig`.
  uint32_t child_lsb = 0;  ///< 0-based LSB bit offset in the child port.
  uint32_t width = 1;
};

struct ScopeContext {
  ScopeId scope_id = ScopeId::Invalid();
  const lang::ElaboratedInstance* elab = nullptr;
  std::unordered_map<std::string, SignalId> signals;
  std::unordered_map<std::string, ArrayId> arrays;
  std::unordered_map<std::string, lang::ResolvedType> signal_types;
  std::unordered_map<std::string, lang::ResolvedType> array_elem_types;
  /// Non-empty when a child `inout` port is aliased directly to parent physical net slices.
  std::unordered_map<std::string, std::vector<InoutSlice>> inout_aliases;
  /// Child instance name -> ScopeContext index.
  std::unordered_map<std::string, size_t> child_scopes;
  /// Local or imported subprogram name -> subprogram ID.
  std::unordered_map<std::string, uint32_t> subprograms;
};

struct LocalFrameBuilder {
  std::vector<ir::LocalSlotMeta>* slots = nullptr;
  std::unordered_map<std::string, uint32_t> slot_by_name;
  std::unordered_map<std::string, lang::ResolvedType> type_by_name;
  /// Static locals inside a non-automatic/static subprogram map to real `SignalId`s.
  std::unordered_map<std::string, SignalId> static_signals;
  std::unordered_map<std::string, lang::ResolvedType> static_types;

  uint32_t AddSlot(std::string name, const lang::ResolvedType& rt, Logic4 init,
                   ir::HvlKind hk = ir::HvlKind::kNone, ClassId cid = ClassId::Invalid(),
                   std::optional<uint32_t> enum_id = std::nullopt,
                   std::optional<uint32_t> covergroup_id = std::nullopt) {
    const auto idx = static_cast<uint32_t>(slots->size());
    slots->push_back(ir::LocalSlotMeta{
        .name = name,
        .width = (hk != ir::HvlKind::kNone) ? 64u : rt.width,
        .is_signed = rt.is_signed,
        .four_state = (hk != ir::HvlKind::kNone) ? false : rt.four_state,
        .hvl_kind = hk,
        .class_id = cid,
        .covergroup_id = covergroup_id,
        .enum_id = enum_id,
        .init_val = (hk != ir::HvlKind::kNone) ? Logic4::Zero(64, false) : std::move(init),
    });
    slot_by_name.insert_or_assign(name, idx);
    type_by_name.insert_or_assign(std::move(name), rt);
    return idx;
  }
};

class Lowerer {
 public:
  Lowerer(const lang::SourceManager& sources, const lang::ElaboratedDesign& elab)
      : sources_(sources), elab_(elab) {}

  Result<ir::SimDesign> Run() {
    design_.timescale = ir::TimescaleInfo{
        .unit_exp = elab_.timescale.unit_exp,
        .precision_exp = elab_.timescale.precision_exp,
    };
    for (const lang::SourceFile& f : sources_.Files()) {
      design_.files.push_back(ir::SourceFileInfo{.id = f.id, .path = f.path});
    }

    // Pass 0: Pre-register all OOP `class` definitions & `covergroup` types so handles resolve in
    // Pass 1.
    RegisterAllClassDefinitions();
    PreRegisterAllCovergroups();

    // Pass 1: Allocate all scopes, signals, arrays, and backing nets top-down
    // so parent signals exist before child `inout` aliases resolve to them.
    for (const lang::ElaboratedInstance& root : elab_.roots) {
      SVL_RETURN_IF_ERROR(AllocateScopeTree(root, ScopeId::Invalid(), std::nullopt));
    }

    // Pass 1b: Pre-register all `clocking` blocks across all scopes so parent modules,
    // subprograms, and `##N` cycle delays see child interface clocking blocks.
    RegisterAllClockingBlocks();

    // Pass 1c: Lower all `covergroup` bodies (now that scopes & signals are allocated).
    SVL_RETURN_IF_ERROR(LowerAllCovergroupBodies());

    // Pass 2: Pre-register all package, class & instance subprogram signatures so
    // mutually recursive and cross-instance calls resolve cleanly.
    SVL_RETURN_IF_ERROR(RegisterAllSubprogramSignatures());

    // Pass 3: Lower all subprogram bodies.
    SVL_RETURN_IF_ERROR(LowerAllSubprogramBodies());

    // Pass 4: Lower port connections (input/output), initializers, continuous assigns,
    // gate primitives, clocking blocks, and procedural processes across all scopes.
    for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
      SVL_RETURN_IF_ERROR(LowerScopeBehavior(sidx));
    }

    // Pass 4b: Lower concurrent SVA assertions (`assert/assume/cover property`).
    for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
      SVL_RETURN_IF_ERROR(LowerScopeAssertions(sidx));
    }

    // Pass 5: Compute complete read-signal sensitivity lists (including transitive
    // reads through functions called from continuous assigns & always_comb).
    FinalizeProcessSensitivities();

    return std::move(design_);
  }

 private:
  // ===========================================================================
  // Pass 0: OOP Class Registry (Simulation-Only Non-`rand` Classes)
  // ===========================================================================

  void CollectClassesFromInstance(const lang::ElaboratedInstance& inst) {
    for (const lang::ClassDecl* cls : inst.classes) {
      class_decls_.push_back(cls);
    }
    for (const lang::ElaboratedInstance& child : inst.children) {
      CollectClassesFromInstance(child);
    }
  }

  void RegisterAllClassDefinitions() {
    for (const auto& [cname, cls] : elab_.unit_classes) {
      (void)cname;
      class_decls_.push_back(cls);
    }
    for (const auto& [pname, pdecl] : elab_.packages) {
      (void)pname;
      for (const lang::ModuleItem& item : pdecl->items) {
        if (const auto* cls = std::get_if<lang::ClassDecl>(&item.node); cls != nullptr) {
          class_decls_.push_back(cls);
        }
      }
    }
    for (const lang::ElaboratedInstance& root : elab_.roots) {
      CollectClassesFromInstance(root);
    }

    // 1. Allocate dense ClassId for every base class and parameterized specialization.
    for (const lang::ClassDecl* cls : class_decls_) {
      if (design_.class_by_name.contains(cls->name)) {
        continue;
      }
      const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
      design_.classes.push_back(ir::SimClassDef{
          .id = cid,
          .name = cls->name,
          .base_class = ClassId::Invalid(),
          .fields = {},
          .field_index = {},
          .vtable = {},
          .constructor_id = std::nullopt,
      });
      design_.class_by_name.emplace(cls->name, cid);
      class_ast_by_id_.push_back(cls);
      class_param_envs_.emplace_back();
      BindDefaultClassParams(cid, *cls);
    }

    // 1b. Instantiate all parameterized class specializations (`Box #(int, 8)`).
    for (const auto& [mangled, spec] : elab_.class_specializations) {
      if (design_.class_by_name.contains(mangled)) {
        continue;
      }
      const auto base_it = design_.class_by_name.find(spec.base_class_name);
      if (base_it == design_.class_by_name.end()) {
        continue;
      }
      const lang::ClassDecl* cls = class_ast_by_id_[base_it->second.Index()];
      const ClassId cid(static_cast<uint32_t>(design_.classes.size()));
      design_.classes.push_back(ir::SimClassDef{
          .id = cid,
          .name = mangled,
          .base_class = ClassId::Invalid(),
          .fields = {},
          .field_index = {},
          .vtable = {},
          .constructor_id = std::nullopt,
      });
      design_.class_by_name.emplace(mangled, cid);
      class_ast_by_id_.push_back(cls);
      class_param_envs_.emplace_back();
      BindDefaultClassParams(cid, *cls);
      // Apply specialization overrides (positional or named).
      ClassParamEnv& penv = class_param_envs_[cid.Index()];
      for (size_t ai = 0; ai < spec.args.size(); ++ai) {
        const lang::ClassSpecArg& a = spec.args[ai];
        const lang::ParamDecl* target_param = nullptr;
        if (!a.param_name.empty()) {
          for (const lang::ParamDecl& p : cls->params) {
            if (p.name == a.param_name) {
              target_param = &p;
              break;
            }
          }
        } else if (ai < cls->params.size()) {
          target_param = &cls->params[ai];
        }
        if (target_param == nullptr) {
          continue;
        }
        if (target_param->is_type_param || a.is_type) {
          penv.type_params.insert_or_assign(target_param->name, a.type_val);
        } else {
          penv.val_params.insert_or_assign(target_param->name, a.value_val);
        }
      }
    }

    // 2. Link base classes & flatten inherited fields.
    for (size_t i = 0; i < design_.classes.size(); ++i) {
      const lang::ClassDecl* cls = class_ast_by_id_[i];
      if (!cls->base_name.empty()) {
        if (const auto bit = design_.class_by_name.find(cls->base_name);
            bit != design_.class_by_name.end()) {
          design_.classes[i].base_class = bit->second;
        }
      }
    }
    for (size_t i = 0; i < design_.classes.size(); ++i) {
      // Collect inheritance chain root -> derived.
      std::vector<size_t> chain;
      size_t cur = i;
      for (size_t guard = 0; guard < 32; ++guard) {
        chain.push_back(cur);
        if (!design_.classes[cur].base_class.IsValid()) {
          break;
        }
        cur = design_.classes[cur].base_class.Index();
      }
      std::ranges::reverse(chain);
      ir::SimClassDef& def = design_.classes[i];
      current_class_ = def.id;
      for (size_t ci : chain) {
        const lang::ClassDecl* cdecl = class_ast_by_id_[ci];
        for (const lang::VarDecl& f : cdecl->fields) {
          if (def.field_index.contains(f.name)) {
            continue;
          }
          const lang::ResolvedType frt = ResolveAstTypeQuick(f.type, std::nullopt);
          ir::HvlKind hk = ClassifyHvlKind(frt, {});
          bool is_array = false;
          bool is_dyn_array = false;
          uint32_t fixed_arr_sz = 0;
          if (!f.unpacked_dims.empty()) {
            const lang::RangeDim& ud = f.unpacked_dims[0];
            if (ud.kind == lang::RangeDim::Kind::kDynamic) {
              hk = ir::HvlKind::kDynArray;
              is_array = true;
              is_dyn_array = true;
            } else if (ud.kind == lang::RangeDim::Kind::kQueue) {
              hk = ir::HvlKind::kQueue;
            } else if (ud.kind == lang::RangeDim::Kind::kAssociative) {
              hk = ir::HvlKind::kAssocArray;
            } else {
              hk = ir::HvlKind::kDynArray;
              is_array = true;
              is_dyn_array = false;
              if (ud.kind == lang::RangeDim::Kind::kSize && ud.msb != nullptr) {
                fixed_arr_sz = static_cast<uint32_t>(EvalStaticLogic(*ud.msb, 0)
                                                         .value_or(Logic4::FromU64(32, 1))
                                                         .ToU64()
                                                         .value_or(1));
              } else if (ud.msb != nullptr && ud.lsb != nullptr) {
                const auto hi = static_cast<int64_t>(EvalStaticLogic(*ud.msb, 0)
                                                         .value_or(Logic4::Zero(32, true))
                                                         .Resize(64, true)
                                                         .ToU64()
                                                         .value_or(0));
                const auto lo = static_cast<int64_t>(EvalStaticLogic(*ud.lsb, 0)
                                                         .value_or(Logic4::Zero(32, true))
                                                         .Resize(64, true)
                                                         .ToU64()
                                                         .value_or(0));
                fixed_arr_sz = static_cast<uint32_t>(std::abs(hi - lo) + 1);
              }
            }
          }
          ClassId fcid = ClassId::Invalid();
          if (hk == ir::HvlKind::kClassObject) {
            if (const auto fit = design_.class_by_name.find(frt.type_name);
                fit != design_.class_by_name.end()) {
              fcid = fit->second;
            }
          }
          ir::RandQualifier rqual = ir::RandQualifier::kNone;
          if (f.rand_qual == lang::AstRandQual::kRand) {
            rqual = ir::RandQualifier::kRand;
          } else if (f.rand_qual == lang::AstRandQual::kRandc) {
            rqual = ir::RandQualifier::kRandc;
          }
          const auto fidx = static_cast<uint32_t>(def.fields.size());
          def.field_index.emplace(f.name, fidx);
          def.fields.push_back(ir::ClassFieldMeta{
              .name = f.name,
              .field_index = fidx,
              .width = is_array ? 64u : frt.width,
              .is_signed = is_array ? false : frt.is_signed,
              .four_state = frt.four_state,
              .hvl_kind = hk,
              .class_id = fcid,
              .rand_qual = rqual,
              .is_array = is_array,
              .is_dynamic_array = is_dyn_array,
              .fixed_array_size = fixed_arr_sz,
              .elem_width = frt.width,
              .elem_signed = frt.is_signed,
              .init_val = is_array ? Logic4::Zero(64, false) : DefaultInitForType(frt),
          });
        }
      }
      current_class_ = ClassId::Invalid();
    }

    // 3. Collect out-of-block constraints (`constraint Cls::name { ... }`) & build
    // ConstraintClassIR.
    BuildAllConstraintClassIrs();
  }

  void CollectOutOfBlockConstraints(const lang::ElaboratedInstance& inst,
                                    std::vector<const lang::ConstraintDecl*>& out) const {
    for (const lang::ConstraintDecl* c : inst.out_of_block_constraints) {
      out.push_back(c);
    }
    for (const lang::ElaboratedInstance& ch : inst.children) {
      CollectOutOfBlockConstraints(ch, out);
    }
  }

  void BuildAllConstraintClassIrs() {
    std::vector<const lang::ConstraintDecl*> out_of_block;
    out_of_block.reserve(elab_.unit_constraints.size());
    for (const lang::ConstraintDecl* c : elab_.unit_constraints) {
      out_of_block.push_back(c);
    }
    for (const auto& [pname, pdecl] : elab_.packages) {
      (void)pname;
      for (const lang::ModuleItem& item : pdecl->items) {
        if (const auto* c = std::get_if<lang::ConstraintDecl>(&item.node); c != nullptr) {
          out_of_block.push_back(c);
        }
      }
    }
    for (const lang::ElaboratedInstance& root : elab_.roots) {
      CollectOutOfBlockConstraints(root, out_of_block);
    }

    for (size_t i = 0; i < design_.classes.size(); ++i) {
      const ir::SimClassDef& def = design_.classes[i];
      std::vector<size_t> chain;
      size_t cur = i;
      for (size_t guard = 0; guard < 32; ++guard) {
        chain.push_back(cur);
        if (!design_.classes[cur].base_class.IsValid()) {
          break;
        }
        cur = design_.classes[cur].base_class.Index();
      }
      std::ranges::reverse(chain);

      bool has_crv = false;
      for (const ir::ClassFieldMeta& fm : def.fields) {
        if (fm.rand_qual != ir::RandQualifier::kNone) {
          has_crv = true;
          break;
        }
      }

      // Collect constraints in inheritance order (derived name overrides base name).
      std::vector<std::string> block_order;
      std::unordered_map<std::string, const lang::ConstraintDecl*> block_by_name;
      for (size_t ci : chain) {
        const lang::ClassDecl* cdecl = class_ast_by_id_[ci];
        for (const lang::ConstraintDecl& cd : cdecl->constraints) {
          if (cd.is_extern && cd.items.empty()) {
            continue;
          }
          if (!block_by_name.contains(cd.name)) {
            block_order.push_back(cd.name);
          }
          block_by_name[cd.name] = &cd;
          has_crv = true;
        }
        for (const lang::ConstraintDecl* oob : out_of_block) {
          if (oob->class_scope == cdecl->name) {
            if (!block_by_name.contains(oob->name)) {
              block_order.push_back(oob->name);
            }
            block_by_name[oob->name] = oob;
            has_crv = true;
          }
        }
      }

      if (!has_crv) {
        continue;
      }

      ir::ConstraintClassIR ccir;
      ccir.class_id = def.id;
      ccir.name = def.name;
      for (const ir::ClassFieldMeta& fm : def.fields) {
        ccir.fields.push_back(ir::RandFieldDecl{
            .name = fm.name,
            .field_index = fm.field_index,
            .width = fm.is_array ? fm.elem_width : fm.width,
            .is_signed = fm.is_array ? fm.elem_signed : fm.is_signed,
            .qual = fm.rand_qual,
            .is_array = fm.is_array,
            .is_dynamic_array = fm.is_dynamic_array,
            .fixed_array_size = fm.fixed_array_size,
            .elem_width = fm.elem_width,
            .elem_signed = fm.elem_signed,
            .loc = SourceLoc::Unknown(),
        });
      }

      current_class_ = def.id;
      std::vector<std::pair<std::string, ir::IrExprPtr>> unused_captures;
      for (const std::string& bname : block_order) {
        const lang::ConstraintDecl* cd = block_by_name[bname];
        ir::ConstraintBlockIR blk;
        blk.name = cd->name;
        blk.is_soft = cd->is_soft;
        blk.enabled_by_default = true;
        blk.loc = cd->loc;
        std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
        for (const lang::AstConstraintItem& item : cd->items) {
          if (auto lowered = LowerConstraintItem(item, &def, nullptr, std::nullopt, nullptr, "",
                                                 iter_vars, unused_captures);
              lowered.has_value()) {
            blk.items.push_back(std::move(*lowered));
          }
        }
        ccir.constraints.push_back(std::move(blk));
      }
      current_class_ = ClassId::Invalid();
      design_.constraint_classes.push_back(std::move(ccir));
    }
  }

  Result<ir::ConstraintExprPtr> LowerConstraintExpr(
      const lang::Expr& expr, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
    auto make_node = [&](ir::ConstraintExprVariant v) -> ir::ConstraintExprPtr {
      return std::make_shared<ir::ConstraintExpr>(
          ir::ConstraintExpr{.node = std::move(v), .loc = expr.loc});
    };
    auto capture_outer = [&](const lang::Expr& cap_expr, const std::string& hint_name,
                             uint32_t width, bool is_signed) -> Result<ir::ConstraintExprPtr> {
      SVL_ASSIGN_OR_RETURN(ir::IrExprPtr lowered_outer,
                           LowerExpr(cap_expr, sidx, fb, nullptr, pkg_ctx));
      const std::string cap_key =
          fmt::format("__cap_{}_{}", captures.size(), hint_name.empty() ? "v" : hint_name);
      captures.emplace_back(cap_key, std::move(lowered_outer));
      return make_node(ir::CVarRefExpr{.name = cap_key, .width = width, .is_signed = is_signed});
    };

    if (const auto* lit = std::get_if<lang::IntLiteralExpr>(&expr.node); lit != nullptr) {
      auto parsed = Logic4::ParseSvLiteral(lit->raw);
      if (!parsed.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kCompile,
                                           fmt::format("invalid SV integer literal '{}'", lit->raw),
                                           expr.loc));
      }
      return make_node(ir::CConstExpr{.value = std::move(*parsed)});
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
      // 1. `foreach` iterator variable
      if (const auto iit = iter_vars.find(id->name); iit != iter_vars.end()) {
        return make_node(ir::CVarRefExpr{
            .name = id->name, .width = iit->second.first, .is_signed = iit->second.second});
      }
      // 2. Target class field
      if (target_cls != nullptr) {
        if (const auto fit = target_cls->field_index.find(id->name);
            fit != target_cls->field_index.end()) {
          const ir::ClassFieldMeta& fm = target_cls->fields[fit->second];
          return make_node(
              ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed});
        }
        // Class value parameter
        if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
          const auto& vmap = class_param_envs_[current_class_.Index()].val_params;
          if (const auto pit = vmap.find(id->name); pit != vmap.end()) {
            return make_node(ir::CConstExpr{.value = pit->second});
          }
        }
      }
      // 3. Ad-hoc `std::randomize` target
      if (adhoc_fields != nullptr) {
        if (const auto ait = adhoc_fields->find(id->name); ait != adhoc_fields->end()) {
          return make_node(ir::CVarRefExpr{.name = ait->second.name,
                                           .width = ait->second.width,
                                           .is_signed = ait->second.is_signed});
        }
      }
      // 4. Compile-time parameter / enum constant in scope
      if (sidx.has_value() && scopes_[*sidx].elab != nullptr) {
        const ScopeContext& sc = scopes_[*sidx];
        if (const auto pit = sc.elab->params.find(id->name); pit != sc.elab->params.end()) {
          if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
            return make_node(ir::CConstExpr{.value = *lv});
          }
        }
        if (const auto eit = sc.elab->enum_constants.find(id->name);
            eit != sc.elab->enum_constants.end()) {
          return make_node(ir::CConstExpr{.value = eit->second});
        }
      }
      // 5. Capture outer local or module signal (for inline `with { x == limit; }`)
      uint32_t w = 32;
      bool is_s = true;
      if (fb != nullptr) {
        if (const auto lit_t = fb->type_by_name.find(id->name); lit_t != fb->type_by_name.end()) {
          w = lit_t->second.width;
          is_s = lit_t->second.is_signed;
        }
      }
      if (sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signals.find(id->name);
            sit != scopes_[*sidx].signals.end()) {
          w = design_.signals[sit->second.Index()].width;
          is_s = design_.signals[sit->second.Index()].is_signed;
        }
      }
      if (sidx.has_value() || fb != nullptr) {
        return capture_outer(expr, id->name, w, is_s);
      }
      return make_node(ir::CVarRefExpr{.name = id->name, .width = 32, .is_signed = true});
    }
    if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
      if (std::holds_alternative<lang::ThisExpr>(mem->base->node) && target_cls != nullptr) {
        if (const auto fit = target_cls->field_index.find(mem->member);
            fit != target_cls->field_index.end()) {
          const ir::ClassFieldMeta& fm = target_cls->fields[fit->second];
          return make_node(
              ir::CVarRefExpr{.name = fm.name, .width = fm.width, .is_signed = fm.is_signed});
        }
      }
      if (mem->member == "size") {
        if (const auto* aid = std::get_if<lang::IdentExpr>(&mem->base->node); aid != nullptr) {
          return make_node(ir::CArraySizeExpr{.array_name = aid->name});
        }
      }
      if (sidx.has_value() || fb != nullptr) {
        return capture_outer(expr, mem->member, 32, true);
      }
      return make_node(ir::CVarRefExpr{.name = mem->member, .width = 32, .is_signed = true});
    }
    if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
      if (const auto* aid = std::get_if<lang::IdentExpr>(&ix->base->node); aid != nullptr) {
        uint32_t ew = 32;
        bool es = false;
        bool is_arr = false;
        if (target_cls != nullptr) {
          if (const auto fit = target_cls->field_index.find(aid->name);
              fit != target_cls->field_index.end()) {
            const ir::ClassFieldMeta& fm = target_cls->fields[fit->second];
            if (fm.is_array) {
              is_arr = true;
              ew = fm.elem_width;
              es = fm.elem_signed;
            }
          }
        }
        if (is_arr) {
          SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ie,
                               LowerConstraintExpr(*ix->index, target_cls, adhoc_fields, sidx, fb,
                                                   pkg_ctx, iter_vars, captures));
          return make_node(ir::CArrayIndexExpr{.array_name = aid->name,
                                               .index = std::move(ie),
                                               .elem_width = ew,
                                               .elem_signed = es});
        }
      }
      // Single-bit select `x[k]`
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e,
                           LowerConstraintExpr(*ix->base, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      const uint32_t bit_idx = static_cast<uint32_t>(EvalStaticLogic(*ix->index, sidx.value_or(0))
                                                         .value_or(Logic4::Zero(32))
                                                         .ToU64()
                                                         .value_or(0));
      return make_node(ir::CSliceExpr{.base = std::move(base_e), .msb = bit_idx, .lsb = bit_idx});
    }
    if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr base_e,
                           LowerConstraintExpr(*sl->base, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      const uint32_t lhs_v = static_cast<uint32_t>(EvalStaticLogic(*sl->lhs, sidx.value_or(0))
                                                       .value_or(Logic4::Zero(32))
                                                       .ToU64()
                                                       .value_or(0));
      const uint32_t rhs_v = static_cast<uint32_t>(EvalStaticLogic(*sl->rhs, sidx.value_or(0))
                                                       .value_or(Logic4::Zero(32))
                                                       .ToU64()
                                                       .value_or(0));
      uint32_t msb = lhs_v;
      uint32_t lsb = rhs_v;
      if (sl->kind == lang::SliceKind::kIndexedPlus) {
        lsb = lhs_v;
        msb = lhs_v + (rhs_v > 0 ? rhs_v - 1u : 0u);
      } else if (sl->kind == lang::SliceKind::kIndexedMinus) {
        msb = lhs_v;
        lsb = (lhs_v + 1u >= rhs_v) ? (lhs_v + 1u - rhs_v) : 0u;
      } else if (msb < lsb) {
        std::swap(msb, lsb);
      }
      return make_node(ir::CSliceExpr{.base = std::move(base_e), .msb = msb, .lsb = lsb});
    }
    if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node); u != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op,
                           LowerConstraintExpr(*u->operand, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      ir::CUnaryOp cop = ir::CUnaryOp::kPlus;
      switch (u->op) {
        case lang::UnaryOp::kPlus:
          cop = ir::CUnaryOp::kPlus;
          break;
        case lang::UnaryOp::kMinus:
          cop = ir::CUnaryOp::kMinus;
          break;
        case lang::UnaryOp::kBitNot:
          cop = ir::CUnaryOp::kBitNot;
          break;
        case lang::UnaryOp::kLogNot:
          cop = ir::CUnaryOp::kLogNot;
          break;
        case lang::UnaryOp::kRedAnd:
          cop = ir::CUnaryOp::kRedAnd;
          break;
        case lang::UnaryOp::kRedNand:
          cop = ir::CUnaryOp::kRedNand;
          break;
        case lang::UnaryOp::kRedOr:
          cop = ir::CUnaryOp::kRedOr;
          break;
        case lang::UnaryOp::kRedNor:
          cop = ir::CUnaryOp::kRedNor;
          break;
        case lang::UnaryOp::kRedXor:
          cop = ir::CUnaryOp::kRedXor;
          break;
        case lang::UnaryOp::kRedXnor:
          cop = ir::CUnaryOp::kRedXnor;
          break;
        default:
          break;
      }
      return make_node(ir::CUnaryExpr{.op = cop, .operand = std::move(op)});
    }
    if (const auto* b = std::get_if<lang::BinaryExpr>(&expr.node); b != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr le,
                           LowerConstraintExpr(*b->lhs, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                               iter_vars, captures));
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr re,
                           LowerConstraintExpr(*b->rhs, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                               iter_vars, captures));
      ir::CBinaryOp cop = ir::CBinaryOp::kAdd;
      switch (b->op) {
        case lang::BinaryOp::kAdd:
          cop = ir::CBinaryOp::kAdd;
          break;
        case lang::BinaryOp::kSub:
          cop = ir::CBinaryOp::kSub;
          break;
        case lang::BinaryOp::kMul:
          cop = ir::CBinaryOp::kMul;
          break;
        case lang::BinaryOp::kDiv:
          cop = ir::CBinaryOp::kDiv;
          break;
        case lang::BinaryOp::kMod:
          cop = ir::CBinaryOp::kMod;
          break;
        case lang::BinaryOp::kBitAnd:
          cop = ir::CBinaryOp::kBitAnd;
          break;
        case lang::BinaryOp::kBitOr:
          cop = ir::CBinaryOp::kBitOr;
          break;
        case lang::BinaryOp::kBitXor:
          cop = ir::CBinaryOp::kBitXor;
          break;
        case lang::BinaryOp::kBitXnor:
          cop = ir::CBinaryOp::kBitXnor;
          break;
        case lang::BinaryOp::kLogAnd:
          cop = ir::CBinaryOp::kLogAnd;
          break;
        case lang::BinaryOp::kLogOr:
          cop = ir::CBinaryOp::kLogOr;
          break;
        case lang::BinaryOp::kImplies:
          cop = ir::CBinaryOp::kImplies;
          break;
        case lang::BinaryOp::kIff:
          cop = ir::CBinaryOp::kIff;
          break;
        case lang::BinaryOp::kEq:
        case lang::BinaryOp::kCaseEq:
        case lang::BinaryOp::kWildEq:
          cop = ir::CBinaryOp::kEq;
          break;
        case lang::BinaryOp::kNeq:
        case lang::BinaryOp::kCaseNeq:
        case lang::BinaryOp::kWildNeq:
          cop = ir::CBinaryOp::kNeq;
          break;
        case lang::BinaryOp::kLt:
          cop = ir::CBinaryOp::kLt;
          break;
        case lang::BinaryOp::kLe:
          cop = ir::CBinaryOp::kLe;
          break;
        case lang::BinaryOp::kGt:
          cop = ir::CBinaryOp::kGt;
          break;
        case lang::BinaryOp::kGe:
          cop = ir::CBinaryOp::kGe;
          break;
        case lang::BinaryOp::kShl:
          cop = ir::CBinaryOp::kShl;
          break;
        case lang::BinaryOp::kShr:
          cop = ir::CBinaryOp::kShr;
          break;
        case lang::BinaryOp::kAShl:
          cop = ir::CBinaryOp::kAShl;
          break;
        case lang::BinaryOp::kAShr:
          cop = ir::CBinaryOp::kAShr;
          break;
        default:
          cop = ir::CBinaryOp::kAdd;
          break;
      }
      return make_node(ir::CBinaryExpr{.op = cop, .lhs = std::move(le), .rhs = std::move(re)});
    }
    if (const auto* t = std::get_if<lang::TernaryExpr>(&expr.node); t != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ce,
                           LowerConstraintExpr(*t->cond, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te,
                           LowerConstraintExpr(*t->then_expr, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr ee,
                           LowerConstraintExpr(*t->else_expr, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      return make_node(ir::CTernaryExpr{
          .cond = std::move(ce), .then_expr = std::move(te), .else_expr = std::move(ee)});
    }
    if (const auto* ie = std::get_if<lang::InsideExpr>(&expr.node); ie != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr val,
                           LowerConstraintExpr(*ie->value, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      ir::CInsideExpr out;
      out.value = std::move(val);
      for (const lang::InsideRange& r : ie->ranges) {
        SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo,
                             LowerConstraintExpr(*r.low, target_cls, adhoc_fields, sidx, fb,
                                                 pkg_ctx, iter_vars, captures));
        ir::ConstraintExprPtr hi;
        if (r.high != nullptr) {
          SVL_ASSIGN_OR_RETURN(hi, LowerConstraintExpr(*r.high, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
        }
        out.ranges.push_back(ir::CInsideRange{.low = std::move(lo),
                                              .high = std::move(hi),
                                              .is_tol_plus_minus = r.is_tol_plus_minus,
                                              .is_tol_plus_pct = r.is_tol_plus_pct});
      }
      return make_node(std::move(out));
    }
    if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node); cast != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr op,
                           LowerConstraintExpr(*cast->operand, target_cls, adhoc_fields, sidx, fb,
                                               pkg_ctx, iter_vars, captures));
      ir::CCastExpr cc;
      cc.operand = std::move(op);
      if (cast->target_type == "signed") {
        cc.target_signed = true;
      } else if (cast->target_type == "unsigned") {
        cc.target_signed = false;
      } else if (cast->target_type == "int") {
        cc.target_width = 32;
        cc.target_signed = true;
      } else if (cast->target_type == "byte") {
        cc.target_width = 8;
        cc.target_signed = true;
      } else if (cast->target_type == "shortint") {
        cc.target_width = 16;
        cc.target_signed = true;
      } else if (cast->target_type == "longint") {
        cc.target_width = 64;
        cc.target_signed = true;
      } else if (cast->width_expr != nullptr) {
        cc.target_width = static_cast<uint32_t>(EvalStaticLogic(*cast->width_expr, sidx.value_or(0))
                                                    .value_or(Logic4::FromU64(32, 32))
                                                    .ToU64()
                                                    .value_or(32));
      }
      return make_node(std::move(cc));
    }
    if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
      if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
          mem != nullptr && mem->member == "size") {
        if (const auto* aid = std::get_if<lang::IdentExpr>(&mem->base->node); aid != nullptr) {
          return make_node(ir::CArraySizeExpr{.array_name = aid->name});
        }
      }
      if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
          cid != nullptr && !call->args.empty()) {
        std::optional<ir::CSysFunc> kind;
        if (cid->name == "$onehot") {
          kind = ir::CSysFunc::kOneHot;
        } else if (cid->name == "$onehot0") {
          kind = ir::CSysFunc::kOneHot0;
        } else if (cid->name == "$countones") {
          kind = ir::CSysFunc::kCountOnes;
        } else if (cid->name == "$clog2") {
          kind = ir::CSysFunc::kClog2;
        } else if (cid->name == "$signed") {
          kind = ir::CSysFunc::kSigned;
        } else if (cid->name == "$unsigned") {
          kind = ir::CSysFunc::kUnsigned;
        }
        if (kind.has_value()) {
          SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr arg,
                               LowerConstraintExpr(*call->args[0], target_cls, adhoc_fields, sidx,
                                                   fb, pkg_ctx, iter_vars, captures));
          return make_node(ir::CSysFuncExpr{.kind = *kind, .arg = std::move(arg)});
        }
      }
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unsupported expression inside constraint", expr.loc));
  }

  Result<ir::ConstraintItem> LowerConstraintItem(
      const lang::AstConstraintItem& item, const ir::SimClassDef* target_cls,
      const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
      std::optional<size_t> sidx, LocalFrameBuilder* fb, const std::string& pkg_ctx,
      std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
      std::vector<std::pair<std::string, ir::IrExprPtr>>& captures) {
    return std::visit(
        [&](const auto& node) -> Result<ir::ConstraintItem> {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::AstConstraintExpr>) {
            SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr e,
                                 LowerConstraintExpr(*node.expr, target_cls, adhoc_fields, sidx, fb,
                                                     pkg_ctx, iter_vars, captures));
            return ir::ConstraintItem{
                .node = ir::ConstraintExprItem{.expr = std::move(e), .is_soft = node.is_soft},
                .loc = item.loc,
            };
          } else if constexpr (std::is_same_v<T, lang::AstDistConstraint>) {
            SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr tgt,
                                 LowerConstraintExpr(*node.target, target_cls, adhoc_fields, sidx,
                                                     fb, pkg_ctx, iter_vars, captures));
            ir::DistConstraintItem dc;
            dc.target = std::move(tgt);
            dc.is_soft = node.is_soft;
            for (const lang::AstDistItem& di : node.items) {
              SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr lo,
                                   LowerConstraintExpr(*di.low, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
              ir::ConstraintExprPtr hi;
              if (di.high != nullptr) {
                SVL_ASSIGN_OR_RETURN(
                    hi, LowerConstraintExpr(*di.high, target_cls, adhoc_fields, sidx, fb, pkg_ctx,
                                            iter_vars, captures));
              }
              SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr w,
                                   LowerConstraintExpr(*di.weight, target_cls, adhoc_fields, sidx,
                                                       fb, pkg_ctx, iter_vars, captures));
              dc.items.push_back(ir::DistItemIR{
                  .low = std::move(lo),
                  .high = std::move(hi),
                  .weight = std::move(w),
                  .kind = di.is_per_range ? ir::DistWeightKind::kPerRange
                                          : ir::DistWeightKind::kPerValue,
              });
            }
            return ir::ConstraintItem{.node = std::move(dc), .loc = item.loc};
          } else if constexpr (std::is_same_v<T, lang::AstSolveOrder>) {
            return ir::ConstraintItem{
                .node = ir::SolveOrderItem{.before = node.before, .after = node.after},
                .loc = item.loc,
            };
          } else if constexpr (std::is_same_v<T, lang::AstImplicationConstraint>) {
            SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr c,
                                 LowerConstraintExpr(*node.cond, target_cls, adhoc_fields, sidx, fb,
                                                     pkg_ctx, iter_vars, captures));
            ir::ImplicationConstraintItem imp;
            imp.cond = std::move(c);
            for (const lang::AstConstraintItem& sub : node.body) {
              SVL_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                   LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
              imp.body.push_back(std::move(sub_ir));
            }
            return ir::ConstraintItem{.node = std::move(imp), .loc = item.loc};
          } else if constexpr (std::is_same_v<T, lang::AstIfElseConstraint>) {
            SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr c,
                                 LowerConstraintExpr(*node.cond, target_cls, adhoc_fields, sidx, fb,
                                                     pkg_ctx, iter_vars, captures));
            ir::IfElseConstraintItem ie;
            ie.cond = std::move(c);
            for (const lang::AstConstraintItem& sub : node.then_body) {
              SVL_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                   LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
              ie.then_body.push_back(std::move(sub_ir));
            }
            for (const lang::AstConstraintItem& sub : node.else_body) {
              SVL_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                   LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
              ie.else_body.push_back(std::move(sub_ir));
            }
            return ir::ConstraintItem{.node = std::move(ie), .loc = item.loc};
          } else if constexpr (std::is_same_v<T, lang::AstUniqueConstraint>) {
            ir::UniqueConstraintItem uq;
            for (const lang::ExprPtr& t : node.targets) {
              SVL_ASSIGN_OR_RETURN(ir::ConstraintExprPtr te,
                                   LowerConstraintExpr(*t, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
              uq.targets.push_back(std::move(te));
            }
            return ir::ConstraintItem{.node = std::move(uq), .loc = item.loc};
          } else if constexpr (std::is_same_v<T, lang::AstForeachConstraint>) {
            ir::ForeachConstraintItem fe;
            fe.array_name = node.array_name;
            fe.iter_var = node.iter_var;
            const auto prev = iter_vars;
            iter_vars.insert_or_assign(node.iter_var, std::make_pair(32u, true));
            for (const lang::AstConstraintItem& sub : node.body) {
              SVL_ASSIGN_OR_RETURN(ir::ConstraintItem sub_ir,
                                   LowerConstraintItem(sub, target_cls, adhoc_fields, sidx, fb,
                                                       pkg_ctx, iter_vars, captures));
              fe.body.push_back(std::move(sub_ir));
            }
            iter_vars = prev;
            return ir::ConstraintItem{.node = std::move(fe), .loc = item.loc};
          }
        },
        item.node);
  }

  const ir::SimClassDef* InferClassDefOfExpr(const lang::Expr& e, std::optional<size_t> sidx,
                                             const LocalFrameBuilder* fb) const {
    if (std::holds_alternative<lang::ThisExpr>(e.node) && current_class_.IsValid()) {
      return &design_.classes[current_class_.Index()];
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
      if (fb != nullptr) {
        if (const auto it = fb->slot_by_name.find(id->name); it != fb->slot_by_name.end()) {
          const ClassId cid = (*fb->slots)[it->second].class_id;
          if (cid.IsValid()) {
            return &design_.classes[cid.Index()];
          }
        }
      }
      if (sidx.has_value()) {
        if (const auto it = scopes_[*sidx].signals.find(id->name);
            it != scopes_[*sidx].signals.end()) {
          const ClassId cid = design_.signals[it->second.Index()].class_id;
          if (cid.IsValid()) {
            return &design_.classes[cid.Index()];
          }
        }
      }
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cur = design_.classes[current_class_.Index()];
        if (const auto fit = cur.field_index.find(id->name); fit != cur.field_index.end()) {
          const ClassId cid = cur.fields[fit->second].class_id;
          if (cid.IsValid()) {
            return &design_.classes[cid.Index()];
          }
        }
      }
    }
    return nullptr;
  }

  Result<ir::RandomizeIrExpr> LowerRandomizeCall(const lang::CallExpr& call,
                                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx) {
    ir::RandomizeIrExpr re;
    const ir::SimClassDef* target_cls = nullptr;
    std::unordered_map<std::string, ir::RandFieldDecl> adhoc_map;

    if (const auto* id = std::get_if<lang::IdentExpr>(&call.callee->node);
        id != nullptr && id->name == "randomize") {
      if (id->package_scope == "std" || (!current_class_.IsValid() && !call.args.empty())) {
        re.is_std_randomize = true;
        for (size_t i = 0; i < call.args.size(); ++i) {
          SVL_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call.args[i], sidx, fb));
          std::string tname = fmt::format("__arg_{}", i);
          if (const auto* aid = std::get_if<lang::IdentExpr>(&call.args[i]->node); aid != nullptr) {
            tname = aid->name;
          }
          ir::RandFieldDecl decl{
              .name = tname,
              .field_index = static_cast<uint32_t>(i),
              .width = lv.width,
              .is_signed = lv.is_signed,
              .qual = ir::RandQualifier::kRand,
              .loc = call.args[i]->loc,
          };
          adhoc_map.emplace(tname, decl);
          re.std_targets.push_back(std::move(lv));
          re.std_target_names.push_back(tname);
          re.std_target_decls.push_back(std::move(decl));
        }
      } else {
        // Bare `randomize()` inside a class method -> `this.randomize()`.
        re.is_std_randomize = false;
        re.receiver = std::make_unique<ir::IrExpr>(
            ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = call.callee->loc});
        if (current_class_.IsValid()) {
          target_cls = &design_.classes[current_class_.Index()];
        }
      }
    } else if (const auto* mem = std::get_if<lang::MemberExpr>(&call.callee->node);
               mem != nullptr && mem->member == "randomize") {
      re.is_std_randomize = false;
      target_cls = InferClassDefOfExpr(*mem->base, sidx, fb);
      SVL_ASSIGN_OR_RETURN(re.receiver, LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
    }

    if (call.has_with_clause) {
      ir::ConstraintBlockIR blk;
      blk.name = "__inline_with";
      blk.enabled_by_default = true;
      std::unordered_map<std::string, std::pair<uint32_t, bool>> iter_vars;
      for (const lang::AstConstraintItem& item : call.with_constraints) {
        SVL_ASSIGN_OR_RETURN(
            ir::ConstraintItem ci,
            LowerConstraintItem(item, target_cls, re.is_std_randomize ? &adhoc_map : nullptr, sidx,
                                fb, pkg_ctx, iter_vars, re.captured_state));
        blk.items.push_back(std::move(ci));
      }
      re.inline_constraint = std::move(blk);
    }
    return re;
  }

  void BindDefaultClassParams(ClassId cid, const lang::ClassDecl& cls) {
    ClassParamEnv& penv = class_param_envs_[cid.Index()];
    for (const lang::ParamDecl& p : cls.params) {
      if (p.is_type_param) {
        penv.type_params.insert_or_assign(p.name, ResolveAstTypeQuick(p.type, std::nullopt));
      } else if (p.default_value != nullptr) {
        if (auto cv = EvalStaticLogic(*p.default_value, 0); cv.has_value()) {
          penv.val_params.insert_or_assign(p.name, *cv);
        }
      }
    }
  }

  std::optional<uint32_t> RegisterEnumType(const lang::ResolvedType& rt) {
    if (rt.enum_members.empty()) {
      return std::nullopt;
    }
    std::string key = rt.type_name + "|";
    for (const auto& [mname, mval] : rt.enum_members) {
      key += mname + "=" + mval.FormatCompactSv() + ";";
    }
    if (const auto it = enum_by_key_.find(key); it != enum_by_key_.end()) {
      return it->second;
    }
    const auto eid = static_cast<uint32_t>(design_.enums.size());
    design_.enums.push_back(ir::SimEnumDef{
        .id = eid,
        .name = rt.type_name,
        .width = rt.width,
        .is_signed = rt.is_signed,
        .members = rt.enum_members,
    });
    enum_by_key_.emplace(std::move(key), eid);
    return eid;
  }

  uint32_t AddLocalSlot(LocalFrameBuilder& fb, std::string name, const lang::ResolvedType& rt,
                        Logic4 init) {
    const ir::HvlKind hk = ClassifyHvlKind(rt, {});
    ClassId cid = ClassId::Invalid();
    std::optional<uint32_t> cgid;
    if (hk == ir::HvlKind::kClassObject) {
      if (const auto cit = design_.class_by_name.find(rt.type_name);
          cit != design_.class_by_name.end()) {
        cid = cit->second;
      }
    } else if (hk == ir::HvlKind::kCovergroup) {
      if (const auto git = design_.covergroup_by_name.find(rt.type_name);
          git != design_.covergroup_by_name.end()) {
        cgid = git->second;
      }
    }
    const std::optional<uint32_t> eid = RegisterEnumType(rt);
    return fb.AddSlot(std::move(name), rt, std::move(init), hk, cid, eid, cgid);
  }

  ir::HvlKind ClassifyHvlKind(const lang::ResolvedType& rt,
                              const std::vector<lang::ResolvedUnpackedDim>& udims) const {
    if (!udims.empty()) {
      if (udims[0].kind == lang::RangeDim::Kind::kQueue)
        return ir::HvlKind::kQueue;
      if (udims[0].kind == lang::RangeDim::Kind::kDynamic)
        return ir::HvlKind::kDynArray;
      if (udims[0].kind == lang::RangeDim::Kind::kAssociative)
        return ir::HvlKind::kAssocArray;
    }
    if (rt.kind == lang::BaseTypeKind::kEvent)
      return ir::HvlKind::kEvent;
    if (rt.kind == lang::BaseTypeKind::kString)
      return ir::HvlKind::kString;
    if (rt.kind == lang::BaseTypeKind::kVirtualInterface)
      return ir::HvlKind::kVirtualInterface;
    if (rt.kind == lang::BaseTypeKind::kNamed) {
      if (rt.type_name == "semaphore")
        return ir::HvlKind::kSemaphore;
      if (rt.type_name == "mailbox")
        return ir::HvlKind::kMailbox;
      if (rt.type_name == "process")
        return ir::HvlKind::kProcess;
      if (design_.class_by_name.contains(rt.type_name))
        return ir::HvlKind::kClassObject;
      if (design_.covergroup_by_name.contains(rt.type_name))
        return ir::HvlKind::kCovergroup;
    }
    return ir::HvlKind::kNone;
  }

  // ===========================================================================
  // Pass 0b & 1c: IEEE 1800-2023 §19 Covergroup Registry & Body Lowering
  // ===========================================================================

  struct PendingCovergroup {
    uint32_t id = 0;
    const lang::CovergroupDecl* decl = nullptr;
    const lang::ElaboratedInstance* owner_inst = nullptr;
    ClassId owner_class = ClassId::Invalid();
  };

  void CollectCovergroupsFromInstance(const lang::ElaboratedInstance& inst) {
    for (const lang::CovergroupDecl* cg : inst.covergroups) {
      RegisterCovergroupEntry(cg, &inst, ClassId::Invalid());
    }
    for (const lang::ElaboratedInstance& ch : inst.children) {
      CollectCovergroupsFromInstance(ch);
    }
  }

  void RegisterCovergroupEntry(const lang::CovergroupDecl* cg,
                               const lang::ElaboratedInstance* owner_inst, ClassId owner_class) {
    if (cg == nullptr) {
      return;
    }
    const auto id = static_cast<uint32_t>(design_.covergroups.size());
    ir::SimCovergroup scg;
    scg.id = id;
    scg.name = cg->name;
    scg.owner_class = owner_class;
    scg.spec.name = cg->name;
    scg.spec.loc = cg->loc;
    design_.covergroups.push_back(std::move(scg));
    design_.covergroup_by_name.emplace(cg->name, id);
    pending_covergroups_.push_back(PendingCovergroup{
        .id = id, .decl = cg, .owner_inst = owner_inst, .owner_class = owner_class});
  }

  void PreRegisterAllCovergroups() {
    for (const auto& [name, cg] : elab_.unit_covergroups) {
      (void)name;
      RegisterCovergroupEntry(cg, nullptr, ClassId::Invalid());
    }
    for (const auto& [pname, pdecl] : elab_.packages) {
      (void)pname;
      for (const lang::ModuleItem& item : pdecl->items) {
        if (const auto* cg = std::get_if<lang::CovergroupDecl>(&item.node); cg != nullptr) {
          RegisterCovergroupEntry(cg, nullptr, ClassId::Invalid());
        }
      }
    }
    for (const lang::ElaboratedInstance& root : elab_.roots) {
      CollectCovergroupsFromInstance(root);
    }
    // Embedded covergroups inside classes create an implicit covergroup-typed field on the class!
    for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
      const lang::ClassDecl* cdecl = class_ast_by_id_[ci];
      ir::SimClassDef& cdef = design_.classes[ci];
      for (const lang::CovergroupDecl& cg : cdecl->covergroups) {
        RegisterCovergroupEntry(&cg, nullptr, cdef.id);
        const uint32_t cgid = design_.covergroups.back().id;
        if (!cdef.field_index.contains(cg.name)) {
          const auto fidx = static_cast<uint32_t>(cdef.fields.size());
          cdef.field_index.emplace(cg.name, fidx);
          cdef.fields.push_back(ir::ClassFieldMeta{
              .name = cg.name,
              .field_index = fidx,
              .width = 64,
              .is_signed = false,
              .four_state = false,
              .hvl_kind = ir::HvlKind::kCovergroup,
              .class_id = ClassId::Invalid(),
              .covergroup_id = cgid,
              .init_val = Logic4::Zero(64, false),
          });
        }
      }
    }
  }

  void ApplyCovOptions(const std::vector<lang::AstCovOptionAssign>& ast_opts,
                       std::optional<size_t> sidx, ir::CoverageOptionsIR& inst_opts,
                       ir::CoverageOptionsIR& type_opts) {
    for (const lang::AstCovOptionAssign& a : ast_opts) {
      ir::CoverageOptionsIR& dst = a.is_type_option ? type_opts : inst_opts;
      if (const auto* sl = std::get_if<lang::StringLiteralExpr>(&a.value->node); sl != nullptr) {
        if (a.name == "comment") {
          dst.comment = sl->value;
        } else if (a.name == "name") {
          dst.name = sl->value;
        }
        continue;
      }
      const auto cv = EvalStaticLogic(*a.value, sidx.value_or(0));
      if (!cv.has_value()) {
        continue;
      }
      const uint64_t val = cv->ToU64().value_or(0);
      if (a.name == "per_instance") {
        dst.per_instance = (val != 0u);
      } else if (a.name == "merge_instances") {
        dst.merge_instances = (val != 0u);
      } else if (a.name == "weight") {
        dst.weight = static_cast<uint32_t>(val);
      } else if (a.name == "goal") {
        dst.goal = static_cast<uint32_t>(val);
      } else if (a.name == "at_least") {
        dst.at_least = static_cast<uint32_t>(val);
      } else if (a.name == "auto_bin_max") {
        dst.auto_bin_max = static_cast<uint32_t>(val);
      } else if (a.name == "cross_num_print_missing") {
        dst.cross_num_print_missing = static_cast<uint32_t>(val);
      }
    }
  }

  ir::BinRangeIR LowerBinRange(const lang::AstBinRange& r, std::optional<size_t> sidx) {
    ir::BinRangeIR out;
    out.is_range = r.is_range;
    out.is_open_low = r.is_open_low;
    out.is_open_high = r.is_open_high;
    if (r.low != nullptr) {
      const Logic4 lv = EvalStaticLogic(*r.low, sidx.value_or(0)).value_or(Logic4::Zero(32, true));
      out.low = static_cast<int64_t>(lv.Resize(64, lv.IsSigned()).ToU64().value_or(0));
    }
    if (r.high != nullptr) {
      const Logic4 hv = EvalStaticLogic(*r.high, sidx.value_or(0)).value_or(Logic4::Zero(32, true));
      out.high = static_cast<int64_t>(hv.Resize(64, hv.IsSigned()).ToU64().value_or(0));
    } else if (!r.is_range) {
      out.high = out.low;
    }
    return out;
  }

  ir::CrossSelectExprPtr LowerCrossSelect(const lang::AstCrossSelectExpr& sel,
                                          std::optional<size_t> sidx) {
    return std::visit(
        [&](const auto& node) -> ir::CrossSelectExprPtr {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::AstCrossBinsof>) {
            ir::CrossBinsofExpr out;
            out.coverpoint = node.coverpoint;
            out.bin_name = node.bin_name;
            out.has_intersect = node.has_intersect;
            for (const lang::AstBinRange& r : node.intersect_ranges) {
              out.intersect_ranges.push_back(LowerBinRange(r, sidx));
            }
            return std::make_shared<ir::CrossSelectExpr>(
                ir::CrossSelectExpr{.node = std::move(out)});
          } else if constexpr (std::is_same_v<T, lang::AstCrossNot>) {
            return std::make_shared<ir::CrossSelectExpr>(ir::CrossSelectExpr{
                .node = ir::CrossSelectNot{.operand = LowerCrossSelect(*node.operand, sidx)}});
          } else {
            return std::make_shared<ir::CrossSelectExpr>(
                ir::CrossSelectExpr{.node = ir::CrossSelectBinOp{
                                        .op = node.is_or ? ir::CrossSelectBinOp::Op::kOr
                                                         : ir::CrossSelectBinOp::Op::kAnd,
                                        .lhs = LowerCrossSelect(*node.lhs, sidx),
                                        .rhs = LowerCrossSelect(*node.rhs, sidx),
                                    }});
          }
        },
        sel.node);
  }

  Status LowerAllCovergroupBodies() {
    for (const PendingCovergroup& pcg : pending_covergroups_) {
      ir::SimCovergroup& scg = design_.covergroups[pcg.id];
      const lang::CovergroupDecl& decl = *pcg.decl;

      std::optional<size_t> sidx;
      if (pcg.owner_inst != nullptr) {
        for (size_t i = 0; i < scopes_.size(); ++i) {
          if (scopes_[i].elab == pcg.owner_inst) {
            sidx = i;
            scg.owner_scope = scopes_[i].scope_id;
            break;
          }
        }
      }

      ApplyCovOptions(decl.options, sidx, scg.spec.options, scg.spec.type_options);

      // Lower `@(event)` sensitivity for automatic event-triggered covergroups.
      if (decl.event.has_value() && sidx.has_value()) {
        for (const lang::EventTerm& term : decl.event->terms) {
          if (const auto* id = std::get_if<lang::IdentExpr>(&term.expr->node); id != nullptr) {
            if (const auto sit = scopes_[*sidx].signals.find(id->name);
                sit != scopes_[*sidx].signals.end()) {
              ir::IrEdge edge = ir::IrEdge::kLevel;
              if (term.edge == lang::EdgeKind::kPosedge) {
                edge = ir::IrEdge::kPosedge;
              } else if (term.edge == lang::EdgeKind::kNegedge) {
                edge = ir::IrEdge::kNegedge;
              } else if (term.edge == lang::EdgeKind::kEdge) {
                edge = ir::IrEdge::kEdge;
              }
              scg.event_sensitivity.push_back(ir::Sensitivity{.signal = sit->second, .edge = edge});
            }
          }
        }
      }

      // Bind `with function sample(args...)` or constructor formal args into local frame.
      LocalFrameBuilder fb;
      fb.slots = &scg.sample_arg_slots;
      const auto& formal_list = !decl.sample_args.empty() ? decl.sample_args : decl.args;
      for (const lang::SubprogramArg& arg : formal_list) {
        const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, sidx);
        (void)AddLocalSlot(fb, arg.name, art, DefaultInitForType(art));
      }

      const ClassId saved_cls = current_class_;
      current_class_ = pcg.owner_class;

      for (const lang::AstCoverpointDecl& cp : decl.coverpoints) {
        SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cp_expr, LowerExpr(*cp.expr, sidx, &fb, nullptr, ""));
        ir::IrExprPtr iff_ir;
        if (cp.iff_expr != nullptr) {
          SVL_ASSIGN_OR_RETURN(iff_ir, LowerExpr(*cp.iff_expr, sidx, &fb, nullptr, ""));
        }

        // Infer coverpoint bitwidth & signedness from expression target.
        uint32_t cp_w = 32;
        bool cp_signed = false;
        if (const auto* id = std::get_if<lang::IdentExpr>(&cp.expr->node); id != nullptr) {
          if (const auto lit = fb.type_by_name.find(id->name); lit != fb.type_by_name.end()) {
            cp_w = lit->second.width;
            cp_signed = lit->second.is_signed;
          } else if (current_class_.IsValid()) {
            const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
            if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
              cp_w = cdef.fields[fit->second].width;
              cp_signed = cdef.fields[fit->second].is_signed;
            }
          } else if (sidx.has_value()) {
            if (const auto sit = scopes_[*sidx].signals.find(id->name);
                sit != scopes_[*sidx].signals.end()) {
              cp_w = design_.signals[sit->second.Index()].width;
              cp_signed = design_.signals[sit->second.Index()].is_signed;
            }
          }
        }

        ir::CoverpointIR cpir;
        cpir.name = cp.name;
        cpir.width = cp_w;
        cpir.is_signed = cp_signed;
        cpir.has_iff = (iff_ir != nullptr);
        cpir.loc = cp.loc;
        ApplyCovOptions(cp.options, sidx, cpir.options, cpir.type_options);

        for (const lang::AstBinDecl& b : cp.bins) {
          ir::BinSpecIR bspec;
          bspec.name = b.name;
          bspec.kind = static_cast<ir::BinKind>(b.kind);
          bspec.loc = b.loc;
          if (b.fixed_count != nullptr) {
            bspec.fixed_count =
                static_cast<uint32_t>(EvalStaticLogic(*b.fixed_count, sidx.value_or(0))
                                          .value_or(Logic4::FromU64(32, 1))
                                          .ToU64()
                                          .value_or(1));
          }
          for (const lang::AstBinRange& r : b.ranges) {
            bspec.ranges.push_back(LowerBinRange(r, sidx));
          }
          for (const auto& seq : b.transitions) {
            std::vector<ir::TransStepIR> ir_seq;
            for (const lang::AstTransStep& st : seq) {
              ir::TransStepIR irst;
              irst.repeat = static_cast<ir::TransRepeatKind>(st.repeat_kind);
              for (const lang::AstBinRange& vr : st.values) {
                irst.values.push_back(LowerBinRange(vr, sidx));
              }
              if (st.min_rep != nullptr) {
                irst.min_rep = static_cast<uint32_t>(EvalStaticLogic(*st.min_rep, sidx.value_or(0))
                                                         .value_or(Logic4::FromU64(32, 1))
                                                         .ToU64()
                                                         .value_or(1));
                irst.max_rep = irst.min_rep;
              }
              if (st.max_rep != nullptr) {
                irst.max_rep =
                    static_cast<uint32_t>(EvalStaticLogic(*st.max_rep, sidx.value_or(0))
                                              .value_or(Logic4::FromU64(32, irst.min_rep))
                                              .ToU64()
                                              .value_or(irst.min_rep));
              }
              ir_seq.push_back(std::move(irst));
            }
            bspec.transitions.push_back(std::move(ir_seq));
          }
          cpir.bins.push_back(std::move(bspec));
        }

        scg.spec.coverpoints.push_back(std::move(cpir));
        scg.runtime_coverpoints.push_back(ir::SimCoverpointRuntime{
            .name = cp.name,
            .width = cp_w,
            .is_signed = cp_signed,
            .expr = std::move(cp_expr),
            .iff_expr = std::move(iff_ir),
        });
      }

      for (const lang::AstCrossDecl& cx : decl.crosses) {
        ir::CrossIR cxir;
        cxir.name = cx.name;
        cxir.coverpoints = cx.coverpoints;
        cxir.loc = cx.loc;
        ApplyCovOptions(cx.options, sidx, cxir.options, cxir.type_options);
        for (const lang::AstCrossBinDecl& cb : cx.bins) {
          ir::CrossBinSpecIR cbspec;
          cbspec.name = cb.name;
          cbspec.kind = static_cast<ir::BinKind>(cb.kind);
          cbspec.loc = cb.loc;
          if (cb.select != nullptr) {
            cbspec.select = LowerCrossSelect(*cb.select, sidx);
          }
          cxir.bins.push_back(std::move(cbspec));
        }
        scg.spec.crosses.push_back(std::move(cxir));
      }

      current_class_ = saved_cls;
    }
    return OkStatus();
  }

  // ===========================================================================
  // Pass 1: Scope / Signal / Array / Inout-Alias Allocation
  // ===========================================================================

  Result<size_t> AllocateScopeTree(const lang::ElaboratedInstance& inst, ScopeId parent_scope,
                                   std::optional<size_t> parent_ctx_idx) {
    const ScopeId sid(static_cast<uint32_t>(design_.scopes.size()));
    design_.scopes.push_back(ir::SimScope{
        .id = sid,
        .parent = parent_scope,
        .name = inst.inst_name,
        .full_path = inst.full_path,
        .module_name = inst.module_name,
        .children = {},
        .signals = {},
        .arrays = {},
    });
    design_.scope_by_path.emplace(inst.full_path, sid);
    if (parent_scope.IsValid()) {
      design_.scopes[parent_scope.Index()].children.push_back(sid);
    }

    const size_t ctx_idx = scopes_.size();
    scopes_.push_back(ScopeContext{.scope_id = sid, .elab = &inst});
    if (parent_ctx_idx.has_value()) {
      scopes_[*parent_ctx_idx].child_scopes.emplace(inst.inst_name, ctx_idx);
    }

    // Resolve `inout` port bindings against parent scope BEFORE creating local signals.
    std::unordered_map<std::string, const lang::Expr*> port_conn_map;
    if (inst.inst_ast != nullptr && parent_ctx_idx.has_value()) {
      const lang::ModuleInstDecl& iast = *inst.inst_ast;
      for (size_t i = 0; i < iast.port_conns.size(); ++i) {
        const lang::NamedConn& nc = iast.port_conns[i];
        if (nc.is_wildcard) {
          // `.*`: connect every unconnected port to same-named signal in parent.
          for (const lang::ElaboratedSignal& p : inst.ports) {
            if (!port_conn_map.contains(p.name)) {
              port_conn_map.emplace(p.name, nullptr);  // nullptr sentinel = same-named parent sig.
            }
          }
        } else if (!nc.port_name.empty()) {
          port_conn_map.insert_or_assign(nc.port_name, nc.expr.get());
        } else if (i < inst.ports.size()) {
          port_conn_map.insert_or_assign(inst.ports[i].name, nc.expr.get());
        }
      }
    }

    // Allocate ports (and bind `inout` ports directly to parent physical `SimNet`s).
    for (const lang::ElaboratedSignal& port : inst.ports) {
      if (port.port_dir == lang::PortDir::kInout && parent_ctx_idx.has_value()) {
        const auto cit = port_conn_map.find(port.name);
        if (cit != port_conn_map.end()) {
          std::vector<InoutSlice> slices;
          if (cit->second == nullptr) {
            // Implicit `.name` or `.*` connection.
            SVL_RETURN_IF_ERROR(ResolveParentInoutByName(*parent_ctx_idx, port.name, 0,
                                                         port.type.width, port.loc, slices));
          } else {
            SVL_RETURN_IF_ERROR(
                ResolveParentInoutExpr(*parent_ctx_idx, *cit->second, 0, port.type.width, slices));
          }
          // Merge child port pull kind (`tri0`/`tri1`) onto every backing parent SimNet!
          const NetKind child_nk = ConvertNetKind(port.type.net_kind);
          for (const InoutSlice& sl : slices) {
            ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
            const NetKind merged = MergeNetKind(psig.net_kind, child_nk);
            psig.net_kind = merged;
            const NetId nid = EnsureBackingNet(sl.phys_sig);
            design_.nets[nid.Index()].kind = merged;
            if (merged == NetKind::kTri0) {
              psig.init_val = Logic4::Zero(psig.width, psig.is_signed);
            } else if (merged == NetKind::kTri1) {
              Logic4 ones = Logic4::Zero(psig.width, psig.is_signed);
              for (uint32_t b = 0; b < psig.width; ++b) {
                ones.SetBit(b, Bit4::kOne);
              }
              psig.init_val = std::move(ones);
            }
          }
          scopes_[ctx_idx].inout_aliases.emplace(port.name, std::move(slices));
          scopes_[ctx_idx].signal_types.emplace(port.name, port.type);
          continue;
        }
      }
      AllocateSignalOrArray(ctx_idx, port, /*is_port=*/true);
    }

    // Allocate internal signals & unpacked arrays.
    for (const lang::ElaboratedSignal& sig : inst.signals) {
      if (scopes_[ctx_idx].signals.contains(sig.name) ||
          scopes_[ctx_idx].inout_aliases.contains(sig.name)) {
        continue;
      }
      AllocateSignalOrArray(ctx_idx, sig, /*is_port=*/false);
    }

    // Recursively allocate children.
    for (const lang::ElaboratedInstance& child : inst.children) {
      SVL_RETURN_IF_ERROR(AllocateScopeTree(child, sid, ctx_idx));
    }

    return ctx_idx;
  }

  void AllocateSignalOrArray(size_t ctx_idx, const lang::ElaboratedSignal& esig, bool is_port) {
    ScopeContext& ctx = scopes_[ctx_idx];
    const std::string full_path = design_.scopes[ctx.scope_id.Index()].full_path + "." + esig.name;
    const ir::HvlKind hvl_kind = ClassifyHvlKind(esig.type, esig.unpacked_dims);

    if (!esig.unpacked_dims.empty() && hvl_kind == ir::HvlKind::kNone) {
      const ArrayId aid(static_cast<uint32_t>(design_.arrays.size()));
      std::vector<ir::ArrayDimInfo> dims;
      uint32_t total = 1;
      for (const lang::ResolvedUnpackedDim& d : esig.unpacked_dims) {
        dims.push_back(ir::ArrayDimInfo{.left = d.left, .right = d.right, .count = d.count});
        total *= std::max<uint32_t>(1, d.count);
      }
      design_.arrays.push_back(ir::SimArray{
          .id = aid,
          .scope = ctx.scope_id,
          .name = esig.name,
          .full_path = full_path,
          .elem_width = esig.type.width,
          .elem_signed = esig.type.is_signed,
          .elem_four_state = esig.type.four_state,
          .dims = std::move(dims),
          .total_elems = total,
          .elem_init = DefaultInitForType(esig.type),
          .loc = esig.loc,
      });
      design_.scopes[ctx.scope_id.Index()].arrays.push_back(aid);
      design_.array_by_path.emplace(full_path, aid);
      ctx.arrays.emplace(esig.name, aid);
      ctx.array_elem_types.emplace(esig.name, esig.type);
      return;
    }

    const SignalId sid(static_cast<uint32_t>(design_.signals.size()));
    std::vector<ir::StructFieldInfo> sfields;
    sfields.reserve(esig.type.struct_fields.size());
    for (const lang::ResolvedStructField& f : esig.type.struct_fields) {
      sfields.push_back(ir::StructFieldInfo{
          .name = f.name,
          .lsb_offset = f.lsb_offset,
          .width = f.width,
          .is_signed = f.is_signed,
          .four_state = f.four_state,
      });
    }
    const NetKind nk = ConvertNetKind(esig.type.net_kind);
    ClassId cid = ClassId::Invalid();
    std::optional<uint32_t> cgid;
    if (hvl_kind == ir::HvlKind::kClassObject) {
      if (const auto cit = design_.class_by_name.find(esig.type.type_name);
          cit != design_.class_by_name.end()) {
        cid = cit->second;
      }
    } else if (hvl_kind == ir::HvlKind::kCovergroup) {
      if (const auto git = design_.covergroup_by_name.find(esig.type.type_name);
          git != design_.covergroup_by_name.end()) {
        cgid = git->second;
      }
    }
    const bool key_is_str =
        !esig.unpacked_dims.empty() && esig.unpacked_dims[0].assoc_key_type == "string";
    const std::optional<uint32_t> enum_id = RegisterEnumType(esig.type);
    design_.signals.push_back(ir::SimSignal{
        .id = sid,
        .scope = ctx.scope_id,
        .name = esig.name,
        .full_path = full_path,
        .width = (hvl_kind != ir::HvlKind::kNone) ? 64u : esig.type.width,
        .msb = esig.type.msb,
        .lsb = esig.type.lsb,
        .is_signed = esig.type.is_signed,
        .four_state = (hvl_kind != ir::HvlKind::kNone) ? false : esig.type.four_state,
        .net_kind = nk,
        .hvl_kind = hvl_kind,
        .class_id = cid,
        .covergroup_id = cgid,
        .enum_id = enum_id,
        .hvl_key_is_string = key_is_str,
        .hvl_elem_is_string = (esig.type.kind == lang::BaseTypeKind::kString),
        .hvl_elem_width = esig.type.width,
        .hvl_elem_signed = esig.type.is_signed,
        .is_port = is_port,
        .is_input_port = (is_port && esig.port_dir == lang::PortDir::kInput),
        .is_inout = (esig.port_dir == lang::PortDir::kInout),
        .init_val = (hvl_kind != ir::HvlKind::kNone) ? Logic4::Zero(64, false)
                                                     : DefaultInitForType(esig.type),
        .backing_net = NetId::Invalid(),
        .struct_fields = std::move(sfields),
        .loc = esig.loc,
    });
    if (nk != NetKind::kVar) {
      (void)EnsureBackingNet(sid);
    }
    design_.scopes[ctx.scope_id.Index()].signals.push_back(sid);
    design_.signal_by_path.emplace(full_path, sid);
    ctx.signals.emplace(esig.name, sid);
    ctx.signal_types.emplace(esig.name, esig.type);
  }

  NetId EnsureBackingNet(SignalId sig_id) {
    ir::SimSignal& sig = design_.signals[sig_id.Index()];
    if (sig.backing_net.IsValid()) {
      return sig.backing_net;
    }
    const NetId nid(static_cast<uint32_t>(design_.nets.size()));
    const NetKind nk = (sig.net_kind != NetKind::kVar) ? sig.net_kind : NetKind::kWire;
    design_.nets.push_back(ir::SimNet{
        .id = nid,
        .signal = sig_id,
        .kind = nk,
        .width = sig.width,
        .drivers = {},
    });
    sig.backing_net = nid;
    return nid;
  }

  ir::NetDriverTarget AllocNetDriver(SignalId phys_sig, uint32_t slice_lsb, uint32_t width,
                                     SourceLoc loc) {
    const NetId nid = EnsureBackingNet(phys_sig);
    ir::SimNet& net = design_.nets[nid.Index()];
    const DriverId did(static_cast<uint32_t>(net.drivers.size()));
    net.drivers.push_back(ir::NetDriverSlot{
        .id = did,
        .bit_lsb = slice_lsb,
        .width = width,
        .loc = loc,
    });
    return ir::NetDriverTarget{.net = nid, .driver = did, .slice_lsb = slice_lsb, .width = width};
  }

  Status ResolveParentInoutByName(size_t parent_idx, const std::string& name, uint32_t child_lsb,
                                  uint32_t width, SourceLoc loc, std::vector<InoutSlice>& out) {
    const ScopeContext& pctx = scopes_[parent_idx];
    if (const auto ait = pctx.inout_aliases.find(name); ait != pctx.inout_aliases.end()) {
      for (const InoutSlice& psl : ait->second) {
        out.push_back(InoutSlice{
            .phys_sig = psl.phys_sig,
            .phys_lsb = psl.phys_lsb,
            .child_lsb = child_lsb + psl.child_lsb,
            .width = psl.width,
        });
      }
      return OkStatus();
    }
    if (const auto sit = pctx.signals.find(name); sit != pctx.signals.end()) {
      out.push_back(InoutSlice{
          .phys_sig = sit->second,
          .phys_lsb = 0,
          .child_lsb = child_lsb,
          .width = std::min(width, design_.signals[sit->second.Index()].width),
      });
      return OkStatus();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        fmt::format("inout port connection '{}' not found in parent scope", name), loc));
  }

  Status ResolveParentInoutExpr(size_t parent_idx, const lang::Expr& expr, uint32_t child_lsb,
                                uint32_t expected_width, std::vector<InoutSlice>& out) {
    const ScopeContext& pctx = scopes_[parent_idx];
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
      return ResolveParentInoutByName(parent_idx, id->name, child_lsb, expected_width, expr.loc,
                                      out);
    }
    if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&sl->base->node); bid != nullptr) {
        SVL_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*sl->lhs, parent_idx));
        SVL_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*sl->rhs, parent_idx));
        const auto w = static_cast<uint32_t>(std::abs(hi - lo) + 1);
        const auto bit_lo = static_cast<uint32_t>(std::min(hi, lo));
        if (const auto sit = pctx.signals.find(bid->name); sit != pctx.signals.end()) {
          const ir::SimSignal& psig = design_.signals[sit->second.Index()];
          const auto rel_lsb = static_cast<uint32_t>(
              std::abs(static_cast<int64_t>(bit_lo) - std::min(psig.msb, psig.lsb)));
          out.push_back(InoutSlice{
              .phys_sig = sit->second,
              .phys_lsb = rel_lsb,
              .child_lsb = child_lsb,
              .width = w,
          });
          return OkStatus();
        }
      }
    }
    if (const auto* idx = std::get_if<lang::IndexExpr>(&expr.node); idx != nullptr) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&idx->base->node); bid != nullptr) {
        SVL_ASSIGN_OR_RETURN(const int64_t bit, EvalStaticI64(*idx->index, parent_idx));
        if (const auto sit = pctx.signals.find(bid->name); sit != pctx.signals.end()) {
          const ir::SimSignal& psig = design_.signals[sit->second.Index()];
          const auto rel_lsb = static_cast<uint32_t>(std::abs(bit - std::min(psig.msb, psig.lsb)));
          out.push_back(InoutSlice{
              .phys_sig = sit->second,
              .phys_lsb = rel_lsb,
              .child_lsb = child_lsb,
              .width = 1,
          });
          return OkStatus();
        }
      }
    }
    if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
      // Concatenation `{nib_a, nib_b}`: MSB-first elements!
      std::vector<uint32_t> elem_widths;
      uint32_t total = 0;
      for (const lang::ExprPtr& el : cat->elements) {
        const uint32_t ew = InferAstExprWidth(*el, parent_idx, nullptr);
        elem_widths.push_back(ew);
        total += ew;
      }
      uint32_t cur_lsb = child_lsb + total;
      for (size_t i = 0; i < cat->elements.size(); ++i) {
        cur_lsb -= elem_widths[i];
        SVL_RETURN_IF_ERROR(
            ResolveParentInoutExpr(parent_idx, *cat->elements[i], cur_lsb, elem_widths[i], out));
      }
      return OkStatus();
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                       "unsupported inout port connection expression", expr.loc));
  }

  // ===========================================================================
  // Pass 2 & 3: Subprogram Registration & Lowering
  // ===========================================================================

  struct PendingSubprogram {
    uint32_t id = 0;
    std::optional<size_t> scope_idx;  ///< `std::nullopt` for package/class subprogram.
    std::string pkg_name;
    ClassId owner_class = ClassId::Invalid();
    const lang::SubprogramDecl* decl = nullptr;
  };

  static uint64_t ParseClockingSkewText(std::string_view text) {
    if (text.empty()) {
      return 0;
    }
    if (!text.empty() && text.front() == '#') {
      text.remove_prefix(1);
    }
    if (text == "1step" || text == "0") {
      return 0;
    }
    return std::strtoull(std::string(text).c_str(), nullptr, 10);
  }

  void RegisterAllClockingBlocks() {
    for (const ScopeContext& ctx : scopes_) {
      const lang::ElaboratedInstance& elab = *ctx.elab;
      for (const lang::ClockingDecl* cb : elab.clockings) {
        ir::SimClockingBlock ir_cb;
        ir_cb.name = cb->name;
        ir_cb.owner_scope = ctx.scope_id;
        if (!cb->event.terms.empty()) {
          const auto& term = cb->event.terms[0];
          if (term.edge == lang::EdgeKind::kNegedge) {
            ir_cb.clock_edge = ir::IrEdge::kNegedge;
          } else if (term.edge == lang::EdgeKind::kEdge) {
            ir_cb.clock_edge = ir::IrEdge::kEdge;
          } else {
            ir_cb.clock_edge = ir::IrEdge::kPosedge;
          }
          if (const auto* cid = std::get_if<lang::IdentExpr>(&term.expr->node); cid != nullptr) {
            if (const auto sit = ctx.signals.find(cid->name); sit != ctx.signals.end()) {
              ir_cb.clock_sig = sit->second;
            }
          }
        }
        ir_cb.input_skew = ParseClockingSkewText(cb->default_input_skew);
        ir_cb.output_skew = ParseClockingSkewText(cb->default_output_skew);
        for (const lang::ClockingSignalDecl& csig : cb->signals) {
          if (const auto sit = ctx.signals.find(csig.name); sit != ctx.signals.end()) {
            ir_cb.signals.emplace(csig.name, sit->second);
            const bool has_explicit = !csig.skew_text.empty();
            if (csig.dir == lang::PortDir::kInput || csig.dir == lang::PortDir::kInout) {
              ir_cb.input_skews[csig.name] =
                  has_explicit ? ParseClockingSkewText(csig.skew_text) : ir_cb.input_skew;
            }
            if (csig.dir == lang::PortDir::kOutput || csig.dir == lang::PortDir::kInout) {
              ir_cb.output_skews[csig.name] =
                  has_explicit ? ParseClockingSkewText(csig.skew_text) : ir_cb.output_skew;
            }
          }
        }
        design_.clockings.push_back(std::move(ir_cb));
      }
    }
  }

  Status RegisterAllSubprogramSignatures() {
    // Index out-of-block `ClassName::method` definitions across `$unit`, packages, and modules.
    struct OutOfBlockDef {
      const lang::SubprogramDecl* decl = nullptr;
      std::optional<size_t> scope_idx;
      std::string pkg_name;
    };
    std::unordered_map<std::string, OutOfBlockDef> extern_defs;
    auto index_out_of_block = [&](const lang::SubprogramDecl* sub, std::optional<size_t> sidx,
                                  const std::string& pname) {
      if (sub != nullptr && sub->name.find("::") != std::string::npos) {
        extern_defs.insert_or_assign(
            sub->name, OutOfBlockDef{.decl = sub, .scope_idx = sidx, .pkg_name = pname});
      }
    };
    for (const auto& [uname, usub] : elab_.unit_subprograms) {
      (void)uname;
      index_out_of_block(usub, std::nullopt, {});
    }
    for (const auto& [pname, pdecl] : elab_.packages) {
      for (const lang::ModuleItem& item : pdecl->items) {
        if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
          index_out_of_block(sub, std::nullopt, pname);
        }
      }
    }
    for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
      for (const lang::SubprogramDecl* sub : scopes_[sidx].elab->subprograms) {
        index_out_of_block(sub, sidx, {});
      }
    }

    // 0. Class methods (inheriting vtable entries from base class first, binding `extern` bodies).
    for (size_t ci = 0; ci < design_.classes.size(); ++ci) {
      ir::SimClassDef& cdef = design_.classes[ci];
      if (cdef.base_class.IsValid()) {
        cdef.vtable = design_.classes[cdef.base_class.Index()].vtable;
      }
      const lang::ClassDecl* cast = class_ast_by_id_[ci];
      current_class_ = cdef.id;
      for (const lang::SubprogramDecl& m : cast->methods) {
        const lang::SubprogramDecl* impl_decl = &m;
        std::optional<size_t> impl_scope = std::nullopt;
        std::string impl_pkg;
        if (m.is_extern) {
          const auto oit = extern_defs.find(cast->name + "::" + m.name);
          if (oit == extern_defs.end()) {
            continue;
          }
          impl_decl = oit->second.decl;
          impl_scope = oit->second.scope_idx;
          impl_pkg = oit->second.pkg_name;
        }
        const uint32_t id =
            RegisterSubprogramStub(cdef.name + "::" + m.name, impl_scope, *impl_decl);
        if (m.name == "new") {
          cdef.constructor_id = id;
        } else {
          cdef.vtable.insert_or_assign(m.name, id);
        }
        pending_subprograms_.push_back(PendingSubprogram{
            .id = id,
            .scope_idx = impl_scope,
            .pkg_name = impl_pkg,
            .owner_class = cdef.id,
            .decl = impl_decl,
        });
      }
      current_class_ = ClassId::Invalid();
    }

    // 1. Package subprograms (skipping out-of-block `Class::method` already bound above).
    for (const auto& [pname, pdecl] : elab_.packages) {
      for (const lang::ModuleItem& item : pdecl->items) {
        if (const auto* sub = std::get_if<lang::SubprogramDecl>(&item.node); sub != nullptr) {
          if (sub->name.find("::") != std::string::npos) {
            continue;
          }
          const uint32_t id = RegisterSubprogramStub(pname + "::" + sub->name, std::nullopt, *sub);
          pkg_subprograms_[pname].emplace(sub->name, id);
          pending_subprograms_.push_back(PendingSubprogram{
              .id = id, .scope_idx = std::nullopt, .pkg_name = pname, .decl = sub});
        }
      }
    }

    // 2. Instance subprograms & package imports into each scope.
    for (size_t sidx = 0; sidx < scopes_.size(); ++sidx) {
      ScopeContext& ctx = scopes_[sidx];
      // Bind imported package functions/tasks into scope.
      for (const lang::ModuleItem& item : ctx.elab->decl->items) {
        if (const auto* imp = std::get_if<lang::ImportDecl>(&item.node); imp != nullptr) {
          if (const auto pit = pkg_subprograms_.find(imp->package_name);
              pit != pkg_subprograms_.end()) {
            if (imp->symbol_name == "*") {
              for (const auto& [fn, id] : pit->second) {
                ctx.subprograms.insert_or_assign(fn, id);
              }
            } else if (const auto fit = pit->second.find(imp->symbol_name);
                       fit != pit->second.end()) {
              ctx.subprograms.insert_or_assign(fit->first, fit->second);
            }
          }
        }
      }
      // Register local module functions/tasks (skipping out-of-block `Class::method`).
      for (const lang::SubprogramDecl* sub : ctx.elab->subprograms) {
        if (sub->name.find("::") != std::string::npos) {
          continue;
        }
        const std::string fpath = ctx.elab->full_path + "." + sub->name;
        const uint32_t id = RegisterSubprogramStub(fpath, sidx, *sub);
        ctx.subprograms.insert_or_assign(sub->name, id);
        pending_subprograms_.push_back(
            PendingSubprogram{.id = id, .scope_idx = sidx, .pkg_name = {}, .decl = sub});
      }
      // Register local module DPI-C imports (`import "DPI-C" ...`).
      for (const lang::DpiImportDecl* dpi : ctx.elab->dpi_decls) {
        if (!dpi->is_export) {
          const std::string fpath = ctx.elab->full_path + "." + dpi->sv_name;
          const uint32_t id = RegisterDpiImportStub(fpath, sidx, *dpi);
          ctx.subprograms.insert_or_assign(dpi->sv_name, id);
        }
      }
    }

    // 3. `$unit` & package DPI-C imports.
    for (const auto& [pname, pdecl] : elab_.packages) {
      for (const lang::ModuleItem& item : pdecl->items) {
        if (const auto* dpi = std::get_if<lang::DpiImportDecl>(&item.node);
            dpi != nullptr && !dpi->is_export) {
          const uint32_t id =
              RegisterDpiImportStub(pname + "::" + dpi->sv_name, std::nullopt, *dpi);
          pkg_subprograms_[pname].insert_or_assign(dpi->sv_name, id);
        }
      }
    }
    for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls) {
      if (dpi != nullptr && !dpi->is_export) {
        const uint32_t id = RegisterDpiImportStub(sv_name, std::nullopt, *dpi);
        unit_subprograms_.insert_or_assign(sv_name, id);
      }
    }

    // 4. Resolve `export "DPI-C"` declarations to their lowered SV subprogram IDs.
    for (ScopeContext& ctx : scopes_) {
      for (const lang::DpiImportDecl* dpi : ctx.elab->dpi_decls) {
        if (dpi->is_export) {
          if (const auto fit = ctx.subprograms.find(dpi->sv_name); fit != ctx.subprograms.end()) {
            design_.dpi_exports.push_back(ir::SimDpiExport{
                .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
                .sv_name = dpi->sv_name,
                .subprogram_id = fit->second,
                .scope = ctx.scope_id,
            });
          }
        }
      }
    }
    for (const auto& [sv_name, dpi] : elab_.unit_dpi_decls) {
      if (dpi != nullptr && dpi->is_export) {
        if (const auto fit = unit_subprograms_.find(sv_name); fit != unit_subprograms_.end()) {
          design_.dpi_exports.push_back(ir::SimDpiExport{
              .c_name = dpi->c_name.empty() ? dpi->sv_name : dpi->c_name,
              .sv_name = dpi->sv_name,
              .subprogram_id = fit->second,
              .scope = ScopeId::Invalid(),
          });
        }
      }
    }
    return OkStatus();
  }

  static ir::DpiTypeKind ClassifyDpiType(const lang::DataType& dt, const lang::ResolvedType& rt) {
    switch (dt.kind) {
      case lang::BaseTypeKind::kVoid:
        return ir::DpiTypeKind::kVoid;
      case lang::BaseTypeKind::kString:
        return ir::DpiTypeKind::kString;
      case lang::BaseTypeKind::kChandle:
        return ir::DpiTypeKind::kChandle;
      case lang::BaseTypeKind::kLongint:
        return ir::DpiTypeKind::kInt64;
      case lang::BaseTypeKind::kReal:
        return ir::DpiTypeKind::kReal;
      case lang::BaseTypeKind::kInt:
      case lang::BaseTypeKind::kShortint:
      case lang::BaseTypeKind::kByte:
        return dt.explicit_unsigned ? ir::DpiTypeKind::kUint32 : ir::DpiTypeKind::kInt32;
      case lang::BaseTypeKind::kBit:
        return dt.packed_dims.empty() ? ir::DpiTypeKind::kUint32 : ir::DpiTypeKind::kBitVec;
      case lang::BaseTypeKind::kLogic:
      case lang::BaseTypeKind::kInteger:
      case lang::BaseTypeKind::kTime:
        return ir::DpiTypeKind::kLogicVec;
      default:
        return rt.four_state ? ir::DpiTypeKind::kLogicVec : ir::DpiTypeKind::kInt32;
    }
  }

  uint32_t RegisterDpiImportStub(std::string full_path, std::optional<size_t> scope_idx,
                                 const lang::DpiImportDecl& dpi) {
    const auto id = static_cast<uint32_t>(design_.subprograms.size());
    ir::SimSubprogram ir_sub;
    ir_sub.id = id;
    ir_sub.full_path = std::move(full_path);
    ir_sub.is_task = dpi.is_task;
    ir_sub.is_automatic = true;
    ir_sub.is_dpi_import = true;
    ir_sub.dpi_is_context = dpi.is_context;
    ir_sub.dpi_c_name = dpi.c_name.empty() ? dpi.sv_name : dpi.c_name;
    ir_sub.dpi_scope = scope_idx.has_value() ? scopes_[*scope_idx].scope_id : ScopeId::Invalid();
    ir_sub.loc = dpi.loc;

    if (!dpi.is_task && dpi.return_type.kind != lang::BaseTypeKind::kVoid) {
      ir_sub.returns_void = false;
      const lang::ResolvedType rt = ResolveAstTypeQuick(dpi.return_type, scope_idx);
      ir_sub.return_width = rt.width;
      ir_sub.return_signed = rt.is_signed;
      ir_sub.return_four_state = rt.four_state;
      ir_sub.return_is_real = (dpi.return_type.kind == lang::BaseTypeKind::kReal);
      ir_sub.return_dpi_type = ClassifyDpiType(dpi.return_type, rt);
    } else {
      ir_sub.returns_void = true;
      ir_sub.return_dpi_type = ir::DpiTypeKind::kVoid;
    }

    uint32_t slot = 0;
    for (const lang::SubprogramArg& arg : dpi.args) {
      const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, scope_idx);
      ir::ArgDir ad = ir::ArgDir::kInput;
      if (arg.dir == lang::PortDir::kOutput) {
        ad = ir::ArgDir::kOutput;
      } else if (arg.dir == lang::PortDir::kInout) {
        ad = ir::ArgDir::kInout;
      } else if (arg.dir == lang::PortDir::kRef) {
        ad = ir::ArgDir::kRef;
      }
      ir_sub.args.push_back(ir::SubprogramArgMeta{
          .name = arg.name,
          .dir = ad,
          .local_slot = slot++,
          .width = art.width,
          .is_signed = art.is_signed,
          .four_state = art.four_state,
          .is_real = (arg.type.kind == lang::BaseTypeKind::kReal),
          .dpi_type = ClassifyDpiType(arg.type, art),
      });
    }

    design_.subprograms.push_back(std::move(ir_sub));
    return id;
  }

  uint32_t RegisterSubprogramStub(std::string full_path, std::optional<size_t> scope_idx,
                                  const lang::SubprogramDecl& sub) {
    const auto id = static_cast<uint32_t>(design_.subprograms.size());
    ir::SimSubprogram ir_sub;
    ir_sub.id = id;
    ir_sub.full_path = std::move(full_path);
    ir_sub.is_task = sub.is_task;
    ir_sub.is_automatic = sub.is_automatic;
    ir_sub.loc = sub.loc;

    if (!sub.is_task && sub.return_type.kind != lang::BaseTypeKind::kVoid) {
      ir_sub.returns_void = false;
      const lang::ResolvedType rt = ResolveAstTypeQuick(sub.return_type, scope_idx);
      ir_sub.return_width = rt.width;
      ir_sub.return_signed = rt.is_signed;
      ir_sub.return_four_state = rt.four_state;
      ir_sub.return_is_real = (sub.return_type.kind == lang::BaseTypeKind::kReal);
    } else {
      ir_sub.returns_void = true;
    }

    design_.subprograms.push_back(std::move(ir_sub));
    return id;
  }

  Status LowerAllSubprogramBodies() {
    for (const PendingSubprogram& ps : pending_subprograms_) {
      ir::SimSubprogram& ir_sub = design_.subprograms[ps.id];
      const lang::SubprogramDecl& sub = *ps.decl;

      LocalFrameBuilder fb;
      fb.slots = &ir_sub.locals;
      current_class_ = ps.owner_class;

      // Slot 0: implicit function-name return variable (IEEE 1800 §13.4.1).
      if (!ir_sub.returns_void) {
        const lang::ResolvedType ret_rt = ResolveAstTypeQuick(sub.return_type, ps.scope_idx);
        const std::string ret_name = [&]() {
          const size_t pos = sub.name.rfind("::");
          return (pos != std::string::npos) ? sub.name.substr(pos + 2u) : sub.name;
        }();
        ir_sub.return_slot = AddLocalSlot(fb, ret_name, ret_rt, DefaultInitForType(ret_rt));
        if (sub.return_type.kind == lang::BaseTypeKind::kReal) {
          (*fb.slots)[ir_sub.return_slot].is_real = true;
        }
      }

      // Arguments.
      for (const lang::SubprogramArg& arg : sub.args) {
        const lang::ResolvedType art = ResolveAstTypeQuick(arg.type, ps.scope_idx);
        Logic4 arg_init = DefaultInitForType(art);
        if (arg.default_value != nullptr) {
          if (const auto* rl = std::get_if<lang::RealLiteralExpr>(&arg.default_value->node);
              rl != nullptr) {
            arg_init = Logic4::FromU64(64, std::bit_cast<uint64_t>(rl->value), false);
          } else if (auto cv = EvalStaticLogic(*arg.default_value, ps.scope_idx.value_or(0));
                     cv.has_value()) {
            arg_init = cv->Resize(art.width, art.is_signed);
          }
        }
        const uint32_t slot = AddLocalSlot(fb, arg.name, art, std::move(arg_init));
        const bool is_real_arg = (arg.type.kind == lang::BaseTypeKind::kReal);
        if (is_real_arg) {
          (*fb.slots)[slot].is_real = true;
        }
        ir::ArgDir ad = ir::ArgDir::kInput;
        if (arg.dir == lang::PortDir::kOutput)
          ad = ir::ArgDir::kOutput;
        else if (arg.dir == lang::PortDir::kInout)
          ad = ir::ArgDir::kInout;
        else if (arg.dir == lang::PortDir::kRef)
          ad = ir::ArgDir::kRef;
        ir_sub.args.push_back(ir::SubprogramArgMeta{
            .name = arg.name,
            .dir = ad,
            .local_slot = slot,
            .width = art.width,
            .is_signed = art.is_signed,
            .four_state = art.four_state,
            .is_real = is_real_arg,
        });
      }

      // Local variable declarations (distinguishing `static` persistent vars from automatic).
      for (const lang::VarDecl& lv : sub.local_vars) {
        const lang::ResolvedType lrt = ResolveAstTypeQuick(lv.type, ps.scope_idx);
        if (lv.is_static || (!sub.is_automatic && !lv.is_automatic && lv.init != nullptr)) {
          // Persistent static variable backed by a hidden `SimSignal` in `StateBuffer`!
          const SignalId ssid(static_cast<uint32_t>(design_.signals.size()));
          Logic4 init_val = DefaultInitForType(lrt);
          if (lv.init != nullptr) {
            if (auto cv = EvalStaticLogic(*lv.init, ps.scope_idx.value_or(0)); cv.has_value()) {
              init_val = cv->Resize(lrt.width, lrt.is_signed);
            }
          }
          ScopeId owner_scope(0);
          if (const std::optional<size_t> sc = ps.scope_idx; sc.has_value()) {
            owner_scope = scopes_[*sc].scope_id;
          }
          design_.signals.push_back(ir::SimSignal{
              .id = ssid,
              .scope = owner_scope,
              .name = sub.name + "." + lv.name,
              .full_path = ir_sub.full_path + "." + lv.name,
              .width = lrt.width,
              .msb = lrt.msb,
              .lsb = lrt.lsb,
              .is_signed = lrt.is_signed,
              .four_state = lrt.four_state,
              .net_kind = NetKind::kVar,
              .is_port = false,
              .is_inout = false,
              .init_val = std::move(init_val),
              .backing_net = NetId::Invalid(),
              .loc = lv.loc,
          });
          fb.static_signals.emplace(lv.name, ssid);
          fb.static_types.emplace(lv.name, lrt);
        } else {
          const uint32_t slot = AddLocalSlot(fb, lv.name, lrt, DefaultInitForType(lrt));
          const ir::LocalSlotMeta& lmeta = (*fb.slots)[slot];
          if (lv.init != nullptr) {
            ir::IrLvalue init_lhs{
                .target = ir::LocalLval{.slot = slot,
                                        .width = lmeta.width,
                                        .is_signed = lmeta.is_signed,
                                        .four_state = lmeta.four_state,
                                        .slice = std::nullopt},
                .width = lmeta.width,
                .is_signed = lmeta.is_signed,
                .four_state = lmeta.four_state,
                .hvl_kind = lmeta.hvl_kind,
                .class_id = lmeta.class_id,
                .enum_id = lmeta.enum_id,
            };
            ir::IrExprPtr init_e;
            if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node); ne != nullptr) {
              SVL_ASSIGN_OR_RETURN(init_e, LowerNewExpr(*ne, init_lhs, *lv.init, ps.scope_idx, &fb,
                                                        ps.pkg_name, lv.loc));
            } else {
              SVL_ASSIGN_OR_RETURN(init_e,
                                   LowerExpr(*lv.init, ps.scope_idx, &fb, &lrt, ps.pkg_name));
            }
            ir_sub.body.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::AssignIrStmt{.non_blocking = false,
                                         .lhs = std::move(init_lhs),
                                         .rhs = std::move(init_e),
                                         .intra_delay = nullptr},
                .loc = lv.loc,
            }));
          }
        }
      }

      for (const lang::StmtPtr& st : sub.body) {
        current_class_ = ps.owner_class;
        SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_st, LowerStmt(*st, ps.scope_idx, &fb, ps.pkg_name));
        ir_sub.body.push_back(std::move(ir_st));
      }
      current_class_ = ClassId::Invalid();
    }
    return OkStatus();
  }

  // ===========================================================================
  // Pass 4: Scope Behavior (Initializers, Port Conns, Assigns, Gates, Processes)
  // ===========================================================================

  Status LowerScopeBehavior(size_t sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    const lang::ElaboratedInstance& elab = *ctx.elab;

    // 1. Evaluate constant signal initializers (`logic clk = 0; logic [7:0] mem_reg = BASE;`).
    for (const lang::ElaboratedSignal& esig : elab.signals) {
      if (esig.init_expr == nullptr || !esig.unpacked_dims.empty()) {
        continue;
      }
      const auto sit = ctx.signals.find(esig.name);
      if (sit == ctx.signals.end()) {
        continue;
      }
      if (auto cv = EvalStaticLogic(*esig.init_expr, sidx); cv.has_value()) {
        ir::SimSignal& s = design_.signals[sit->second.Index()];
        s.init_val = cv->Resize(s.width, s.is_signed);
        if (!s.four_state) {
          s.init_val = s.init_val.ToTwoState();
        }
      }
    }

    // 2. Lower child module `input` / `output` port connections into continuous assigns.
    for (const auto& [cname, child_sidx] : ctx.child_scopes) {
      const lang::ElaboratedInstance& celab = *scopes_[child_sidx].elab;
      if (celab.inst_ast == nullptr) {
        continue;
      }
      const lang::ModuleInstDecl& iast = *celab.inst_ast;
      std::unordered_map<std::string, const lang::Expr*> pmap;
      for (size_t i = 0; i < iast.port_conns.size(); ++i) {
        const lang::NamedConn& nc = iast.port_conns[i];
        if (nc.is_wildcard) {
          for (const lang::ElaboratedSignal& p : celab.ports) {
            if (!pmap.contains(p.name)) {
              pmap.emplace(p.name, nullptr);
            }
          }
        } else if (!nc.port_name.empty()) {
          pmap.insert_or_assign(nc.port_name, nc.expr.get());
        } else if (i < celab.ports.size()) {
          pmap.insert_or_assign(celab.ports[i].name, nc.expr.get());
        }
      }

      for (const lang::ElaboratedSignal& port : celab.ports) {
        if (port.port_dir == lang::PortDir::kInout) {
          continue;  // Already aliased directly to parent physical nets!
        }
        const auto pit = pmap.find(port.name);
        if (pit == pmap.end()) {
          continue;
        }
        const auto csig_it = scopes_[child_sidx].signals.find(port.name);
        if (csig_it == scopes_[child_sidx].signals.end()) {
          continue;
        }
        const SignalId child_sig = csig_it->second;
        lang::IdentExpr implicit_parent_id{.package_scope = {}, .name = port.name};
        lang::Expr implicit_parent_expr{.node = implicit_parent_id, .loc = iast.loc};
        const lang::Expr& parent_expr =
            (pit->second != nullptr) ? *pit->second : implicit_parent_expr;

        if (port.port_dir == lang::PortDir::kInput) {
          // `child.port = parent_expr;`
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr rhs,
                               LowerExpr(parent_expr, sidx, nullptr, &port.type, ""));
          AddDirectContAssign(ctx.scope_id, child_sig, std::move(rhs), iast.loc);
        } else if (port.port_dir == lang::PortDir::kOutput) {
          // `parent_lval = child.port;`
          SVL_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(parent_expr, sidx, nullptr));
          auto rhs = std::make_unique<ir::IrExpr>(
              ir::IrExpr{.node = ir::SignalReadExpr{.signal = child_sig}, .loc = iast.loc});
          AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), iast.loc);
        }
      }
    }

    // 3. Lower continuous `assign` declarations.
    for (const lang::ContinuousAssignDecl* ca : elab.assigns) {
      SVL_RETURN_IF_ERROR(LowerContinuousAssign(sidx, *ca));
    }

    // 4. Lower gate primitives (`bufif1`, `bufif0`, `notif1`, `notif0`, `and`, `or`, ...).
    for (const lang::GateInstDecl* gate : elab.gates) {
      SVL_RETURN_IF_ERROR(LowerGateInst(sidx, *gate));
    }

    // 5. Lower procedural processes (`initial`, `final`, `always`, `always_ff`, `always_comb`).
    for (const lang::ProcessDecl* p : elab.processes) {
      ir::SimProcess proc;
      proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
      proc.scope = ctx.scope_id;
      proc.loc = p->loc;
      switch (p->kind) {
        case lang::ProcessKind::kInitial:
          proc.kind = ir::SimProcessKind::kInitial;
          break;
        case lang::ProcessKind::kFinal:
          proc.kind = ir::SimProcessKind::kFinal;
          break;
        case lang::ProcessKind::kAlways:
          proc.kind = ir::SimProcessKind::kAlways;
          break;
        case lang::ProcessKind::kAlwaysComb:
          proc.kind = ir::SimProcessKind::kAlwaysComb;
          break;
        case lang::ProcessKind::kAlwaysFf:
          proc.kind = ir::SimProcessKind::kAlwaysFf;
          break;
        case lang::ProcessKind::kAlwaysLatch:
          proc.kind = ir::SimProcessKind::kAlwaysLatch;
          break;
      }
      LocalFrameBuilder fb;
      fb.slots = &proc.locals;
      SVL_ASSIGN_OR_RETURN(proc.body, LowerStmt(*p->body, sidx, &fb, ""));
      design_.processes.push_back(std::move(proc));
    }

    return OkStatus();
  }

  void AddDirectContAssign(ScopeId scope, SignalId target_sig, ir::IrExprPtr rhs, SourceLoc loc) {
    const ir::SimSignal& s = design_.signals[target_sig.Index()];
    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = scope;
    proc.kind = ir::SimProcessKind::kContinuousAssign;
    proc.loc = loc;
    if (s.backing_net.IsValid()) {
      proc.cont_net_target = AllocNetDriver(target_sig, 0, s.width, loc);
      proc.cont_rhs = std::move(rhs);
    } else {
      proc.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node =
              ir::AssignIrStmt{
                  .non_blocking = false,
                  .lhs = ir::IrLvalue{.target = ir::SignalLval{.signal = target_sig,
                                                               .slice = std::nullopt},
                                      .width = s.width,
                                      .is_signed = s.is_signed,
                                      .four_state = s.four_state},
                  .rhs = std::move(rhs),
                  .intra_delay = nullptr,
              },
          .loc = loc,
      });
    }
    design_.processes.push_back(std::move(proc));
  }

  void AddLvalContAssign(ScopeId scope, ir::IrLvalue lhs, ir::IrExprPtr rhs, SourceLoc loc) {
    if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
      const ir::SimSignal& s = design_.signals[sl->signal.Index()];
      if (s.backing_net.IsValid()) {
        uint32_t slice_lsb = 0;
        uint32_t width = s.width;
        if (sl->slice.has_value() && sl->slice->lsb_expr == nullptr) {
          slice_lsb = sl->slice->const_lsb;
          width = sl->slice->width;
        }
        ir::SimProcess proc;
        proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
        proc.scope = scope;
        proc.kind = ir::SimProcessKind::kContinuousAssign;
        proc.loc = loc;
        proc.cont_net_target = AllocNetDriver(sl->signal, slice_lsb, width, loc);
        proc.cont_rhs = std::move(rhs);
        design_.processes.push_back(std::move(proc));
        return;
      }
    }
    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = scope;
    proc.kind = ir::SimProcessKind::kContinuousAssign;
    proc.loc = loc;
    proc.body = std::make_unique<ir::IrStmt>(ir::IrStmt{
        .node = ir::AssignIrStmt{.non_blocking = false,
                                 .lhs = std::move(lhs),
                                 .rhs = std::move(rhs),
                                 .intra_delay = nullptr},
        .loc = loc,
    });
    design_.processes.push_back(std::move(proc));
  }

  Status LowerContinuousAssign(size_t sidx, const lang::ContinuousAssignDecl& ca) {
    const ScopeContext& ctx = scopes_[sidx];

    // Check if LHS is an `inout` aliased port!
    if (const auto* id = std::get_if<lang::IdentExpr>(&ca.lhs->node); id != nullptr) {
      if (const auto ait = ctx.inout_aliases.find(id->name); ait != ctx.inout_aliases.end()) {
        for (const InoutSlice& sl : ait->second) {
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr rhs_full,
                               LowerExpr(*ca.rhs, sidx, nullptr, nullptr, ""));
          ir::IrExprPtr piece_rhs = std::move(rhs_full);
          if (sl.child_lsb != 0 || ait->second.size() > 1) {
            piece_rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::SliceIrExpr{
                        .base = std::move(piece_rhs),
                        .lsb_expr = MakeConstU32(sl.child_lsb, ca.loc),
                        .width = sl.width,
                        .result_signed = false,
                        .base_lsb = 0,
                        .base_descending = true,
                        .raw_zero_based = true,
                    },
                .loc = ca.loc,
            });
          }
          ir::SimProcess proc;
          proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
          proc.scope = ctx.scope_id;
          proc.kind = ir::SimProcessKind::kContinuousAssign;
          proc.loc = ca.loc;
          proc.cont_net_target = AllocNetDriver(sl.phys_sig, sl.phys_lsb, sl.width, ca.loc);
          proc.cont_rhs = std::move(piece_rhs);
          design_.processes.push_back(std::move(proc));
        }
        return OkStatus();
      }
    }

    SVL_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*ca.lhs, sidx, nullptr));
    SVL_ASSIGN_OR_RETURN(ir::IrExprPtr rhs, LowerExpr(*ca.rhs, sidx, nullptr, nullptr, ""));
    AddLvalContAssign(ctx.scope_id, std::move(lhs), std::move(rhs), ca.loc);
    return OkStatus();
  }

  Status LowerGateInst(size_t sidx, const lang::GateInstDecl& gate) {
    if (gate.terminals.size() < 2) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "gate primitive requires at least 2 terminals", gate.loc));
    }
    const ScopeContext& ctx = scopes_[sidx];
    const ir::SimGateKind gk = ConvertGateKind(gate.kind);
    const bool is_tristate = (gk == ir::SimGateKind::kBufif0 || gk == ir::SimGateKind::kBufif1 ||
                              gk == ir::SimGateKind::kNotif0 || gk == ir::SimGateKind::kNotif1);

    uint32_t gate_width = 1;
    if (gate.array_range.has_value() && gate.array_range->msb != nullptr &&
        gate.array_range->lsb != nullptr) {
      SVL_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*gate.array_range->msb, sidx));
      SVL_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*gate.array_range->lsb, sidx));
      gate_width = static_cast<uint32_t>(std::abs(hi - lo) + 1);
    }

    // Check if terminal[0] (output) is an `inout` aliased port!
    if (const auto* id = std::get_if<lang::IdentExpr>(&gate.terminals[0]->node); id != nullptr) {
      if (const auto ait = ctx.inout_aliases.find(id->name); ait != ctx.inout_aliases.end()) {
        for (const InoutSlice& sl : ait->second) {
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr data_full,
                               LowerExpr(*gate.terminals[1], sidx, nullptr, nullptr, ""));
          ir::IrExprPtr data_piece = std::move(data_full);
          if (sl.child_lsb != 0 || ait->second.size() > 1) {
            data_piece = std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::SliceIrExpr{
                        .base = std::move(data_piece),
                        .lsb_expr = MakeConstU32(sl.child_lsb, gate.loc),
                        .width = sl.width,
                        .result_signed = false,
                        .base_lsb = 0,
                        .base_descending = true,
                        .raw_zero_based = true,
                    },
                .loc = gate.loc,
            });
          }
          ir::IrExprPtr ctrl_e;
          if (is_tristate && gate.terminals.size() >= 3) {
            SVL_ASSIGN_OR_RETURN(ctrl_e, LowerExpr(*gate.terminals[2], sidx, nullptr, nullptr, ""));
          }
          ir::SimProcess proc;
          proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
          proc.scope = ctx.scope_id;
          proc.kind = ir::SimProcessKind::kGatePrimitive;
          proc.loc = gate.loc;
          proc.gate_spec = ir::GateEvalSpec{
              .kind = gk,
              .width = sl.width,
              .data_expr = std::move(data_piece),
              .ctrl_expr = std::move(ctrl_e),
              .extra_inputs = {},
              .net_target = AllocNetDriver(sl.phys_sig, sl.phys_lsb, sl.width, gate.loc),
              .direct_target = std::nullopt,
          };
          design_.processes.push_back(std::move(proc));
        }
        return OkStatus();
      }
    }

    SVL_ASSIGN_OR_RETURN(ir::IrLvalue out_lval, LowerLvalue(*gate.terminals[0], sidx, nullptr));
    if (!gate.array_range.has_value()) {
      gate_width = out_lval.width;
    }

    SVL_ASSIGN_OR_RETURN(ir::IrExprPtr data_e,
                         LowerExpr(*gate.terminals[1], sidx, nullptr, nullptr, ""));
    ir::IrExprPtr ctrl_e;
    std::vector<ir::IrExprPtr> extra;
    if (is_tristate) {
      if (gate.terminals.size() < 3) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "tri-state gate requires control terminal", gate.loc));
      }
      SVL_ASSIGN_OR_RETURN(ctrl_e, LowerExpr(*gate.terminals[2], sidx, nullptr, nullptr, ""));
    } else {
      for (size_t i = 2; i < gate.terminals.size(); ++i) {
        SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ei,
                             LowerExpr(*gate.terminals[i], sidx, nullptr, nullptr, ""));
        extra.push_back(std::move(ei));
      }
    }

    ir::GateEvalSpec spec;
    spec.kind = gk;
    spec.width = gate_width;
    spec.data_expr = std::move(data_e);
    spec.ctrl_expr = std::move(ctrl_e);
    spec.extra_inputs = std::move(extra);

    if (const auto* sl = std::get_if<ir::SignalLval>(&out_lval.target); sl != nullptr) {
      const ir::SimSignal& sig = design_.signals[sl->signal.Index()];
      if (sig.backing_net.IsValid()) {
        uint32_t lsb = 0;
        uint32_t w = gate_width;
        if (sl->slice.has_value() && sl->slice->lsb_expr == nullptr) {
          lsb = sl->slice->const_lsb;
          w = sl->slice->width;
        }
        spec.net_target = AllocNetDriver(sl->signal, lsb, w, gate.loc);
      } else {
        spec.direct_target = std::move(out_lval);
      }
    } else {
      spec.direct_target = std::move(out_lval);
    }

    ir::SimProcess proc;
    proc.id = ProcessId(static_cast<uint32_t>(design_.processes.size()));
    proc.scope = ctx.scope_id;
    proc.kind = ir::SimProcessKind::kGatePrimitive;
    proc.loc = gate.loc;
    proc.gate_spec = std::move(spec);
    design_.processes.push_back(std::move(proc));
    return OkStatus();
  }

  // ===========================================================================
  // Statement Lowering
  // ===========================================================================

  Result<ir::IrStmtPtr> LowerStmt(const lang::Stmt& stmt, std::optional<size_t> sidx,
                                  LocalFrameBuilder* fb, const std::string& pkg_ctx) {
    return std::visit(
        [&](const auto& node) -> Result<ir::IrStmtPtr> {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::EmptyStmt>) {
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::BlockStmt>) {
            ir::BlockIrStmt blk;
            blk.label = node.label;
            // Save/restore local scope name shadows on block exit.
            auto saved_slots =
                (fb != nullptr) ? fb->slot_by_name : std::unordered_map<std::string, uint32_t>{};
            auto saved_types = (fb != nullptr)
                                   ? fb->type_by_name
                                   : std::unordered_map<std::string, lang::ResolvedType>{};
            if (fb != nullptr) {
              for (const lang::VarDecl& lv : node.local_vars) {
                const lang::ResolvedType lrt = ResolveAstTypeQuick(lv.type, sidx);
                const uint32_t slot = AddLocalSlot(*fb, lv.name, lrt, DefaultInitForType(lrt));
                const ir::LocalSlotMeta& lmeta = (*fb->slots)[slot];
                if (lv.init != nullptr) {
                  ir::IrLvalue init_lhs{
                      .target = ir::LocalLval{.slot = slot,
                                              .width = lmeta.width,
                                              .is_signed = lmeta.is_signed,
                                              .four_state = lmeta.four_state,
                                              .slice = std::nullopt},
                      .width = lmeta.width,
                      .is_signed = lmeta.is_signed,
                      .four_state = lmeta.four_state,
                      .hvl_kind = lmeta.hvl_kind,
                      .class_id = lmeta.class_id,
                      .enum_id = lmeta.enum_id,
                  };
                  ir::IrExprPtr init_e;
                  if (const auto* ne = std::get_if<lang::NewExpr>(&lv.init->node); ne != nullptr) {
                    SVL_ASSIGN_OR_RETURN(
                        init_e, LowerNewExpr(*ne, init_lhs, *lv.init, sidx, fb, pkg_ctx, lv.loc));
                  } else {
                    SVL_ASSIGN_OR_RETURN(init_e, LowerExpr(*lv.init, sidx, fb, &lrt, pkg_ctx));
                  }
                  blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{
                      .node = ir::AssignIrStmt{.non_blocking = false,
                                               .lhs = std::move(init_lhs),
                                               .rhs = std::move(init_e),
                                               .intra_delay = nullptr},
                      .loc = lv.loc,
                  }));
                }
              }
            }
            for (const lang::StmtPtr& s : node.stmts) {
              SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_s, LowerStmt(*s, sidx, fb, pkg_ctx));
              blk.stmts.push_back(std::move(ir_s));
            }
            if (fb != nullptr) {
              fb->slot_by_name = std::move(saved_slots);
              fb->type_by_name = std::move(saved_types);
            }
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = std::move(blk), .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::AssignStmt>) {
            const lang::ResolvedType* hint = InferLhsStructType(*node.lhs, sidx, fb);
            SVL_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
            // Special case: `lhs = new(...)` or `lhs = new[n]` passes target `HvlKind`/`ClassId`!
            ir::IrExprPtr rhs;
            if (const auto* ne = std::get_if<lang::NewExpr>(&node.rhs->node); ne != nullptr) {
              SVL_ASSIGN_OR_RETURN(
                  rhs, LowerNewExpr(*ne, lhs, *node.lhs, sidx, fb, pkg_ctx, node.rhs->loc));
            } else {
              SVL_ASSIGN_OR_RETURN(rhs, LowerExpr(*node.rhs, sidx, fb, hint, pkg_ctx));
            }
            if (node.compound_op.has_value()) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr lhs_read,
                                   LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
              rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::BinaryIrExpr{.op = ConvertBinaryOp(*node.compound_op),
                                           .lhs = std::move(lhs_read),
                                           .rhs = std::move(rhs)},
                  .loc = stmt.loc,
              });
            }
            ir::IrExprPtr intra_d;
            if (node.intra_delay != nullptr) {
              SVL_ASSIGN_OR_RETURN(intra_d,
                                   LowerExpr(*node.intra_delay, sidx, fb, nullptr, pkg_ctx));
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node =
                    ir::AssignIrStmt{.non_blocking = (node.kind == lang::AssignKind::kNonBlocking),
                                     .lhs = std::move(lhs),
                                     .rhs = std::move(rhs),
                                     .intra_delay = std::move(intra_d)},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::ForceReleaseStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*node.lhs, sidx, fb));
            const auto* sl = std::get_if<ir::SignalLval>(&lhs.target);
            if (sl == nullptr) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration, "force/release target must be a signal", stmt.loc));
            }
            ir::IrExprPtr rhs;
            if (node.rhs != nullptr) {
              SVL_ASSIGN_OR_RETURN(rhs, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node =
                    ir::ForceReleaseIrStmt{
                        .is_force = (node.kind == lang::ForceReleaseStmt::Kind::kForce),
                        .signal = sl->signal,
                        .rhs = std::move(rhs),
                    },
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::ExprStmt>) {
            return LowerExprAsStmt(*node.expr, sidx, fb, pkg_ctx);
          } else if constexpr (std::is_same_v<T, lang::IfStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cond,
                                 LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr tb, LowerStmt(*node.then_branch, sidx, fb, pkg_ctx));
            ir::IrStmtPtr eb;
            if (node.else_branch != nullptr) {
              SVL_ASSIGN_OR_RETURN(eb, LowerStmt(*node.else_branch, sidx, fb, pkg_ctx));
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::IfIrStmt{.cond = std::move(cond),
                                     .cond_text = FormatAstExpr(*node.cond),
                                     .then_branch = std::move(tb),
                                     .else_branch = std::move(eb)},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::CaseStmt>) {
            ir::CaseIrStmt cs;
            if (node.kind == lang::CaseKind::kCasex)
              cs.kind = ir::IrCaseKind::kCasex;
            else if (node.kind == lang::CaseKind::kCasez)
              cs.kind = ir::IrCaseKind::kCasez;
            else
              cs.kind = ir::IrCaseKind::kCase;
            cs.selector_text = FormatAstExpr(*node.selector);
            SVL_ASSIGN_OR_RETURN(cs.selector,
                                 LowerExpr(*node.selector, sidx, fb, nullptr, pkg_ctx));
            for (const lang::CaseItem& ci : node.items) {
              ir::CaseIrItem ici;
              ici.is_default = ci.is_default;
              for (const lang::ExprPtr& pat : ci.patterns) {
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ip, LowerExpr(*pat, sidx, fb, nullptr, pkg_ctx));
                ici.patterns.push_back(std::move(ip));
              }
              SVL_ASSIGN_OR_RETURN(ici.body, LowerStmt(*ci.body, sidx, fb, pkg_ctx));
              cs.items.push_back(std::move(ici));
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(cs), .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::ForStmt>) {
            ir::ForIrStmt fs;
            auto saved_slots =
                (fb != nullptr) ? fb->slot_by_name : std::unordered_map<std::string, uint32_t>{};
            auto saved_types = (fb != nullptr)
                                   ? fb->type_by_name
                                   : std::unordered_map<std::string, lang::ResolvedType>{};
            if (fb != nullptr) {
              for (const lang::VarDecl& iv : node.init_vars) {
                const lang::ResolvedType lrt = ResolveAstTypeQuick(iv.type, sidx);
                const uint32_t slot = fb->AddSlot(iv.name, lrt, DefaultInitForType(lrt));
                if (iv.init != nullptr) {
                  SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                       LowerExpr(*iv.init, sidx, fb, &lrt, pkg_ctx));
                  fs.init.push_back(
                      std::make_unique<ir::IrStmt>(
                          ir::IrStmt{
                              .node =
                                  ir::AssignIrStmt{
                                      .non_blocking = false,
                                      .lhs =
                                          ir::IrLvalue{
                                              .target = ir::LocalLval{.slot = slot,
                                                                      .width = lrt.width,
                                                                      .is_signed = lrt.is_signed,
                                                                      .four_state = lrt.four_state,
                                                                      .slice = std::nullopt},
                                              .width = lrt.width,
                                              .is_signed = lrt.is_signed,
                                              .four_state = lrt.four_state,
                                          },
                                      .rhs = std::move(ie),
                                      .intra_delay = nullptr,
                                  },
                              .loc = iv.loc,
                          }));
                }
              }
            }
            for (const lang::StmtPtr& is : node.init_stmts) {
              SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_is, LowerStmt(*is, sidx, fb, pkg_ctx));
              fs.init.push_back(std::move(ir_is));
            }
            if (node.cond != nullptr) {
              SVL_ASSIGN_OR_RETURN(fs.cond, LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            }
            for (const lang::StmtPtr& ss : node.step_stmts) {
              SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_ss, LowerStmt(*ss, sidx, fb, pkg_ctx));
              fs.step.push_back(std::move(ir_ss));
            }
            SVL_ASSIGN_OR_RETURN(fs.body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            if (fb != nullptr) {
              fb->slot_by_name = std::move(saved_slots);
              fb->type_by_name = std::move(saved_types);
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fs), .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::WhileStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cond,
                                 LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::WhileIrStmt{.is_do_while = node.is_do_while,
                                        .cond = std::move(cond),
                                        .body = std::move(body)},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::RepeatStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cnt,
                                 LowerExpr(*node.count, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::RepeatIrStmt{.count = std::move(cnt), .body = std::move(body)},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::ForeverStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = ir::ForeverIrStmt{.body = std::move(body)}, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::DelayStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr d,
                                 LowerExpr(*node.delay, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::DelayIrStmt{.delay = std::move(d), .body = std::move(body)},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::ForkStmt>) {
            ir::ForkIrStmt fk;
            if (node.join_kind == lang::ForkJoinKind::kJoinAny) {
              fk.join_kind = ir::IrForkJoinKind::kJoinAny;
            } else if (node.join_kind == lang::ForkJoinKind::kJoinNone) {
              fk.join_kind = ir::IrForkJoinKind::kJoinNone;
            } else {
              fk.join_kind = ir::IrForkJoinKind::kJoin;
            }
            for (const lang::StmtPtr& br : node.branches) {
              SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr ir_br, LowerStmt(*br, sidx, fb, pkg_ctx));
              fk.branches.push_back(std::move(ir_br));
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fk), .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::TriggerStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e,
                                 LowerExpr(*node.event_expr, sidx, fb, nullptr, pkg_ctx));
            ir::TriggerEventIrStmt tr;
            tr.non_blocking = node.non_blocking;
            if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node); sr != nullptr) {
              tr.event_sig = sr->signal;
            } else if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ev_e->node);
                       lr != nullptr) {
              tr.local_slot = lr->slot;
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = tr, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::DisableStmt>) {
            if (node.is_disable_fork) {
              return std::make_unique<ir::IrStmt>(
                  ir::IrStmt{.node = ir::DisableForkIrStmt{}, .loc = stmt.loc});
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::DisableBlockIrStmt{.target_block = node.target_block},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::CycleDelayStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cyc,
                                 LowerExpr(*node.cycles, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            SignalId clk = SignalId::Invalid();
            ir::IrEdge edge = ir::IrEdge::kPosedge;
            if (!design_.clockings.empty()) {
              clk = design_.clockings.back().clock_sig;
              edge = design_.clockings.back().clock_edge;
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::CycleDelayIrStmt{.cycles = std::move(cyc),
                                             .clock_sig = clk,
                                             .clock_edge = edge,
                                             .body = std::move(body)},
                .loc = stmt.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::EventCtrlStmt>) {
            ir::EventWaitIrStmt ew;
            SVL_ASSIGN_OR_RETURN(ew.body, LowerStmt(*node.body, sidx, fb, pkg_ctx));
            // Check for `@(ev)` where `ev` is a named `event` handle!
            if (!node.control.is_star && node.control.terms.size() == 1 &&
                node.control.terms[0].edge == lang::EdgeKind::kLevel) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e, LowerExpr(*node.control.terms[0].expr, sidx,
                                                                 fb, nullptr, pkg_ctx));
              if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node);
                  sr != nullptr &&
                  design_.signals[sr->signal.Index()].hvl_kind == ir::HvlKind::kEvent) {
                return std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::WaitEventHandleIrStmt{.event_sig = sr->signal,
                                                      .local_slot = std::nullopt,
                                                      .body = std::move(ew.body)},
                    .loc = stmt.loc,
                });
              }
              if (const auto* lr = std::get_if<ir::LocalReadExpr>(&ev_e->node);
                  lr != nullptr && fb != nullptr && lr->slot < fb->slots->size() &&
                  (*fb->slots)[lr->slot].hvl_kind == ir::HvlKind::kEvent) {
                return std::make_unique<ir::IrStmt>(ir::IrStmt{
                    .node = ir::WaitEventHandleIrStmt{.event_sig = SignalId::Invalid(),
                                                      .local_slot = lr->slot,
                                                      .body = std::move(ew.body)},
                    .loc = stmt.loc,
                });
              }
            }
            if (node.control.is_star) {
              // Extract all signals read inside `ew.body`.
              std::vector<SignalId> reads;
              CollectStmtReads(*ew.body, reads);
              for (SignalId rsig : reads) {
                ew.events.push_back(ir::Sensitivity{.signal = rsig, .edge = ir::IrEdge::kLevel});
              }
            } else {
              for (const lang::EventTerm& term : node.control.terms) {
                ir::IrEdge e = ir::IrEdge::kLevel;
                if (term.edge == lang::EdgeKind::kPosedge)
                  e = ir::IrEdge::kPosedge;
                else if (term.edge == lang::EdgeKind::kNegedge)
                  e = ir::IrEdge::kNegedge;
                else if (term.edge == lang::EdgeKind::kEdge)
                  e = ir::IrEdge::kEdge;
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ev_e,
                                     LowerExpr(*term.expr, sidx, fb, nullptr, pkg_ctx));
                if (const auto* sr = std::get_if<ir::SignalReadExpr>(&ev_e->node); sr != nullptr) {
                  ew.events.push_back(ir::Sensitivity{.signal = sr->signal, .edge = e});
                }
              }
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ew), .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::WaitStmt>) {
            if (node.is_wait_fork) {
              return std::make_unique<ir::IrStmt>(
                  ir::IrStmt{.node = ir::WaitForkIrStmt{}, .loc = stmt.loc});
            }
            if (node.cond != nullptr) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr c,
                                   LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
              SVL_ASSIGN_OR_RETURN(ir::IrStmtPtr b, LowerStmt(*node.body, sidx, fb, pkg_ctx));
              return std::make_unique<ir::IrStmt>(ir::IrStmt{
                  .node = ir::WaitCondIrStmt{.cond = std::move(c), .body = std::move(b)},
                  .loc = stmt.loc,
              });
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::ReturnStmt>) {
            ir::IrExprPtr val;
            if (node.value != nullptr) {
              SVL_ASSIGN_OR_RETURN(val, LowerExpr(*node.value, sidx, fb, nullptr, pkg_ctx));
            }
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = ir::ReturnIrStmt{.value = std::move(val)}, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::BreakStmt>) {
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = ir::BreakIrStmt{}, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::ContinueStmt>) {
            return std::make_unique<ir::IrStmt>(
                ir::IrStmt{.node = ir::ContinueIrStmt{}, .loc = stmt.loc});
          } else if constexpr (std::is_same_v<T, lang::ImmediateAssertStmt>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cond,
                                 LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            ir::IrStmtPtr pass_s;
            ir::IrStmtPtr fail_s;
            if (node.pass_stmt != nullptr) {
              SVL_ASSIGN_OR_RETURN(pass_s, LowerStmt(*node.pass_stmt, sidx, fb, pkg_ctx));
            }
            if (node.fail_stmt != nullptr) {
              SVL_ASSIGN_OR_RETURN(fail_s, LowerStmt(*node.fail_stmt, sidx, fb, pkg_ctx));
            }
            ir::AssertKind ak = ir::AssertKind::kAssert;
            if (node.kind == lang::ImmediateAssertStmt::Kind::kAssume) {
              ak = ir::AssertKind::kAssume;
            } else if (node.kind == lang::ImmediateAssertStmt::Kind::kCover) {
              ak = ir::AssertKind::kCover;
            }
            return std::make_unique<ir::IrStmt>(ir::IrStmt{
                .node = ir::AssertIrStmt{.kind = ak,
                                         .label = node.label,
                                         .cond_text = FormatAstExpr(*node.cond),
                                         .cond = std::move(cond),
                                         .pass_stmt = std::move(pass_s),
                                         .fail_stmt = std::move(fail_s)},
                .loc = stmt.loc,
            });
          } else {
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = stmt.loc});
          }
        },
        stmt.node);
  }

  Result<ir::IrStmtPtr> LowerExprAsStmt(const lang::Expr& expr, std::optional<size_t> sidx,
                                        LocalFrameBuilder* fb, const std::string& pkg_ctx) {
    // 0. `void'(expr);` — unwrap void cast statement (e.g. `void'(obj.randomize());`).
    if (const auto* cast = std::get_if<lang::CastExpr>(&expr.node);
        cast != nullptr && cast->target_type == "void" && cast->operand != nullptr) {
      return LowerExprAsStmt(*cast->operand, sidx, fb, pkg_ctx);
    }

    // 1. `i++` / `i--` / `++i` / `--i` desugared into `i = i +/- 1`.
    if (const auto* u = std::get_if<lang::UnaryExpr>(&expr.node);
        u != nullptr && (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc ||
                         u->op == lang::UnaryOp::kPostDec || u->op == lang::UnaryOp::kPreDec)) {
      const bool is_inc = (u->op == lang::UnaryOp::kPostInc || u->op == lang::UnaryOp::kPreInc);
      SVL_ASSIGN_OR_RETURN(ir::IrLvalue lhs, LowerLvalue(*u->operand, sidx, fb));
      SVL_ASSIGN_OR_RETURN(ir::IrExprPtr cur, LowerExpr(*u->operand, sidx, fb, nullptr, pkg_ctx));
      auto one = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::ConstExpr{.value = Logic4::FromU64(32, 1, true)},
          .loc = expr.loc,
      });
      auto rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::BinaryIrExpr{.op = is_inc ? ir::IrBinaryOp::kAdd : ir::IrBinaryOp::kSub,
                                   .lhs = std::move(cur),
                                   .rhs = std::move(one)},
          .loc = expr.loc,
      });
      return std::make_unique<ir::IrStmt>(ir::IrStmt{
          .node = ir::AssignIrStmt{.non_blocking = false,
                                   .lhs = std::move(lhs),
                                   .rhs = std::move(rhs),
                                   .intra_delay = nullptr},
          .loc = expr.loc,
      });
    }

    // 2. Bare system task (`$finish;`, `$stop;`) or bare task call (`step_cpu;`).
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
      if (id->name == "$finish" || id->name == "$stop") {
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::FinishIrStmt{.is_stop = (id->name == "$stop")},
            .loc = expr.loc,
        });
      }
      if (const auto sub_id = ResolveSubprogram(id->package_scope, id->name, sidx, pkg_ctx);
          sub_id.has_value()) {
        return std::make_unique<ir::IrStmt>(ir::IrStmt{
            .node = ir::TaskCallIrStmt{.subprogram_id = *sub_id, .args = {}, .arg_lvals = {}},
            .loc = expr.loc,
        });
      }
    }

    // 3. Call expression (`$display(...)`, `$readmemh(...)`, `s1.latch_write()`,
    // `split_nibbles(...)`).
    if (const auto* call = std::get_if<lang::CallExpr>(&expr.node); call != nullptr) {
      // System tasks.
      if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
          cid != nullptr && !cid->name.empty() && cid->name[0] == '$') {
        if (cid->name == "$finish" || cid->name == "$stop") {
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::FinishIrStmt{.is_stop = (cid->name == "$stop")},
              .loc = expr.loc,
          });
        }
        if (cid->name == "$display" || cid->name == "$write" || cid->name == "$strobe" ||
            cid->name == "$info" || cid->name == "$warning" || cid->name == "$error" ||
            cid->name == "$fatal") {
          ir::DisplayIrStmt ds;
          if (cid->name == "$write")
            ds.kind = ir::DisplayKind::kWrite;
          else if (cid->name == "$strobe")
            ds.kind = ir::DisplayKind::kStrobe;
          else if (cid->name == "$info")
            ds.kind = ir::DisplayKind::kInfo;
          else if (cid->name == "$warning")
            ds.kind = ir::DisplayKind::kWarning;
          else if (cid->name == "$error")
            ds.kind = ir::DisplayKind::kError;
          else if (cid->name == "$fatal")
            ds.kind = ir::DisplayKind::kFatal;
          for (const lang::ExprPtr& a : call->args) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
            ds.args.push_back(std::move(ia));
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ds), .loc = expr.loc});
        }
        if (cid->name == "$readmemh" || cid->name == "$readmemb") {
          if (call->args.size() < 2) {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            fmt::format("{} requires at least 2 arguments", cid->name), expr.loc));
          }
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr fname,
                               LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
          const auto* aid_expr = std::get_if<lang::IdentExpr>(&call->args[1]->node);
          if (aid_expr == nullptr || !sidx.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration, "$readmem target must be an unpacked array", expr.loc));
          }
          const auto ait = scopes_[*sidx].arrays.find(aid_expr->name);
          if (ait == scopes_[*sidx].arrays.end()) {
            return std::unexpected(Error::Make(
                ErrorCode::kElaboration,
                fmt::format("unknown unpacked array '{}' in {}", aid_expr->name, cid->name),
                expr.loc));
          }
          ir::ReadMemIrStmt rm;
          rm.is_hex = (cid->name == "$readmemh");
          rm.filename_expr = std::move(fname);
          rm.array = ait->second;
          if (call->args.size() >= 3) {
            SVL_ASSIGN_OR_RETURN(rm.start_expr,
                                 LowerExpr(*call->args[2], sidx, fb, nullptr, pkg_ctx));
          }
          if (call->args.size() >= 4) {
            SVL_ASSIGN_OR_RETURN(rm.finish_expr,
                                 LowerExpr(*call->args[3], sidx, fb, nullptr, pkg_ctx));
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(rm), .loc = expr.loc});
        }
        if (cid->name == "$cast" && call->args.size() >= 2) {
          SVL_ASSIGN_OR_RETURN(ir::IrLvalue dst, LowerLvalue(*call->args[0], sidx, fb));
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr src,
                               LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{
              .node = ir::CastIrStmt{.dest = std::move(dst), .src = std::move(src)},
              .loc = expr.loc,
          });
        }
        if (cid->name == "$fclose" || cid->name == "$fwrite" || cid->name == "$fdisplay" ||
            cid->name == "$fscanf" || cid->name == "$fgets") {
          ir::FileIoIrStmt fio;
          if (cid->name == "$fclose") {
            fio.kind = ir::FileIoIrStmt::Kind::kFclose;
          } else if (cid->name == "$fwrite") {
            fio.kind = ir::FileIoIrStmt::Kind::kFwrite;
          } else if (cid->name == "$fdisplay") {
            fio.kind = ir::FileIoIrStmt::Kind::kFdisplay;
          } else if (cid->name == "$fscanf") {
            fio.kind = ir::FileIoIrStmt::Kind::kFscanf;
          } else {
            fio.kind = ir::FileIoIrStmt::Kind::kFgets;
          }
          if (fio.kind == ir::FileIoIrStmt::Kind::kFgets) {
            if (call->args.size() >= 2) {
              SVL_ASSIGN_OR_RETURN(fio.fd_expr,
                                   LowerExpr(*call->args[1], sidx, fb, nullptr, pkg_ctx));
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr str_e,
                                   LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
              fio.args.push_back(std::move(str_e));
              if (auto lv = LowerLvalue(*call->args[0], sidx, fb); lv.has_value()) {
                fio.arg_lvals.emplace_back(std::move(*lv));
              } else {
                fio.arg_lvals.emplace_back(std::nullopt);
              }
            }
          } else if (!call->args.empty()) {
            SVL_ASSIGN_OR_RETURN(fio.fd_expr,
                                 LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
            for (size_t i = 1; i < call->args.size(); ++i) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ia,
                                   LowerExpr(*call->args[i], sidx, fb, nullptr, pkg_ctx));
              fio.args.push_back(std::move(ia));
              if (fio.kind == ir::FileIoIrStmt::Kind::kFscanf && i >= 2) {
                if (auto lv = LowerLvalue(*call->args[i], sidx, fb); lv.has_value()) {
                  fio.arg_lvals.emplace_back(std::move(*lv));
                } else {
                  fio.arg_lvals.emplace_back(std::nullopt);
                }
              } else {
                fio.arg_lvals.emplace_back(std::nullopt);
              }
            }
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(fio), .loc = expr.loc});
        }
        if (cid->name == "$set_coverage_db_name" || cid->name == "$load_coverage_db") {
          ir::CovDbIrStmt cdb;
          cdb.is_load = (cid->name == "$load_coverage_db");
          if (!call->args.empty()) {
            SVL_ASSIGN_OR_RETURN(cdb.path_expr,
                                 LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(cdb), .loc = expr.loc});
        }
        // Other system tasks (`$dumpfile`, `$dumpvars`, etc.) -> Nop for now.
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
      }

      // `super.new(...)` and `super.method(...)` base-class dispatch!
      if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node);
          mem != nullptr && std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
        if (!current_class_.IsValid()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration, "'super' used outside of class", expr.loc));
        }
        const ClassId base_cid = design_.classes[current_class_.Index()].base_class;
        if (!base_cid.IsValid()) {
          return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                             "'super' used in class with no base class", expr.loc));
        }
        const ir::SimClassDef& base_def = design_.classes[base_cid.Index()];
        std::optional<uint32_t> target_sub;
        if (mem->member == "new") {
          target_sub = base_def.constructor_id;
        } else if (const auto mit = base_def.vtable.find(mem->member);
                   mit != base_def.vtable.end()) {
          target_sub = mit->second;
        }
        if (!target_sub.has_value()) {
          // Base class has implicit default constructor -> no-op.
          if (mem->member == "new") {
            return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              fmt::format("base class '{}' has no method '{}'", base_def.name, mem->member),
              expr.loc));
        }
        const ir::SimSubprogram& callee_sub = design_.subprograms[*target_sub];
        ir::TaskCallIrStmt tc;
        tc.subprogram_id = *target_sub;
        tc.preserve_this = true;
        for (size_t i = 0; i < call->args.size(); ++i) {
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                               LowerExpr(*call->args[i], sidx, fb, nullptr, pkg_ctx));
          tc.args.push_back(std::move(ae));
          if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
            SVL_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call->args[i], sidx, fb));
            tc.arg_lvals.emplace_back(std::move(lv));
          } else {
            tc.arg_lvals.emplace_back(std::nullopt);
          }
        }
        return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
      }

      // `std::randomize(...) [with { ... }]` or bare class `randomize()` statement
      if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
          cid != nullptr && cid->name == "randomize") {
        SVL_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re, LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
        return std::make_unique<ir::IrStmt>(
            ir::IrStmt{.node = ir::RandomizeIrStmt{.expr = std::move(re)}, .loc = expr.loc});
      }

      // HVL method call statement (`sem.get()`, `mb.put()`, `q.push_back()`, `obj.method()`).
      if (const auto* mem = std::get_if<lang::MemberExpr>(&call->callee->node); mem != nullptr) {
        if (mem->member == "randomize") {
          SVL_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re,
                               LowerRandomizeCall(*call, sidx, fb, pkg_ctx));
          return std::make_unique<ir::IrStmt>(
              ir::IrStmt{.node = ir::RandomizeIrStmt{.expr = std::move(re)}, .loc = expr.loc});
        }
        if ((mem->member == "rand_mode" || mem->member == "constraint_mode") &&
            !call->args.empty()) {
          const bool is_cm = (mem->member == "constraint_mode");
          ir::CrvModeIrStmt ms;
          ms.is_constraint_mode = is_cm;
          if (const auto* inner = std::get_if<lang::MemberExpr>(&mem->base->node);
              inner != nullptr) {
            SVL_ASSIGN_OR_RETURN(ms.obj_expr, LowerExpr(*inner->base, sidx, fb, nullptr, pkg_ctx));
            ms.target_name = inner->member;
          } else {
            SVL_ASSIGN_OR_RETURN(ms.obj_expr, LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
          }
          SVL_ASSIGN_OR_RETURN(ms.value_expr,
                               LowerExpr(*call->args[0], sidx, fb, nullptr, pkg_ctx));
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(ms), .loc = expr.loc});
        }
        // Distinguish hierarchical module task call (`u_b0.do_write(...)`) from HVL method call!
        const bool is_child_module_call = [&]() {
          if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
              bid != nullptr && sidx.has_value()) {
            return scopes_[*sidx].child_scopes.contains(bid->name);
          }
          return false;
        }();
        if (!is_child_module_call) {
          SVL_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                               LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
          ir::HvlMethodCallIrStmt mc;
          mc.receiver = std::move(recv);
          mc.method = mem->member;
          for (const lang::ExprPtr& a : call->args) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
            mc.args.push_back(std::move(ae));
            if (auto lv = LowerLvalue(*a, sidx, fb); lv.has_value()) {
              mc.arg_lvals.emplace_back(std::move(*lv));
            } else {
              mc.arg_lvals.emplace_back(std::nullopt);
            }
          }
          return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(mc), .loc = expr.loc});
        }
      }

      // User task / void-function call (local, package-scoped, or hierarchical
      // `u_b0.do_write(...)`).
      SVL_ASSIGN_OR_RETURN(const uint32_t sub_id, ResolveCallee(*call->callee, sidx, pkg_ctx));
      const ir::SimSubprogram& callee_sub = design_.subprograms[sub_id];
      ir::TaskCallIrStmt tc;
      tc.subprogram_id = sub_id;
      for (size_t i = 0; i < call->args.size(); ++i) {
        const lang::ResolvedType* arg_hint = nullptr;
        if (i < callee_sub.args.size()) {
          // Check if formal argument is a struct typedef so `'{...}` actuals lower properly!
          arg_hint = LookupSubprogramArgType(sub_id, i);
        }
        SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                             LowerExpr(*call->args[i], sidx, fb, arg_hint, pkg_ctx));
        tc.args.push_back(std::move(ae));
        if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
          SVL_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*call->args[i], sidx, fb));
          tc.arg_lvals.emplace_back(std::move(lv));
        } else {
          tc.arg_lvals.emplace_back(std::nullopt);
        }
      }
      return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(tc), .loc = expr.loc});
    }

    return std::make_unique<ir::IrStmt>(ir::IrStmt{.node = ir::NopStmt{}, .loc = expr.loc});
  }

  // ===========================================================================
  // Lvalue & Expression Lowering (Including Packed Structs & Assignment Patterns)
  // ===========================================================================

  /// Resolves a nested packed struct member chain (`o2.inner.tag`) to its root base
  /// expression, cumulative LSB bit offset, field width, signedness, and struct metadata.
  struct StructFieldChain {
    const lang::Expr* root_expr = nullptr;
    uint32_t lsb_offset = 0;
    uint32_t width = 1;
    bool is_signed = false;
    bool four_state = true;
    const lang::ResolvedStructField* leaf_field = nullptr;
  };

  std::optional<StructFieldChain> TryResolveStructMemberChain(const lang::Expr& expr,
                                                              std::optional<size_t> sidx,
                                                              const LocalFrameBuilder* fb) const {
    std::vector<std::string_view> chain;
    const lang::Expr* cur = &expr;
    while (const auto* mem = std::get_if<lang::MemberExpr>(&cur->node)) {
      chain.push_back(mem->member);
      cur = mem->base.get();
    }
    if (chain.empty()) {
      return std::nullopt;
    }
    std::ranges::reverse(chain);

    const lang::ResolvedType* root_rt = InferBaseStructType(*cur, sidx, fb);
    if (root_rt == nullptr || root_rt->struct_fields.empty()) {
      return std::nullopt;
    }

    const std::vector<lang::ResolvedStructField>* fields = &root_rt->struct_fields;
    uint32_t acc_lsb = 0;
    const lang::ResolvedStructField* found = nullptr;
    for (std::string_view fname : chain) {
      found = nullptr;
      for (const lang::ResolvedStructField& f : *fields) {
        if (f.name == fname) {
          found = &f;
          break;
        }
      }
      if (found == nullptr) {
        return std::nullopt;
      }
      acc_lsb += found->lsb_offset;
      fields = &found->sub_fields;
    }
    if (found == nullptr) {
      return std::nullopt;
    }
    return StructFieldChain{
        .root_expr = cur,
        .lsb_offset = acc_lsb,
        .width = found->width,
        .is_signed = found->is_signed,
        .four_state = found->four_state,
        .leaf_field = found,
    };
  }

  const lang::ResolvedType* InferBaseStructType(const lang::Expr& expr, std::optional<size_t> sidx,
                                                const LocalFrameBuilder* fb) const {
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
      if (fb != nullptr) {
        if (const auto tit = fb->type_by_name.find(id->name); tit != fb->type_by_name.end()) {
          return &tit->second;
        }
        if (const auto stit = fb->static_types.find(id->name); stit != fb->static_types.end()) {
          return &stit->second;
        }
      }
      if (sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signal_types.find(id->name);
            sit != scopes_[*sidx].signal_types.end()) {
          return &sit->second;
        }
      }
    }
    // Array element of packed struct: `tbl[2]` -> element type `elem_t`!
    if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
      const lang::Expr* base = ix->base.get();
      while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
        base = inner->base.get();
      }
      if (const auto* aid = std::get_if<lang::IdentExpr>(&base->node);
          aid != nullptr && sidx.has_value()) {
        if (const auto ait = scopes_[*sidx].array_elem_types.find(aid->name);
            ait != scopes_[*sidx].array_elem_types.end()) {
          return &ait->second;
        }
      }
    }
    return nullptr;
  }

  const lang::ResolvedType* InferLhsStructType(const lang::Expr& lhs, std::optional<size_t> sidx,
                                               const LocalFrameBuilder* fb) const {
    return InferBaseStructType(lhs, sidx, fb);
  }

  const lang::ResolvedType* LookupSubprogramArgType(uint32_t sub_id, size_t arg_idx) const {
    for (const PendingSubprogram& ps : pending_subprograms_) {
      if (ps.id == sub_id && arg_idx < ps.decl->args.size()) {
        const lang::DataType& dt = ps.decl->args[arg_idx].type;
        if (dt.kind == lang::BaseTypeKind::kNamed && ps.scope_idx.has_value()) {
          const auto& tds = scopes_[*ps.scope_idx].elab->typedefs;
          if (const auto it = tds.find(dt.type_name); it != tds.end()) {
            return &it->second;
          }
        }
      }
    }
    return nullptr;
  }

  Result<ir::IrLvalue> LowerLvalue(const lang::Expr& expr, std::optional<size_t> sidx,
                                   LocalFrameBuilder* fb) {
    // 1. Concatenation LHS `{a, b}`
    if (const auto* cat = std::get_if<lang::ConcatExpr>(&expr.node); cat != nullptr) {
      ir::ConcatLval cl;
      uint32_t total_w = 0;
      for (const lang::ExprPtr& el : cat->elements) {
        SVL_ASSIGN_OR_RETURN(ir::IrLvalue part, LowerLvalue(*el, sidx, fb));
        total_w += part.width;
        cl.parts.push_back(std::move(part));
      }
      return ir::IrLvalue{
          .target = std::move(cl), .width = total_w, .is_signed = false, .four_state = true};
    }

    // 2. Slice or bit-select on packed struct field or signal/local/array!
    if (const auto* sl = std::get_if<lang::SliceExpr>(&expr.node); sl != nullptr) {
      SVL_ASSIGN_OR_RETURN(ir::IrLvalue base_lv, LowerLvalue(*sl->base, sidx, fb));
      SVL_ASSIGN_OR_RETURN(const int64_t a, EvalStaticI64(*sl->lhs, sidx.value_or(0)));
      SVL_ASSIGN_OR_RETURN(const int64_t b, EvalStaticI64(*sl->rhs, sidx.value_or(0)));
      uint32_t rel_lsb = 0;
      uint32_t w = 1;
      if (sl->kind == lang::SliceKind::kConstRange) {
        w = static_cast<uint32_t>(std::abs(a - b) + 1);
        rel_lsb = static_cast<uint32_t>(std::min(a, b));
      } else if (sl->kind == lang::SliceKind::kIndexedPlus) {
        w = static_cast<uint32_t>(std::max<int64_t>(1, b));
        rel_lsb = static_cast<uint32_t>(std::max<int64_t>(0, a));
      } else {
        w = static_cast<uint32_t>(std::max<int64_t>(1, b));
        rel_lsb = static_cast<uint32_t>(std::max<int64_t>(0, a - b + 1));
      }
      ComposeSliceOntoLval(base_lv, rel_lsb, w, nullptr);
      return base_lv;
    }

    // 3. Packed struct member access `p1.u8` / `o2.inner.tag` / `tbl[2].data`!
    if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb); chain.has_value()) {
      SVL_ASSIGN_OR_RETURN(ir::IrLvalue root_lv, LowerLvalue(*chain->root_expr, sidx, fb));
      ComposeSliceOntoLval(root_lv, chain->lsb_offset, chain->width, nullptr);
      root_lv.is_signed = chain->is_signed;
      root_lv.four_state = chain->four_state;
      return root_lv;
    }

    // 3b. Interface / virtual-interface / clocking / class object field lvalue (`this.x`, `obj.x`,
    // `vif.data`, `u_if.data`, `cb.data`)!
    if (const auto* mem = std::get_if<lang::MemberExpr>(&expr.node); mem != nullptr) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
          bid != nullptr && sidx.has_value()) {
        // Direct child interface signal (`u_if.data = 8'h55`).
        if (const auto cit = scopes_[*sidx].child_scopes.find(bid->name);
            cit != scopes_[*sidx].child_scopes.end()) {
          const ScopeContext& cctx = scopes_[cit->second];
          if (const auto sit = cctx.signals.find(mem->member); sit != cctx.signals.end()) {
            const ir::SimSignal& s = design_.signals[sit->second.Index()];
            return ir::IrLvalue{
                .target = ir::SignalLval{.signal = sit->second, .slice = std::nullopt},
                .width = s.width,
                .is_signed = s.is_signed,
                .four_state = s.four_state,
                .hvl_kind = s.hvl_kind,
            };
          }
        }
        // Clocking block output drive (`cb.data <= ...`).
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
            if (const auto csit = cb.signals.find(mem->member); csit != cb.signals.end()) {
              const ir::SimSignal& s = design_.signals[csit->second.Index()];
              uint64_t oskew = cb.output_skew;
              if (const auto oit = cb.output_skews.find(mem->member);
                  oit != cb.output_skews.end()) {
                oskew = oit->second;
              }
              return ir::IrLvalue{
                  .target =
                      ir::SignalLval{
                          .signal = csit->second, .slice = std::nullopt, .clocking_skew = oskew},
                  .width = s.width,
                  .is_signed = s.is_signed,
                  .four_state = s.four_state,
                  .hvl_kind = s.hvl_kind,
                  .class_id = s.class_id,
                  .enum_id = s.enum_id,
              };
            }
          }
        }
      }
      // Nested clocking output drive (`bus.cb.data <= ...`, `vif.cb.data <= ...`).
      if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&mem->base->node);
          inner_mem != nullptr) {
        for (const ir::SimClockingBlock& cb : design_.clockings) {
          if (cb.name == inner_mem->member) {
            uint64_t oskew = cb.output_skew;
            if (const auto oit = cb.output_skews.find(mem->member); oit != cb.output_skews.end()) {
              oskew = oit->second;
            }
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr vif_e,
                                 LowerExpr(*inner_mem->base, sidx, fb, nullptr, ""));
            return ir::IrLvalue{
                .target = ir::ObjFieldLval{.obj_expr = std::move(vif_e),
                                           .field_name = mem->member,
                                           .clocking_skew = oskew},
                .width = 64,
                .is_signed = true,
                .four_state = false,
                .hvl_kind = ir::HvlKind::kNone,
            };
          }
        }
      }
      SVL_ASSIGN_OR_RETURN(ir::IrExprPtr obj_e, LowerExpr(*mem->base, sidx, fb, nullptr, ""));
      return ir::IrLvalue{
          .target =
              ir::ObjFieldLval{
                  .obj_expr = std::move(obj_e), .field_name = mem->member, .clocking_skew = 0},
          .width = 64,
          .is_signed = true,
          .four_state = false,
          .hvl_kind = ir::HvlKind::kNone,
      };
    }

    // 4. Index expression: unpacked array `arr[i]`, HVL collection `q[i]`/`dyn[i]`/`map[k]`,
    // class array field `obj.arr[i]`, OR vector bit-select `p1.u8[7]`!
    if (const auto* ix = std::get_if<lang::IndexExpr>(&expr.node); ix != nullptr) {
      // Check for class array field `obj.arr[i]` or `arr[i]` inside class method.
      if (const auto* mem = std::get_if<lang::MemberExpr>(&ix->base->node); mem != nullptr) {
        if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
            cdef != nullptr) {
          if (const auto fit = cdef->field_index.find(mem->member);
              fit != cdef->field_index.end() && cdef->fields[fit->second].is_array) {
            const ir::ClassFieldMeta& fm = cdef->fields[fit->second];
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr he, LowerExpr(*ix->base, sidx, fb, nullptr, ""));
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
            return ir::IrLvalue{
                .target = ir::HvlIndexLval{.handle_sig = SignalId::Invalid(),
                                           .local_slot = std::nullopt,
                                           .handle_expr = std::move(he),
                                           .kind = ir::HvlKind::kDynArray,
                                           .key_expr = std::move(ke)},
                .width = fm.elem_width,
                .is_signed = fm.elem_signed,
                .four_state = fm.four_state,
                .hvl_kind = ir::HvlKind::kNone,
            };
          }
        }
      }
      // Check for HVL collection index lvalue (`q[i] = v`, `dyn[i] = v`, `map[k] = v`).
      if (const auto* hid = std::get_if<lang::IdentExpr>(&ix->base->node); hid != nullptr) {
        if (sidx.has_value()) {
          if (const auto sit = scopes_[*sidx].signals.find(hid->name);
              sit != scopes_[*sidx].signals.end()) {
            const ir::SimSignal& sig = design_.signals[sit->second.Index()];
            if (sig.hvl_kind == ir::HvlKind::kQueue || sig.hvl_kind == ir::HvlKind::kDynArray ||
                sig.hvl_kind == ir::HvlKind::kAssocArray) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ke, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
              return ir::IrLvalue{
                  .target = ir::HvlIndexLval{.handle_sig = sit->second,
                                             .local_slot = std::nullopt,
                                             .kind = sig.hvl_kind,
                                             .key_expr = std::move(ke)},
                  .width = sig.hvl_elem_width,
                  .is_signed = sig.hvl_elem_signed,
                  .four_state = false,
                  .hvl_kind = sig.hvl_elem_is_string ? ir::HvlKind::kString : ir::HvlKind::kNone,
              };
            }
          }
        }
      }
      // Collect chained indices `grid[r][c]`.
      std::vector<const lang::Expr*> idx_exprs;
      const lang::Expr* base = &expr;
      while (const auto* inner = std::get_if<lang::IndexExpr>(&base->node)) {
        idx_exprs.push_back(inner->index.get());
        base = inner->base.get();
      }
      std::ranges::reverse(idx_exprs);

      // Check if `base` is an unpacked array!
      if (const auto* bid = std::get_if<lang::IdentExpr>(&base->node);
          bid != nullptr && sidx.has_value()) {
        if (const auto ait = scopes_[*sidx].arrays.find(bid->name);
            ait != scopes_[*sidx].arrays.end()) {
          const ir::SimArray& arr = design_.arrays[ait->second.Index()];
          const size_t ndims = arr.dims.size();
          if (idx_exprs.size() >= ndims) {
            std::vector<ir::IrExprPtr> ir_indices;
            for (size_t d = 0; d < ndims; ++d) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                   LowerExpr(*idx_exprs[d], sidx, fb, nullptr, ""));
              ir_indices.push_back(std::move(ie));
            }
            ir::IrLvalue lv{
                .target = ir::ArrayLval{.array = ait->second,
                                        .indices = std::move(ir_indices),
                                        .slice = std::nullopt},
                .width = arr.elem_width,
                .is_signed = arr.elem_signed,
                .four_state = arr.elem_four_state,
            };
            if (idx_exprs.size() > ndims) {
              // Extra trailing bit-select on array element `arr[i][bit]`.
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e,
                                   LowerExpr(*idx_exprs[ndims], sidx, fb, nullptr, ""));
              ComposeSliceOntoLval(lv, 0, 1, std::move(bit_e));
            }
            return lv;
          }
        }
      }

      // Otherwise it is a single-bit select on a vector/struct field (`p1.u8[7]`, `out_v[2]`).
      SVL_ASSIGN_OR_RETURN(ir::IrLvalue base_lv, LowerLvalue(*ix->base, sidx, fb));
      if (auto cidx = EvalStaticI64(*ix->index, sidx.value_or(0)); cidx.has_value()) {
        ComposeSliceOntoLval(base_lv, static_cast<uint32_t>(std::max<int64_t>(0, *cidx)), 1,
                             nullptr);
      } else {
        SVL_ASSIGN_OR_RETURN(ir::IrExprPtr dyn_idx, LowerExpr(*ix->index, sidx, fb, nullptr, ""));
        ComposeSliceOntoLval(base_lv, 0, 1, std::move(dyn_idx));
      }
      return base_lv;
    }

    // 5. Simple identifier (local slot, static local, or scope signal).
    if (const auto* id = std::get_if<lang::IdentExpr>(&expr.node); id != nullptr) {
      if (fb != nullptr) {
        if (const auto lit = fb->slot_by_name.find(id->name); lit != fb->slot_by_name.end()) {
          const ir::LocalSlotMeta& meta = (*fb->slots)[lit->second];
          return ir::IrLvalue{
              .target = ir::LocalLval{.slot = lit->second,
                                      .width = meta.width,
                                      .is_signed = meta.is_signed,
                                      .four_state = meta.four_state,
                                      .slice = std::nullopt},
              .width = meta.width,
              .is_signed = meta.is_signed,
              .four_state = meta.four_state,
              .hvl_kind = meta.hvl_kind,
              .class_id = meta.class_id,
              .enum_id = meta.enum_id,
          };
        }
        if (const auto stit = fb->static_signals.find(id->name); stit != fb->static_signals.end()) {
          const ir::SimSignal& s = design_.signals[stit->second.Index()];
          return ir::IrLvalue{
              .target = ir::SignalLval{.signal = stit->second, .slice = std::nullopt},
              .width = s.width,
              .is_signed = s.is_signed,
              .four_state = s.four_state,
              .hvl_kind = s.hvl_kind,
              .class_id = s.class_id,
              .enum_id = s.enum_id,
          };
        }
      }
      if (sidx.has_value()) {
        if (const auto sit = scopes_[*sidx].signals.find(id->name);
            sit != scopes_[*sidx].signals.end()) {
          const ir::SimSignal& s = design_.signals[sit->second.Index()];
          return ir::IrLvalue{
              .target = ir::SignalLval{.signal = sit->second, .slice = std::nullopt},
              .width = s.width,
              .is_signed = s.is_signed,
              .four_state = s.four_state,
              .hvl_kind = s.hvl_kind,
              .class_id = s.class_id,
              .enum_id = s.enum_id,
          };
        }
      }
      // Bare field inside a class method (`x = 5;` -> `this.x = 5;`).
      if (current_class_.IsValid()) {
        const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
        if (const auto fit = cdef.field_index.find(id->name); fit != cdef.field_index.end()) {
          const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
          return ir::IrLvalue{
              .target = ir::ObjFieldLval{.obj_expr = std::make_unique<ir::IrExpr>(
                                             ir::IrExpr{.node = ir::ThisIrExpr{}, .loc = expr.loc}),
                                         .field_name = id->name,
                                         .clocking_skew = 0},
              .width = fm.width,
              .is_signed = fm.is_signed,
              .four_state = fm.four_state,
              .hvl_kind = fm.hvl_kind,
          };
        }
      }
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         fmt::format("unknown lvalue identifier '{}'", id->name),
                                         expr.loc));
    }

    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unsupported assignment target", expr.loc));
  }

  void ComposeSliceOntoLval(ir::IrLvalue& lv, uint32_t add_lsb, uint32_t new_width,
                            ir::IrExprPtr dyn_lsb) const {
    auto apply = [&](std::optional<ir::BitSliceTarget>& sl, int32_t base_lsb, bool desc) {
      if (!sl.has_value()) {
        sl = ir::BitSliceTarget{
            .lsb_expr = std::move(dyn_lsb),
            .const_lsb = add_lsb,
            .width = new_width,
            .base_lsb = base_lsb,
            .base_descending = desc,
            .raw_zero_based = true,
        };
      } else {
        if (dyn_lsb == nullptr && sl->lsb_expr == nullptr) {
          sl->const_lsb += add_lsb;
        } else if (dyn_lsb != nullptr) {
          sl->lsb_expr = std::move(dyn_lsb);
        }
        sl->width = new_width;
      }
    };

    if (auto* s = std::get_if<ir::SignalLval>(&lv.target)) {
      const ir::SimSignal& sig = design_.signals[s->signal.Index()];
      apply(s->slice, std::min(sig.msb, sig.lsb), sig.msb >= sig.lsb);
    } else if (auto* a = std::get_if<ir::ArrayLval>(&lv.target)) {
      apply(a->slice, 0, true);
    } else if (auto* l = std::get_if<ir::LocalLval>(&lv.target)) {
      apply(l->slice, 0, true);
    }
    lv.width = new_width;
    lv.is_signed = false;
  }

  Result<ir::IrExprPtr> LowerExpr(const lang::Expr& expr, std::optional<size_t> sidx,
                                  LocalFrameBuilder* fb, const lang::ResolvedType* struct_hint,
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
                      ir::ConstExpr{
                          .value = std::move(v), .is_unsized_fill = true, .fill_bit = fb4},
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
            return std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = ir::StringConstExpr{.value = node.value}, .loc = expr.loc});
          } else if constexpr (std::is_same_v<T, lang::TimeLiteralExpr>) {
            // Parse leading integer for delay ticks.
            uint64_t ticks = 0;
            for (char c : node.raw) {
              if (c >= '0' && c <= '9') {
                ticks = ticks * 10u + static_cast<uint64_t>(c - '0');
              } else if (c != '_') {
                break;
              }
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = Logic4::FromU64(64, ticks)},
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
            if (node.name == "$stime") {
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SysFuncIrExpr{.kind = ir::SysFuncKind::kStime}, .loc = expr.loc});
            }
            // Local variable / argument / static local in function/task/block.
            if (fb != nullptr && node.package_scope.empty()) {
              if (const auto lit = fb->slot_by_name.find(node.name);
                  lit != fb->slot_by_name.end()) {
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
            if (sidx.has_value() && node.package_scope.empty()) {
              const ScopeContext& ctx = scopes_[*sidx];
              // `inout` aliased port -> read directly from parent physical net(s)!
              if (const auto ait = ctx.inout_aliases.find(node.name);
                  ait != ctx.inout_aliases.end()) {
                return BuildInoutReadExpr(ait->second, expr.loc);
              }
              if (const auto sit = ctx.signals.find(node.name); sit != ctx.signals.end()) {
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::SignalReadExpr{.signal = sit->second},
                    .loc = expr.loc,
                });
              }
              // Interface instance handle (`vif = u_if;` or `new(u_if)`)!
              if (const auto cit = ctx.child_scopes.find(node.name);
                  cit != ctx.child_scopes.end()) {
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::ScopeHandleIrExpr{.interface_scope = scopes_[cit->second].scope_id},
                    .loc = expr.loc,
                });
              }
              if (const auto pit = ctx.elab->params.find(node.name);
                  pit != ctx.elab->params.end()) {
                if (const auto* lv = std::get_if<Logic4>(&pit->second)) {
                  return std::make_unique<ir::IrExpr>(
                      ir::IrExpr{.node = ir::ConstExpr{.value = *lv}, .loc = expr.loc});
                }
                if (const auto* sv = std::get_if<std::string>(&pit->second)) {
                  return std::make_unique<ir::IrExpr>(
                      ir::IrExpr{.node = ir::StringConstExpr{.value = *sv}, .loc = expr.loc});
                }
              }
              if (const auto eit = ctx.elab->enum_constants.find(node.name);
                  eit != ctx.elab->enum_constants.end()) {
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = ir::ConstExpr{.value = eit->second}, .loc = expr.loc});
              }
            }
            // Package-scoped enum literal lookup (e.g. `FULL_ON` inside `package UPF;` or
            // `UPF::FULL_ON`).
            {
              const std::string& target_pkg =
                  !node.package_scope.empty() ? node.package_scope : pkg_ctx;
              if (!target_pkg.empty()) {
                if (const auto pit = elab_.packages.find(target_pkg); pit != elab_.packages.end()) {
                  for (const lang::ModuleItem& pitem : pit->second->items) {
                    if (const auto* td = std::get_if<lang::TypedefDecl>(&pitem.node);
                        td != nullptr && td->type.kind == lang::BaseTypeKind::kEnum) {
                      int64_t next_val = 0;
                      const uint32_t ew = (td->type.enum_base != nullptr &&
                                           td->type.enum_base->kind == lang::BaseTypeKind::kInt)
                                              ? 32u
                                              : 32u;
                      for (const auto& em : td->type.enum_members) {
                        int64_t cur_val = next_val;
                        if (em.value != nullptr) {
                          if (auto ev = EvalStaticI64(*em.value, sidx.value_or(0));
                              ev.has_value()) {
                            cur_val = *ev;
                          }
                        }
                        if (em.name == node.name) {
                          return std::make_unique<ir::IrExpr>(ir::IrExpr{
                              .node = ir::ConstExpr{.value = Logic4::FromI64(ew, cur_val, true)},
                              .loc = expr.loc,
                          });
                        }
                        next_val = cur_val + 1;
                      }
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
            // Bare field or class value-parameter read inside a class method.
            if (current_class_.IsValid()) {
              if (current_class_.Index() < class_param_envs_.size()) {
                const auto& vparams = class_param_envs_[current_class_.Index()].val_params;
                if (const auto vpit = vparams.find(node.name); vpit != vparams.end()) {
                  return std::make_unique<ir::IrExpr>(
                      ir::IrExpr{.node = ir::ConstExpr{.value = vpit->second}, .loc = expr.loc});
                }
              }
              const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
              if (cdef.field_index.contains(node.name)) {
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
            return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                               fmt::format("unknown identifier '{}'", node.name),
                                               expr.loc));
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            // Packed struct member read (`p1.s8`, `o2.inner.tag`, `tbl[2].data`)!
            if (const auto chain = TryResolveStructMemberChain(expr, sidx, fb); chain.has_value()) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr base_e,
                                   LowerExpr(*chain->root_expr, sidx, fb, nullptr, pkg_ctx));
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SliceIrExpr{.base = std::move(base_e),
                                          .lsb_expr = MakeConstU32(chain->lsb_offset, expr.loc),
                                          .width = chain->width,
                                          .result_signed = chain->is_signed,
                                          .base_lsb = 0,
                                          .base_descending = true,
                                          .raw_zero_based = true},
                  .loc = expr.loc,
              });
            }
            // Named event `.triggered` property!
            if (node.member == "triggered") {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                                   LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::HvlMethodCallIrExpr{.receiver = std::move(recv),
                                                  .method = "triggered",
                                                  .args = {},
                                                  .arg_lvals = {}},
                  .loc = expr.loc,
              });
            }
            // Nested interface/virtual-interface clocking block read (`bus.cb.data`,
            // `vif.cb.data`).
            if (const auto* inner_mem = std::get_if<lang::MemberExpr>(&node.base->node);
                inner_mem != nullptr) {
              // Case A: `bus.cb.data` where `bus` is a child interface instance in current scope.
              if (const auto* iface_id = std::get_if<lang::IdentExpr>(&inner_mem->base->node);
                  iface_id != nullptr && sidx.has_value()) {
                if (const auto cit = scopes_[*sidx].child_scopes.find(iface_id->name);
                    cit != scopes_[*sidx].child_scopes.end()) {
                  const ScopeId iface_scope = scopes_[cit->second].scope_id;
                  for (const ir::SimClockingBlock& cb : design_.clockings) {
                    if (cb.owner_scope == iface_scope && cb.name == inner_mem->member) {
                      uint64_t iskew = cb.input_skew;
                      if (const auto iit = cb.input_skews.find(node.member);
                          iit != cb.input_skews.end()) {
                        iskew = iit->second;
                      }
                      return std::make_unique<ir::IrExpr>(ir::IrExpr{
                          .node =
                              ir::ObjFieldReadIrExpr{
                                  .obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                      .node = ir::ScopeHandleIrExpr{.interface_scope = iface_scope},
                                      .loc = expr.loc}),
                                  .field_name = node.member,
                                  .preponed_sample = true,
                                  .input_skew = iskew},
                          .loc = expr.loc,
                      });
                    }
                  }
                }
              }
              // Case B: `vif.cb.data` where `vif` is a virtual interface handle.
              for (const ir::SimClockingBlock& cb : design_.clockings) {
                if (cb.name == inner_mem->member) {
                  uint64_t iskew = cb.input_skew;
                  if (const auto iit = cb.input_skews.find(node.member);
                      iit != cb.input_skews.end()) {
                    iskew = iit->second;
                  }
                  SVL_ASSIGN_OR_RETURN(ir::IrExprPtr vif_e,
                                       LowerExpr(*inner_mem->base, sidx, fb, nullptr, pkg_ctx));
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(vif_e),
                                                     .field_name = node.member,
                                                     .preponed_sample = true,
                                                     .input_skew = iskew},
                      .loc = expr.loc,
                  });
                }
              }
            }
            // Hierarchical signal read (`u_if.data`) or clocking block read (`cb.data`).
            if (const auto* bid = std::get_if<lang::IdentExpr>(&node.base->node);
                bid != nullptr && sidx.has_value()) {
              if (const auto cit = scopes_[*sidx].child_scopes.find(bid->name);
                  cit != scopes_[*sidx].child_scopes.end()) {
                const ScopeContext& cctx = scopes_[cit->second];
                if (const auto sit = cctx.signals.find(node.member); sit != cctx.signals.end()) {
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::SignalReadExpr{.signal = sit->second},
                      .loc = expr.loc,
                  });
                }
              }
              for (const ir::SimClockingBlock& cb : design_.clockings) {
                if (cb.owner_scope == scopes_[*sidx].scope_id && cb.name == bid->name) {
                  if (const auto csit = cb.signals.find(node.member); csit != cb.signals.end()) {
                    uint64_t iskew = cb.input_skew;
                    if (const auto iit = cb.input_skews.find(node.member);
                        iit != cb.input_skews.end()) {
                      iskew = iit->second;
                    }
                    return std::make_unique<ir::IrExpr>(ir::IrExpr{
                        .node =
                            ir::ObjFieldReadIrExpr{
                                .obj_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
                                    .node =
                                        ir::ScopeHandleIrExpr{.interface_scope = cb.owner_scope},
                                    .loc = expr.loc}),
                                .field_name = node.member,
                                .preponed_sample = true,
                                .input_skew = iskew},
                        .loc = expr.loc,
                    });
                  }
                }
              }
            }
            // OOP object field / virtual interface signal read (`this.x`, `obj.x`, `vif.data`).
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr obj_e,
                                 LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ObjFieldReadIrExpr{.obj_expr = std::move(obj_e),
                                               .field_name = node.member,
                                               .preponed_sample = false},
                .loc = expr.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            // Class array field read (`obj.arr[i]` or `arr[i]` inside class).
            if (const auto* mem = std::get_if<lang::MemberExpr>(&node.base->node); mem != nullptr) {
              if (const ir::SimClassDef* cdef = InferClassDefOfExpr(*mem->base, sidx, fb);
                  cdef != nullptr) {
                if (const auto fit = cdef->field_index.find(mem->member);
                    fit != cdef->field_index.end() && cdef->fields[fit->second].is_array) {
                  SVL_ASSIGN_OR_RETURN(ir::IrExprPtr he,
                                       LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
                  SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                       LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                                     .local_slot = std::nullopt,
                                                     .handle_expr = std::move(he),
                                                     .kind = ir::HvlKind::kDynArray,
                                                     .key_expr = std::move(ke)},
                      .loc = expr.loc,
                  });
                }
              }
            }
            if (const auto* aid = std::get_if<lang::IdentExpr>(&node.base->node);
                aid != nullptr && current_class_.IsValid()) {
              const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
              if (const auto fit = cdef.field_index.find(aid->name);
                  fit != cdef.field_index.end() && cdef.fields[fit->second].is_array) {
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr he,
                                     LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                     LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                return std::make_unique<ir::IrExpr>(ir::IrExpr{
                    .node = ir::HvlIndexReadIrExpr{.handle_sig = SignalId::Invalid(),
                                                   .local_slot = std::nullopt,
                                                   .handle_expr = std::move(he),
                                                   .kind = ir::HvlKind::kDynArray,
                                                   .key_expr = std::move(ke)},
                    .loc = expr.loc,
                });
              }
            }
            // HVL collection read (`q[i]`, `q[$]`, `dyn[i]`, `map[k]`).
            if (const auto* hid = std::get_if<lang::IdentExpr>(&node.base->node);
                hid != nullptr && sidx.has_value()) {
              if (const auto sit = scopes_[*sidx].signals.find(hid->name);
                  sit != scopes_[*sidx].signals.end()) {
                const ir::SimSignal& sig = design_.signals[sit->second.Index()];
                if (sig.hvl_kind == ir::HvlKind::kQueue || sig.hvl_kind == ir::HvlKind::kDynArray ||
                    sig.hvl_kind == ir::HvlKind::kAssocArray) {
                  SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ke,
                                       LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
                  return std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node = ir::HvlIndexReadIrExpr{.handle_sig = sit->second,
                                                     .local_slot = std::nullopt,
                                                     .kind = sig.hvl_kind,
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
              if (const auto ait = scopes_[*sidx].arrays.find(bid->name);
                  ait != scopes_[*sidx].arrays.end()) {
                const ir::SimArray& arr = design_.arrays[ait->second.Index()];
                const size_t ndims = arr.dims.size();
                if (idxs.size() >= ndims) {
                  std::vector<ir::IrExprPtr> ir_idxs;
                  for (size_t d = 0; d < ndims; ++d) {
                    SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ie,
                                         LowerExpr(*idxs[d], sidx, fb, nullptr, pkg_ctx));
                    ir_idxs.push_back(std::move(ie));
                  }
                  ir::IrExprPtr arr_e = std::make_unique<ir::IrExpr>(ir::IrExpr{
                      .node =
                          ir::ArrayReadExpr{.array = ait->second, .indices = std::move(ir_idxs)},
                      .loc = expr.loc,
                  });
                  if (idxs.size() > ndims) {
                    SVL_ASSIGN_OR_RETURN(ir::IrExprPtr bit_e,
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
            // Bit-select on a packed vector (`target[i]`, `r[0]`, `gnt[0]`).
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr b_e,
                                 LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr i_e,
                                 LowerExpr(*node.index, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SliceIrExpr{.base = std::move(b_e),
                                        .lsb_expr = std::move(i_e),
                                        .width = 1,
                                        .result_signed = false,
                                        .base_lsb = 0,
                                        .base_descending = true,
                                        .raw_zero_based = true},
                .loc = expr.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::SliceExpr>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr b_e,
                                 LowerExpr(*node.base, sidx, fb, nullptr, pkg_ctx));
            if (node.kind == lang::SliceKind::kConstRange) {
              SVL_ASSIGN_OR_RETURN(const int64_t hi, EvalStaticI64(*node.lhs, sidx.value_or(0)));
              SVL_ASSIGN_OR_RETURN(const int64_t lo, EvalStaticI64(*node.rhs, sidx.value_or(0)));
              const auto w = static_cast<uint32_t>(std::abs(hi - lo) + 1);
              const auto lsb = static_cast<uint32_t>(std::min(hi, lo));
              return std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::SliceIrExpr{.base = std::move(b_e),
                                          .lsb_expr = MakeConstU32(lsb, expr.loc),
                                          .width = w,
                                          .result_signed = false,
                                          .base_lsb = 0,
                                          .base_descending = true,
                                          .raw_zero_based = true},
                  .loc = expr.loc,
              });
            }
            SVL_ASSIGN_OR_RETURN(const int64_t w_i64, EvalStaticI64(*node.rhs, sidx.value_or(0)));
            const auto w = static_cast<uint32_t>(std::max<int64_t>(1, w_i64));
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr base_idx,
                                 LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
            if (node.kind == lang::SliceKind::kIndexedMinus) {
              base_idx = std::make_unique<ir::IrExpr>(ir::IrExpr{
                  .node = ir::BinaryIrExpr{.op = ir::IrBinaryOp::kSub,
                                           .lhs = std::move(base_idx),
                                           .rhs = MakeConstU32(w - 1, expr.loc)},
                  .loc = expr.loc,
              });
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::SliceIrExpr{.base = std::move(b_e),
                                        .lsb_expr = std::move(base_idx),
                                        .width = w,
                                        .result_signed = false,
                                        .base_lsb = 0,
                                        .base_descending = true,
                                        .raw_zero_based = true},
                .loc = expr.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::AssignPatternExpr>) {
            // Lower `'{...}` packed struct assignment pattern to a bit-exact `ConcatIrExpr`!
            if (struct_hint == nullptr || struct_hint->struct_fields.empty()) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration,
                  "assignment pattern `'{...}` requires a known packed struct target type",
                  expr.loc));
            }
            return LowerStructAssignPattern(node, *struct_hint, sidx, fb, pkg_ctx, expr.loc);
          } else if constexpr (std::is_same_v<T, lang::ConcatExpr>) {
            ir::ConcatIrExpr cat;
            for (const lang::ExprPtr& el : node.elements) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*el, sidx, fb, nullptr, pkg_ctx));
              cat.parts.push_back(std::move(ie));
            }
            return std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = std::move(cat), .loc = expr.loc});
          } else if constexpr (std::is_same_v<T, lang::ReplicateExpr>) {
            SVL_ASSIGN_OR_RETURN(const int64_t cnt, EvalStaticI64(*node.count, sidx.value_or(0)));
            ir::ReplicateIrExpr rep;
            rep.count = static_cast<uint32_t>(std::max<int64_t>(0, cnt));
            for (const lang::ExprPtr& el : node.elements) {
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ie, LowerExpr(*el, sidx, fb, nullptr, pkg_ctx));
              rep.parts.push_back(std::move(ie));
            }
            return std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = std::move(rep), .loc = expr.loc});
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr op,
                                 LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::UnaryIrExpr{.op = ConvertUnaryOp(node.op), .operand = std::move(op)},
                .loc = expr.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr l, LowerExpr(*node.lhs, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr r, LowerExpr(*node.rhs, sidx, fb, nullptr, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::BinaryIrExpr{
                        .op = ConvertBinaryOp(node.op), .lhs = std::move(l), .rhs = std::move(r)},
                .loc = expr.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::TernaryExpr>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr c,
                                 LowerExpr(*node.cond, sidx, fb, nullptr, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr t,
                                 LowerExpr(*node.then_expr, sidx, fb, struct_hint, pkg_ctx));
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr e,
                                 LowerExpr(*node.else_expr, sidx, fb, struct_hint, pkg_ctx));
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node =
                    ir::TernaryIrExpr{
                        .cond = std::move(c), .then_expr = std::move(t), .else_expr = std::move(e)},
                .loc = expr.loc,
            });
          } else if constexpr (std::is_same_v<T, lang::CastExpr>) {
            SVL_ASSIGN_OR_RETURN(ir::IrExprPtr op,
                                 LowerExpr(*node.operand, sidx, fb, nullptr, pkg_ctx));
            ir::CastIrExpr cast;
            cast.operand = std::move(op);
            if (node.target_type == "signed") {
              cast.target_signed = true;
            } else if (node.target_type == "unsigned") {
              cast.target_signed = false;
            } else if (node.target_type == "real" || node.target_type == "shortreal" ||
                       node.target_type == "realtime") {
              cast.target_width = 64;
              cast.to_real = true;
            } else if (node.target_type == "int") {
              cast.target_width = 32;
              cast.target_signed = true;
              cast.from_real_to_int = true;
            } else if (node.width_expr != nullptr) {
              SVL_ASSIGN_OR_RETURN(const int64_t w,
                                   EvalStaticI64(*node.width_expr, sidx.value_or(0)));
              cast.target_width = static_cast<uint32_t>(std::max<int64_t>(1, w));
            }
            return std::make_unique<ir::IrExpr>(
                ir::IrExpr{.node = std::move(cast), .loc = expr.loc});
          } else if constexpr (std::is_same_v<T, lang::CallExpr>) {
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
              else
                sf.kind = ir::SysFuncKind::kTime;
              for (const lang::ExprPtr& a : node.args) {
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ia, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
                sf.args.push_back(std::move(ia));
                if (sf.kind == ir::SysFuncKind::kCast || sf.kind == ir::SysFuncKind::kFgets ||
                    sf.kind == ir::SysFuncKind::kFscanf) {
                  if (auto lv = LowerLvalue(*a, sidx, fb); lv.has_value()) {
                    sf.arg_lvals.emplace_back(std::move(*lv));
                  } else {
                    sf.arg_lvals.emplace_back(std::nullopt);
                  }
                }
              }
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(sf), .loc = expr.loc});
            }

            // `super.method(...)` expression call (direct base-class dispatch preserving `this`).
            if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
                mem != nullptr && std::holds_alternative<lang::SuperExpr>(mem->base->node)) {
              if (!current_class_.IsValid()) {
                return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                                   "'super' used outside of class", expr.loc));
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
              const ir::SimSubprogram& callee_sub = design_.subprograms[mit->second];
              ir::FuncCallIrExpr fc;
              fc.subprogram_id = mit->second;
              fc.preserve_this = true;
              for (size_t i = 0; i < node.args.size(); ++i) {
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                                     LowerExpr(*node.args[i], sidx, fb, nullptr, pkg_ctx));
                fc.args.push_back(std::move(ae));
                if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
                  SVL_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*node.args[i], sidx, fb));
                  fc.arg_lvals.emplace_back(std::move(lv));
                } else {
                  fc.arg_lvals.emplace_back(std::nullopt);
                }
              }
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(fc), .loc = expr.loc});
            }

            // `std::randomize(...) [with { ... }]` or bare class `randomize()` expression
            if (const auto* cid = std::get_if<lang::IdentExpr>(&node.callee->node);
                cid != nullptr && cid->name == "randomize") {
              SVL_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re,
                                   LowerRandomizeCall(node, sidx, fb, pkg_ctx));
              return std::make_unique<ir::IrExpr>(
                  ir::IrExpr{.node = std::move(re), .loc = expr.loc});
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
            if (const auto* mem = std::get_if<lang::MemberExpr>(&node.callee->node);
                mem != nullptr) {
              if (mem->member == "randomize") {
                SVL_ASSIGN_OR_RETURN(ir::RandomizeIrExpr re,
                                     LowerRandomizeCall(node, sidx, fb, pkg_ctx));
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = std::move(re), .loc = expr.loc});
              }
              if ((mem->member == "rand_mode" || mem->member == "constraint_mode") &&
                  node.args.empty()) {
                ir::CrvModeIrExpr mq;
                mq.is_constraint_mode = (mem->member == "constraint_mode");
                if (const auto* inner = std::get_if<lang::MemberExpr>(&mem->base->node);
                    inner != nullptr) {
                  SVL_ASSIGN_OR_RETURN(mq.obj_expr,
                                       LowerExpr(*inner->base, sidx, fb, nullptr, pkg_ctx));
                  mq.target_name = inner->member;
                } else {
                  SVL_ASSIGN_OR_RETURN(mq.obj_expr,
                                       LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
                }
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = std::move(mq), .loc = expr.loc});
              }
              const bool is_child_mod = [&]() {
                if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
                    bid != nullptr && sidx.has_value()) {
                  return scopes_[*sidx].child_scopes.contains(bid->name);
                }
                return false;
              }();
              if (!is_child_mod) {
                SVL_ASSIGN_OR_RETURN(ir::IrExprPtr recv,
                                     LowerExpr(*mem->base, sidx, fb, nullptr, pkg_ctx));
                ir::HvlMethodCallIrExpr mc;
                mc.receiver = std::move(recv);
                mc.method = mem->member;
                for (const lang::ExprPtr& a : node.args) {
                  SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
                  mc.args.push_back(std::move(ae));
                  if (auto lv = LowerLvalue(*a, sidx, fb); lv.has_value()) {
                    mc.arg_lvals.emplace_back(std::move(*lv));
                  } else {
                    mc.arg_lvals.emplace_back(std::nullopt);
                  }
                }
                return std::make_unique<ir::IrExpr>(
                    ir::IrExpr{.node = std::move(mc), .loc = expr.loc});
              }
            }

            SVL_ASSIGN_OR_RETURN(const uint32_t sub_id, ResolveCallee(*node.callee, sidx, pkg_ctx));
            const ir::SimSubprogram& callee_sub = design_.subprograms[sub_id];
            ir::FuncCallIrExpr fc;
            fc.subprogram_id = sub_id;
            for (size_t i = 0; i < node.args.size(); ++i) {
              const lang::ResolvedType* arg_hint = LookupSubprogramArgType(sub_id, i);
              SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae,
                                   LowerExpr(*node.args[i], sidx, fb, arg_hint, pkg_ctx));
              fc.args.push_back(std::move(ae));
              if (i < callee_sub.args.size() && callee_sub.args[i].dir != ir::ArgDir::kInput) {
                SVL_ASSIGN_OR_RETURN(ir::IrLvalue lv, LowerLvalue(*node.args[i], sidx, fb));
                fc.arg_lvals.emplace_back(std::move(lv));
              } else {
                fc.arg_lvals.emplace_back(std::nullopt);
              }
            }
            return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(fc), .loc = expr.loc});
          } else {
            return std::make_unique<ir::IrExpr>(ir::IrExpr{
                .node = ir::ConstExpr{.value = Logic4::Zero(32)},
                .loc = expr.loc,
            });
          }
        },
        expr.node);
  }

  Result<ir::IrExprPtr> LowerNewExpr(const lang::NewExpr& ne, const ir::IrLvalue& lhs,
                                     const lang::Expr& lhs_ast, std::optional<size_t> sidx,
                                     LocalFrameBuilder* fb, const std::string& pkg_ctx,
                                     SourceLoc loc) {
    ir::HvlNewIrExpr hn;
    hn.kind = lhs.hvl_kind;
    if (ne.array_size != nullptr) {
      hn.kind = ir::HvlKind::kDynArray;
      SVL_ASSIGN_OR_RETURN(hn.size_or_bound, LowerExpr(*ne.array_size, sidx, fb, nullptr, pkg_ctx));
    }
    if (const auto* sl = std::get_if<ir::SignalLval>(&lhs.target); sl != nullptr) {
      const ir::SimSignal& s = design_.signals[sl->signal.Index()];
      hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : s.hvl_kind;
      hn.class_id = s.class_id;
      hn.covergroup_id = s.covergroup_id;
      hn.inst_name = s.full_path;
    } else if (const auto* ll = std::get_if<ir::LocalLval>(&lhs.target);
               ll != nullptr && fb != nullptr && ll->slot < fb->slots->size()) {
      hn.kind =
          (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : (*fb->slots)[ll->slot].hvl_kind;
      hn.class_id = (*fb->slots)[ll->slot].class_id;
      hn.covergroup_id = (*fb->slots)[ll->slot].covergroup_id;
      hn.inst_name = (*fb->slots)[ll->slot].name;
    } else if (const auto* ofl = std::get_if<ir::ObjFieldLval>(&lhs.target);
               ofl != nullptr && current_class_.IsValid()) {
      const ir::SimClassDef& cdef = design_.classes[current_class_.Index()];
      if (const auto fit = cdef.field_index.find(ofl->field_name); fit != cdef.field_index.end()) {
        const ir::ClassFieldMeta& fm = cdef.fields[fit->second];
        hn.kind = (ne.array_size != nullptr) ? ir::HvlKind::kDynArray : fm.hvl_kind;
        hn.class_id = fm.class_id;
        hn.covergroup_id = fm.covergroup_id;
        hn.inst_name = cdef.name + "." + fm.name;
      }
    }
    (void)lhs_ast;
    for (const lang::ExprPtr& a : ne.args) {
      SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ae, LowerExpr(*a, sidx, fb, nullptr, pkg_ctx));
      hn.args.push_back(std::move(ae));
    }
    if ((hn.kind == ir::HvlKind::kSemaphore || hn.kind == ir::HvlKind::kMailbox) &&
        !hn.args.empty()) {
      hn.size_or_bound = std::move(hn.args[0]);
      hn.args.clear();
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(hn), .loc = loc});
  }

  Result<ir::IrExprPtr> LowerStructAssignPattern(const lang::AssignPatternExpr& pat,
                                                 const lang::ResolvedType& struct_type,
                                                 std::optional<size_t> sidx, LocalFrameBuilder* fb,
                                                 const std::string& pkg_ctx, SourceLoc loc) {
    const auto& fields = struct_type.struct_fields;
    std::vector<const lang::Expr*> assigned(fields.size(), nullptr);
    const lang::Expr* default_expr = nullptr;

    size_t pos_idx = 0;
    for (const lang::PatternItem& item : pat.items) {
      if (!item.key.has_value()) {
        if (pos_idx < fields.size()) {
          assigned[pos_idx++] = item.value.get();
        }
      } else {
        const std::string& key = *item.key;
        if (key == "default") {
          default_expr = item.value.get();
        } else {
          for (size_t fi = 0; fi < fields.size(); ++fi) {
            if (fields[fi].name == key) {
              assigned[fi] = item.value.get();
              break;
            }
          }
        }
      }
    }

    ir::ConcatIrExpr cat;
    for (size_t fi = 0; fi < fields.size(); ++fi) {
      const lang::ResolvedStructField& f = fields[fi];
      const lang::Expr* fexpr = assigned[fi] != nullptr ? assigned[fi] : default_expr;
      ir::IrExprPtr lowered;
      if (fexpr == nullptr) {
        lowered = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::ConstExpr{.value = Logic4::Zero(f.width, f.is_signed)},
            .loc = loc,
        });
      } else {
        lang::ResolvedType sub_hint;
        sub_hint.width = f.width;
        sub_hint.is_signed = f.is_signed;
        sub_hint.four_state = f.four_state;
        sub_hint.struct_fields = f.sub_fields;
        SVL_ASSIGN_OR_RETURN(
            lowered,
            LowerExpr(*fexpr, sidx, fb, f.sub_fields.empty() ? nullptr : &sub_hint, pkg_ctx));
        // Explicitly resize every field to its exact packed bit width!
        lowered = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::CastIrExpr{.target_width = f.width,
                                   .target_signed = f.is_signed,
                                   .operand = std::move(lowered)},
            .loc = loc,
        });
      }
      cat.parts.push_back(std::move(lowered));
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
  }

  ir::IrExprPtr BuildInoutReadExpr(const std::vector<InoutSlice>& slices, SourceLoc loc) const {
    if (slices.size() == 1) {
      const InoutSlice& sl = slices[0];
      const ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
      auto rd = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = sl.phys_sig}, .loc = loc});
      if (sl.phys_lsb == 0 && sl.width == psig.width) {
        return rd;
      }
      return std::make_unique<ir::IrExpr>(ir::IrExpr{
          .node = ir::SliceIrExpr{.base = std::move(rd),
                                  .lsb_expr = MakeConstU32(sl.phys_lsb, loc),
                                  .width = sl.width,
                                  .result_signed = false,
                                  .base_lsb = 0,
                                  .base_descending = true,
                                  .raw_zero_based = true},
          .loc = loc,
      });
    }
    // Sort MSB-first by `child_lsb` descending for `ConcatIrExpr`.
    std::vector<InoutSlice> sorted = slices;
    std::ranges::sort(
        sorted, [](const InoutSlice& a, const InoutSlice& b) { return a.child_lsb > b.child_lsb; });
    ir::ConcatIrExpr cat;
    for (const InoutSlice& sl : sorted) {
      auto rd = std::make_unique<ir::IrExpr>(
          ir::IrExpr{.node = ir::SignalReadExpr{.signal = sl.phys_sig}, .loc = loc});
      const ir::SimSignal& psig = design_.signals[sl.phys_sig.Index()];
      if (sl.phys_lsb != 0 || sl.width != psig.width) {
        rd = std::make_unique<ir::IrExpr>(ir::IrExpr{
            .node = ir::SliceIrExpr{.base = std::move(rd),
                                    .lsb_expr = MakeConstU32(sl.phys_lsb, loc),
                                    .width = sl.width,
                                    .result_signed = false,
                                    .base_lsb = 0,
                                    .base_descending = true,
                                    .raw_zero_based = true},
            .loc = loc,
        });
      }
      cat.parts.push_back(std::move(rd));
    }
    return std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(cat), .loc = loc});
  }

  // ===========================================================================
  // Pass 4b: Concurrent SVA Assertions (`assert/assume/cover property`)
  // ===========================================================================

  Status LowerSvaStepList(
      const std::vector<lang::SvaSeqStep>& steps, size_t sidx,
      const std::unordered_map<std::string, const lang::SvaNamedDecl*>& named_decls,
      const std::unordered_map<std::string, const lang::Expr*>& arg_subst,
      std::vector<ir::SimSvaSeqStep>& out, uint32_t depth = 0) {
    if (depth > 8u) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "SVA sequence expansion loop"));
    }
    auto lower_with_subst = [&](const lang::Expr& e) -> Result<ir::IrExprPtr> {
      if (const auto* id = std::get_if<lang::IdentExpr>(&e.node);
          id != nullptr && id->package_scope.empty()) {
        if (const auto sit = arg_subst.find(id->name); sit != arg_subst.end()) {
          return LowerExpr(*sit->second, sidx, nullptr, nullptr, {});
        }
      }
      return LowerExpr(e, sidx, nullptr, nullptr, {});
    };

    for (const lang::SvaSeqStep& st : steps) {
      const lang::SvaNamedDecl* seq_decl = nullptr;
      const std::vector<lang::ExprPtr>* call_args = nullptr;
      if (st.expr != nullptr) {
        if (const auto* id = std::get_if<lang::IdentExpr>(&st.expr->node);
            id != nullptr && id->package_scope.empty()) {
          if (const auto it = named_decls.find(id->name);
              it != named_decls.end() && it->second->is_sequence) {
            seq_decl = it->second;
          }
        } else if (const auto* call = std::get_if<lang::CallExpr>(&st.expr->node);
                   call != nullptr) {
          if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
              cid != nullptr && cid->package_scope.empty()) {
            if (const auto it = named_decls.find(cid->name);
                it != named_decls.end() && it->second->is_sequence) {
              seq_decl = it->second;
              call_args = &call->args;
            }
          }
        }
      }
      if (seq_decl != nullptr) {
        std::unordered_map<std::string, const lang::Expr*> sub_map = arg_subst;
        if (call_args != nullptr) {
          for (size_t k = 0; k < seq_decl->formal_args.size() && k < call_args->size(); ++k) {
            sub_map[seq_decl->formal_args[k]] = (*call_args)[k].get();
          }
        }
        const size_t before = out.size();
        SVL_RETURN_IF_ERROR(LowerSvaStepList(seq_decl->body.consequent, sidx, named_decls, sub_map,
                                             out, depth + 1));
        if (out.size() > before) {
          out[before].min_delay += st.min_delay;
          out[before].max_delay += st.max_delay;
        }
        continue;
      }
      SVL_ASSIGN_OR_RETURN(ir::IrExprPtr ie, lower_with_subst(*st.expr));
      out.push_back(ir::SimSvaSeqStep{
          .min_delay = st.min_delay,
          .max_delay = st.max_delay,
          .expr = std::move(ie),
      });
    }
    return OkStatus();
  }

  Status LowerScopeAssertions(size_t sidx) {
    const ScopeContext& ctx = scopes_[sidx];
    std::unordered_map<std::string, const lang::SvaNamedDecl*> named_decls;
    for (const lang::SvaNamedDecl* nd : ctx.elab->sva_decls) {
      named_decls.insert_or_assign(nd->name, nd);
    }

    for (const lang::ConcurrentAssertDecl* ca : ctx.elab->concurrent_asserts) {
      const lang::SvaPropertyExpr* prop = &ca->prop;
      std::unordered_map<std::string, const lang::Expr*> arg_subst;

      if (prop->implication == lang::SvaImplicationKind::kNone && prop->consequent.size() == 1u &&
          prop->consequent[0].expr != nullptr) {
        const lang::Expr& e0 = *prop->consequent[0].expr;
        const lang::SvaNamedDecl* pdecl = nullptr;
        const std::vector<lang::ExprPtr>* call_args = nullptr;
        if (const auto* id = std::get_if<lang::IdentExpr>(&e0.node);
            id != nullptr && id->package_scope.empty()) {
          if (const auto it = named_decls.find(id->name); it != named_decls.end()) {
            pdecl = it->second;
          }
        } else if (const auto* call = std::get_if<lang::CallExpr>(&e0.node); call != nullptr) {
          if (const auto* cid = std::get_if<lang::IdentExpr>(&call->callee->node);
              cid != nullptr && cid->package_scope.empty()) {
            if (const auto it = named_decls.find(cid->name); it != named_decls.end()) {
              pdecl = it->second;
              call_args = &call->args;
            }
          }
        }
        if (pdecl != nullptr) {
          if (call_args != nullptr) {
            for (size_t k = 0; k < pdecl->formal_args.size() && k < call_args->size(); ++k) {
              arg_subst[pdecl->formal_args[k]] = (*call_args)[k].get();
            }
          }
          prop = &pdecl->body;
        }
      }

      ir::SimConcurrentAssert ir_a;
      ir_a.id = static_cast<uint32_t>(design_.assertions.size());
      ir_a.scope = ctx.scope_id;
      ir_a.label = ca->label.empty() ? fmt::format("{}.sva_{}", ctx.elab->full_path, ir_a.id)
                                     : (ctx.elab->full_path + "." + ca->label);
      if (ca->kind == lang::ConcurrentAssertDecl::Kind::kAssume) {
        ir_a.kind = ir::AssertKind::kAssume;
      } else if (ca->kind == lang::ConcurrentAssertDecl::Kind::kCover) {
        ir_a.kind = ir::AssertKind::kCover;
      } else {
        ir_a.kind = ir::AssertKind::kAssert;
      }
      ir_a.loc = ca->loc;

      const std::optional<lang::EventControl>& clk_ev =
          ca->prop.clock_event.has_value() ? ca->prop.clock_event : prop->clock_event;
      if (clk_ev.has_value() && !clk_ev->terms.empty()) {
        const lang::EventTerm& term = clk_ev->terms[0];
        if (term.edge == lang::EdgeKind::kNegedge) {
          ir_a.clock_edge = ir::IrEdge::kNegedge;
        } else if (term.edge == lang::EdgeKind::kEdge) {
          ir_a.clock_edge = ir::IrEdge::kEdge;
        } else {
          ir_a.clock_edge = ir::IrEdge::kPosedge;
        }
        if (term.expr != nullptr) {
          const lang::Expr* clk_expr = term.expr.get();
          if (const auto* id = std::get_if<lang::IdentExpr>(&clk_expr->node);
              id != nullptr && id->package_scope.empty()) {
            if (const auto sit = arg_subst.find(id->name); sit != arg_subst.end()) {
              clk_expr = sit->second;
            }
          }
          if (const auto* cid = std::get_if<lang::IdentExpr>(&clk_expr->node); cid != nullptr) {
            if (const auto csig = ctx.signals.find(cid->name); csig != ctx.signals.end()) {
              ir_a.clock_sig = csig->second;
            }
          }
        }
      }

      const lang::Expr* dis_expr =
          (ca->prop.disable_iff != nullptr) ? ca->prop.disable_iff.get() : prop->disable_iff.get();
      if (dis_expr != nullptr) {
        SVL_ASSIGN_OR_RETURN(ir_a.disable_iff, LowerExpr(*dis_expr, sidx, nullptr, nullptr, {}));
      }

      if (prop->implication == lang::SvaImplicationKind::kOverlap) {
        ir_a.implication = ir::SvaImplication::kOverlap;
      } else if (prop->implication == lang::SvaImplicationKind::kNonOverlap) {
        ir_a.implication = ir::SvaImplication::kNonOverlap;
      }

      SVL_RETURN_IF_ERROR(
          LowerSvaStepList(prop->antecedent, sidx, named_decls, arg_subst, ir_a.antecedent));
      SVL_RETURN_IF_ERROR(
          LowerSvaStepList(prop->consequent, sidx, named_decls, arg_subst, ir_a.consequent));

      if (ca->pass_stmt != nullptr) {
        SVL_ASSIGN_OR_RETURN(ir_a.pass_stmt, LowerStmt(*ca->pass_stmt, sidx, nullptr, {}));
      }
      if (ca->fail_stmt != nullptr) {
        SVL_ASSIGN_OR_RETURN(ir_a.fail_stmt, LowerStmt(*ca->fail_stmt, sidx, nullptr, {}));
      }
      design_.assertions.push_back(std::move(ir_a));
    }
    return OkStatus();
  }

  // ===========================================================================
  // Pass 5: Sensitivity Extraction (Transitive Through Subprograms)
  // ===========================================================================

  void FinalizeProcessSensitivities() {
    // 1. Collect signals directly read by every subprogram.
    std::vector<std::vector<SignalId>> sub_reads(design_.subprograms.size());
    for (size_t i = 0; i < design_.subprograms.size(); ++i) {
      for (const ir::IrStmtPtr& st : design_.subprograms[i].body) {
        CollectStmtReads(*st, sub_reads[i]);
      }
    }

    // 2. Populate `read_signals`, `write_signals`, and sensitivity lists for continuous assigns,
    // gates, and always_comb.
    for (ir::SimProcess& proc : design_.processes) {
      std::vector<SignalId> reads;
      std::vector<SignalId> writes;
      if (proc.cont_rhs != nullptr) {
        CollectExprReads(*proc.cont_rhs, reads, &sub_reads);
      }
      if (proc.cont_net_target.has_value() && proc.cont_net_target->net.IsValid() &&
          proc.cont_net_target->net.Index() < design_.nets.size()) {
        const SignalId s = design_.nets[proc.cont_net_target->net.Index()].signal;
        if (s.IsValid()) {
          writes.push_back(s);
        }
      }
      if (proc.gate_spec.has_value()) {
        const auto& gs = *proc.gate_spec;
        if (gs.data_expr != nullptr) {
          CollectExprReads(*gs.data_expr, reads, &sub_reads);
        }
        if (gs.ctrl_expr != nullptr) {
          CollectExprReads(*gs.ctrl_expr, reads, &sub_reads);
        }
        for (const ir::IrExprPtr& ex : gs.extra_inputs) {
          CollectExprReads(*ex, reads, &sub_reads);
        }
        if (const auto& dt = gs.direct_target; dt.has_value()) {
          CollectLvalWrites(*dt, writes);
        }
        if (const auto& nt = gs.net_target; nt.has_value()) {
          if (nt->net.IsValid() && nt->net.Index() < design_.nets.size()) {
            const SignalId s = design_.nets[nt->net.Index()].signal;
            if (s.IsValid()) {
              writes.push_back(s);
            }
          }
        }
      }
      if (proc.body != nullptr) {
        CollectStmtReads(*proc.body, reads, &sub_reads);
        CollectStmtWrites(*proc.body, writes);
      }
      std::ranges::sort(reads);
      reads.erase(std::ranges::unique(reads).begin(), reads.end());
      proc.read_signals = reads;

      std::ranges::sort(writes);
      writes.erase(std::ranges::unique(writes).begin(), writes.end());
      proc.write_signals = writes;

      if (proc.kind == ir::SimProcessKind::kContinuousAssign ||
          proc.kind == ir::SimProcessKind::kGatePrimitive ||
          proc.kind == ir::SimProcessKind::kAlwaysComb) {
        proc.sensitivity.clear();
        for (SignalId sid : proc.read_signals) {
          proc.sensitivity.push_back(ir::Sensitivity{.signal = sid, .edge = ir::IrEdge::kLevel});
        }
      }
    }
  }

  void CollectExprReads(const ir::IrExpr& e, std::vector<SignalId>& out,
                        const std::vector<std::vector<SignalId>>* sub_reads = nullptr) const {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::SignalReadExpr>) {
            out.push_back(node.signal);
          } else if constexpr (std::is_same_v<T, ir::ArrayReadExpr>) {
            for (const ir::IrExprPtr& idx : node.indices) {
              CollectExprReads(*idx, out, sub_reads);
            }
          } else if constexpr (std::is_same_v<T, ir::UnaryIrExpr>) {
            CollectExprReads(*node.operand, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::BinaryIrExpr>) {
            CollectExprReads(*node.lhs, out, sub_reads);
            CollectExprReads(*node.rhs, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::TernaryIrExpr>) {
            CollectExprReads(*node.cond, out, sub_reads);
            CollectExprReads(*node.then_expr, out, sub_reads);
            CollectExprReads(*node.else_expr, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::ConcatIrExpr> ||
                               std::is_same_v<T, ir::ReplicateIrExpr>) {
            for (const ir::IrExprPtr& p : node.parts) {
              CollectExprReads(*p, out, sub_reads);
            }
          } else if constexpr (std::is_same_v<T, ir::SliceIrExpr>) {
            CollectExprReads(*node.base, out, sub_reads);
            if (node.lsb_expr != nullptr) {
              CollectExprReads(*node.lsb_expr, out, sub_reads);
            }
          } else if constexpr (std::is_same_v<T, ir::CastIrExpr>) {
            CollectExprReads(*node.operand, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::SysFuncIrExpr>) {
            for (const ir::IrExprPtr& a : node.args) {
              CollectExprReads(*a, out, sub_reads);
            }
          } else if constexpr (std::is_same_v<T, ir::FuncCallIrExpr>) {
            for (const ir::IrExprPtr& a : node.args) {
              CollectExprReads(*a, out, sub_reads);
            }
            if (sub_reads != nullptr && node.subprogram_id < sub_reads->size()) {
              for (SignalId sr : (*sub_reads)[node.subprogram_id]) {
                out.push_back(sr);
              }
            }
          }
        },
        e.node);
  }

  void CollectStmtReads(const ir::IrStmt& s, std::vector<SignalId>& out,
                        const std::vector<std::vector<SignalId>>* sub_reads = nullptr) const {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const ir::IrStmtPtr& st : node.stmts)
              CollectStmtReads(*st, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            CollectExprReads(*node.rhs, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            CollectExprReads(*node.cond, out, sub_reads);
            CollectStmtReads(*node.then_branch, out, sub_reads);
            if (node.else_branch != nullptr)
              CollectStmtReads(*node.else_branch, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            CollectExprReads(*node.selector, out, sub_reads);
            for (const ir::CaseIrItem& ci : node.items) {
              for (const ir::IrExprPtr& p : ci.patterns)
                CollectExprReads(*p, out, sub_reads);
              CollectStmtReads(*ci.body, out, sub_reads);
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const ir::IrStmtPtr& st : node.init)
              CollectStmtReads(*st, out, sub_reads);
            if (node.cond != nullptr)
              CollectExprReads(*node.cond, out, sub_reads);
            for (const ir::IrStmtPtr& st : node.step)
              CollectStmtReads(*st, out, sub_reads);
            CollectStmtReads(*node.body, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt>) {
            CollectExprReads(*node.cond, out, sub_reads);
            CollectStmtReads(*node.body, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::RepeatIrStmt>) {
            CollectExprReads(*node.count, out, sub_reads);
            CollectStmtReads(*node.body, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::ForeverIrStmt>) {
            CollectStmtReads(*node.body, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::DelayIrStmt>) {
            CollectStmtReads(*node.body, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::EventWaitIrStmt>) {
            CollectStmtReads(*node.body, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::ReturnIrStmt>) {
            if (node.value != nullptr)
              CollectExprReads(*node.value, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::DisplayIrStmt>) {
            for (const ir::IrExprPtr& a : node.args)
              CollectExprReads(*a, out, sub_reads);
          } else if constexpr (std::is_same_v<T, ir::TaskCallIrStmt>) {
            for (const ir::IrExprPtr& a : node.args)
              CollectExprReads(*a, out, sub_reads);
            if (sub_reads != nullptr && node.subprogram_id < sub_reads->size()) {
              for (SignalId sr : (*sub_reads)[node.subprogram_id]) {
                out.push_back(sr);
              }
            }
          }
        },
        s.node);
  }

  void CollectLvalWrites(const ir::IrLvalue& lv, std::vector<SignalId>& out) const {
    std::visit(
        [&](const auto& t) {
          using T = std::decay_t<decltype(t)>;
          if constexpr (std::is_same_v<T, ir::SignalLval>) {
            if (t.signal.IsValid()) {
              out.push_back(t.signal);
            }
          } else if constexpr (std::is_same_v<T, ir::ConcatLval>) {
            for (const ir::IrLvalue& p : t.parts) {
              CollectLvalWrites(p, out);
            }
          }
        },
        lv.target);
  }

  void CollectStmtWrites(const ir::IrStmt& s, std::vector<SignalId>& out) const {
    std::visit(
        [&](const auto& node) {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ir::BlockIrStmt>) {
            for (const ir::IrStmtPtr& st : node.stmts) {
              CollectStmtWrites(*st, out);
            }
          } else if constexpr (std::is_same_v<T, ir::AssignIrStmt>) {
            CollectLvalWrites(node.lhs, out);
          } else if constexpr (std::is_same_v<T, ir::IfIrStmt>) {
            CollectStmtWrites(*node.then_branch, out);
            if (node.else_branch != nullptr) {
              CollectStmtWrites(*node.else_branch, out);
            }
          } else if constexpr (std::is_same_v<T, ir::CaseIrStmt>) {
            for (const ir::CaseIrItem& ci : node.items) {
              CollectStmtWrites(*ci.body, out);
            }
          } else if constexpr (std::is_same_v<T, ir::ForIrStmt>) {
            for (const ir::IrStmtPtr& st : node.init) {
              CollectStmtWrites(*st, out);
            }
            for (const ir::IrStmtPtr& st : node.step) {
              CollectStmtWrites(*st, out);
            }
            CollectStmtWrites(*node.body, out);
          } else if constexpr (std::is_same_v<T, ir::WhileIrStmt> ||
                               std::is_same_v<T, ir::RepeatIrStmt> ||
                               std::is_same_v<T, ir::ForeverIrStmt> ||
                               std::is_same_v<T, ir::DelayIrStmt> ||
                               std::is_same_v<T, ir::EventWaitIrStmt>) {
            CollectStmtWrites(*node.body, out);
          }
        },
        s.node);
  }

  // ===========================================================================
  // Helpers
  // ===========================================================================

  static std::string FormatAstExpr(const lang::Expr& expr, uint32_t depth = 0) {
    if (depth > 8u) {
      return "...";
    }
    return std::visit(
        [depth](const auto& node) -> std::string {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, lang::IdentExpr>) {
            return node.package_scope.empty() ? node.name : (node.package_scope + "::" + node.name);
          } else if constexpr (std::is_same_v<T, lang::IntLiteralExpr>) {
            return node.raw;
          } else if constexpr (std::is_same_v<T, lang::RealLiteralExpr>) {
            return fmt::format("{}", node.value);
          } else if constexpr (std::is_same_v<T, lang::StringLiteralExpr>) {
            return "\"" + node.value + "\"";
          } else if constexpr (std::is_same_v<T, lang::MemberExpr>) {
            return FormatAstExpr(*node.base, depth + 1) + "." + node.member;
          } else if constexpr (std::is_same_v<T, lang::IndexExpr>) {
            return FormatAstExpr(*node.base, depth + 1) + "[" +
                   FormatAstExpr(*node.index, depth + 1) + "]";
          } else if constexpr (std::is_same_v<T, lang::UnaryExpr>) {
            const char* op = "";
            switch (node.op) {
              case lang::UnaryOp::kLogNot:
                op = "!";
                break;
              case lang::UnaryOp::kBitNot:
                op = "~";
                break;
              case lang::UnaryOp::kMinus:
                op = "-";
                break;
              case lang::UnaryOp::kRedAnd:
                op = "&";
                break;
              case lang::UnaryOp::kRedOr:
                op = "|";
                break;
              case lang::UnaryOp::kRedXor:
                op = "^";
                break;
              default:
                op = "";
                break;
            }
            return std::string(op) + FormatAstExpr(*node.operand, depth + 1);
          } else if constexpr (std::is_same_v<T, lang::BinaryExpr>) {
            const char* op = " ? ";
            switch (node.op) {
              case lang::BinaryOp::kLogAnd:
                op = " && ";
                break;
              case lang::BinaryOp::kLogOr:
                op = " || ";
                break;
              case lang::BinaryOp::kEq:
                op = " == ";
                break;
              case lang::BinaryOp::kNeq:
                op = " != ";
                break;
              case lang::BinaryOp::kCaseEq:
                op = " === ";
                break;
              case lang::BinaryOp::kCaseNeq:
                op = " !== ";
                break;
              case lang::BinaryOp::kLt:
                op = " < ";
                break;
              case lang::BinaryOp::kLe:
                op = " <= ";
                break;
              case lang::BinaryOp::kGt:
                op = " > ";
                break;
              case lang::BinaryOp::kGe:
                op = " >= ";
                break;
              case lang::BinaryOp::kBitAnd:
                op = " & ";
                break;
              case lang::BinaryOp::kBitOr:
                op = " | ";
                break;
              case lang::BinaryOp::kBitXor:
                op = " ^ ";
                break;
              case lang::BinaryOp::kAdd:
                op = " + ";
                break;
              case lang::BinaryOp::kSub:
                op = " - ";
                break;
              default:
                op = " op ";
                break;
            }
            return FormatAstExpr(*node.lhs, depth + 1) + op + FormatAstExpr(*node.rhs, depth + 1);
          } else {
            return "<expr>";
          }
        },
        expr.node);
  }

  static ir::IrExprPtr MakeConstU32(uint32_t v, SourceLoc loc) {
    return std::make_unique<ir::IrExpr>(ir::IrExpr{
        .node = ir::ConstExpr{.value = Logic4::FromU64(32, v, false)},
        .loc = loc,
    });
  }

  std::optional<uint32_t> ResolveSubprogram(const std::string& pkg_scope, const std::string& name,
                                            std::optional<size_t> sidx,
                                            const std::string& pkg_ctx) const {
    if (!pkg_scope.empty()) {
      if (const auto pit = pkg_subprograms_.find(pkg_scope); pit != pkg_subprograms_.end()) {
        if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
          return fit->second;
        }
      }
      return std::nullopt;
    }
    if (!pkg_ctx.empty()) {
      if (const auto pit = pkg_subprograms_.find(pkg_ctx); pit != pkg_subprograms_.end()) {
        if (const auto fit = pit->second.find(name); fit != pit->second.end()) {
          return fit->second;
        }
      }
    }
    if (sidx.has_value()) {
      if (const auto sit = scopes_[*sidx].subprograms.find(name);
          sit != scopes_[*sidx].subprograms.end()) {
        return sit->second;
      }
    }
    if (const auto uit = unit_subprograms_.find(name); uit != unit_subprograms_.end()) {
      return uit->second;
    }
    return std::nullopt;
  }

  Result<uint32_t> ResolveCallee(const lang::Expr& callee, std::optional<size_t> sidx,
                                 const std::string& pkg_ctx) const {
    if (const auto* id = std::get_if<lang::IdentExpr>(&callee.node); id != nullptr) {
      if (const auto sid = ResolveSubprogram(id->package_scope, id->name, sidx, pkg_ctx);
          sid.has_value()) {
        return *sid;
      }
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         fmt::format("unknown function/task '{}'", id->name),
                                         callee.loc));
    }
    // Hierarchical task/function call: `s1.latch_write()`, `u_b0.do_write(...)`!
    if (const auto* mem = std::get_if<lang::MemberExpr>(&callee.node); mem != nullptr) {
      if (const auto* bid = std::get_if<lang::IdentExpr>(&mem->base->node);
          bid != nullptr && sidx.has_value()) {
        if (const auto cit = scopes_[*sidx].child_scopes.find(bid->name);
            cit != scopes_[*sidx].child_scopes.end()) {
          if (const auto fit = scopes_[cit->second].subprograms.find(mem->member);
              fit != scopes_[cit->second].subprograms.end()) {
            return fit->second;
          }
        }
      }
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          fmt::format("unknown hierarchical task/function '.{}'", mem->member), callee.loc));
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "unsupported callee expression", callee.loc));
  }

  lang::ResolvedType ResolveAstTypeQuick(const lang::DataType& dt,
                                         std::optional<size_t> sidx) const {
    if (dt.kind == lang::BaseTypeKind::kNamed) {
      if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
        const auto& tparams = class_param_envs_[current_class_.Index()].type_params;
        if (const auto tpit = tparams.find(dt.type_name); tpit != tparams.end()) {
          return tpit->second;
        }
      }
      if (sidx.has_value()) {
        if (const auto tit = scopes_[*sidx].elab->typedefs.find(dt.type_name);
            tit != scopes_[*sidx].elab->typedefs.end()) {
          return tit->second;
        }
      } else {
        for (const ScopeContext& sc : scopes_) {
          if (const auto tit = sc.elab->typedefs.find(dt.type_name);
              tit != sc.elab->typedefs.end()) {
            return tit->second;
          }
        }
      }
    }
    lang::ResolvedType rt;
    rt.kind = dt.kind;
    rt.is_signed = dt.is_signed;
    rt.type_name = dt.type_name;
    rt.modport_name = dt.modport_name;
    if (dt.kind == lang::BaseTypeKind::kNamed && !dt.class_param_args.empty()) {
      std::string mangled = dt.type_name + "#(";
      for (size_t ai = 0; ai < dt.class_param_args.size(); ++ai) {
        const lang::ClassParamArg& arg = dt.class_param_args[ai];
        if (ai > 0) {
          mangled += ',';
        }
        if (!arg.param_name.empty()) {
          mangled += "." + arg.param_name + "=";
        }
        if (arg.is_type && arg.type_val != nullptr) {
          const lang::ResolvedType ta = ResolveAstTypeQuick(*arg.type_val, sidx);
          mangled += fmt::format("T{}_{}_{}_{}", static_cast<int>(ta.kind), ta.width,
                                 ta.is_signed ? "s" : "u", ta.type_name);
        } else if (arg.expr_val != nullptr) {
          if (auto iv = EvalStaticI64(*arg.expr_val, sidx.value_or(0)); iv.has_value()) {
            mangled += std::to_string(*iv);
          } else if (const auto* id = std::get_if<lang::IdentExpr>(&arg.expr_val->node);
                     id != nullptr) {
            lang::DataType ndt;
            ndt.kind = lang::BaseTypeKind::kNamed;
            ndt.type_name = id->name;
            const lang::ResolvedType ta = ResolveAstTypeQuick(ndt, sidx);
            mangled += fmt::format("T{}_{}_{}_{}", static_cast<int>(ta.kind), ta.width,
                                   ta.is_signed ? "s" : "u", ta.type_name);
          }
        }
      }
      mangled += ')';
      rt.type_name = std::move(mangled);
    }
    switch (dt.kind) {
      case lang::BaseTypeKind::kInt:
        rt.width = 32;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case lang::BaseTypeKind::kInteger:
        rt.width = 32;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = true;
        break;
      case lang::BaseTypeKind::kShortint:
        rt.width = 16;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case lang::BaseTypeKind::kLongint:
        rt.width = 64;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case lang::BaseTypeKind::kByte:
        rt.width = 8;
        rt.is_signed = !dt.explicit_unsigned;
        rt.four_state = false;
        break;
      case lang::BaseTypeKind::kTime:
        rt.width = 64;
        rt.four_state = true;
        break;
      case lang::BaseTypeKind::kBit:
        rt.width = 1;
        rt.four_state = false;
        break;
      case lang::BaseTypeKind::kString:
      case lang::BaseTypeKind::kEvent:
      case lang::BaseTypeKind::kChandle:
      case lang::BaseTypeKind::kVirtualInterface:
      case lang::BaseTypeKind::kNamed:
        rt.width = 64;
        rt.four_state = false;
        break;
      default:
        rt.width = 1;
        rt.four_state = true;
        break;
    }
    if (!dt.packed_dims.empty() && dt.packed_dims[0].msb != nullptr &&
        dt.packed_dims[0].lsb != nullptr) {
      const auto hi = EvalStaticI64(*dt.packed_dims[0].msb, sidx.value_or(0));
      const auto lo = EvalStaticI64(*dt.packed_dims[0].lsb, sidx.value_or(0));
      if (hi.has_value() && lo.has_value()) {
        rt.width = static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
        rt.msb = static_cast<int32_t>(*hi);
        rt.lsb = static_cast<int32_t>(*lo);
      }
    }
    return rt;
  }

  Result<Logic4> EvalStaticLogic(const lang::Expr& e, size_t sidx) const {
    if (const auto* il = std::get_if<lang::IntLiteralExpr>(&e.node); il != nullptr) {
      if (auto parsed = Logic4::ParseSvLiteral(il->raw); parsed.has_value()) {
        return *parsed;
      }
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
      if (current_class_.IsValid() && current_class_.Index() < class_param_envs_.size()) {
        const auto& vparams = class_param_envs_[current_class_.Index()].val_params;
        if (const auto vpit = vparams.find(id->name); vpit != vparams.end()) {
          return vpit->second;
        }
      }
    }
    if (const auto* id = std::get_if<lang::IdentExpr>(&e.node);
        id != nullptr && sidx < scopes_.size()) {
      const auto& params = scopes_[sidx].elab->params;
      if (const auto pit = params.find(id->name); pit != params.end()) {
        if (const auto* lv = std::get_if<Logic4>(&pit->second)) {
          return *lv;
        }
      }
      const auto& enums = scopes_[sidx].elab->enum_constants;
      if (const auto eit = enums.find(id->name); eit != enums.end()) {
        return eit->second;
      }
    }
    if (const auto* u = std::get_if<lang::UnaryExpr>(&e.node); u != nullptr) {
      SVL_ASSIGN_OR_RETURN(const int64_t v, EvalStaticI64(*u->operand, sidx));
      if (u->op == lang::UnaryOp::kMinus)
        return Logic4::FromI64(32, -v, true);
      if (u->op == lang::UnaryOp::kPlus)
        return Logic4::FromI64(32, v, true);
    }
    if (const auto* b = std::get_if<lang::BinaryExpr>(&e.node); b != nullptr) {
      SVL_ASSIGN_OR_RETURN(const int64_t l, EvalStaticI64(*b->lhs, sidx));
      SVL_ASSIGN_OR_RETURN(const int64_t r, EvalStaticI64(*b->rhs, sidx));
      if (b->op == lang::BinaryOp::kAdd)
        return Logic4::FromI64(32, l + r, true);
      if (b->op == lang::BinaryOp::kSub)
        return Logic4::FromI64(32, l - r, true);
      if (b->op == lang::BinaryOp::kMul)
        return Logic4::FromI64(32, l * r, true);
      if (b->op == lang::BinaryOp::kDiv && r != 0)
        return Logic4::FromI64(32, l / r, true);
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration, "non-constant expression", e.loc));
  }

  Result<int64_t> EvalStaticI64(const lang::Expr& e, size_t sidx) const {
    SVL_ASSIGN_OR_RETURN(Logic4 lv, EvalStaticLogic(e, sidx));
    const auto u = lv.Resize(64, lv.IsSigned()).ToU64();
    if (!u.has_value()) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration, "constant has X/Z", e.loc));
    }
    return static_cast<int64_t>(*u);
  }

  uint32_t InferAstExprWidth(const lang::Expr& e, size_t sidx, const LocalFrameBuilder* fb) const {
    if (const auto* id = std::get_if<lang::IdentExpr>(&e.node); id != nullptr) {
      if (sidx < scopes_.size()) {
        if (const auto sit = scopes_[sidx].signals.find(id->name);
            sit != scopes_[sidx].signals.end()) {
          return design_.signals[sit->second.Index()].width;
        }
        if (const auto ait = scopes_[sidx].inout_aliases.find(id->name);
            ait != scopes_[sidx].inout_aliases.end()) {
          uint32_t w = 0;
          for (const InoutSlice& sl : ait->second)
            w += sl.width;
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
      const auto a = EvalStaticI64(*sl->lhs, sidx);
      const auto b = EvalStaticI64(*sl->rhs, sidx);
      if (a.has_value() && b.has_value()) {
        return static_cast<uint32_t>(std::abs(*a - *b) + 1);
      }
    }
    if (std::holds_alternative<lang::IndexExpr>(e.node)) {
      return 1;
    }
    return 1;
  }

  struct ClassParamEnv {
    std::unordered_map<std::string, lang::ResolvedType> type_params;
    std::unordered_map<std::string, Logic4> val_params;
  };

  const lang::SourceManager& sources_;
  const lang::ElaboratedDesign& elab_;
  ir::SimDesign design_;
  std::vector<ScopeContext> scopes_;
  std::vector<const lang::ClassDecl*> class_decls_;
  std::vector<const lang::ClassDecl*> class_ast_by_id_;
  std::vector<PendingCovergroup> pending_covergroups_;
  std::vector<ClassParamEnv> class_param_envs_;
  std::unordered_map<std::string, uint32_t> enum_by_key_;
  ClassId current_class_ = ClassId::Invalid();
  std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> pkg_subprograms_;
  std::unordered_map<std::string, uint32_t> unit_subprograms_;
  std::vector<PendingSubprogram> pending_subprograms_;
};

}  // namespace

Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                const lang::ElaboratedDesign& elaborated) {
  Lowerer lowerer(sources, elaborated);
  return lowerer.Run();
}

Result<ir::SimDesign> CompileFiles(const std::vector<std::filesystem::path>& files,
                                   const CompileOptions& options) {
  lang::SourceManager sm;
  for (const auto& dir : options.include_dirs) {
    sm.AddIncludeDir(dir);
  }
  std::vector<uint32_t> fids;
  fids.reserve(files.size());
  for (const auto& path : files) {
    SVL_ASSIGN_OR_RETURN(const uint32_t fid, sm.LoadFile(path));
    fids.push_back(fid);
  }
  lang::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.defines;
  lang::Preprocessor pp(sm, std::move(pp_opts));
  SVL_ASSIGN_OR_RETURN(lang::PreprocessOutput pp_out, pp.PreprocessFiles(fids));
  SVL_ASSIGN_OR_RETURN(lang::CompilationUnit cu, lang::ParseTokens(pp_out, options.features));
  lang::ElaborateOptions elab_opts;
  elab_opts.top_module = options.top_module;
  elab_opts.param_overrides = options.param_overrides;
  SVL_ASSIGN_OR_RETURN(lang::ElaboratedDesign elab, lang::Elaborate(cu, elab_opts));
  return LowerToIr(sm, elab);
}

Result<ir::SimDesign> CompileString(std::string virtual_path, std::string content,
                                    const CompileOptions& options) {
  lang::SourceManager sm;
  for (const auto& dir : options.include_dirs) {
    sm.AddIncludeDir(dir);
  }
  const uint32_t fid = sm.AddBuffer(std::move(virtual_path), std::move(content));
  lang::PreprocessOptions pp_opts;
  pp_opts.initial_defines = options.defines;
  lang::Preprocessor pp(sm, std::move(pp_opts));
  SVL_ASSIGN_OR_RETURN(lang::PreprocessOutput pp_out, pp.PreprocessFiles({fid}));
  SVL_ASSIGN_OR_RETURN(lang::CompilationUnit cu, lang::ParseTokens(pp_out, options.features));
  lang::ElaborateOptions elab_opts;
  elab_opts.top_module = options.top_module;
  elab_opts.param_overrides = options.param_overrides;
  SVL_ASSIGN_OR_RETURN(lang::ElaboratedDesign elab, lang::Elaborate(cu, elab_opts));
  return LowerToIr(sm, elab);
}

}  // namespace svl::frontend
