// =============================================================================
// elab_program_checker.cpp — IEEE 1800-2023 §24 Program & §17 Checker Elaboration
// =============================================================================

#include "elab_program_checker.hpp"

namespace svpp::lang::detail {

Status NormalizeProgramAndCheckerInstance(const ModuleDecl& mod, ElaboratedInstance& out) {
  out.is_program = mod.is_program;
  out.is_checker = mod.is_checker;

  if (mod.is_checker) {
    for (ElaboratedSignal& port : out.ports) {
      if (port.port_dir == PortDir::kNone) {
        port.port_dir = PortDir::kInput;
      }
    }
  }
  return OkStatus();
}

}  // namespace svpp::lang::detail
