//! IEEE 1800-2023 Annex K / Annex M VPI integer constants.

// Object types
/// `vpiConstant`
pub const VPI_CONSTANT: i32 = 7;
/// `vpiIntegerVar`
pub const VPI_INTEGER_VAR: i32 = 25;
/// `vpiIterator`
pub const VPI_ITERATOR: i32 = 27;
/// `vpiMemory`
pub const VPI_MEMORY: i32 = 29;
/// `vpiMemoryWord`
pub const VPI_MEMORY_WORD: i32 = 30;
/// `vpiModule`
pub const VPI_MODULE: i32 = 32;
/// `vpiNet`
pub const VPI_NET: i32 = 36;
/// `vpiNetBit`
pub const VPI_NET_BIT: i32 = 37;
/// `vpiParameter`
pub const VPI_PARAMETER: i32 = 41;
/// `vpiPort`
pub const VPI_PORT: i32 = 44;
/// `vpiPortBit`
pub const VPI_PORT_BIT: i32 = 45;
/// `vpiRealVar`
pub const VPI_REAL_VAR: i32 = 47;
/// `vpiReg` / `vpiLogicVar`
pub const VPI_REG: i32 = 48;
/// `vpiRegBit` / `vpiVarBit`
pub const VPI_REG_BIT: i32 = 49;
/// `vpiCallback`
pub const VPI_CALLBACK: i32 = 107;
/// `vpiNetArray`
pub const VPI_NET_ARRAY: i32 = 114;
/// `vpiRange`
pub const VPI_RANGE: i32 = 115;
/// `vpiRegArray` / `vpiArrayVar`
pub const VPI_REG_ARRAY: i32 = 116;
/// `vpiPackage`
pub const VPI_PACKAGE: i32 = 600;
/// `vpiInterface`
pub const VPI_INTERFACE: i32 = 601;
/// `vpiIntVar`
pub const VPI_INT_VAR: i32 = 612;
/// `vpiStringVar`
pub const VPI_STRING_VAR: i32 = 616;
/// `vpiBitVar`
pub const VPI_BIT_VAR: i32 = 620;

// Relationships (1-to-1 and 1-to-many)
/// `vpiLeftRange`
pub const VPI_LEFT_RANGE: i32 = 79;
/// `vpiParent`
pub const VPI_PARENT: i32 = 81;
/// `vpiRightRange`
pub const VPI_RIGHT_RANGE: i32 = 83;
/// `vpiScope`
pub const VPI_SCOPE: i32 = 84;
/// `vpiBit`
pub const VPI_BIT: i32 = 90;
/// `vpiInternalScope`
pub const VPI_INTERNAL_SCOPE: i32 = 92;
/// `vpiVariables`
pub const VPI_VARIABLES: i32 = 100;
/// `vpiPorts`
pub const VPI_PORTS: i32 = 125;
/// `vpiInstance`
pub const VPI_INSTANCE: i32 = 745;

// Properties
/// `vpiUndefined`
pub const VPI_UNDEFINED: i32 = -1;
/// `vpiType`
pub const VPI_TYPE: i32 = 1;
/// `vpiName`
pub const VPI_NAME: i32 = 2;
/// `vpiFullName`
pub const VPI_FULL_NAME: i32 = 3;
/// `vpiSize`
pub const VPI_SIZE: i32 = 4;
/// `vpiFile`
pub const VPI_FILE: i32 = 5;
/// `vpiLineNo`
pub const VPI_LINE_NO: i32 = 6;
/// `vpiTopModule`
pub const VPI_TOP_MODULE: i32 = 7;
/// `vpiDefName`
pub const VPI_DEF_NAME: i32 = 9;
/// `vpiTimeUnit`
pub const VPI_TIME_UNIT: i32 = 11;
/// `vpiTimePrecision`
pub const VPI_TIME_PRECISION: i32 = 12;
/// `vpiDefFile`
pub const VPI_DEF_FILE: i32 = 15;
/// `vpiDefLineNo`
pub const VPI_DEF_LINE_NO: i32 = 16;
/// `vpiScalar`
pub const VPI_SCALAR: i32 = 17;
/// `vpiVector`
pub const VPI_VECTOR: i32 = 18;
/// `vpiDirection`
pub const VPI_DIRECTION: i32 = 20;
/// `vpiInput`
pub const VPI_INPUT: i32 = 1;
/// `vpiOutput`
pub const VPI_OUTPUT: i32 = 2;
/// `vpiInout`
pub const VPI_INOUT: i32 = 3;
/// `vpiNoDirection`
pub const VPI_NO_DIRECTION: i32 = 5;
/// `vpiArray`
pub const VPI_ARRAY: i32 = 28;
/// `vpiConstType`
pub const VPI_CONST_TYPE: i32 = 40;
/// `vpiIntConst`
pub const VPI_INT_CONST: i32 = 7;
/// `vpiSigned`
pub const VPI_SIGNED: i32 = 65;
/// `vpiIsMemory`
pub const VPI_IS_MEMORY: i32 = 73;

// Control operations
/// `vpiStop`
pub const VPI_STOP: i32 = 66;
/// `vpiFinish`
pub const VPI_FINISH: i32 = 67;
/// `vpiReset`
pub const VPI_RESET: i32 = 68;

// Time types
/// `vpiScaledRealTime`
pub const VPI_SCALED_REAL_TIME: i32 = 1;
/// `vpiSimTime`
pub const VPI_SIM_TIME: i32 = 2;
/// `vpiSuppressTime`
pub const VPI_SUPPRESS_TIME: i32 = 3;

// Value formats
/// `vpiBinStrVal`
pub const VPI_BIN_STR_VAL: i32 = 1;
/// `vpiOctStrVal`
pub const VPI_OCT_STR_VAL: i32 = 2;
/// `vpiDecStrVal`
pub const VPI_DEC_STR_VAL: i32 = 3;
/// `vpiHexStrVal`
pub const VPI_HEX_STR_VAL: i32 = 4;
/// `vpiScalarVal`
pub const VPI_SCALAR_VAL: i32 = 5;
/// `vpiIntVal`
pub const VPI_INT_VAL: i32 = 6;
/// `vpiRealVal`
pub const VPI_REAL_VAL: i32 = 7;
/// `vpiStringVal`
pub const VPI_STRING_VAL: i32 = 8;
/// `vpiVectorVal`
pub const VPI_VECTOR_VAL: i32 = 9;
/// `vpiObjTypeVal`
pub const VPI_OBJ_TYPE_VAL: i32 = 12;
/// `vpiSuppressVal`
pub const VPI_SUPPRESS_VAL: i32 = 13;

// Put value flags
/// `vpiNoDelay`
pub const VPI_NO_DELAY: i32 = 1;
/// `vpiInertialDelay`
pub const VPI_INERTIAL_DELAY: i32 = 2;
/// `vpiTransportDelay`
pub const VPI_TRANSPORT_DELAY: i32 = 3;
/// `vpiPureTransportDelay`
pub const VPI_PURE_TRANSPORT_DELAY: i32 = 4;
/// `vpiForceFlag`
pub const VPI_FORCE_FLAG: i32 = 5;
/// `vpiReleaseFlag`
pub const VPI_RELEASE_FLAG: i32 = 6;
/// `vpiCancelEvent`
pub const VPI_CANCEL_EVENT: i32 = 7;
/// `vpiReturnEvent`
pub const VPI_RETURN_EVENT: i32 = 0x1000;

// Scalars
/// `vpi0`
pub const VPI_0: i32 = 0;
/// `vpi1`
pub const VPI_1: i32 = 1;
/// `vpiZ`
pub const VPI_Z: i32 = 2;
/// `vpiX`
pub const VPI_X: i32 = 3;

// Error levels & states
/// `vpiPLI`
pub const VPI_PLI: i32 = 2;
/// `vpiRun`
pub const VPI_RUN: i32 = 3;
/// `vpiError`
pub const VPI_ERROR: i32 = 3;

// Callback reasons
/// `cbValueChange`
pub const CB_VALUE_CHANGE: i32 = 1;
/// `cbAtStartOfSimTime`
pub const CB_AT_START_OF_SIM_TIME: i32 = 5;
/// `cbReadWriteSynch`
pub const CB_READ_WRITE_SYNCH: i32 = 6;
/// `cbReadOnlySynch`
pub const CB_READ_ONLY_SYNCH: i32 = 7;
/// `cbNextSimTime`
pub const CB_NEXT_SIM_TIME: i32 = 8;
/// `cbAfterDelay`
pub const CB_AFTER_DELAY: i32 = 9;
/// `cbStartOfSimulation`
pub const CB_START_OF_SIMULATION: i32 = 11;
/// `cbEndOfSimulation`
pub const CB_END_OF_SIMULATION: i32 = 12;

/// Human-readable VPI type name for `vpi_get_str(vpiType, h)`.
#[must_use]
pub const fn vpi_type_name(vpi_type: i32) -> &'static str {
    match vpi_type {
        VPI_MODULE => "vpiModule",
        VPI_NET => "vpiNet",
        VPI_NET_BIT => "vpiNetBit",
        VPI_REG => "vpiReg",
        VPI_REG_BIT => "vpiRegBit",
        VPI_BIT_VAR => "vpiBitVar",
        VPI_INTEGER_VAR => "vpiIntegerVar",
        VPI_INT_VAR => "vpiIntVar",
        VPI_REAL_VAR => "vpiRealVar",
        VPI_STRING_VAR => "vpiStringVar",
        VPI_PORT => "vpiPort",
        VPI_PORT_BIT => "vpiPortBit",
        VPI_REG_ARRAY => "vpiRegArray",
        VPI_MEMORY => "vpiMemory",
        VPI_MEMORY_WORD => "vpiMemoryWord",
        VPI_RANGE => "vpiRange",
        VPI_CONSTANT => "vpiConstant",
        VPI_ITERATOR => "vpiIterator",
        VPI_CALLBACK => "vpiCallback",
        _ => "vpiUnknown",
    }
}
