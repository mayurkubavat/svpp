/**
 * @file lower_crv_util.hpp
 * @brief Shared internal CRV lowering helpers for dollar bounds, iterator checks, and field chains.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lower_context.hpp"

namespace svpp::frontend::detail {

struct ResolvedCrvFieldChain {
  std::string dotted_name;
  const ir::ClassFieldMeta* leaf = nullptr;
};

struct OuterArrayCapture {
  ir::HvlKind kind = ir::HvlKind::kNone;
  uint32_t elem_width = 32;
  bool elem_signed = true;
  uint32_t fixed_size = 0;
  int64_t fixed_lo = 0;
  bool fixed_descending = false;
  std::string hint;
  std::optional<lang::Expr> stripped_expr;
};

[[nodiscard]] std::optional<ResolvedCrvFieldChain> ResolveCrvFieldChain(
    const lang::Expr& expr, const ir::SimClassDef* root_cls,
    const std::vector<ir::SimClassDef>& classes);

[[nodiscard]] bool HasThisRootExpr(const lang::Expr& expr) noexcept;

[[nodiscard]] std::optional<std::string> FormatStdRandTargetKey(const lang::Expr& expr);

[[nodiscard]] bool MatchesStdRandTarget(
    const lang::Expr& expr, const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields);

[[nodiscard]] ir::ConstraintExprPtr NormalizeFixedArrayIdx(uint32_t fixed_size, int64_t fixed_lo,
                                                           bool fixed_desc,
                                                           ir::ConstraintExprPtr ie, SourceLoc loc);

[[nodiscard]] ir::ConstraintExprPtr MakeConstraintDollarBound(const ir::ConstraintExpr& target,
                                                              bool is_high, SourceLoc loc);

[[nodiscard]] bool ExprUsesIterVar(
    const lang::Expr& expr,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars) noexcept;

/// @brief Callback type for lowering a nested AST sub-expression into CRV IR.
using CrvLowerSubExprFn = std::function<Result<ir::ConstraintExprPtr>(const lang::Expr&)>;

/// @brief Lowers `foreach (obj_arr[i][j].sub.dyn_arr[k])` into `ForeachConstraintItem` with
///        populated `outer_hops`. Returns `std::nullopt` if `array_expr` has no indexed outer hop.
[[nodiscard]] std::optional<Result<ir::ConstraintItem>> TryLowerCrvIndexedForeach(
    const lang::Expr& array_expr, const std::vector<std::pair<size_t, std::string>>& vars,
    std::vector<ir::ConstraintItem> body, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::vector<std::unordered_map<std::string, lang::ResolvedType>>& class_field_types,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc);

/// @brief Lowers `grid[i][j].cfg.vals[k]` (1D/2D object-array element array-member indexing,
///        multi-hop object arrays `a[i].b[j].x`, and packed-struct tails `grid[i][j].cfg.pkts[k].f`).
[[nodiscard]] std::optional<Result<ir::ConstraintExprPtr>> TryLowerCrvIndexedMemberOrElem(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::vector<std::unordered_map<std::string, lang::ResolvedType>>& class_field_types,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc);

/// @brief Lowers `grid[i][j].cfg.vals.size()` / `.num()` into `CArraySizeExpr` with `outer_hops`.
[[nodiscard]] std::optional<Result<ir::ConstraintExprPtr>> TryLowerCrvIndexedArraySize(
    const lang::Expr& base_expr, bool assoc_only, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes, const CrvLowerSubExprFn& lower_sub, SourceLoc loc);

/// @brief Lowers a resolved class static property `SignalId` into either a captured runtime read
///        (for inline `with {}`) or a class-block `CVarRefExpr` (for `ConstraintClassIR`).
[[nodiscard]] ir::ConstraintExprPtr LowerCrvStaticSignalVar(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, bool capture_mode,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures, SourceLoc loc);

/// @brief Lowers a static array reference (`LUT.size()`, `LUT[i]`, or `inside { LUT }`) inside a
///        class constraint block.
[[nodiscard]] std::optional<ir::ConstraintExprPtr> TryLowerCrvStaticArraySize(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, bool assoc_only, SourceLoc loc);

[[nodiscard]] std::optional<Result<ir::ConstraintExprPtr>> TryLowerCrvStaticArrayIndex(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, const lang::Expr& idx_ast,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc);

[[nodiscard]] std::optional<ir::ConstraintExprPtr> TryLowerCrvStaticInsideArray(
    SignalId sid, const ir::SimDesign& design, std::string_view local_name,
    bool use_local_name_in_class_block, SourceLoc loc);

[[nodiscard]] Result<ir::ConstraintExprPtr> LowerCrvConcatElements(
    const std::vector<lang::ExprPtr>& elements, int64_t repeat_count,
    const CrvLowerSubExprFn& lower_sub, SourceLoc loc);

Result<lang::Expr> CloneWithoutLocalPrefix(const lang::Expr& expr);
bool ExprReferencesConstraintTarget(
    const lang::Expr& expr, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars);
ir::ConstraintExprPtr TryLowerTargetFieldQuery(
    std::string_view fn, const lang::Expr& arg, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields, int64_t dim,
    SourceLoc loc);
ir::ConstraintExprPtr BuildFlattenedMultiDimIndexExpr(
    std::span<const ir::ClassFieldDim> udims, std::vector<ir::ConstraintExprPtr> lowered_idxs,
    SourceLoc loc);
ir::ConstraintExprPtr CrvPureBuildConstArrayMux(std::span<const Logic4> celems,
                                                const ir::ConstraintExprPtr& ie, SourceLoc loc);
std::pair<const lang::Expr*, std::vector<const lang::Expr*>> UnwindIndexExprChain(
    const lang::Expr& expr);
bool IsAllFixedMultiDim(std::span<const ir::ClassFieldDim> udims) noexcept;
bool IsAllFixedDims(std::span<const ir::ClassFieldDim> udims) noexcept;
std::pair<uint32_t, uint32_t> ResolveCrvSliceBounds(lang::SliceKind kind, uint32_t lhs_v,
                                                    uint32_t rhs_v) noexcept;
const lang::Expr*& ActiveRandReceiverSlot() noexcept;
ir::CUnaryOp MapConstraintUnaryOp(lang::UnaryOp op) noexcept;
ir::CBinaryOp MapConstraintBinaryOp(lang::BinaryOp op) noexcept;
uint32_t InferConstraintExprWidth(const ir::ConstraintExpr& ce) noexcept;
Result<ir::ConstraintExprPtr> BuildConstraintConcat(const std::vector<ir::ConstraintExprPtr>& elems,
                                                    SourceLoc loc);
bool IsCrvStringEqOp(lang::BinaryOp op) noexcept;
std::optional<Result<lang::Expr>> PrepareNonRandCrvStringCmp(
    const lang::Expr& expr, const ir::SimClassDef* target_cls, const ir::SimDesign& design,
    const LocalFrameBuilder* fb, ClassId current_class,
    const std::unordered_map<std::string, ir::RandFieldDecl>* adhoc_fields,
    const std::unordered_map<std::string, std::pair<uint32_t, bool>>& iter_vars,
    const lang::Expr* recv_ast, const std::function<uint8_t(const lang::Expr&)>& probe_leaf);
std::vector<Logic4> LookupCrvTargetClassArrayParam(
    const lang::IdentExpr& aid, const ir::SimClassDef* target_cls,
    const std::vector<ir::SimClassDef>& classes,
    const std::vector<ClassParamEnv>& class_param_envs);
std::string RegisterCrvOuterArrayCapture(
    const OuterArrayCapture& cap, ir::IrExprPtr lowered,
    std::vector<std::pair<std::string, ir::IrExprPtr>>& captures);
std::optional<OuterArrayCapture> CrvOuterCapFromSignal(const ir::SimSignal& s,
                                                       const std::string& hint);
void RewriteCrvCapturedCallExpr(lang::Expr& cap_expr, const lang::CallExpr& orig_call,
                                const lang::Expr* recv_ast, const ir::SimClassDef* target_cls,
                                ClassId current_class,
                                const std::vector<ir::SimClassDef>& classes);
std::optional<ir::CSysFunc> MapCrvSysFuncName(std::string_view name) noexcept;
bool AppendCrvSimArrayInsideRanges(ArrayId arr_id, const ir::SimArray& sa,
                                   const std::string& arr_name, const lang::InsideRange& r,
                                   std::vector<std::pair<std::string, ir::IrExprPtr>>& captures,
                                   std::vector<ir::CInsideRange>& out_ranges, SourceLoc loc);

}  // namespace svpp::frontend::detail
