"""Standard `cocotb.runner.Runner` adapter for the `sv++` (`svpp`) simulator.

Follows the industry-standard simulator-as-host / VPI-as-plugin pattern:
Python owns environment setup (`COCOTB_TEST_MODULES`, `LIBPYTHON_LOC`, `GPI_USERS`,
`results.xml` validation) and invokes `sv++ --vpi <libcocotbvpi>` directly.

Compatible with both `cocotb 2.x` (`cocotb_tools.runner`) and `cocotb 1.9.x`
(`cocotb.runner`, e.g. for legacy `pyuvm 3.x` testbenches).

Usage:
    from svpp_runner import Svpp  # or get_svpp_runner()

    runner = Svpp()
    runner.build(sources=["dut.sv"], hdl_toplevel="dut", waves=True)
    runner.test(hdl_toplevel="dut", test_module="test_dut", plusargs=["+UVM_TESTNAME=smoke"])
"""

from __future__ import annotations

import os
import shutil
from collections.abc import Mapping, Sequence
from pathlib import Path
from typing import Any, ClassVar

try:
    import cocotb_tools.config as _cocotb_config
    from cocotb_tools.runner import Runner, _Command  # type: ignore[attr-defined]

    _IS_COCOTB_1X = False
except ImportError:
    import cocotb.config as _cocotb_config  # type: ignore[no-redef]
    from cocotb.runner import Runner  # type: ignore[no-redef]

    _Command = list[str]  # type: ignore[misc]
    _IS_COCOTB_1X = True


def _resolve_vpi_lib() -> str:
    override = os.environ.get("SVPP_VPI_LIB", "")
    if override and os.path.exists(override):
        return override
    for sim in ("dsim", "modelsim", "icarus"):
        try:
            p = str(_cocotb_config.lib_name_path("vpi", sim))
            if os.path.exists(p):
                return p
        except Exception:
            pass
    raise RuntimeError(
        "Unable to locate a cocotb VPI shared library (tried SVPP_VPI_LIB, dsim, modelsim, icarus)."
    )


class Svpp(Runner):
    """`cocotb` Runner implementation for `sv++` (`svpp`)."""

    supported_gpi_interfaces: ClassVar[dict[str, list[str]]] = {"verilog": ["vpi"]}

    def __init__(self, executable: str | os.PathLike[str] | None = None) -> None:
        self._explicit_bin = str(executable) if executable is not None else os.environ.get("SVPP_BIN")
        self._compiled_sources: list[str] = []
        self._compiled_flags: list[str] = []
        super().__init__()

    def _simulator_in_path(self) -> None:
        if self._explicit_bin:
            if not os.path.exists(self._explicit_bin):
                raise SystemExit(f"ERROR: svpp executable not found at {self._explicit_bin}!")
            self.executable = self._explicit_bin
            return
        found = shutil.which("svpp") or shutil.which("sv++")
        if found is None:
            raise SystemExit("ERROR: svpp / sv++ executable not found in PATH (or set SVPP_BIN)!")
        self.executable = found

    def _get_include_options(self, includes: Sequence[Any]) -> _Command:
        return [f"+incdir+{inc}" for inc in includes]

    def _get_define_options(self, defines: Mapping[str, object]) -> _Command:
        opts: list[str] = []
        for name, val in defines.items():
            if val is None or val == "":
                opts.append(f"+define+{name}")
            else:
                opts.append(f"+define+{name}={val}")
        return opts

    def _get_parameter_options(self, parameters: Mapping[str, object]) -> _Command:
        opts: list[str] = []
        for name, val in parameters.items():
            opts.extend(["-G", f"{name}={val}"])
        return opts

    def _build_command(self) -> list[_Command]:
        # Capture sources and compile flags for single-step compile+run in `_test_command`,
        # and run `svpp check` during `build()` to catch RTL syntax/elaboration errors early.
        raw_sources = list(getattr(self, "_sources", [])) + list(
            getattr(self, "_verilog_sources", [])
        )
        self._compiled_sources = [
            str(s.value) if hasattr(s, "value") else str(s) for s in raw_sources
        ]
        flags: list[str] = []
        if self.hdl_toplevel:
            flags.extend(["--top", self.hdl_toplevel])
        flags.extend(self._get_include_options(self.includes))
        flags.extend(self._get_define_options(self.defines))
        flags.extend(self._get_parameter_options(self.parameters))
        if self.timescale:
            flags.extend(["-timescale", f"{self.timescale[0]}/{self.timescale[1]}"])
        flags.extend(str(a) for a in self.build_args)
        self._compiled_flags = flags

        if not self._compiled_sources:
            return []
        return [[self.executable, "check", *self._compiled_flags, *self._compiled_sources]]

    def _test_command(self) -> list[_Command]:
        if getattr(self, "pre_cmd", None) is not None:
            raise RuntimeError("pre_cmd is not supported by svpp.")

        vpi_lib = _resolve_vpi_lib()
        cmd: list[str] = [self.executable, "--vpi", vpi_lib]
        if self.sim_hdl_toplevel and "--top" not in self._compiled_flags:
            cmd.extend(["--top", self.sim_hdl_toplevel])
        cmd.extend(self._compiled_flags)

        if self.timescale and "-timescale" not in self._compiled_flags:
            cmd.extend(["-timescale", f"{self.timescale[0]}/{self.timescale[1]}"])

        if self.waves or self.gui:
            waves_file = Path(self.build_dir) / f"{self.sim_hdl_toplevel or 'dut'}.fst"
            cmd.extend(["--fst", str(waves_file)])

        cmd.extend(str(a) for a in self.test_args)
        cmd.extend(str(p) for p in self.plusargs)
        cmd.extend(self._compiled_sources)
        return [cmd]


def get_svpp_runner(executable: str | os.PathLike[str] | None = None) -> Svpp:
    """Factory returning a configured :class:`Svpp` cocotb runner."""
    return Svpp(executable=executable)
