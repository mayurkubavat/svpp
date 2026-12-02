"""End-to-end pyuvm 5.0.0 verification suite for `sv++` (`svpp`).

Exercises:
  - UVM phase progression + objections (`uvm_root`, `uvm_test`, `uvm_env`)
  - `ConfigDB`, `uvm_factory` type overrides, and `cocotb.plusargs`
  - `uvm_sequencer` -> `uvm_driver` handshake + `uvm_monitor` -> `uvm_analysis_port`
    -> `uvm_tlm_analysis_fifo` -> `uvm_scoreboard`
  - IEEE 1800.2 RAL (`uvm_reg_block`, `uvm_reg`, `uvm_reg_field`, `uvm_reg_map`,
    `uvm_reg_adapter`) frontdoor write/read + VPI backdoor & `gen_lane` checks
"""

from __future__ import annotations

import random

import cocotb
from cocotb.clock import Clock
from cocotb.queue import Queue
from cocotb.triggers import NextTimeStep, ReadOnly, RisingEdge
import pyuvm
from pyuvm import (
    ConfigDB,
    uvm_access_e,
    uvm_analysis_port,
    uvm_component,
    uvm_driver,
    uvm_endianness_e,
    uvm_env,
    uvm_factory,
    uvm_monitor,
    uvm_reg,
    uvm_reg_adapter,
    uvm_reg_block,
    uvm_reg_bus_op,
    uvm_reg_field,
    uvm_sequence,
    uvm_sequence_item,
    uvm_sequencer,
    uvm_status_e,
    uvm_test,
    uvm_tlm_analysis_fifo,
)


def alu_model(op: int, a: int, b: int) -> int:
    if op == 0:
        return (a + b) & 0xFFFF
    if op == 1:
        return (a - b) & 0xFF
    if op == 2:
        return (a ^ b) & 0xFF
    return (a * b) & 0xFFFF


# ---------------------------------------------------------------------------
# BFM
# ---------------------------------------------------------------------------


class AluRegBfm:
    def __init__(self, dut) -> None:
        self.dut = dut
        self.cmd_q: Queue[tuple[int, int, int]] = Queue()
        self.res_q: Queue[int] = Queue()
        self._started = False

    async def start(self) -> None:
        if self._started:
            return
        self._started = True
        cocotb.start_soon(Clock(self.dut.clk, 10, unit="ns").start())
        await self.reset()
        cocotb.start_soon(self._monitor_loop())

    async def reset(self) -> None:
        self.dut.rst_n.value = 0
        self.dut.alu_valid.value = 0
        self.dut.alu_op.value = 0
        self.dut.alu_a.value = 0
        self.dut.alu_b.value = 0
        self.dut.reg_en.value = 0
        self.dut.reg_wr.value = 0
        self.dut.reg_addr.value = 0
        self.dut.reg_wdata.value = 0
        for _ in range(3):
            await RisingEdge(self.dut.clk)
        self.dut.rst_n.value = 1
        await RisingEdge(self.dut.clk)

    async def drive_alu(self, op: int, a: int, b: int) -> None:
        self.dut.alu_valid.value = 1
        self.dut.alu_op.value = op
        self.dut.alu_a.value = a
        self.dut.alu_b.value = b
        await RisingEdge(self.dut.clk)
        self.dut.alu_valid.value = 0

    async def reg_access(self, is_write: bool, addr: int, wdata: int = 0) -> int:
        self.dut.reg_en.value = 1
        self.dut.reg_wr.value = 1 if is_write else 0
        self.dut.reg_addr.value = addr
        self.dut.reg_wdata.value = wdata
        await RisingEdge(self.dut.clk)
        self.dut.reg_en.value = 0
        self.dut.reg_wr.value = 0
        await ReadOnly()
        rdata = int(self.dut.reg_rdata.value)
        await NextTimeStep()
        return rdata

    async def _monitor_loop(self) -> None:
        while True:
            await RisingEdge(self.dut.clk)
            # Sample DUT inputs at the active clock edge (what `always_ff` just captured)
            # before the driver schedules next-cycle stimulus in ReadWrite.
            rst_n = int(self.dut.rst_n.value)
            valid = int(self.dut.alu_valid.value)
            op = int(self.dut.alu_op.value)
            a = int(self.dut.alu_a.value)
            b = int(self.dut.alu_b.value)
            await ReadOnly()
            if rst_n == 1:
                if valid == 1:
                    await self.cmd_q.put((op, a, b))
                if int(self.dut.alu_rvalid.value) == 1:
                    await self.res_q.put(int(self.dut.alu_result.value))


# ---------------------------------------------------------------------------
# ALU Agent & Scoreboard
# ---------------------------------------------------------------------------


class AluSeqItem(uvm_sequence_item):
    def __init__(self, name: str = "AluSeqItem", op: int = 0, a: int = 0, b: int = 0) -> None:
        super().__init__(name)
        self.op = op
        self.a = a
        self.b = b

    def randomize(self, rng: random.Random) -> None:
        self.op = rng.randint(0, 3)
        self.a = rng.randint(0, 255)
        self.b = rng.randint(0, 255)


class AluSequence(uvm_sequence):
    def __init__(self, name: str = "AluSequence", num_ops: int = 12) -> None:
        super().__init__(name)
        self.num_ops = num_ops
        self.used_override = False

    async def body(self) -> None:
        rng = random.Random(2026)
        for i in range(self.num_ops):
            item = AluSeqItem(f"item_{i}")
            await self.start_item(item)
            item.randomize(rng)
            await self.finish_item(item)


class AluXorOnlySequence(AluSequence):
    """Factory-override sequence driving deterministic XOR/MUL operations."""

    async def body(self) -> None:
        self.used_override = True
        for i in range(self.num_ops):
            item = AluSeqItem(f"ov_item_{i}", op=(2 if i % 2 == 0 else 3), a=(i * 7) & 0xFF, b=0x5A)
            await self.start_item(item)
            await self.finish_item(item)


class AluDriver(uvm_driver):
    def start_of_simulation_phase(self) -> None:
        self.bfm: AluRegBfm = ConfigDB().get(self, "", "BFM")

    async def run_phase(self) -> None:
        while True:
            item: AluSeqItem = await self.seq_item_port.get_next_item()
            await self.bfm.drive_alu(item.op, item.a, item.b)
            self.seq_item_port.item_done()


class AluMonitor(uvm_monitor):
    def build_phase(self) -> None:
        self.cmd_ap = uvm_analysis_port("cmd_ap", self)
        self.res_ap = uvm_analysis_port("res_ap", self)

    def start_of_simulation_phase(self) -> None:
        self.bfm: AluRegBfm = ConfigDB().get(self, "", "BFM")

    async def run_phase(self) -> None:
        cocotb.start_soon(self._watch_cmds())
        cocotb.start_soon(self._watch_res())

    async def _watch_cmds(self) -> None:
        while True:
            cmd = await self.bfm.cmd_q.get()
            self.cmd_ap.write(cmd)

    async def _watch_res(self) -> None:
        while True:
            res = await self.bfm.res_q.get()
            self.res_ap.write(res)


class AluScoreboard(uvm_component):
    def build_phase(self) -> None:
        self.cmd_fifo = uvm_tlm_analysis_fifo("cmd_fifo", self)
        self.res_fifo = uvm_tlm_analysis_fifo("res_fifo", self)
        self.checked = 0
        self.errors = 0

    def check_phase(self) -> None:
        while self.cmd_fifo.can_get() and self.res_fifo.can_get():
            _, (op, a, b) = self.cmd_fifo.try_get()
            _, got = self.res_fifo.try_get()
            exp = alu_model(op, a, b)
            if got != exp:
                self.errors += 1
                self.logger.error(f"ALU mismatch op={op} a={a} b={b}: got={got:#x} exp={exp:#x}")
            self.checked += 1
        assert self.errors == 0, f"scoreboard detected {self.errors} mismatches"
        assert self.checked > 0, "scoreboard checked 0 transactions"


# ---------------------------------------------------------------------------
# RAL (IEEE 1800.2 uvm_reg_block / uvm_reg_adapter)
# ---------------------------------------------------------------------------


class RegBusItem(uvm_sequence_item):
    def __init__(self, name: str = "RegBusItem") -> None:
        super().__init__(name)
        self.is_write = False
        self.addr = 0
        self.data = 0


class RegBusDriver(uvm_driver):
    def start_of_simulation_phase(self) -> None:
        self.bfm: AluRegBfm = ConfigDB().get(self, "", "BFM")

    async def run_phase(self) -> None:
        while True:
            item: RegBusItem = await self.seq_item_port.get_next_item()
            rdata = await self.bfm.reg_access(item.is_write, item.addr, item.data)
            if not item.is_write:
                item.data = rdata
            self.seq_item_port.item_done()


class RegBusAdapter(uvm_reg_adapter):
    def reg2bus(self, rw: uvm_reg_bus_op) -> uvm_sequence_item:
        item = RegBusItem("reg_bus_item")
        item.is_write = rw.kind == uvm_access_e.UVM_WRITE
        item.addr = int(rw.addr)
        item.data = int(rw.data)
        return item

    def bus2reg(self, bus_item: uvm_sequence_item, rw: uvm_reg_bus_op) -> None:
        assert isinstance(bus_item, RegBusItem)
        rw.kind = uvm_access_e.UVM_WRITE if bus_item.is_write else uvm_access_e.UVM_READ
        rw.addr = bus_item.addr
        rw.data = bus_item.data
        rw.status = uvm_status_e.UVM_IS_OK


class Simple32Reg(uvm_reg):
    def __init__(self, name: str, reset_val: int = 0) -> None:
        super().__init__(name, 32)
        self._reset_val = reset_val
        self.value = uvm_reg_field("value")

    def build(self) -> None:
        self.value.configure(self, 32, 0, "RW", False, self._reset_val, True, False, True)


class AluRegBlock(uvm_reg_block):
    def __init__(self, name: str = "AluRegBlock") -> None:
        super().__init__(name)
        self.default_map = self.create_map("default_map", 0x0, 4, uvm_endianness_e.UVM_LITTLE_ENDIAN)
        self.ctrl = Simple32Reg("ctrl", reset_val=0x1)
        self.ctrl.configure(self)
        self.ctrl.build()
        self.default_map.add_reg(self.ctrl, 0x00, "RW")

        self.scratch = Simple32Reg("scratch", reset_val=0x0)
        self.scratch.configure(self)
        self.scratch.build()
        self.default_map.add_reg(self.scratch, 0x04, "RW")
        self.lock_model()


# ---------------------------------------------------------------------------
# UVM Env & Tests
# ---------------------------------------------------------------------------


class AluRegEnv(uvm_env):
    def build_phase(self) -> None:
        self.alu_seqr = uvm_sequencer("alu_seqr", self)
        self.alu_drv = AluDriver("alu_drv", self)
        self.alu_mon = AluMonitor("alu_mon", self)
        self.scb = AluScoreboard("scb", self)
        self.reg_seqr = uvm_sequencer("reg_seqr", self)
        self.reg_drv = RegBusDriver("reg_drv", self)
        self.reg_adapter = RegBusAdapter("reg_adapter")
        self.reg_block = AluRegBlock("reg_block")

    def connect_phase(self) -> None:
        self.alu_drv.seq_item_port.connect(self.alu_seqr.seq_item_export)
        self.alu_mon.cmd_ap.connect(self.scb.cmd_fifo.analysis_export)
        self.alu_mon.res_ap.connect(self.scb.res_fifo.analysis_export)
        self.reg_drv.seq_item_port.connect(self.reg_seqr.seq_item_export)
        self.reg_block.default_map.set_sequencer(self.reg_seqr, self.reg_adapter)


@pyuvm.test()
class AluRegFullTest(uvm_test):
    def build_phase(self) -> None:
        self.bfm = AluRegBfm(cocotb.top)
        ConfigDB().set(None, "*", "BFM", self.bfm)
        self.env = AluRegEnv("env", self)

    async def run_phase(self) -> None:
        self.raise_objection()
        await self.bfm.start()

        # 1. RAL frontdoor write + read + VPI backdoor verification
        status = await self.env.reg_block.scratch.write(0xCAFE_BABE)
        assert status == uvm_status_e.UVM_IS_OK
        status, rval = await self.env.reg_block.scratch.read()
        assert status == uvm_status_e.UVM_IS_OK
        assert rval == 0xCAFE_BABE, f"RAL scratch read mismatch: {rval:#x}"
        assert int(cocotb.top.scratch_reg.value) == 0xCAFE_BABE

        status, ctrl_val = await self.env.reg_block.ctrl.read()
        assert status == uvm_status_e.UVM_IS_OK
        assert ctrl_val == 0x1, f"RAL ctrl reset mismatch: {ctrl_val:#x}"

        # 2. ALU randomized sequence driven via plusarg count
        num_ops = int(cocotb.plusargs.get("PYUVM_OPS", "16"))
        seq = AluSequence.create("alu_seq")
        seq.num_ops = num_ops
        await seq.start(self.env.alu_seqr)
        for _ in range(3):
            await RisingEdge(cocotb.top.clk)

        # 3. Verify generate-scope lane counters sum to total ALU ops
        even_ops = int(cocotb.top.gen_lane[0].op_cnt.value)
        odd_ops = int(cocotb.top.gen_lane[1].op_cnt.value)
        assert even_ops + odd_ops == num_ops, f"gen_lane sum {even_ops}+{odd_ops} != {num_ops}"

        self.logger.info(
            f"PYUVM_E2E_BASE_PASSED ops={num_ops} even={even_ops} odd={odd_ops} ral=0x{rval:x}"
        )
        self.drop_objection()


@pyuvm.test()
class AluRegFactoryOverrideTest(uvm_test):
    def build_phase(self) -> None:
        uvm_factory().set_type_override_by_type(AluSequence, AluXorOnlySequence)
        self.bfm = AluRegBfm(cocotb.top)
        ConfigDB().set(None, "*", "BFM", self.bfm)
        self.env = AluRegEnv("env", self)

    async def run_phase(self) -> None:
        self.raise_objection()
        await self.bfm.start()

        seq = AluSequence.create("alu_seq")
        assert isinstance(seq, AluXorOnlySequence), f"factory override failed: {type(seq)}"
        seq.num_ops = 8
        await seq.start(self.env.alu_seqr)
        for _ in range(3):
            await RisingEdge(cocotb.top.clk)

        assert seq.used_override
        assert int(cocotb.top.gen_lane[0].op_cnt.value) == 4
        assert int(cocotb.top.gen_lane[1].op_cnt.value) == 4
        self.logger.info("PYUVM_E2E_FACTORY_PASSED ops=8 even=4 odd=4")
        self.drop_objection()
