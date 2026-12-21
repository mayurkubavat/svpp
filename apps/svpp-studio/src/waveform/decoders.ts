// =============================================================================
// apps/svpp-studio/src/waveform/decoders.ts
// Sandboxed Protocol & Value Decoders (MAS-Safe, Zero Subprocess Forks,
// WASM-Translator Compatible ABI)
// =============================================================================

import type { SignalTraceRow, TraceDecoderId, WaveSegment } from "../types";

/** Decoded display label and optional accent color produced by a waveform value decoder. */
export interface DecodedWaveLabel {
  text: string;
  color?: string;
}

/** Pure function mapping a single {@link WaveSegment} and bit width to a decoded label. */
export type SignalDecoderFn = (seg: WaveSegment, width: number) => DecodedWaveLabel | null;

/** Descriptor registered for a built-in or custom value decoder plugin. */
export interface DecoderDescriptor {
  id: TraceDecoderId;
  label: string;
  shortLabel: string;
  decode: SignalDecoderFn;
}

/** Multi-signal protocol transaction span synthesized from bus handshake signals. */
export interface ProtocolTransaction {
  t_start: number;
  t_end: number;
  label: string;
  status: "ok" | "error" | "pending";
  color: string;
}

function parseUnsignedInt(seg: WaveSegment): number | null {
  if (seg.has_x || seg.has_z) return null;
  if (seg.dec !== null && seg.dec !== undefined && seg.dec !== "") {
    const n = Number.parseInt(seg.dec, 10);
    if (Number.isFinite(n)) return n >>> 0;
  }
  const cleanHex = (seg.hex ?? "").replace(/^(?:0x|\d+'[sS]?[hH])/, "").replace(/_/g, "");
  if (cleanHex && /^[0-9a-fA-F]+$/.test(cleanHex)) {
    const n = Number.parseInt(cleanHex, 16);
    if (Number.isFinite(n)) return n >>> 0;
  }
  return null;
}

const FSM_STATES = ["IDLE", "START", "RUN", "WAIT", "ACK", "DONE", "RETRY", "ERR"];

const AXI_RESP_MAP: Record<number, DecodedWaveLabel> = {
  0: { text: "OKAY", color: "#10b981" },
  1: { text: "EXOKAY", color: "#06b6d4" },
  2: { text: "SLVERR", color: "#f59e0b" },
  3: { text: "DECERR", color: "#ef4444" },
};

const APB_PHASE_MAP: Record<number, DecodedWaveLabel> = {
  0: { text: "IDLE", color: "#64748b" },
  1: { text: "SETUP", color: "#3b82f6" },
  2: { text: "ACCESS", color: "#10b981" },
  3: { text: "WAIT", color: "#f59e0b" },
};

function decodeRv32i(seg: WaveSegment): DecodedWaveLabel | null {
  const insn = parseUnsignedInt(seg);
  if (insn === null) return null;
  if (insn === 0x00000013) return { text: "nop", color: "#64748b" };
  const opcode = insn & 0x7f;
  const rd = (insn >>> 7) & 0x1f;
  const funct3 = (insn >>> 12) & 0x7;
  const rs1 = (insn >>> 15) & 0x1f;
  const rs2 = (insn >>> 20) & 0x1f;
  switch (opcode) {
    case 0x13: {
      const ops = ["addi", "slli", "slti", "sltiu", "xori", "srli", "ori", "andi"];
      return { text: `${ops[funct3] ?? "opi"} x${rd},x${rs1}`, color: "#3b82f6" };
    }
    case 0x33: {
      const ops = ["add", "sll", "slt", "sltu", "xor", "srl", "or", "and"];
      return { text: `${ops[funct3] ?? "op"} x${rd},x${rs1},x${rs2}`, color: "#6366f1" };
    }
    case 0x03:
      return { text: `lw x${rd},(x${rs1})`, color: "#10b981" };
    case 0x23:
      return { text: `sw x${rs2},(x${rs1})`, color: "#f59e0b" };
    case 0x63:
      return { text: `br x${rs1},x${rs2}`, color: "#8b5cf6" };
    case 0x6f:
      return { text: `jal x${rd}`, color: "#ec4899" };
    case 0x37:
      return { text: `lui x${rd}`, color: "#06b6d4" };
    case 0x73:
      return { text: "sys/csr", color: "#ef4444" };
    default:
      return { text: `0x${insn.toString(16).padStart(8, "0")}` };
  }
}

/** Built-in sandbox-safe value decoders selectable in `svWave` context menus. */
export const BUILTIN_DECODERS: readonly DecoderDescriptor[] = [
  {
    id: "none",
    label: "None (Raw Radix)",
    shortLabel: "Raw",
    decode: () => null,
  },
  {
    id: "fsm_enum",
    label: "FSM State Enum",
    shortLabel: "FSM",
    decode: (seg) => {
      const n = parseUnsignedInt(seg);
      if (n === null) return null;
      const name = FSM_STATES[n % FSM_STATES.length];
      return { text: name, color: name === "ERR" ? "#ef4444" : name === "DONE" ? "#10b981" : undefined };
    },
  },
  {
    id: "axi4_resp",
    label: "AXI4 BRESP/RRESP",
    shortLabel: "AXI4",
    decode: (seg) => {
      const n = parseUnsignedInt(seg);
      if (n === null) return null;
      return AXI_RESP_MAP[n & 0x3] ?? null;
    },
  },
  {
    id: "apb_phase",
    label: "APB Bus Phase",
    shortLabel: "APB",
    decode: (seg) => {
      const n = parseUnsignedInt(seg);
      if (n === null) return null;
      return APB_PHASE_MAP[n & 0x3] ?? null;
    },
  },
  {
    id: "riscv_rv32i",
    label: "RISC-V RV32I Disasm",
    shortLabel: "RV32I",
    decode: (seg) => decodeRv32i(seg),
  },
  {
    id: "fixed_q8",
    label: "Fixed-Point Q8.8",
    shortLabel: "Q8.8",
    decode: (seg) => {
      const n = parseUnsignedInt(seg);
      if (n === null) return null;
      return { text: (n / 256).toFixed(2) };
    },
  },
];

const customDecoders = new Map<string, DecoderDescriptor>();

/** Registers a custom in-process value decoder plugin by ID. */
export function registerCustomDecoder(
  id: string,
  label: string,
  decode: SignalDecoderFn,
): void {
  customDecoders.set(id, {
    id: id as TraceDecoderId,
    label,
    shortLabel: label.slice(0, 8),
    decode,
  });
}

/** Decodes a single waveform segment using the requested built-in or custom decoder. */
export function decodeSegmentWithPlugin(
  decoderId: TraceDecoderId | undefined,
  seg: WaveSegment,
  width: number,
): DecodedWaveLabel | null {
  if (!decoderId || decoderId === "none") return null;
  const custom = customDecoders.get(decoderId);
  if (custom) return custom.decode(seg, width);
  const builtin = BUILTIN_DECODERS.find((d) => d.id === decoderId);
  return builtin ? builtin.decode(seg, width) : null;
}

/** Synthesizes multi-signal AXI4 or APB protocol transactions from active waveform rows. */
export function decodeProtocolTransactions(
  rows: readonly SignalTraceRow[],
  protocol: "axi4" | "apb",
): ProtocolTransaction[] {
  const findBySuffix = (re: RegExp) => rows.find((r) => re.test(r.name.toLowerCase()));
  const txns: ProtocolTransaction[] = [];

  if (protocol === "axi4") {
    const validRow = findBySuffix(/(?:aw|ar|w|r)?valid$/);
    const readyRow = findBySuffix(/(?:aw|ar|w|r)?ready$/);
    const addrRow = findBySuffix(/(?:aw|ar)?addr$/);
    const respRow = findBySuffix(/(?:b|r)?resp$/);
    if (!validRow) return [];

    for (const seg of validRow.segments) {
      const isHigh = seg.bit4 === "1" || parseUnsignedInt(seg) === 1;
      if (!isHigh) continue;
      const mid = (seg.t_start + seg.t_end) / 2;
      const readySeg = readyRow?.segments.find((s) => s.t_start <= mid && s.t_end >= mid);
      const handshaked = !readyRow || readySeg?.bit4 === "1" || parseUnsignedInt(readySeg ?? seg) === 1;
      const addrSeg = addrRow?.segments.find((s) => s.t_start <= mid && s.t_end >= mid);
      const respSeg = respRow?.segments.find((s) => s.t_start <= mid && s.t_end >= mid);
      const respVal = respSeg ? parseUnsignedInt(respSeg) : 0;
      const isErr = respVal !== null && respVal >= 2;
      const addrTxt = addrSeg ? `0x${addrSeg.hex}` : "TXN";
      txns.push({
        t_start: seg.t_start,
        t_end: seg.t_end,
        label: handshaked ? `AXI ${addrTxt} [${isErr ? "ERR" : "OKAY"}]` : `AXI ${addrTxt} [STALL]`,
        status: isErr ? "error" : handshaked ? "ok" : "pending",
        color: isErr ? "#ef4444" : handshaked ? "#10b981" : "#f59e0b",
      });
    }
    return txns;
  }

  // APB transaction decoder (`psel && penable`)
  const pselRow = findBySuffix(/psel$/);
  const penableRow = findBySuffix(/penable$/);
  const pwriteRow = findBySuffix(/pwrite$/);
  const paddrRow = findBySuffix(/paddr$/);
  if (!pselRow) return [];

  for (const seg of pselRow.segments) {
    const selHigh = seg.bit4 === "1" || parseUnsignedInt(seg) === 1;
    if (!selHigh) continue;
    const mid = (seg.t_start + seg.t_end) / 2;
    const enSeg = penableRow?.segments.find((s) => s.t_start <= mid && s.t_end >= mid);
    const wrSeg = pwriteRow?.segments.find((s) => s.t_start <= mid && s.t_end >= mid);
    const addrSeg = paddrRow?.segments.find((s) => s.t_start <= mid && s.t_end >= mid);
    const isAccess = !penableRow || enSeg?.bit4 === "1";
    const isWr = wrSeg?.bit4 === "1";
    const addrTxt = addrSeg ? `0x${addrSeg.hex}` : "";
    txns.push({
      t_start: seg.t_start,
      t_end: seg.t_end,
      label: `APB ${isWr ? "WR" : "RD"} ${addrTxt}`.trim(),
      status: isAccess ? "ok" : "pending",
      color: isWr ? "#3b82f6" : "#10b981",
    });
  }
  return txns;
}
