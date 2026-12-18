// =============================================================================
// upf_builtin_pkg.cpp — Built-In IEEE 1801 §7.4 `package UPF;` Injector
// =============================================================================

#include "upf_builtin_pkg.hpp"

#include <algorithm>
#include <string>

namespace svpp::frontend::detail {

namespace {

constexpr const char* kBuiltinUpfPackageSv = R"sv(
package UPF;

  typedef enum int {
    OFF          = 0,
    UNDETERMINED = 1,
    PARTIAL_ON   = 2,
    FULL_ON      = 3
  } state;

  typedef enum int {
    NORMAL                  = 0,
    CORRUPT                 = 1,
    CORRUPT_ON_ACTIVITY     = 2,
    CORRUPT_STATE_ON_CHANGE = 3
  } power_state_simstate;

  typedef struct packed {
    state      st;
    int signed voltage;
  } supply_net_type;

  import "DPI-C" function bit  sclp_dpi_supply_on(input string pad_name, input real value);
  import "DPI-C" function bit  sclp_dpi_supply_off(input string pad_name);
  import "DPI-C" function bit  sclp_dpi_supply_partial_on(input string pad_name, input real value);
  import "DPI-C" function bit  sclp_dpi_supply_undetermined(input string pad_name);
  import "DPI-C" function bit  sclp_dpi_supply_exists(input string pad_name);
  import "DPI-C" function int  sclp_dpi_get_supply_state(input string pad_name);
  import "DPI-C" function real sclp_dpi_get_supply_voltage(input string pad_name);
  import "DPI-C" function int  sclp_dpi_get_domain_simstate(input string domain_name);
  import "DPI-C" function bit  sclp_dpi_bind_checker(input string inst_name,
                                                     input string checker_module,
                                                     input string target_scope);

  function automatic bit supply_on(input string pad_name, input real value = 1.0);
    return sclp_dpi_supply_on(pad_name, value);
  endfunction

  function automatic bit supply_off(input string pad_name);
    return sclp_dpi_supply_off(pad_name);
  endfunction

  function automatic bit supply_partial_on(input string pad_name, input real value = 0.5);
    return sclp_dpi_supply_partial_on(pad_name, value);
  endfunction

  function automatic bit supply_undetermined(input string pad_name);
    return sclp_dpi_supply_undetermined(pad_name);
  endfunction

  function automatic bit supply_exists(input string pad_name);
    return sclp_dpi_supply_exists(pad_name);
  endfunction

  function automatic real get_supply_voltage(input string pad_name);
    return sclp_dpi_get_supply_voltage(pad_name);
  endfunction

  function automatic supply_net_type get_supply_value(input string pad_name);
    supply_net_type res;
    res.st      = state'(sclp_dpi_get_supply_state(pad_name));
    res.voltage = int'(sclp_dpi_get_supply_voltage(pad_name) * 1.0e6);
    return res;
  endfunction

  function automatic supply_net_type query_supply(input string pad_name);
    return get_supply_value(pad_name);
  endfunction

  function automatic bit get_supply_on_state(input supply_net_type s);
    return (s.st == FULL_ON);
  endfunction

  function automatic power_state_simstate get_domain_simstate(input string domain_name);
    return power_state_simstate'(sclp_dpi_get_domain_simstate(domain_name));
  endfunction

  function automatic bit bind_checker(input string inst_name, input string checker_module,
                                      input string target_scope = "");
    return sclp_dpi_bind_checker(inst_name, checker_module, target_scope);
  endfunction

endpackage : UPF
)sv";

}  // namespace

Status InjectBuiltinUpfPackageIfNeeded(lang::SourceManager& sources, lang::CompilationUnit& cu,
                                       std::span<const lang::Token> tokens,
                                       const lang::PreprocessOptions& pp_opts,
                                       const lang::FeatureFlags& parse_features,
                                       DiagnosticBag& diags) {
  const bool already_defined =
      std::ranges::any_of(cu.packages, [](const lang::PackageDecl& p) { return p.name == "UPF"; });
  if (already_defined) {
    return OkStatus();
  }

  const bool references_upf = std::ranges::any_of(tokens, [](const lang::Token& tok) {
    return tok.kind == lang::TokenKind::kIdent && tok.text == "UPF";
  });
  if (!references_upf) {
    return OkStatus();
  }

  const uint32_t fid = sources.AddBuffer("<builtin:UPF.sv>", std::string(kBuiltinUpfPackageSv));
  lang::PreprocessOptions local_pp = pp_opts;
  local_pp.diagnostics = &diags;
  lang::Preprocessor pp(sources, local_pp);
  SVPP_ASSIGN_OR_RETURN(auto pp_out, pp.PreprocessFiles({fid}));
  SVPP_ASSIGN_OR_RETURN(auto upf_cu, lang::ParseTokens(pp_out, parse_features, &sources, &diags));

  if (!upf_cu.packages.empty()) {
    cu.packages.insert(cu.packages.begin(), std::make_move_iterator(upf_cu.packages.begin()),
                       std::make_move_iterator(upf_cu.packages.end()));
  }
  return OkStatus();
}

}  // namespace svpp::frontend::detail
