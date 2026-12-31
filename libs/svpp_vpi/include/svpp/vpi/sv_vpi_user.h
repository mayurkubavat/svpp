/* =============================================================================
 * svpp/vpi/sv_vpi_user.h — IEEE 1800-2023 Annex M SystemVerilog VPI Header
 * ============================================================================= */

/**
 * @file sv_vpi_user.h
 * @brief IEEE 1800-2023 Annex M SystemVerilog VPI object, typespec, relation,
 *        property, and callback constants extending `vpi_user.h`.
 */

#ifndef SVPP_VPI_SV_VPI_USER_H
#define SVPP_VPI_SV_VPI_USER_H

#include "vpi_user.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SystemVerilog design unit, scope, and reference object types (IEEE 1800-2023 Annex M) */
#define vpiPackage 600         /**< SystemVerilog package object type. */
#ifndef vpiInterface
#define vpiInterface 601       /**< SystemVerilog interface instance object type. */
#endif
#define vpiProgram 602         /**< SystemVerilog program instance object type. */
#define vpiInterfaceArray 603  /**< Array of interface instances object type. */
#define vpiProgramArray 604    /**< Array of program instances object type. */
#define vpiTypespec 605        /**< Generic type specification object type. */
#define vpiModport 606         /**< Interface modport declaration object type. */
#define vpiInterfaceTfDecl 607 /**< Interface task/function declaration object type. */
#define vpiRefObj 608          /**< Reference object (`ref` formal/port) type. */
#define vpiTypeParameter 609   /**< Type parameter object type. */

/* SystemVerilog variable object types (IEEE 1800-2023 Annex M) */
#define vpiVarBit vpiRegBit /**< Single bit-select of a variable (`vpiRegBit`). */
#define vpiLongIntVar 610   /**< 64-bit signed `longint` variable object type. */
#define vpiShortIntVar 611  /**< 16-bit signed `shortint` variable object type. */
#define vpiIntVar 612       /**< 32-bit signed `int` variable object type. */
#define vpiShortRealVar 613 /**< 32-bit `shortreal` variable object type. */
#define vpiByteVar 614      /**< 8-bit signed `byte` variable object type. */
#define vpiClassVar 615     /**< Class handle variable object type. */
#ifndef vpiStringVar
#define vpiStringVar 616    /**< SystemVerilog `string` variable object type. */
#endif
#ifndef vpiEnumVar
#define vpiEnumVar 617      /**< SystemVerilog `enum` variable object type. */
#endif
#ifndef vpiStructVar
#define vpiStructVar 618    /**< SystemVerilog `struct` variable object type. */
#endif
#define vpiUnionVar 619     /**< SystemVerilog `union` variable object type. */
#define vpiBitVar 620       /**< 2-state `bit` variable object type. */
#define vpiLogicVar vpiReg  /**< 4-state `logic` variable object type (`vpiReg`). */
#ifndef vpiArrayVar
#define vpiArrayVar vpiRegArray /**< Unpacked array variable object type (`vpiRegArray`). */
#endif
#define vpiClassObj 621     /**< Dynamic class instance object type. */
#define vpiChandleVar 622   /**< DPI `chandle` variable object type. */
#ifndef vpiPackedArrayVar
#define vpiPackedArrayVar 623 /**< Packed array variable object type. */
#endif
#define vpiVirtualInterfaceVar 728 /**< Virtual interface variable object type. */

/* SystemVerilog net object types (IEEE 1800-2023 Annex M) */
#define vpiNettypeDecl 523       /**< User-defined `nettype` declaration object type. */
#define vpiUnionNet 525          /**< SystemVerilog `union` net object type. */
#define vpiShortRealNet 526      /**< `shortreal` net object type. */
#define vpiRealNet 527           /**< `real` net object type. */
#define vpiByteNet 528           /**< `byte` net object type. */
#define vpiShortIntNet 529       /**< `shortint` net object type. */
#define vpiIntNet 530            /**< `int` net object type. */
#define vpiLongIntNet 531        /**< `longint` net object type. */
#define vpiBitNet 532            /**< `bit` net object type. */
#define vpiInterconnectNet 533   /**< Typeless `interconnect` net object type. */
#define vpiInterconnectArray 534 /**< Array of `interconnect` nets object type. */
#ifndef vpiArrayNet
#define vpiArrayNet vpiNetArray  /**< Unpacked array net object type (`vpiNetArray`). */
#endif
#ifndef vpiEnumNet
#define vpiEnumNet 680           /**< SystemVerilog `enum` net object type. */
#endif
#define vpiIntegerNet 681        /**< `integer` net object type. */
#define vpiLogicNet vpiNet       /**< `logic` net object type (`vpiNet`). */
#define vpiTimeNet 682           /**< `time` net object type. */
#ifndef vpiStructNet
#define vpiStructNet 683         /**< SystemVerilog `struct` net object type. */
#endif
#ifndef vpiPackedArrayNet
#define vpiPackedArrayNet 693    /**< Packed array net object type. */
#endif

/* SystemVerilog typespec object types (IEEE 1800-2023 Annex M) */
#define vpiLongIntTypespec 625     /**< `longint` typespec object type. */
#define vpiShortRealTypespec 626   /**< `shortreal` typespec object type. */
#define vpiByteTypespec 627        /**< `byte` typespec object type. */
#define vpiShortIntTypespec 628    /**< `shortint` typespec object type. */
#define vpiIntTypespec 629         /**< `int` typespec object type. */
#define vpiClassTypespec 630       /**< Class typespec object type. */
#define vpiStringTypespec 631      /**< `string` typespec object type. */
#define vpiChandleTypespec 632     /**< `chandle` typespec object type. */
#define vpiEnumTypespec 633        /**< Enumeration typespec object type. */
#define vpiEnumConst 634           /**< Enumeration constant object type. */
#define vpiIntegerTypespec 635     /**< `integer` typespec object type. */
#define vpiTimeTypespec 636        /**< `time` typespec object type. */
#define vpiRealTypespec 637        /**< `real` typespec object type. */
#define vpiStructTypespec 638      /**< Struct typespec object type. */
#define vpiUnionTypespec 639       /**< Union typespec object type. */
#define vpiBitTypespec 640         /**< `bit` typespec object type. */
#define vpiLogicTypespec 641       /**< `logic` typespec object type. */
#define vpiArrayTypespec 642       /**< Unpacked array typespec object type. */
#define vpiVoidTypespec 643        /**< `void` typespec object type. */
#define vpiTypespecMember 644      /**< Struct/union typespec member object type. */
#define vpiPackedArrayTypespec 692 /**< Packed array typespec object type. */
#define vpiSequenceTypespec 696    /**< SVA `sequence` typespec object type. */
#define vpiPropertyTypespec 697    /**< SVA `property` typespec object type. */
#define vpiEventTypespec 698       /**< `event` typespec object type. */
#define vpiInterfaceTypespec 906   /**< Interface typespec object type. */

/* Clocking, class, constraint, statement, and assertion object types (IEEE 1800-2023 Annex M) */
#define vpiDistItem 645               /**< Constraint `dist` weight item object type. */
#define vpiAliasStmt 646              /**< Net `alias` statement object type. */
#define vpiThread 647                 /**< Simulation thread object type. */
#define vpiMethodFuncCall 648         /**< Class/built-in method function call object type. */
#define vpiMethodTaskCall 649         /**< Class/built-in method task call object type. */
#define vpiClockingBlock 650          /**< Clocking block object type. */
#define vpiClockingIODecl 651         /**< Clocking block signal I/O declaration object type. */
#define vpiClassDefn 652              /**< Class definition object type. */
#define vpiConstraint 653             /**< Randomization constraint block object type. */
#define vpiConstraintOrdering 654     /**< Constraint `solve ... before` ordering object type. */
#define vpiPropertyDecl 655           /**< Concurrent SVA `property` declaration object type. */
#define vpiPropertySpec 656           /**< Concurrent SVA property specification object type. */
#define vpiPropertyExpr 657           /**< Concurrent SVA property expression object type. */
#define vpiMulticlockSequenceExpr 658 /**< Multi-clock SVA sequence expression object type. */
#define vpiClockedSeq 659             /**< Clocked SVA sequence expression object type. */
#define vpiPropertyInst 660           /**< Concurrent SVA property instance object type. */
#define vpiSequenceDecl 661           /**< Concurrent SVA `sequence` declaration object type. */
#define vpiCaseProperty 662           /**< SVA `case` property expression object type. */
#define vpiSequenceInst 664           /**< Concurrent SVA sequence instance object type. */
#ifndef vpiImmediateAssert
#define vpiImmediateAssert 665        /**< Immediate or deferred `assert` object type. */
#endif
#define vpiReturn 666                 /**< Function return variable object type. */
#define vpiAnyPattern 667             /**< Generic assignment pattern object type. */
#define vpiTaggedPattern 668          /**< Tagged union assignment pattern object type. */
#define vpiStructPattern 669          /**< Struct assignment pattern object type. */
#define vpiDoWhile 670                /**< `do ... while` loop statement object type. */
#define vpiOrderedWait 671            /**< `wait_order` statement object type. */
#define vpiWaitFork 672               /**< `wait fork` statement object type. */
#define vpiDisableFork 673            /**< `disable fork` statement object type. */
#define vpiExpectStmt 674             /**< Procedural `expect` statement object type. */
#define vpiForeachStmt 675            /**< `foreach` loop statement object type. */
#define vpiFinal 676                  /**< `final` procedure object type. */
#define vpiExtends 677                /**< Class inheritance `extends` clause object type. */
#define vpiDistribution 678           /**< Constraint `dist` expression object type. */
#define vpiSeqFormalDecl 679          /**< Sequence formal argument declaration object type. */
#define vpiBreak 684                  /**< `break` jump statement object type. */
#define vpiContinue 685               /**< `continue` jump statement object type. */
#ifndef vpiAssert
#define vpiAssert 686                 /**< Concurrent `assert property` object type. */
#endif
#ifndef vpiAssume
#define vpiAssume 687                 /**< Concurrent `assume property` object type. */
#endif
#ifndef vpiCover
#define vpiCover 688                  /**< Concurrent `cover property` object type. */
#endif
#ifndef vpiDisableCondition
#define vpiDisableCondition 689       /**< Assertion `disable iff` condition relation. */
#endif
#ifndef vpiClockingEvent
#define vpiClockingEvent 690          /**< Assertion clocking event relation. */
#endif
#define vpiReturnStmt 691             /**< `return` statement object type. */
#ifndef vpiImmediateAssume
#define vpiImmediateAssume 694        /**< Immediate or deferred `assume` object type. */
#endif
#ifndef vpiImmediateCover
#define vpiImmediateCover 695         /**< Immediate or deferred `cover` object type. */
#endif
#define vpiPropFormalDecl 699         /**< Property formal argument declaration object type. */
#ifndef vpiRestrict
#define vpiRestrict 901               /**< Concurrent `restrict property` object type. */
#endif
#define vpiClockedProp 902            /**< Clocked SVA property expression object type. */
#define vpiLetDecl 903                /**< SVA `let` declaration object type. */
#define vpiLetExpr 904                /**< SVA `let` expression object type. */
#define vpiCasePropertyItem 905       /**< SVA `case` property item object type. */

/* SystemVerilog 1-to-1 and 1-to-many relation methods (IEEE 1800-2023 Annex M) */
#define vpiActual 700            /**< Actual object referenced by a `ref`/alias handle. */
#define vpiTypedefAlias 701      /**< Underlying aliased typespec relation handle type. */
#define vpiIndexTypespec 702     /**< Associative array index typespec relation handle type. */
#define vpiBaseTypespec 703      /**< Base typespec relation handle type. */
#define vpiElemTypespec 704      /**< Array element typespec relation handle type. */
#define vpiNetTypedefAlias 705   /**< Underlying nettype alias relation handle type. */
#define vpiInputSkew 706         /**< Clocking input skew expression relation handle type. */
#define vpiOutputSkew 707        /**< Clocking output skew expression relation handle type. */
#define vpiGlobalClocking 708    /**< Global clocking block relation handle type. */
#define vpiDefaultClocking 709   /**< Default clocking block relation handle type. */
#define vpiDefaultDisableIff 710 /**< Default `disable iff` expression relation handle type. */
#define vpiOrigin 713            /**< Origin object relation handle type. */
#define vpiPrefix 714            /**< Hierarchical prefix relation handle type. */
#define vpiWith 715              /**< Constraint/randomization `with` clause relation. */
#define vpiProperty 718          /**< Underlying property expression relation handle type. */
#define vpiTypedef 725           /**< Scope typedef iteration relation handle type. */
#define vpiImport 726            /**< Package import iteration relation handle type. */
#define vpiDerivedClasses 727    /**< Derived class iteration relation handle type. */
#define vpiMethods 730           /**< Class method iteration relation handle type. */
#define vpiSolveBefore 731       /**< `solve ... before` left-hand variable relation. */
#define vpiSolveAfter 732        /**< `solve ... before` right-hand variable relation. */
#define vpiConcurrentAssertion 740 /**< Concurrent assertion iteration relation handle type. */
#define vpiConcurrentAssertions vpiConcurrentAssertion /**< Plural alias for concurrent assertions. */
#define vpiMatchItem 741         /**< Sequence match-item iteration relation handle type. */
#ifndef vpiMember
#define vpiMember 742            /**< Struct/union member iteration relation handle type. */
#endif
#define vpiElement 743           /**< Array/collection element iteration relation handle type. */
#ifndef vpiAssertion
#define vpiAssertion 744         /**< Assertion iteration relation handle type. */
#endif
#ifndef vpiInstance
#define vpiInstance 745          /**< Generic instance iteration relation handle type. */
#endif

/* SystemVerilog generic object properties (IEEE 1800-2023 Annex M) */
#define vpiTop 600               /**< Boolean property: `1` for top-level design unit. */
#define vpiUnit 602              /**< Boolean property: `1` for compilation unit (`$unit`). */
#define vpiJoinType 603          /**< `fork` join kind integer property. */
#define vpiJoin 0                /**< `fork ... join` kind value. */
#define vpiJoinNone 1            /**< `fork ... join_none` kind value. */
#define vpiJoinAny 2             /**< `fork ... join_any` kind value. */
#define vpiAccessType 604        /**< Task/function access qualifier integer property. */
#define vpiForkJoinAcc 1         /**< `forkjoin` interface task access value. */
#define vpiExternAcc 2           /**< `extern` method/prototype access value. */
#define vpiDPIExportAcc 3        /**< DPI `export` task/function access value. */
#define vpiDPIImportAcc 4        /**< DPI `import` task/function access value. */
#define vpiArrayType 606         /**< Unpacked array category integer property. */
#define vpiStaticArray 1         /**< Fixed-size unpacked array category value. */
#define vpiDynamicArray 2        /**< Dynamic unpacked array category value. */
#define vpiAssocArray 3          /**< Associative unpacked array category value. */
#define vpiQueueArray 4          /**< Queue unpacked array category value. */
#define vpiArrayMember 607       /**< Boolean property: `1` if object is an array member. */
#define vpiIsRandomized 608      /**< Boolean property: `1` when randomization is enabled. */
#define vpiLocalVarDecls 609     /**< Boolean property: `1` when local var decls exist. */
#define vpiRandType 610          /**< Randomization qualifier integer property. */
#define vpiNotRand 1             /**< Non-random class property value. */
#define vpiRand 2                /**< `rand` class property value. */
#define vpiRandC 3               /**< `randc` class property value. */
#define vpiPortType 611          /**< Interface/modport port kind integer property. */
#define vpiInterfacePort 1       /**< Interface port kind value. */
#define vpiModportPort 2         /**< Modport port kind value. */
#define vpiConstantVariable 612  /**< Boolean property: `1` for `const` variables. */
#define vpiStructUnionMember 615 /**< Boolean property: `1` for struct/union members. */
#define vpiVisibility 620        /**< Class member visibility integer property. */
#define vpiPublicVis 1           /**< Public class member visibility value. */
#define vpiProtectedVis 2        /**< Protected class member visibility value. */
#define vpiLocalVis 3            /**< Local class member visibility value. */
#ifndef vpiPacked
#define vpiPacked 630            /**< Boolean property: `1` for packed layout. */
#endif
#define vpiTagged 632            /**< Boolean property: `1` for `tagged` union. */
#define vpiRef 6                 /**< `ref` argument direction value (`vpiDirection`). */
#define vpiVirtual 635           /**< Boolean property: `1` for `virtual` classes/methods/ifs. */
#define vpiHasActual 636         /**< Boolean property: `1` when `ref` has an actual. */
#define vpiIsConstraintEnabled 638 /**< Boolean property: `1` when constraint is enabled. */
#define vpiSoft 639              /**< Boolean property: `1` for `soft` constraints. */
#define vpiMethod 645            /**< Boolean property: `1` for class methods. */
#define vpiIsClockInferred 649   /**< Boolean property: `1` when assertion clock is inferred. */
#ifndef vpiIsDeferred
#define vpiIsDeferred 657        /**< Boolean property: `1` for deferred immediate assertions. */
#endif
#define vpiDPIPure 665           /**< Boolean property: `1` for `pure` DPI imports. */
#define vpiDPIContext 666        /**< Boolean property: `1` for `context` DPI imports. */
#define vpiDPICStr 667           /**< DPI specification string property (`vpiDPI` / `vpiDPIC`). */
#define vpiDPI 1                 /**< Legacy `"DPI"` specification value. */
#define vpiDPIC 2                /**< Standard `"DPI-C"` specification value. */
#define vpiDPICIdentifier 668    /**< External C identifier string property for DPI. */
#define vpiIsModPort 669         /**< Boolean property: `1` for modport handles. */
#ifndef vpiIsFinal
#define vpiIsFinal 670           /**< Boolean property: `1` for `final` deferred assertions. */
#endif

/* SystemVerilog dynamic/thread callback reasons (IEEE 1800-2023 Annex M) */
#define cbStartOfThread 600 /**< Thread creation/start callback reason. */
#define cbEndOfThread 601   /**< Thread termination callback reason. */
#define cbEnterThread 602   /**< Thread entry/resumption callback reason. */
#define cbStartOfFrame 603  /**< Automatic stack frame entry callback reason. */
#define cbEndOfFrame 604    /**< Automatic stack frame exit callback reason. */
#define cbSizeChange 605    /**< Dynamic array or queue size change callback reason. */
#define cbCreateObj 700     /**< Dynamic class object creation callback reason. */
#define cbReclaimObj 701    /**< Dynamic object reclamation callback reason. */
#define cbEndOfObject 702   /**< Dynamic object lifetime end callback reason. */

#ifdef __cplusplus
}
#endif

#endif /* SVPP_VPI_SV_VPI_USER_H */
