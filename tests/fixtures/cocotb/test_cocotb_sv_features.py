import cocotb
from cocotb.clock import Clock
from cocotb.triggers import NextTimeStep, ReadOnly, RisingEdge, Timer, ValueChange


@cocotb.test()
async def test_sv_features_and_plusargs(dut):
    """Verifies bit-select edges, 2D arrays, real/string vars, gen scopes, and plusargs."""
    cocotb.start_soon(Clock(dut.clk, 10, unit="ns").start())

    dut.rst_n.value = 0
    dut.din.value = 0x10
    dut.r_sig.value = 2.71828
    dut.str_sig.value = b"svpp_ok"
    dut.arr2d[1][0].value = 0x5A
    await Timer(15, unit="ns")
    dut.rst_n.value = 1
    await RisingEdge(dut.clk)
    await ReadOnly()

    assert int(dut.dout.value) == 0x11
    assert abs(dut.r_sig.value - 2.71828) < 1e-9
    assert dut.str_sig.value == b"svpp_ok"
    assert int(dut.arr2d[1][0].value) == 0x5A
    assert int(dut.gen_lane[0].lane_reg.value) == 0x10
    assert int(dut.gen_lane[1].lane_reg.value) == 0x11
    assert cocotb.plusargs.get("UVM_TESTNAME") == "sv_feat_test"

    await NextTimeStep()

    # Bit-select edge filtering: toggling bit 1 must not fire a RisingEdge on bit 0.
    bit0_hits = []

    async def watch_bit0():
        await RisingEdge(dut.din[0])
        bit0_hits.append(int(dut.din.value))

    t_bit = cocotb.start_soon(watch_bit0())
    dut.din.value = 0x12
    await Timer(5, unit="ns")
    assert bit0_hits == []
    dut.din.value = 0x13
    await t_bit
    assert bit0_hits == [0x13]

    # 2D array element value-change trigger.
    arr_hits = []

    async def watch_arr():
        await ValueChange(dut.arr2d[1][0])
        arr_hits.append(int(dut.arr2d[1][0].value))

    t_arr = cocotb.start_soon(watch_arr())
    dut.arr2d[1][0].value = 0xA5
    await t_arr
    assert arr_hits == [0xA5]

    dut._log.info("SVPP cocotb SV features PASSED")
