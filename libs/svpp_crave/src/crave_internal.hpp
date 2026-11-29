#pragma once

#include <crave/backend/SolveOrder.hpp>
#include <crave/frontend/Distribution.hpp>
#include <crave/ir/ConstraintManager.hpp>
#include <crave/ir/Context.hpp>
#include <crave/ir/DistReferenceExpr.hpp>
#include <crave/ir/Node.hpp>
#include <crave/ir/VariableContainer.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/sim/crv_port.hpp"

namespace svpp::crave_adapter::detail {

struct VarInfo {
  int id = -1;
  uint32_t width = 32;
  bool is_signed = false;
  bool is_rand = false;
  bool is_randc = false;
  crave::NodePtr node;
};

struct LowerContext {
  const sim::SolveRequest& req;
  crave::VariableContainer& vcon;
  crave::Context& ctx;
  crave::ConstraintManager& cm;
  crave::SolveOrder& solve_order;
  const std::unordered_map<std::string, VarInfo>& vars;
  const std::unordered_map<std::string, size_t>& array_sizes;
  const std::unordered_map<std::string, std::vector<std::string>>& array_elem_names;
  const std::unordered_map<std::string, VarInfo>* array_size_vars = nullptr;
  std::unordered_map<std::string, int64_t> iter_env;
  size_t item_seq = 0;
};

uint64_t MaskForWidth(uint32_t w) noexcept;
std::string ArrayElemKey(std::string_view arr_name, size_t idx);
crave::NodePtr MakeCraveConstant(const Logic4& v);

std::optional<int64_t> TryEvalConstI64(const ir::ConstraintExpr& expr,
                                       const std::unordered_map<std::string, Logic4>& state_values,
                                       const std::unordered_map<std::string, int64_t>& iter_env,
                                       const std::unordered_map<std::string, size_t>& array_sizes);

Result<crave::NodePtr> LowerConstraintExpr(LowerContext& lc, const ir::ConstraintExpr& expr);
Status EmitConstraintItem(LowerContext& lc, const std::string& bname,
                          const ir::ConstraintItem& item, const crave::NodePtr& guard,
                          bool block_soft);

std::unordered_set<std::string> CollectSizeConstrainedDynArrays(
    const std::vector<ir::RandFieldDecl>& fields,
    const std::vector<const ir::ConstraintBlockIR*>& blocks, const sim::SolveRequest& req);
uint32_t ComputeDynArraySizeCap(const std::vector<const ir::ConstraintBlockIR*>& blocks);
Status EmitPhase1ConstraintItem(LowerContext& lc, const std::string& bname,
                                const ir::ConstraintItem& item, const crave::NodePtr& guard,
                                bool block_soft,
                                const std::unordered_set<std::string>& dyn_arrays);

}  // namespace svpp::crave_adapter::detail
