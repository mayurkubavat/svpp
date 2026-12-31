/* =============================================================================
 * svpp/vpi/vpi_user.h — IEEE 1800-2023 Annex K Standard VPI C ABI Header
 * ============================================================================= */

/**
 * @file vpi_user.h
 * @brief IEEE 1800-2023 Annex K standard VPI C ABI types, object/property/
 *        callback constants, data structures, and `vpi_*` entry points.
 */

#ifndef SVPP_VPI_VPI_USER_H
#define SVPP_VPI_VPI_USER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Signed 32-bit PLI/VPI integer type. */
typedef int32_t PLI_INT32;
/** @brief Unsigned 32-bit PLI/VPI integer type. */
typedef uint32_t PLI_UINT32;
/** @brief Signed 64-bit PLI/VPI integer type. */
typedef int64_t PLI_INT64;
/** @brief 8-bit character type used by PLI/VPI string APIs. */
typedef char PLI_BYTE8;
/** @brief Opaque handle to a VPI design object, iterator, or callback. */
typedef void* vpiHandle;

/* Object types (IEEE 1800-2023 Annex K) */
#define vpiConstant 7         /**< Constant literal object type. */
#define vpiFunction 20        /**< Function declaration object type. */
#define vpiIntegerVar 25      /**< Integer variable object type. */
#define vpiIterator 27        /**< Collection iterator object type. */
#define vpiMemory 29          /**< Legacy Verilog memory array object type. */
#define vpiMemoryWord 30      /**< Individual element of an unpacked array/memory. */
#define vpiModPath 31         /**< Specify block module path object type. */
#define vpiModule 32          /**< Module instance object type. */
#define vpiNamedBegin 33      /**< Named sequential block object type. */
#define vpiNamedEvent 34      /**< Named event object type. */
#define vpiNamedFork 35       /**< Named parallel block object type. */
#define vpiNet 36             /**< Net object type. */
#define vpiNetBit 37          /**< Single bit-select of a net. */
#define vpiParameter 41       /**< Parameter or localparam object type. */
#define vpiPartSelect 42      /**< Part-select expression object type. */
#define vpiPathTerm 43        /**< Specify module path terminal object type. */
#define vpiPort 44            /**< Module port object type. */
#define vpiPortBit 45         /**< Single bit of a module port. */
#define vpiPrimitive 46       /**< Gate/switch primitive instance object type. */
#define vpiRealVar 47         /**< Real-valued variable object type. */
#define vpiReg 48             /**< Logic/reg variable object type. */
#define vpiRegBit 49          /**< Single bit-select of a logic/reg variable. */
#define vpiTask 59            /**< Task declaration object type. */
#define vpiTchk 60            /**< System timing check object type. */
#define vpiTchkTerm 61        /**< Timing check terminal object type. */
#define vpiTimeVar 63         /**< Time variable object type. */
#define vpiIndex 78           /**< Index relation handle type. */
#define vpiLeftRange 79       /**< Left bound range relation handle type. */
#define vpiParent 81          /**< Parent object relation handle type. */
#define vpiRightRange 83      /**< Right bound range relation handle type. */
#define vpiScope 84           /**< Enclosing scope relation handle type. */
#define vpiBit 90             /**< Generic bit object type. */
#define vpiInternalScope 92   /**< Internal scope iteration relation. */
#define vpiVariables 100      /**< Variables iteration relation. */
#define vpiCallback 107       /**< Registered VPI callback object type. */
#define vpiNetArray 114       /**< Unpacked net array object type. */
#define vpiRange 115          /**< Range specification object type. */
#define vpiRegArray 116       /**< Unpacked reg/logic array object type. */
#define vpiGenScopeArray 133  /**< Generate-for scope array object type. */
#define vpiGenScope 134       /**< Individual generate scope instance object type. */
#define vpiInterface 601      /**< Interface instance object type. */
#define vpiStringVar 616      /**< SystemVerilog string variable object type. */
#define vpiEnumVar 617        /**< SystemVerilog enum variable object type. */
#define vpiStructVar 618      /**< SystemVerilog struct variable object type. */
#define vpiArrayVar vpiRegArray /**< Unpacked array variable object type (`vpiRegArray`). */
#define vpiPackedArrayVar 623 /**< Packed array variable object type. */
#define vpiPacked 630         /**< Boolean property indicating packed layout. */
#define vpiEnumNet 680        /**< SystemVerilog enum net object type. */
#define vpiStructNet 683      /**< SystemVerilog struct net object type. */
#define vpiArrayNet vpiNetArray /**< Unpacked array net object type (`vpiNetArray`). */
#define vpiPackedArrayNet 693 /**< Packed array net object type. */
#define vpiMember 742         /**< Struct/union member iteration relation. */
#define vpiAssertion 744      /**< Assertion iteration relation (IEEE 1800 §39). */
#define vpiInstance 745       /**< Generic instance iteration relation. */

/* Assertion object types & relations (IEEE 1800-2023 §39 / Annex N) */
#define vpiImmediateAssert 665      /**< Immediate or deferred `assert` object type. */
#define vpiAssert 686               /**< Concurrent `assert property` object type. */
#define vpiAssume 687               /**< Concurrent `assume property` object type. */
#define vpiCover 688                /**< Concurrent `cover property` object type. */
#define vpiDisableCondition 689     /**< Assertion `disable iff` condition relation. */
#define vpiClockingEvent 690        /**< Assertion clocking event relation. */
#define vpiImmediateAssume 694      /**< Immediate or deferred `assume` object type. */
#define vpiImmediateCover 695       /**< Immediate or deferred `cover` object type. */
#define vpiAssertionStepSuccess 696 /**< Assertion step success status/object code. */
#define vpiAssertionStepFailure 697 /**< Assertion step failure status/object code. */
#define vpiRestrict 901             /**< Concurrent `restrict property` object type. */

/* Properties */
#define vpiUndefined (-1)   /**< Sentinel returned when a property is undefined. */
#define vpiType 1           /**< Object type integer/string property. */
#define vpiName 2           /**< Local object name string property. */
#define vpiFullName 3       /**< Full hierarchical path string property. */
#define vpiSize 4           /**< Bit width or array length integer property. */
#define vpiFile 5           /**< Source file path string property. */
#define vpiLineNo 6         /**< Source line number integer property. */
#define vpiTopModule 7      /**< Boolean property: `1` for top-level module. */
#define vpiDefName 9        /**< Module/interface definition name string property. */
#define vpiTimeUnit 11      /**< Timescale unit exponent (`-15..0`) property. */
#define vpiTimePrecision 12 /**< Timescale precision exponent (`-15..0`) property. */
#define vpiScalar 17        /**< Boolean property: `1` for 1-bit scalar objects. */
#define vpiVector 18        /**< Boolean property: `1` for multi-bit vectors. */
#define vpiDirection 20     /**< Port direction integer property. */
#define vpiInput 1          /**< Input port direction value. */
#define vpiOutput 2         /**< Output port direction value. */
#define vpiInout 3          /**< Inout port direction value. */
#define vpiMixedIO 4        /**< Mixed-direction port value. */
#define vpiNoDirection 5    /**< Non-port / no-direction value. */
#define vpiNetType 22       /**< Net kind integer property. */
#define vpiArray 28         /**< Boolean property: `1` for array objects. */
#define vpiConstType 40     /**< Constant representation category property. */
#define vpiDecConst 1       /**< Decimal constant type value. */
#define vpiRealConst 2      /**< Real constant type value. */
#define vpiBinaryConst 3    /**< Binary constant type value. */
#define vpiOctConst 4       /**< Octal constant type value. */
#define vpiHexConst 5       /**< Hexadecimal constant type value. */
#define vpiStringConst 6    /**< String constant type value. */
#define vpiAutomatic 50     /**< Boolean property: `1` for automatic lifetime. */
#define vpiSigned 65        /**< Boolean property: `1` for signed types. */
#define vpiLocalParam 70    /**< Boolean property: `1` for `localparam`. */
#define vpiIsDeferred 657   /**< Boolean property: `1` for deferred immediate assertions. */
#define vpiIsFinal 670      /**< Boolean property: `1` for `final` deferred assertions. */
#define vpiAssertionDirective 671 /**< Assertion directive kind property (`vpiAssert`, etc.). */

/* Timing check types & properties (IEEE 1800-2023 Annex K) */
#define vpiTchkType 44 /**< System timing check kind integer property. */
#define vpiSetup 1     /**< `$setup` timing check kind. */
#define vpiHold 2      /**< `$hold` timing check kind. */
#define vpiPeriod 3    /**< `$period` timing check kind. */
#define vpiWidth 4     /**< `$width` timing check kind. */
#define vpiSkew 5      /**< `$skew` timing check kind. */
#define vpiRecovery 6  /**< `$recovery` timing check kind. */
#define vpiNoChange 7  /**< `$nochange` timing check kind. */
#define vpiSetupHold 8 /**< `$setuphold` timing check kind. */
#define vpiFullskew 9  /**< `$fullskew` timing check kind. */
#define vpiRecrem 10   /**< `$recrem` timing check kind. */
#define vpiRemoval 11  /**< `$removal` timing check kind. */
#define vpiTimeskew 12 /**< `$timeskew` timing check kind. */

/* Drive & charge strength bitmasks (IEEE 1800-2023 Annex K) */
#define vpiSupplyDrive 0x80  /**< Supply drive strength bitmask. */
#define vpiStrongDrive 0x40  /**< Strong drive strength bitmask. */
#define vpiPullDrive 0x20    /**< Pull drive strength bitmask. */
#define vpiWeakDrive 0x08    /**< Weak drive strength bitmask. */
#define vpiLargeCharge 0x10  /**< Large charge storage strength bitmask. */
#define vpiMediumCharge 0x04 /**< Medium charge storage strength bitmask. */
#define vpiSmallCharge 0x02  /**< Small charge storage strength bitmask. */
#define vpiHiZ 0x01          /**< High-impedance strength bitmask. */

/* Value formats */
#define vpiBinStrVal 1    /**< Binary ASCII string value format. */
#define vpiOctStrVal 2    /**< Octal ASCII string value format. */
#define vpiDecStrVal 3    /**< Decimal ASCII string value format. */
#define vpiHexStrVal 4    /**< Hexadecimal ASCII string value format. */
#define vpiScalarVal 5    /**< Single 4-state scalar value format. */
#define vpiIntVal 6       /**< Signed 32-bit integer value format. */
#define vpiRealVal 7      /**< IEEE-754 double-precision real value format. */
#define vpiStringVal 8    /**< Packed/SV ASCII string value format. */
#define vpiVectorVal 9    /**< Canonical 32-bit `aval`/`bval` vector format. */
#define vpiStrengthVal 10 /**< Signal strength (`s_vpi_strengthval`) format. */
#define vpiTimeVal 11     /**< Simulation timestamp (`s_vpi_time`) format. */
#define vpiObjTypeVal 12  /**< Request object's natural native value format. */
#define vpiSuppressVal 13 /**< Suppress value marshaling in callbacks. */

/* Scalar values */
#define vpi0 0        /**< Logic `0` scalar value. */
#define vpi1 1        /**< Logic `1` scalar value. */
#define vpiZ 2        /**< Logic `Z` (high-impedance) scalar value. */
#define vpiX 3        /**< Logic `X` (unknown) scalar value. */
#define vpiH 4        /**< Logic `H` (`1` or `Z`) scalar value. */
#define vpiL 5        /**< Logic `L` (`0` or `Z`) scalar value. */
#define vpiDontCare 6 /**< Don't-care scalar value. */

/* Put value flags */
#define vpiNoDelay 1            /**< Apply `vpi_put_value` immediately without delay. */
#define vpiInertialDelay 2      /**< Schedule write with inertial delay semantics. */
#define vpiTransportDelay 3     /**< Schedule write with transport delay semantics. */
#define vpiPureTransportDelay 4 /**< Schedule write with pure transport delay semantics. */
#define vpiForceFlag 5          /**< Procedurally force target signal to the value. */
#define vpiReleaseFlag 6        /**< Release any active procedural force on target. */
#define vpiReturnEvent 0x1000   /**< Flag bit requesting event handle return. */

/* Time types */
#define vpiScaledRealTime 1 /**< Time represented in `s_vpi_time::real`. */
#define vpiSimTime 2        /**< 64-bit integer time in `high`/`low`. */
#define vpiSuppressTime 3   /**< Suppress timestamp reporting. */

/* Callback reasons */
#define cbValueChange 1        /**< Target signal/bit/field/array element changed. */
#define cbStmt 2               /**< Statement execution callback reason. */
#define cbForce 3              /**< Target object was procedurally forced. */
#define cbRelease 4            /**< Target object was released from force. */
#define cbAtStartOfSimTime 5   /**< Beginning of a simulation time slot. */
#define cbReadWriteSynch 6     /**< Read-write synchronization region callback. */
#define cbReadOnlySynch 7      /**< Read-only synchronization region callback. */
#define cbNextSimTime 8        /**< Next non-empty simulation time step callback. */
#define cbAfterDelay 9         /**< Relative delay timer callback. */
#define cbEndOfCompile 10      /**< End of compilation callback reason. */
#define cbStartOfSimulation 11 /**< Start of simulation lifecycle callback. */
#define cbEndOfSimulation 12   /**< End of simulation lifecycle callback. */
#define cbError 13             /**< Runtime error notification callback reason. */
#define cbNBASynch 30          /**< Non-blocking assignment region callback. */
#define cbAtEndOfSimTime 31    /**< End of a simulation time slot callback. */

/* Assertion callback reasons (IEEE 1800-2023 §39.5.2 / Annex N) */
#define cbAssertionStart 606              /**< Assertion attempt started. */
#define cbAssertionSuccess 607            /**< Assertion attempt succeeded non-vacuously. */
#define cbAssertionFailure 608            /**< Assertion attempt failed. */
#define cbAssertionStepSuccess 609        /**< Assertion evaluation step succeeded. */
#define cbAssertionStepFailure 610        /**< Assertion evaluation step failed. */
#define cbAssertionDisable 611            /**< Assertion was disabled. */
#define cbAssertionEnable 612             /**< Assertion was enabled. */
#define cbAssertionReset 613              /**< Assertion state was reset. */
#define cbAssertionKill 614               /**< Active assertion attempt was killed. */
#define cbAssertionSysInitialized 615     /**< Assertion system initialized. */
#define cbAssertionSysOn 616              /**< Assertion system turned on. */
#define cbAssertionSysOff 617             /**< Assertion system turned off. */
#define cbAssertionSysEnd 618             /**< Assertion system ended at end of simulation. */
#define cbAssertionSysReset 619           /**< Assertion system was reset. */
#define cbAssertionSysKill 631            /**< All active assertion attempts killed. */
#define cbAssertionVacuousSuccess 657     /**< Assertion attempt passed vacuously. */
#define cbAssertionDisabledEvaluation 658 /**< Attempt disabled via `disable iff`. */
#define cbAssertionSysLock 659            /**< Assertion system locked. */
#define cbAssertionSysUnlock 660          /**< Assertion system unlocked. */
#define cbAssertionLock 661               /**< Assertion locked. */
#define cbAssertionUnlock 662             /**< Assertion unlocked. */
#define cbAssertionSysStart 663           /**< Assertion system started at simulation start. */
#define cbAssertionSysStop 664            /**< Assertion system stopped. */

/* Control operations */
#define vpiStop 66   /**< Stop simulation (`$stop`). */
#define vpiFinish 67 /**< Finish simulation (`$finish`). */
#define vpiReset 68  /**< Reset simulation operation code. */

/* Assertion control operations (IEEE 1800-2023 §39.5.3 / Annex N) */
#define vpiAssertionDisable 620     /**< Disable a target assertion. */
#define vpiAssertionEnable 621      /**< Enable a target assertion. */
#define vpiAssertionReset 622       /**< Reset a target assertion. */
#define vpiAssertionKill 623        /**< Kill active attempts on a target assertion. */
#define vpiAssertionEnableStep 624  /**< Enable step callbacks on a target assertion. */
#define vpiAssertionDisableStep 625 /**< Disable step callbacks on a target assertion. */
#define vpiAssertionClockSteps 626  /**< Clock-step assertion evaluation mode. */
#define vpiAssertionSysOn 627       /**< Enable all unlocked assertions globally. */
#define vpiAssertionSysOff 628      /**< Disable all unlocked assertions globally. */
#define vpiAssertionSysEnd 629      /**< End the assertion system globally. */
#define vpiAssertionSysReset 630    /**< Reset all unlocked assertions globally. */
#define vpiAssertionSysKill 632     /**< Kill all active assertion attempts globally. */
#define vpiAssertionLock 645        /**< Lock control state of a target assertion. */
#define vpiAssertionUnlock 646      /**< Unlock control state of a target assertion. */
#define vpiAssertionSysLock 647     /**< Lock assertion system control state globally. */
#define vpiAssertionSysUnlock 648   /**< Unlock assertion system control state globally. */

/* Error levels */
#define vpiNotice 1   /**< Informational diagnostic severity. */
#define vpiWarning 2  /**< Warning diagnostic severity. */
#define vpiError 3    /**< Recoverable error diagnostic severity. */
#define vpiSystem 4   /**< System error diagnostic severity. */
#define vpiInternal 5 /**< Internal simulator error severity. */

/** @brief IEEE 1800-2023 Annex K simulation timestamp container. */
typedef struct t_vpi_time {
  PLI_INT32 type;  /**< Time encoding (`vpiSimTime`, `vpiScaledRealTime`, `vpiSuppressTime`). */
  PLI_UINT32 high; /**< Upper 32 bits of 64-bit simulation time. */
  PLI_UINT32 low;  /**< Lower 32 bits of 64-bit simulation time. */
  double real;     /**< Floating-point scaled simulation time. */
} s_vpi_time,      /**< Struct alias for `struct t_vpi_time`. */
    *p_vpi_time;   /**< Pointer alias for `struct t_vpi_time*`. */

/** @brief IEEE 1800-2023 Annex K delay descriptor for `vpi_get_delays` / `vpi_put_delays`. */
typedef struct t_vpi_delay {
  struct t_vpi_time* da;  /**< Pointer to user-allocated array of `s_vpi_time` entries. */
  PLI_INT32 no_of_delays; /**< Number of delay entries (`1`, `2`, `3`, `6`, or `12`). */
  PLI_INT32 time_type;    /**< Time encoding (`vpiScaledRealTime` or `vpiSimTime`). */
  PLI_INT32 mtm_flag;     /**< Non-zero when each delay stores a min:typ:max triplet. */
  PLI_INT32 append_flag;  /**< Non-zero to incrementally add to existing delays. */
  PLI_INT32 pulsere_flag; /**< Non-zero to access `PATHPULSE$` reject/error limits. */
} s_vpi_delay,            /**< Struct alias for `struct t_vpi_delay`. */
    *p_vpi_delay;         /**< Pointer alias for `struct t_vpi_delay*`. */

/** @brief Canonical 32-bit VPI 4-state vector chunk (`aval`/`bval`). */
typedef struct t_vpi_vecval_vpi {
  PLI_UINT32 aval;     /**< Value plane (`0=0, 1=1, Z=0, X=1`). */
  PLI_UINT32 bval;     /**< Control plane (`0` for known, `1` for `Z`/`X`). */
} s_vpi_vecval_vpi,    /**< Struct alias for `struct t_vpi_vecval_vpi`. */
    *p_vpi_vecval_vpi; /**< Pointer alias for `struct t_vpi_vecval_vpi*`. */

/** @brief Single-bit signal strength representation (`vpiStrengthVal`). */
typedef struct t_vpi_strengthval {
  PLI_INT32 logic;      /**< Scalar logic value (`vpi0`, `vpi1`, `vpiZ`, or `vpiX`). */
  PLI_INT32 s0;         /**< Strength bitmask toward `0`. */
  PLI_INT32 s1;         /**< Strength bitmask toward `1`. */
} s_vpi_strengthval,    /**< Struct alias for `struct t_vpi_strengthval`. */
    *p_vpi_strengthval; /**< Pointer alias for `struct t_vpi_strengthval*`. */

/** @brief Tagged union value container passed to `vpi_get_value` and `vpi_put_value`. */
typedef struct t_vpi_value {
  PLI_INT32 format; /**< Requested or populated value format (`vpi*Val`). */
  /** @brief Format-specific payload union. */
  union {
    PLI_BYTE8* str;             /**< String payload (`vpiBinStrVal`/`Hex`/`Oct`/`Dec`/`String`). */
    PLI_INT32 scalar;           /**< Scalar payload (`vpiScalarVal`). */
    PLI_INT32 integer;          /**< Signed 32-bit integer payload (`vpiIntVal`). */
    double real;                /**< IEEE-754 double payload (`vpiRealVal`). */
    p_vpi_time time;            /**< Timestamp payload (`vpiTimeVal`). */
    p_vpi_vecval_vpi vector;    /**< 4-state vector word array payload (`vpiVectorVal`). */
    p_vpi_strengthval strength; /**< Drive strength payload (`vpiStrengthVal`). */
    PLI_BYTE8* misc;            /**< Miscellaneous raw pointer payload. */
  } value;                      /**< Active payload union field selected by `format`. */
} s_vpi_value,                  /**< Struct alias for `struct t_vpi_value`. */
    *p_vpi_value;               /**< Pointer alias for `struct t_vpi_value*`. */

/** @brief Callback registration and invocation descriptor (`vpi_register_cb`). */
typedef struct t_cb_data {
  PLI_INT32 reason;                       /**< Callback trigger reason (`cb*`). */
  PLI_INT32 (*cb_rtn)(struct t_cb_data*); /**< User callback function pointer. */
  vpiHandle obj;                          /**< Target VPI object handle (optional). */
  p_vpi_time time;                        /**< Trigger delay/timestamp pointer (optional). */
  p_vpi_value value;                      /**< Value format/payload pointer (optional). */
  PLI_INT32 index;                        /**< Element index (if applicable). */
  PLI_BYTE8* user_data;                   /**< Opaque caller context pointer passed back. */
} s_cb_data,                              /**< Struct alias for `struct t_cb_data`. */
    *p_cb_data;                           /**< Pointer alias for `struct t_cb_data*`. */

/** @brief Simulator identification and command-line metadata (`vpi_get_vlog_info`). */
typedef struct t_vpi_vlog_info {
  PLI_INT32 argc;     /**< Number of command-line arguments in `argv`. */
  PLI_BYTE8** argv;   /**< Array of null-terminated argument strings. */
  PLI_BYTE8* product; /**< Simulator product name (`"svpp"`). */
  PLI_BYTE8* version; /**< Simulator product version string. */
} s_vpi_vlog_info,    /**< Struct alias for `struct t_vpi_vlog_info`. */
    *p_vpi_vlog_info; /**< Pointer alias for `struct t_vpi_vlog_info*`. */

/** @brief Structured diagnostic record populated by `vpi_chk_error()`. */
typedef struct t_vpi_error_info {
  PLI_INT32 state;     /**< Simulator state indicator (`1` when an error occurred). */
  PLI_INT32 level;     /**< Error severity level (`vpiNotice`..`vpiInternal`). */
  PLI_BYTE8* message;  /**< Human-readable error message. */
  PLI_BYTE8* product;  /**< Simulator product name. */
  PLI_BYTE8* code;     /**< Machine-readable diagnostic code string. */
  PLI_BYTE8* file;     /**< Source file path (if available). */
  PLI_INT32 line;      /**< Source line number (if available). */
} s_vpi_error_info,    /**< Struct alias for `struct t_vpi_error_info`. */
    *p_vpi_error_info; /**< Pointer alias for `struct t_vpi_error_info*`. */

/** @brief Source location span descriptor embedded in `s_vpi_assertion_info`. */
typedef struct t_vpi_source_info {
  PLI_BYTE8* fileName;   /**< Source file path string. */
  PLI_INT32 startLine;   /**< Starting 1-based source line number. */
  PLI_INT32 startColumn; /**< Starting 1-based source column number. */
  PLI_INT32 endLine;     /**< Ending 1-based source line number. */
  PLI_INT32 endColumn;   /**< Ending 1-based source column number. */
} s_vpi_source_info,     /**< Struct alias for `struct t_vpi_source_info`. */
    *p_vpi_source_info;  /**< Pointer alias for `struct t_vpi_source_info*`. */

/** @brief Static metadata descriptor populated by `vpi_get_assertion_info()`. */
typedef struct t_vpi_assertion_info {
  PLI_BYTE8* assertname;        /**< Local assertion label or synthesized name. */
  vpiHandle instance;           /**< Enclosing scope/instance handle. */
  PLI_BYTE8* defname;           /**< Enclosing module/interface definition name. */
  vpiHandle clock;              /**< Primary clocking event/signal handle, or `NULL`. */
  PLI_INT32 directive_type;     /**< Directive type (`vpiAssert`, `vpiImmediateAssert`, etc.). */
  s_vpi_source_info sourceinfo; /**< Declaration source file, line, and column span. */
} s_vpi_assertion_info,         /**< Struct alias for `struct t_vpi_assertion_info`. */
    *p_vpi_assertion_info;      /**< Pointer alias for `struct t_vpi_assertion_info*`. */

/** @brief IEEE 1800-2023 Annex N assertion step transition detail descriptor. */
typedef struct t_vpi_assertion_step_info {
  PLI_INT32 matched_expression_count; /**< Number of matched expressions in `matched_exprs`. */
  vpiHandle* matched_exprs;           /**< Array of matched expression handles. */
  PLI_INT32 stateFrom;                /**< Source automaton state identifier. */
  PLI_INT32 stateTo;                  /**< Destination automaton state identifier. */
} s_vpi_assertion_step_info,          /**< Struct alias for `struct t_vpi_assertion_step_info`. */
    *p_vpi_assertion_step_info;       /**< Pointer alias for `struct t_vpi_assertion_step_info*`. */

/** @brief IEEE 1800-2023 Annex N assertion attempt detail passed to assertion callbacks. */
typedef struct t_vpi_attempt_info {
  /** @brief Reason-specific attempt detail union. */
  union {
    vpiHandle failExpr;            /**< Failing expression handle for `cbAssertionFailure`. */
    p_vpi_assertion_step_info step; /**< Step transition detail for step callbacks. */
  } detail;                        /**< Active detail union member. */
  s_vpi_time attemptStartTime;     /**< Simulation time when this attempt began. */
} s_vpi_attempt_info,              /**< Struct alias for `struct t_vpi_attempt_info`. */
    *p_vpi_attempt_info;           /**< Pointer alias for `struct t_vpi_attempt_info*`. */

/**
 * @brief Callback function signature for IEEE 1800-2023 §39.5.2 `vpi_register_assertion_cb()`.
 * @param reason Assertion callback reason (`cbAssertion*`).
 * @param cb_time Simulation timestamp of the callback event.
 * @param assertion Target assertion handle (`NULL` for system-level `cbAssertionSys*` callbacks).
 * @param info Attempt detail record (`NULL` for system-level callbacks).
 * @param user_data Opaque caller context pointer supplied at registration.
 * @return User callback return code (typically `0`).
 */
typedef PLI_INT32(vpi_assertion_callback_func)(PLI_INT32 reason, p_vpi_time cb_time,
                                               vpiHandle assertion, p_vpi_attempt_info info,
                                               PLI_BYTE8* user_data);

/**
 * @brief Obtains a 1-to-1 related handle (e.g. `vpiScope`, `vpiParent`, `vpiLeftRange`) from @p
 * refHandle.
 * @param type Relationship or object type constant.
 * @param refHandle Reference VPI object handle.
 * @return Related `vpiHandle`, or `NULL` if unavailable or IP-protected.
 */
vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle);

/**
 * @brief Indexes into a signal, struct member, unpacked array, or generate scope array by @p indx.
 * @param object Parent VPI object handle.
 * @param indx SystemVerilog user index.
 * @return Element/bit/slice handle, or `NULL` if out of bounds or IP-protected.
 */
vpiHandle vpi_handle_by_index(vpiHandle object, PLI_INT32 indx);

/**
 * @brief Resolves a design object by hierarchical or scope-relative name.
 * @param name Null-terminated hierarchical or local name.
 * @param scope Optional enclosing scope/struct handle (`NULL` for root lookup).
 * @return Matching `vpiHandle`, or `NULL` if not found or IP-protected.
 */
vpiHandle vpi_handle_by_name(const PLI_BYTE8* name, vpiHandle scope);

/**
 * @brief Creates a collection iterator over child objects of kind @p type under @p refHandle.
 * @param type Target object/relation constant (e.g. `vpiModule`, `vpiNet`, `vpiReg`).
 * @param refHandle Parent handle, or `NULL` to iterate top-level modules.
 * @return Iterator `vpiHandle`, or `NULL` if the collection is empty.
 */
vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle);

/**
 * @brief Advances @p iterator and returns the next handle (auto-freeing at end per IEEE 1800
 * §38.34).
 * @param iterator Iterator handle created by `vpi_iterate()`.
 * @return Next object handle, or `NULL` once exhausted.
 */
vpiHandle vpi_scan(vpiHandle iterator);

/**
 * @brief Queries an integer or boolean property on @p object (or global timescale when `object ==
 * NULL`).
 * @param property Property constant (`vpiType`, `vpiSize`, `vpiSigned`, etc.).
 * @param object Target VPI object handle (or `NULL` for timescale properties).
 * @return Integer property value, or `0`/`vpiUndefined` if unsupported or IP-protected.
 */
PLI_INT32 vpi_get(PLI_INT32 property, vpiHandle object);

/**
 * @brief Queries a string property (`vpiName`, `vpiFullName`, `vpiDefName`, `vpiFile`, `vpiType`).
 * @param property String property constant.
 * @param object Target VPI object handle.
 * @return Ephemeral null-terminated string owned by the VPI string ring, or `NULL`.
 */
PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object);

/**
 * @brief Reads the current simulation value of @p expr into @p value_p in `value_p->format`.
 * @param expr Target signal, bit-select, struct member, array word, parameter, or constant handle.
 * @param value_p In/out value container specifying requested format and receiving data.
 */
void vpi_get_value(vpiHandle expr, p_vpi_value value_p);

/**
 * @brief Writes, schedules, forces, or releases a value on @p object.
 * @param object Target signal, bit-select, struct member, or array word handle.
 * @param value_p Source value container (may be `NULL` for `vpiReleaseFlag`).
 * @param time_p Optional delay timestamp for delayed write modes.
 * @param flags Scheduling/force/release flags (`vpiNoDelay`, `vpiForceFlag`, etc.).
 * @return Target handle on success, or `NULL` on error or illegal region.
 */
vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags);

/**
 * @brief Reads live delays or timing-check limits on a modpath, tchk, net, or primitive.
 * @param object Target VPI object handle.
 * @param delay_p In/out delay structure with caller-allocated `da` array.
 */
void vpi_get_delays(vpiHandle object, p_vpi_delay delay_p);

/**
 * @brief Updates live delays or timing-check limits on a modpath, tchk, net, or primitive.
 * @param object Target VPI object handle.
 * @param delay_p Input delay descriptor containing updated delay values.
 */
void vpi_put_delays(vpiHandle object, p_vpi_delay delay_p);

/**
 * @brief Populates @p time_p with the current simulation timestamp.
 * @param object Optional reference object handle (ignored for global time).
 * @param time_p Destination `s_vpi_time` structure.
 */
void vpi_get_time(vpiHandle object, p_vpi_time time_p);

/**
 * @brief Registers a simulation lifecycle, synchronization, delay, or value-change callback.
 * @param cb_data_p Callback specification (`cb_rtn` must be non-null).
 * @return Callback `vpiHandle` usable with `vpi_remove_cb()`, or `NULL` on error.
 */
vpiHandle vpi_register_cb(p_cb_data cb_data_p);

/**
 * @brief Cancels and reclaims a previously registered VPI callback.
 * @param cb_obj Callback handle returned by `vpi_register_cb()` or `vpi_register_assertion_cb()`.
 * @return `1` if removed, `0` if invalid or already inactive.
 */
PLI_INT32 vpi_remove_cb(vpiHandle cb_obj);

/**
 * @brief Registers a per-assertion or global/system IEEE 1800-2023 §39 assertion callback.
 * @param assertion Target assertion handle, or `NULL` for global/system assertion callbacks.
 * @param reason Assertion callback reason (`cbAssertion*`).
 * @param cb_rtn Callback function pointer (must be non-null).
 * @param user_data Opaque caller context pointer passed back on invocation.
 * @return Callback `vpiHandle` removable via `vpi_remove_cb()`, or `NULL` on error.
 */
vpiHandle vpi_register_assertion_cb(vpiHandle assertion, PLI_INT32 reason,
                                    vpi_assertion_callback_func* cb_rtn, PLI_BYTE8* user_data);

/**
 * @brief Populates @p info with static metadata for assertion handle @p assert_handle.
 * @param assert_handle Target assertion VPI handle.
 * @param info Destination `s_vpi_assertion_info` structure.
 * @return `1` on success, `0` if invalid or IP-protected.
 */
PLI_INT32 vpi_get_assertion_info(vpiHandle assert_handle, p_vpi_assertion_info info);

/**
 * @brief Issues a simulator or assertion control operation (`vpiStop`, `vpiFinish`,
 *        `vpiAssertion*`).
 * @param operation Control operation constant.
 * @return `1` on acceptance, `0` if rejected.
 */
PLI_INT32 vpi_control(PLI_INT32 operation, ...);

/**
 * @brief Frees a transient VPI handle (iterator, bit-select, slice, word, or inactive callback).
 * @param object Handle to release.
 * @return `1` on success, `0` if null or no active session.
 */
PLI_INT32 vpi_free_object(vpiHandle object);

/**
 * @brief IEEE 1800-2023 alias for `vpi_free_object()`.
 * @param object Handle to release.
 * @return `1` on success, `0` if null or no active session.
 */
PLI_INT32 vpi_release_handle(vpiHandle object);

/**
 * @brief Populates @p vlog_info_p with simulator product, version, and CLI arguments.
 * @param vlog_info_p Output structure to fill.
 * @return `1` on success, `0` if null or no active session.
 */
PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p);

/**
 * @brief Checks and clears the last recorded VPI error in the active session.
 * @param error_info_p Optional output structure populated with diagnostic details.
 * @return Non-zero error severity level if an error was pending, or `0` if clean.
 */
PLI_INT32 vpi_chk_error(p_vpi_error_info error_info_p);

/**
 * @brief Formats a message into the active VPI session log buffer.
 * @param format Printf-style format string (if `NULL`, returns `0`).
 * @return Number of characters formatted, or `0` if @p format is `NULL`.
 */
PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...);

#ifdef __cplusplus
}
#endif

#endif /* SVPP_VPI_VPI_USER_H */
