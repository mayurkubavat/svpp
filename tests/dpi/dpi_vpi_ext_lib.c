/* =============================================================================
 * tests/dpi/dpi_vpi_ext_lib.c — DPI-C & Annex M VPI Extension Test Fixture
 * ============================================================================= */

#include <stdint.h>
#include <stdio.h>

#include "svpp/dpi/svdpi.h"
#include "sv_vpi_user.h"

int c_check_sv_vpi_macros(void) {
  int ok = 1;
  /* Exact IEEE 1800-2023 Annex M object types */
  ok &= (vpiPackage == 600);
  ok &= (vpiInterface == 601);
  ok &= (vpiProgram == 602);
  ok &= (vpiInterfaceArray == 603);
  ok &= (vpiProgramArray == 604);
  ok &= (vpiTypespec == 605);
  ok &= (vpiModport == 606);
  ok &= (vpiInterfaceTfDecl == 607);
  ok &= (vpiRefObj == 608);
  ok &= (vpiTypeParameter == 609);
  /* Variables & nets */
  ok &= (vpiVarBit == vpiRegBit);
  ok &= (vpiLongIntVar == 610);
  ok &= (vpiShortIntVar == 611);
  ok &= (vpiIntVar == 612);
  ok &= (vpiShortRealVar == 613);
  ok &= (vpiByteVar == 614);
  ok &= (vpiClassVar == 615);
  ok &= (vpiStringVar == 616);
  ok &= (vpiEnumVar == 617);
  ok &= (vpiStructVar == 618);
  ok &= (vpiUnionVar == 619);
  ok &= (vpiBitVar == 620);
  ok &= (vpiLogicVar == vpiReg);
  ok &= (vpiArrayVar == vpiRegArray);
  ok &= (vpiClassObj == 621);
  ok &= (vpiChandleVar == 622);
  ok &= (vpiPackedArrayVar == 623);
  ok &= (vpiVirtualInterfaceVar == 728);
  ok &= (vpiArrayNet == vpiNetArray);
  ok &= (vpiUnionNet == 525);
  ok &= (vpiStructNet == 683);
  ok &= (vpiPackedArrayNet == 693);
  /* Typespecs */
  ok &= (vpiLongIntTypespec == 625);
  ok &= (vpiShortRealTypespec == 626);
  ok &= (vpiByteTypespec == 627);
  ok &= (vpiShortIntTypespec == 628);
  ok &= (vpiIntTypespec == 629);
  ok &= (vpiClassTypespec == 630);
  ok &= (vpiStringTypespec == 631);
  ok &= (vpiChandleTypespec == 632);
  ok &= (vpiEnumTypespec == 633);
  ok &= (vpiEnumConst == 634);
  ok &= (vpiIntegerTypespec == 635);
  ok &= (vpiTimeTypespec == 636);
  ok &= (vpiRealTypespec == 637);
  ok &= (vpiStructTypespec == 638);
  ok &= (vpiUnionTypespec == 639);
  ok &= (vpiBitTypespec == 640);
  ok &= (vpiLogicTypespec == 641);
  ok &= (vpiArrayTypespec == 642);
  ok &= (vpiVoidTypespec == 643);
  ok &= (vpiTypespecMember == 644);
  ok &= (vpiPackedArrayTypespec == 692);
  ok &= (vpiSequenceTypespec == 696);
  ok &= (vpiPropertyTypespec == 697);
  ok &= (vpiEventTypespec == 698);
  ok &= (vpiInterfaceTypespec == 906);
  /* Clocking, classes, constraints, assertions */
  ok &= (vpiClockingBlock == 650);
  ok &= (vpiClockingIODecl == 651);
  ok &= (vpiClassDefn == 652);
  ok &= (vpiConstraint == 653);
  ok &= (vpiConstraintOrdering == 654);
  ok &= (vpiPropertyDecl == 655);
  ok &= (vpiPropertySpec == 656);
  ok &= (vpiPropertyExpr == 657);
  ok &= (vpiMulticlockSequenceExpr == 658);
  ok &= (vpiClockedSeq == 659);
  ok &= (vpiPropertyInst == 660);
  ok &= (vpiSequenceDecl == 661);
  ok &= (vpiCaseProperty == 662);
  ok &= (vpiSequenceInst == 664);
  ok &= (vpiImmediateAssert == 665);
  ok &= (vpiReturn == 666);
  ok &= (vpiAssert == 686);
  ok &= (vpiAssume == 687);
  ok &= (vpiCover == 688);
  ok &= (vpiReturnStmt == 691);
  ok &= (vpiImmediateAssume == 694);
  ok &= (vpiImmediateCover == 695);
  ok &= (vpiRestrict == 901);
  ok &= (vpiClockedProp == 902);
  ok &= (vpiCasePropertyItem == 905);
  /* Relations & properties */
  ok &= (vpiActual == 700);
  ok &= (vpiTypedefAlias == 701);
  ok &= (vpiIndexTypespec == 702);
  ok &= (vpiBaseTypespec == 703);
  ok &= (vpiElemTypespec == 704);
  ok &= (vpiImport == 726);
  ok &= (vpiMember == 742);
  ok &= (vpiAssertion == 744);
  ok &= (vpiInstance == 745);
  ok &= (vpiUnit == 602);
  ok &= (vpiAccessType == 604);
  ok &= (vpiForkJoinAcc == 1 && vpiExternAcc == 2 && vpiDPIExportAcc == 3 && vpiDPIImportAcc == 4);
  ok &= (vpiArrayMember == 607);
  ok &= (vpiIsRandomized == 608);
  ok &= (vpiConstantVariable == 612);
  ok &= (vpiVisibility == 620);
  ok &= (vpiPublicVis == 1 && vpiProtectedVis == 2 && vpiLocalVis == 3);
  ok &= (vpiVirtual == 635);
  /* Callbacks */
  ok &= (cbStartOfThread == 600 && cbSizeChange == 605);
  ok &= (cbCreateObj == 700 && cbReclaimObj == 701 && cbEndOfObject == 702);
  return ok;
}

void c_fill_fixed1d(int out_arr[4]) {
  out_arr[0] = 11;
  out_arr[1] = 22;
  out_arr[2] = 33;
  out_arr[3] = 44;
}

void c_fill_fixed2d(int out_mat[2][3]) {
  out_mat[0][0] = 101;
  out_mat[0][1] = 102;
  out_mat[0][2] = 103;
  out_mat[1][0] = 201;
  out_mat[1][1] = 202;
  out_mat[1][2] = 203;
}

void c_scale_fixed1d(int io_arr[4], int mult) {
  for (int i = 0; i < 4; ++i) {
    io_arr[i] *= mult;
  }
}

void c_fill_fixed4s(svLogicVecVal out_arr[3]) {
  /* [0] = 8'b1010_0101 (0xA5, known) */
  out_arr[0].aval = 0xA5u;
  out_arr[0].bval = 0x00u;
  /* [1] = 8'b11xx_00zz -> bits 7:6=11(a=1,b=0), 5:4=xx(a=1,b=1), 3:2=00(a=0,b=0), 1:0=zz(a=0,b=1) */
  out_arr[1].aval = 0xF0u;
  out_arr[1].bval = 0x33u;
  /* [2] = 8'b0011_1100 (0x3C, known) */
  out_arr[2].aval = 0x3Cu;
  out_arr[2].bval = 0x00u;
}

int c_sum_open1d(const svOpenArrayHandle h) {
  const int lo = svLow(h, 1);
  const int hi = svHigh(h, 1);
  int sum = 0;
  for (int i = lo; i <= hi; ++i) {
    const int* p = (const int*)svGetArrElemPtr1(h, i);
    if (p != NULL) {
      sum += *p;
    }
  }
  return sum;
}

int c_xor_packed32(const svBitVecVal* a, const svLogicVecVal* b) {
  return (int)(a[0] ^ b[0].aval);
}

int c_vpi_probe_and_bump(const char* sig_path, int delta) {
  vpiHandle h = vpi_handle_by_name(sig_path, NULL);
  if (h == NULL) {
    return -100;
  }
  const PLI_INT32 kind = vpi_get(vpiType, h);
  const PLI_INT32 width = vpi_get(vpiSize, h);
  if (kind != vpiLogicVar || width != 32) {
    return -200;
  }
  s_vpi_value val;
  val.format = vpiIntVal;
  vpi_get_value(h, &val);
  val.value.integer += delta;
  if (vpi_put_value(h, &val, NULL, vpiNoDelay) == NULL) {
    return -300;
  }
  vpi_printf("VPI_FROM_SV_LIB %s=%d\n", sig_path, (int)val.value.integer);
  return (int)val.value.integer;
}
