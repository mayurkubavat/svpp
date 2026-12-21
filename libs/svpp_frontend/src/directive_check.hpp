/**
 * @file directive_check.hpp
 * @brief Internal declarations for IEEE 1800-2023 Clause 22 directive validation passes.
 */
// IEEE 1800-2023 §22.3. Check active compiler directives before lowering.
// Source buffers and preprocessed tokens consumed by the parser remain immutable.
#pragma once

#include <unordered_map>

#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

void CheckResetallPlacement(CompileResult& result, const std::vector<uint32_t>& inputs,
                            const CompileOptions& options, const lang::PreprocessOptions& policy,
                            const lang::PreprocessOutput& original,
                            std::unordered_map<std::string, lang::NetKind>& net_types);

}  // namespace svpp::frontend::detail
