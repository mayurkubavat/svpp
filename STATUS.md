# STATUS — svrun

> Private GitHub repository (`https://github.com/mayurkubavat/svrun`; local clone `~/Silicon/git/svrun`, symlinked at `~/Silicon/active/svrun`). Update before ending a session.

## Current Milestone

`v0.1.0` clean-room foundational release built directly on `svlang = "0.6.2"` (`crates.io` publish intentionally deferred for now):
- Strict acyclic module DAG (`error` -> `value` -> `ir` -> `partition` / `frontend` / `trace` / `backend` -> `scheduler` -> `debug` -> `session`).
- Flat planar `(val_words, xz_words)` `u32` `StateBuffer` and 128-byte cache-line aligned `PartitionWriteLog` (Apple Silicon M5 Max UMA + P-core ready).
- Configurable `ExecutionConfig` (`CpuScalar`, optional `--features parallel` `CpuParallel` via `rayon`, and `Gpu` backend seam).
- `DebugSession` step/probe interface + `TraceSink` (`VcdSink`, `MemoryTraceSink`) for future `apps/svrun-studio` GUI and MCP integration.

## Next Milestones

- `v0.2.0`: Multi-module `inout`/tri-state resolution, functions/tasks, packed structs/unpacked arrays, `$readmemh`/`$readmemb`, FST waveforms.
- `v0.3.0`: Dynamic SV / HVL (`class`, dynamic arrays/queues, `fork..join`, events/semaphores/mailboxes, interfaces, clocking blocks).
- `v0.4.0`: Constrained randomization, covergroups/code coverage, concurrent SVA (via `svlang::SvaBinder`).
- `v0.5.0`: DPI-C, VPI + cocotb runner, gate-level UDPs/SDF, IEEE 1801 UPF, and `gpu-wgpu` / macOS `gpu-metal` dataflow offload.
