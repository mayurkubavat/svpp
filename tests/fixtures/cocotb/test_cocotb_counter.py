import cocotb
from cocotb.clock import Clock
from cocotb.triggers import RisingEdge, Timer


@cocotb.test()
async def test_clock_and_rising_edge(dut):
    """Drives a real SV counter via cocotb Clock + RisingEdge + Timer triggers."""
    cocotb.start_soon(Clock(dut.clk, 10, unit="ns").start())

    dut.rst_n.value = 0
    dut.en.value = 0
    await Timer(15, unit="ns")
    assert int(dut.count.value) == 0, f"expected 0 in reset, got {dut.count.value}"

    dut.rst_n.value = 1
    dut.en.value = 1
    for expected in range(1, 6):
        await RisingEdge(dut.clk)
        await Timer(1, unit="ns")
        got = int(dut.count.value)
        assert got == expected, f"cycle {expected}: expected {expected}, got {got}"

    dut.en.value = 0
    await RisingEdge(dut.clk)
    await Timer(1, unit="ns")
    assert int(dut.count.value) == 5, f"expected hold at 5, got {dut.count.value}"
    dut._log.info("SVL cocotb Clock+RisingEdge PASSED (count=5)")
