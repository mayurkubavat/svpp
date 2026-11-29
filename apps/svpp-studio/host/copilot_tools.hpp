// =============================================================================
// copilot_tools.hpp — 9 Focused Fixed-Order SV++ Studio Copilot Tools
// =============================================================================

#pragma once

#include <vector>

#include "svpp/ai/ollama.hpp"

namespace svpp::studio {

/// Returns the 9 focused `sv++` Copilot tools in deterministic fixed order
/// (guaranteed byte-identical across turns for Ollama KV-cache prefix reuse).
[[nodiscard]] const std::vector<ai::ChatToolSpec>& GetCopilotToolSpecs();

}  // namespace svpp::studio
