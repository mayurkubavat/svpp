/// @file tcl_shims.cpp
/// @brief Embedded Tcl dialect compatibility shims partitioned by `TclFlavor`, mapping standard
///        simulation-control commands onto canonical `::svpp::*` C++ commands.

#include "tcl_internal.hpp"

namespace svpp::tcl::detail {

namespace {

// Safe-mode `puts` shim: deletes native `puts` completely (never retaining `::svpp::_orig_puts`)
// and routes only stdout/stderr through `::svpp::emit`, rejecting all other channels.
constexpr std::string_view kSafePutsRedirectShim = R"tcl(
if {[llength [info commands puts]] > 0} {
  rename puts ""
}
proc puts {args} {
  set argc [llength $args]
  if {$argc == 0 || $argc > 3} {
    error "wrong # args: should be \"puts ?-nonewline? ?channelId? string\""
  }
  set nl 1
  set idx 0
  if {[lindex $args 0] eq "-nonewline"} {
    set nl 0
    set idx 1
  }
  set rem [expr {$argc - $idx}]
  if {$rem < 1 || $rem > 2} {
    error "wrong # args: should be \"puts ?-nonewline? ?channelId? string\""
  }
  if {$rem == 1} {
    ::svpp::emit stdout $nl [lindex $args $idx]
    return ""
  }
  set chan [lindex $args $idx]
  if {$chan eq "stdout" || $chan eq "stderr"} {
    ::svpp::emit $chan $nl [lindex $args [expr {$idx + 1}]]
    return ""
  }
  error "puts: channel I/O is disabled in safe interpreter mode"
}
)tcl";

// Redirect stdout/stderr `puts` through `::svpp::emit` so C++ callers & tests capture script
// output cleanly while preserving `puts <fileId> <str>` for open file channels.
constexpr std::string_view kPutsRedirectShim = R"tcl(
if {[llength [info commands puts]] > 0} {
  rename puts ::svpp::_orig_puts
}
proc puts {args} {
  set argc [llength $args]
  if {$argc == 0 || $argc > 3} {
    error "wrong # args: should be \"puts ?-nonewline? ?channelId? string\""
  }
  set nl 1
  set idx 0
  if {[lindex $args 0] eq "-nonewline"} {
    set nl 0
    set idx 1
  }
  set rem [expr {$argc - $idx}]
  if {$rem < 1 || $rem > 2} {
    error "wrong # args: should be \"puts ?-nonewline? ?channelId? string\""
  }
  if {$rem == 1} {
    ::svpp::emit stdout $nl [lindex $args $idx]
    return ""
  }
  set chan [lindex $args $idx]
  if {$chan eq "stdout" || $chan eq "stderr"} {
    ::svpp::emit $chan $nl [lindex $args [expr {$idx + 1}]]
    return ""
  }
  if {[llength [info commands ::svpp::_orig_puts]] > 0} {
    return [::svpp::_orig_puts {*}$args]
  }
  error "puts: channel I/O is disabled in safe interpreter mode"
}
)tcl";

// Core top-level commands installed for all flavors (`svpp`, `auto`, `ucli`, `probe`, `do`).
constexpr std::string_view kCoreShims = R"tcl(
proc run {args} { return [::svpp::run {*}$args] }
proc step {args} { return [::svpp::step {*}$args] }
proc next {args} { return [::svpp::step {*}$args] }
proc finish {args} { return [::svpp::finish {*}$args] }
proc quit {args} { return [::svpp::quit {*}$args] }
proc sim_time {args} { return [::svpp::time {*}$args] }
proc now {args} { return [::svpp::time {*}$args] }
proc get {args} { return [::svpp::get {*}$args] }
proc force {args} { return [::svpp::force {*}$args] }
proc deposit {args} { return [::svpp::deposit {*}$args] }
proc release {args} { return [::svpp::release {*}$args] }
proc forces {args} { return [::svpp::forces {*}$args] }
proc scope {args} { return [::svpp::scope {*}$args] }
proc find {args} { return [::svpp::find {*}$args] }
proc describe {args} { return [::svpp::describe {*}$args] }
proc drivers {args} { return [::svpp::drivers {*}$args] }
proc loads {args} { return [::svpp::loads {*}$args] }
proc stack {args} { return [::svpp::stack {*}$args] }
proc profile {args} { return [::svpp::profile {*}$args] }
proc stop {args} { return [::svpp::stop {*}$args] }
proc database {args} { return [::svpp::database {*}$args] }
proc probe {args} { return [::svpp::probe {*}$args] }
proc save {args} { return [::svpp::save {*}$args] }
proc restore {args} { return [::svpp::restore {*}$args] }
proc coverage {args} { return [::svpp::coverage {*}$args] }
proc power {args} { return [::svpp::power {*}$args] }
proc sdf_annotate {args} { return [::svpp::sdf {*}$args] }
proc test_plusarg {args} { return [::svpp::plusargs {*}$args] }
proc upf_supply_on {net {voltage 1.0}} { return [::svpp::power -on $net $voltage] }
proc upf_supply_off {net} { return [::svpp::power -off $net] }

# Delete native `exit` (never keep a renamed bypass handle) so scripts unwind cleanly.
if {[llength [info commands exit]] > 0} {
  rename exit ""
}
proc exit {{code 0}} {
  ::svpp::quit $code
  return ""
}

proc help {} {
  puts "sv++ Tcl simulation control commands:"
  puts "  run [-all|-abs <t>|-delta [N]|-step|<duration> [unit]]"
  puts "  step [-delta] [N] | next | finish | quit [code] | now | sim_time"
  puts "  get [-radix hex|bin|oct|dec|signed|unsigned|ascii] <sig>"
  puts "  force [-freeze|-deposit] <sig> <val> [-after <t>] [-cancel <t>] [-repeat <t>]"
  puts "  deposit <sig> <val> | release <sig|-all> | forces"
  puts "  scope [-up|-cd <path>|<path>] | find [-scopes|-signals] [-scoped] [glob]"
  puts "  describe <obj> | drivers <sig> | loads <sig> | stack | profile"
  puts "  stop -time|-line|-change|-condition ... [-command <tcl>] [-continue] [-skip N]"
  puts "  database -open|-close|-flush|-list | probe -create|-disable|-enable"
  puts "  save <ckpt> | restore <ckpt> | coverage -save <xml>|-report"
  puts "  power -on|-off|-state|-report | sdf_annotate <f> | test_plusarg <prefix>"
}
)tcl";

// Unified CLI dialect shims (`TclFlavor::kUcli` and `TclFlavor::kAuto`).
constexpr std::string_view kUcliShims = R"tcl(
proc env {args} { return [::svpp::scope {*}$args] }
proc readers {args} { return [::svpp::loads {*}$args] }
proc where {args} { return [::svpp::stack {*}$args] }
proc checkpoint {args} { return [::svpp::save {*}$args] }

proc call {args} {
  if {[llength $args] == 0} {
    error "usage: call <command> ?args...?"
  }
  return [uplevel 1 $args]
}

proc senv {{key ""}} {
  if {$key eq "" || $key eq "time"} {
    return [::svpp::time]
  }
  if {$key eq "scope"} {
    return [::svpp::scope]
  }
  error "senv: unsupported key '$key'"
}

proc show {args} {
  set argc [llength $args]
  if {$argc == 0} {
    return [::svpp::find -signals *]
  }
  set flag [lindex $args 0]
  set pat "*"
  if {$argc >= 2} {
    set pat [lindex $args 1]
  }
  if {$flag eq "-forces"} {
    if {$argc != 1} { error "usage: show -forces" }
    return [::svpp::forces]
  } elseif {$flag eq "-scopes" || $flag eq "-instances"} {
    if {$argc > 2} { error "usage: show $flag ?glob?" }
    return [::svpp::find -scopes -scoped -- $pat]
  } elseif {$flag eq "-signals" || $flag eq "-variables"} {
    if {$argc > 2} { error "usage: show $flag ?glob?" }
    return [::svpp::find -signals -scoped -- $pat]
  } elseif {$flag eq "-all"} {
    if {$argc > 2} { error "usage: show -all ?glob?" }
    return [::svpp::find -scopes -signals -scoped -- $pat]
  }
  if {$argc > 1} {
    error "usage: show ?-forces|-scopes|-signals|-all? ?glob?"
  }
  return [::svpp::find -signals -- $flag]
}

proc dump {args} {
  set argc [llength $args]
  if {$argc == 0} {
    return [::svpp::database -list]
  }
  set i 0
  set open_file ""
  set open_type ""
  set fid ""
  set action ""
  set add_targets {}
  set depth 0
  set aggregates 0
  while {$i < $argc} {
    set tok [lindex $args $i]
    if {$tok eq "-file"} {
      if {$i + 1 >= $argc} { error "dump: -file requires a path" }
      incr i
      set open_file [lindex $args $i]
    } elseif {$tok eq "-type"} {
      if {$i + 1 >= $argc} { error "dump: -type requires fst or vcd" }
      incr i
      set open_type [string tolower [lindex $args $i]]
      if {$open_type ne "fst" && $open_type ne "vcd"} {
        error "dump: unsupported -type '$open_type' (expected fst or vcd)"
      }
    } elseif {$tok eq "-fid"} {
      if {$i + 1 >= $argc} { error "dump: -fid requires a database handle" }
      incr i
      set fid [lindex $args $i]
    } elseif {$tok eq "-add"} {
      if {$i + 1 >= $argc} { error "dump: -add requires a target" }
      incr i
      lappend add_targets [lindex $args $i]
    } elseif {$tok eq "-depth"} {
      if {$i + 1 >= $argc} { error "dump: -depth requires a value" }
      incr i
      set depth [lindex $args $i]
    } elseif {$tok eq "-aggregates"} {
      set aggregates 1
    } elseif {$tok eq "-disable" || $tok eq "-enable" || $tok eq "-flush" || $tok eq "-close"} {
      if {$action ne ""} { error "dump: multiple control actions specified" }
      set action $tok
    } else {
      error "dump: unknown option '$tok'"
    }
    incr i
  }
  if {$action ne ""} {
    if {$open_file ne "" || $open_type ne "" || [llength $add_targets] > 0 || $aggregates} {
      error "dump: $action cannot be combined with -file/-type/-add"
    }
    if {$action eq "-disable"} {
      if {$fid ne ""} { ::svpp::probe -disable -db $fid } else { ::svpp::probe -disable }
    } elseif {$action eq "-enable"} {
      if {$fid ne ""} { ::svpp::probe -enable -db $fid } else { ::svpp::probe -enable }
    } elseif {$action eq "-flush"} {
      if {$fid ne ""} { ::svpp::database -flush $fid } else { ::svpp::database -flush }
    } elseif {$action eq "-close"} {
      if {$fid ne ""} { ::svpp::database -close $fid } else { ::svpp::database -close }
    }
    return ""
  }
  set created_fid ""
  if {$open_file ne ""} {
    set ocmd [list ::svpp::database -open]
    if {$open_type eq "fst"} {
      lappend ocmd -fst
    } elseif {$open_type eq "vcd"} {
      lappend ocmd -vcd
    }
    lappend ocmd -into $open_file -default
    if {$fid ne ""} {
      lappend ocmd $fid
    }
    set created_fid [{*}$ocmd]
  }
  if {[llength $add_targets] > 0} {
    set pcmd [list ::svpp::probe -create -depth $depth]
    if {$fid ne ""} { lappend pcmd -db $fid }
    if {$aggregates} { lappend pcmd -memories }
    foreach t $add_targets { lappend pcmd $t }
    {*}$pcmd
  }
  return $created_fid
}
)tcl";

// Database/probe dialect shims (`TclFlavor::kProbe` and `TclFlavor::kAuto`).
constexpr std::string_view kProbeShims = R"tcl(
proc value {args} { return [::svpp::get {*}$args] }
proc reset {args} {
  error "reset: simulation reset requires a saved checkpoint; use restore <checkpoint_path>"
}
)tcl";

// Batch `do`-script dialect shims (`TclFlavor::kDo` and `TclFlavor::kAuto`).
constexpr std::string_view kDoShims = R"tcl(
proc examine {args} { return [::svpp::get {*}$args] }
proc noforce {args} { return [::svpp::release {*}$args] }

proc bp {file line} { return [::svpp::stop -file $file -line $line] }
proc bd {id} { return [::svpp::stop -disable $id] }
proc be {id} { return [::svpp::stop -enable $id] }
proc nobp {id} { return [::svpp::stop -delete $id] }

proc when {cond body} {
  return [::svpp::stop -condition $cond -command $body -continue]
}
proc nowhen {id} { return [::svpp::stop -delete $id] }

proc restart {args} {
  error "restart: simulation restart requires a saved checkpoint; use restore <checkpoint_path>"
}

proc vcd {subcmd args} {
  switch -- $subcmd {
    file {
      if {[llength $args] != 1} { error "usage: vcd file <path>" }
      ::svpp::database -open -vcd -into [lindex $args 0] -default
    }
    add {
      set targets {}
      foreach a $args {
        if {$a ne "-r"} { lappend targets $a }
      }
      ::svpp::probe -create {*}$targets
    }
    on {
      if {[llength $args] != 0} { error "usage: vcd on" }
      ::svpp::probe -enable
    }
    off {
      if {[llength $args] != 0} { error "usage: vcd off" }
      ::svpp::probe -disable
    }
    flush {
      if {[llength $args] != 0} { error "usage: vcd flush" }
      ::svpp::database -flush
    }
    default { error "vcd: unknown subcommand '$subcmd'" }
  }
}

proc do {script_path args} {
  set n [llength $args]
  set existed {}
  set saved {}
  for {set k 1} {$k <= $n} {incr k} {
    if {[uplevel 1 [list info exists $k]]} {
      lappend existed $k
      lappend saved [uplevel 1 [list set $k]]
    }
    uplevel 1 [list set $k [lindex $args [expr {$k - 1}]]]
  }
  catch {uplevel 1 [list source $script_path]} res opts
  for {set k 1} {$k <= $n} {incr k} {
    uplevel 1 [list unset -nocomplain -- $k]
  }
  foreach k $existed v $saved {
    uplevel 1 [list set $k $v]
  }
  return -options $opts $res
}
)tcl";

}  // namespace

Status InstallDialectShims(EngineState& state) {
  Tcl_Interp* interp = state.guard.interp;
  if (state.opts.safe_interp) {
    SVPP_ASSIGN_OR_RETURN(
        std::string ignored,
        EvalScriptOnInterp(state, interp, kSafePutsRedirectShim, 0, /*refresh_limits=*/false));
    (void)ignored;
  } else if (state.opts.out != nullptr || state.opts.err != nullptr) {
    SVPP_ASSIGN_OR_RETURN(std::string ignored, EvalScriptOnInterp(state, interp, kPutsRedirectShim,
                                                                  0, /*refresh_limits=*/false));
    (void)ignored;
  }
  SVPP_ASSIGN_OR_RETURN(std::string ignored_core,
                        EvalScriptOnInterp(state, interp, kCoreShims, 0, /*refresh_limits=*/false));
  (void)ignored_core;
  switch (state.opts.flavor) {
    case TclFlavor::kSvpp:
      break;
    case TclFlavor::kUcli: {
      SVPP_ASSIGN_OR_RETURN(
          std::string ignored_ucli,
          EvalScriptOnInterp(state, interp, kUcliShims, 0, /*refresh_limits=*/false));
      (void)ignored_ucli;
      break;
    }
    case TclFlavor::kProbe: {
      SVPP_ASSIGN_OR_RETURN(
          std::string ignored_probe,
          EvalScriptOnInterp(state, interp, kProbeShims, 0, /*refresh_limits=*/false));
      (void)ignored_probe;
      break;
    }
    case TclFlavor::kDo: {
      SVPP_ASSIGN_OR_RETURN(std::string ignored_do, EvalScriptOnInterp(state, interp, kDoShims, 0,
                                                                       /*refresh_limits=*/false));
      (void)ignored_do;
      break;
    }
    case TclFlavor::kAuto: {
      SVPP_ASSIGN_OR_RETURN(
          std::string ignored_ucli,
          EvalScriptOnInterp(state, interp, kUcliShims, 0, /*refresh_limits=*/false));
      (void)ignored_ucli;
      SVPP_ASSIGN_OR_RETURN(
          std::string ignored_probe,
          EvalScriptOnInterp(state, interp, kProbeShims, 0, /*refresh_limits=*/false));
      (void)ignored_probe;
      SVPP_ASSIGN_OR_RETURN(std::string ignored_do, EvalScriptOnInterp(state, interp, kDoShims, 0,
                                                                       /*refresh_limits=*/false));
      (void)ignored_do;
      break;
    }
  }
  return OkStatus();
}

}  // namespace svpp::tcl::detail
