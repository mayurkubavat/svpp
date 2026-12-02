import cocotb
from cocotb.triggers import Timer


@cocotb.test()
async def test_expected_failure(dut):
    await Timer(5, unit="ns")
    assert False, "intentional cocotb failure for CI exit-code verification"
