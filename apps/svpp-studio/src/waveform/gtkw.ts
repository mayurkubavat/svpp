// =============================================================================
// apps/svpp-studio/src/waveform/gtkw.ts
// Bidirectional `.gtkw` Waveform Layout & Canonical `.svpp-session` Interchange
// =============================================================================

import type {
  LayoutPreset,
  Radix,
  SvppSessionFile,
  ThemeMode,
  TraceColorPreset,
  TraceDisplayMode,
  TraceGroup,
  TraceSignalConfig,
  UiViewport,
  WaveMarker,
} from "../types";

// Standard `.gtkw` trace flag bitmask constants.
const GTKW_FLAG_HEX = 0x22;
const GTKW_FLAG_DEC = 0x24;
const GTKW_FLAG_SIGNED = 0x28;
const GTKW_FLAG_BIN = 0x40;
const GTKW_FLAG_OCT = 0x200;
const GTKW_FLAG_ASCII = 0x100000;
const GTKW_FLAG_ANALOG_STEP = 0x8000;
const GTKW_FLAG_ANALOG_INTERP = 0x8001;
const GTKW_FLAG_GROUP_OPEN = 0x800200;
const GTKW_FLAG_GROUP_CLOSED = 0xc00200;
const GTKW_FLAG_GROUP_END = 0x1000200;

const COLOR_TO_GTKW: Record<TraceColorPreset, number> = {
  default: 0,
  rose: 1,
  amber: 2,
  emerald: 3,
  cyan: 4,
  indigo: 5,
  violet: 6,
};

const GTKW_TO_COLOR: Record<number, TraceColorPreset> = {
  1: "rose",
  2: "amber",
  3: "emerald",
  4: "cyan",
  5: "indigo",
  6: "violet",
  7: "emerald",
};

/** Normalizes a WCP color name into a built-in {@link TraceColorPreset}. */
export function normalizeWcpColor(raw: string): TraceColorPreset {
  const c = raw.trim().toLowerCase();
  switch (c) {
    case "green":
    case "emerald":
      return "emerald";
    case "blue":
    case "cyan":
    case "teal":
      return "cyan";
    case "indigo":
    case "navy":
      return "indigo";
    case "amber":
    case "yellow":
    case "orange":
    case "gold":
      return "amber";
    case "red":
    case "rose":
    case "crimson":
    case "pink":
      return "rose";
    case "violet":
    case "purple":
    case "magenta":
      return "violet";
    default:
      return "default";
  }
}

/** Decoded signals, groups, per-signal configs, markers, and viewport parsed from a `.gtkw` file. */
export interface ParsedGtkwLayout {
  signals: string[];
  groups: TraceGroup[];
  signalConfigs: Record<string, TraceSignalConfig>;
  markers: WaveMarker[];
  viewport?: UiViewport;
  radix?: Radix;
}

/** Input payload serialized into a `.gtkw` layout file by {@link serializeGtkw}. */
export interface GtkwSerializeInput {
  signals: string[];
  groups: TraceGroup[];
  signalConfigs: Record<string, TraceSignalConfig>;
  markers: WaveMarker[];
  viewport?: UiViewport;
  radix?: Radix;
  dumpfile?: string | null;
}

function decodeGtkwFlags(flags: number): { radix?: Radix; displayMode?: TraceDisplayMode } {
  let radix: Radix | undefined;
  let displayMode: TraceDisplayMode | undefined;
  if ((flags & GTKW_FLAG_ASCII) === GTKW_FLAG_ASCII) {
    radix = "ascii";
  } else if ((flags & GTKW_FLAG_OCT) === GTKW_FLAG_OCT) {
    radix = "oct";
  } else if ((flags & GTKW_FLAG_BIN) === GTKW_FLAG_BIN) {
    radix = "bin";
  } else if ((flags & 0x28) === GTKW_FLAG_SIGNED) {
    radix = "signed";
  } else if ((flags & 0x24) === GTKW_FLAG_DEC) {
    radix = "dec";
  } else if ((flags & 0x22) === GTKW_FLAG_HEX) {
    radix = "hex";
  }
  if ((flags & GTKW_FLAG_ANALOG_INTERP) === GTKW_FLAG_ANALOG_INTERP) {
    displayMode = "analog_linear";
  } else if ((flags & GTKW_FLAG_ANALOG_STEP) === GTKW_FLAG_ANALOG_STEP) {
    displayMode = "analog";
  }
  return { radix, displayMode };
}

function encodeGtkwFlags(cfg?: TraceSignalConfig, fallbackRadix?: Radix): number {
  const radix = cfg?.radix ?? fallbackRadix ?? "hex";
  let flags = GTKW_FLAG_HEX;
  switch (radix) {
    case "dec":
      flags = GTKW_FLAG_DEC;
      break;
    case "signed":
      flags = GTKW_FLAG_SIGNED;
      break;
    case "bin":
      flags = GTKW_FLAG_BIN;
      break;
    case "oct":
      flags = GTKW_FLAG_OCT;
      break;
    case "ascii":
      flags = GTKW_FLAG_ASCII;
      break;
    default:
      flags = GTKW_FLAG_HEX;
      break;
  }
  if (cfg?.displayMode === "analog_linear") {
    flags |= GTKW_FLAG_ANALOG_INTERP;
  } else if (cfg?.displayMode === "analog") {
    flags |= GTKW_FLAG_ANALOG_STEP;
  }
  return flags;
}

function stripGtkwBusRange(rawPath: string): string {
  // `.gtkw` files append `[msb:lsb]` to vector signals; strip trailing range suffix.
  return rawPath.replace(/\[\d+:\d+\]$/, "").trim();
}

/** Parses a `.gtkw` layout file into SV++ signals, groups, display configs, markers, and viewport. */
export function parseGtkw(text: string): ParsedGtkwLayout {
  const lines = text.split(/\r?\n/);
  const signals: string[] = [];
  const seenSignals = new Set<string>();
  const groups: TraceGroup[] = [];
  const signalConfigs: Record<string, TraceSignalConfig> = {};
  const markerTimes = new Map<string, number>();
  const markerNames = new Map<string, string>();

  let currentFlags = GTKW_FLAG_HEX;
  let pendingColor: TraceColorPreset | undefined;
  let activeGroupId: string | null = null;
  let groupSeq = 0;
  let timeStart = 0;
  let cursorPrimary: number | null = null;
  let cursorSecondary: number | null = null;
  let pendingGroupFlags = 0;

  for (const rawLine of lines) {
    const line = rawLine.trim();
    if (!line || line.startsWith("[*]") || line.startsWith("[dumpfile") || line.startsWith("[savefile") || line.startsWith("[size]") || line.startsWith("[pos]") || line.startsWith("[treeopen]") || line.startsWith("[sst_") || line.startsWith("[signals_width]")) {
      continue;
    }

    if (line.startsWith("[timestart]")) {
      const val = Number.parseInt(line.slice("[timestart]".length).trim(), 10);
      if (Number.isFinite(val) && val >= 0) {
        timeStart = val;
      }
      continue;
    }

    if (line.startsWith("[color]")) {
      const idx = Number.parseInt(line.slice("[color]".length).trim(), 10);
      pendingColor = GTKW_TO_COLOR[idx] ?? "default";
      continue;
    }

    if (line.startsWith("[markername]")) {
      const rest = line.slice("[markername]".length).trim();
      const sp = rest.indexOf(" ");
      if (sp > 0) {
        const key = rest.slice(0, sp).trim().toUpperCase();
        const label = rest.slice(sp + 1).trim();
        if (key && label) markerNames.set(key, label);
      }
      continue;
    }

    if (line.startsWith("*")) {
      // `*zoom primary_marker mA mB ...`
      const parts = line
        .slice(1)
        .trim()
        .split(/\s+/)
        .map((p) => Number.parseFloat(p));
      if (parts.length >= 2 && Number.isFinite(parts[1]) && parts[1] >= 0) {
        cursorPrimary = Math.round(parts[1]);
      }
      if (parts.length >= 3 && Number.isFinite(parts[2]) && parts[2] >= 0) {
        cursorSecondary = Math.round(parts[2]);
      }
      for (let idx = 2; idx < parts.length && idx < 28; idx++) {
        const t = parts[idx];
        if (Number.isFinite(t) && t >= 0) {
          const letter = String.fromCharCode(65 + (idx - 2));
          markerTimes.set(letter, Math.round(t));
        }
      }
      continue;
    }

    if (line.startsWith("@")) {
      const parsed = Number.parseInt(line.slice(1).trim(), 16);
      if (Number.isFinite(parsed)) {
        if ((parsed & GTKW_FLAG_GROUP_END) === GTKW_FLAG_GROUP_END) {
          activeGroupId = null;
          pendingGroupFlags = 0;
        } else if (
          (parsed & GTKW_FLAG_GROUP_CLOSED) === GTKW_FLAG_GROUP_CLOSED ||
          (parsed & GTKW_FLAG_GROUP_OPEN) === GTKW_FLAG_GROUP_OPEN
        ) {
          pendingGroupFlags = parsed;
        } else {
          currentFlags = parsed;
          pendingGroupFlags = 0;
        }
      }
      continue;
    }

    if (line.startsWith("-")) {
      const label = line.slice(1).trim();
      if (!label || label.toLowerCase() === "grp_end") {
        activeGroupId = null;
        pendingGroupFlags = 0;
        continue;
      }
      if (pendingGroupFlags !== 0 || label.length > 0) {
        groupSeq += 1;
        const id = `gtkw-grp-${groupSeq}`;
        const collapsed = (pendingGroupFlags & GTKW_FLAG_GROUP_CLOSED) === GTKW_FLAG_GROUP_CLOSED;
        groups.push({ id, name: label, collapsed });
        activeGroupId = id;
        pendingGroupFlags = 0;
      }
      continue;
    }

    if (line.startsWith("[")) {
      continue;
    }

    const sigPath = stripGtkwBusRange(line);
    if (!sigPath) continue;
    if (!seenSignals.has(sigPath)) {
      seenSignals.add(sigPath);
      signals.push(sigPath);
    }
    const decoded = decodeGtkwFlags(currentFlags);
    const cfg: TraceSignalConfig = {};
    if (decoded.radix) cfg.radix = decoded.radix;
    if (decoded.displayMode) cfg.displayMode = decoded.displayMode;
    if (pendingColor && pendingColor !== "default") cfg.color = pendingColor;
    if (activeGroupId) cfg.groupId = activeGroupId;
    if (Object.keys(cfg).length > 0) {
      signalConfigs[sigPath] = cfg;
    }
    pendingColor = undefined;
  }

  const markers: WaveMarker[] = [];
  for (const [key, t] of markerTimes.entries()) {
    markers.push({
      id: `gtkw-m-${key}`,
      label: markerNames.get(key) ?? `M_${key}`,
      time: t,
      color: "amber",
    });
  }

  const viewport: UiViewport | undefined =
    cursorPrimary !== null || timeStart > 0
      ? {
          t_start: timeStart,
          t_end: Math.max(timeStart + 40, (cursorPrimary ?? timeStart) + 40),
          cursor_primary: cursorPrimary,
          cursor_secondary: cursorSecondary,
        }
      : undefined;

  return {
    signals,
    groups,
    signalConfigs,
    markers,
    viewport,
  };
}

/** Serializes watched signals, groups, display configs, markers, and viewport to `.gtkw` text. */
export function serializeGtkw(input: GtkwSerializeInput): string {
  const out: string[] = [];
  out.push("[*] SV++ svWave Layout Export (.gtkw)");
  if (input.dumpfile) {
    out.push(`[dumpfile] "${input.dumpfile}"`);
  }
  const tStart = Math.max(0, Math.round(input.viewport?.t_start ?? 0));
  out.push(`[timestart] ${tStart}`);

  const c1 = input.viewport?.cursor_primary ?? -1;
  const markerSlots = Array.from({ length: 26 }, (_, idx) => {
    const m = input.markers[idx];
    return m ? Math.round(m.time) : -1;
  });
  out.push(`*0.0 ${c1} ${markerSlots.join(" ")}`);
  input.markers.slice(0, 26).forEach((m, idx) => {
    const letter = String.fromCharCode(65 + idx);
    out.push(`[markername] ${letter} ${m.label}`);
  });

  const emitted = new Set<string>();
  const emitSignal = (sig: string) => {
    const cfg = input.signalConfigs[sig];
    const flags = encodeGtkwFlags(cfg, input.radix);
    out.push(`@${flags.toString(16)}`);
    if (cfg?.color && cfg.color !== "default") {
      const colorCode = COLOR_TO_GTKW[cfg.color] ?? 0;
      if (colorCode > 0) {
        out.push(`[color] ${colorCode}`);
      }
    }
    out.push(sig);
    emitted.add(sig);
  };

  for (const grp of input.groups) {
    const members = input.signals.filter((s) => input.signalConfigs[s]?.groupId === grp.id);
    if (members.length === 0) continue;
    const grpFlag = grp.collapsed ? GTKW_FLAG_GROUP_CLOSED : GTKW_FLAG_GROUP_OPEN;
    out.push(`@${grpFlag.toString(16)}`);
    out.push(`-${grp.name}`);
    for (const sig of members) {
      emitSignal(sig);
    }
    out.push(`@${GTKW_FLAG_GROUP_END.toString(16)}`);
    out.push("-grp_end");
  }

  for (const sig of input.signals) {
    if (!emitted.has(sig)) {
      emitSignal(sig);
    }
  }

  return `${out.join("\n")}\n`;
}

/** Recursively sorts object keys for deterministic JSON serialization. */
export function canonicalizeJson(value: unknown): unknown {
  if (Array.isArray(value)) {
    return value.map(canonicalizeJson);
  }
  if (value !== null && typeof value === "object") {
    const sorted: Record<string, unknown> = {};
    for (const key of Object.keys(value as Record<string, unknown>).sort()) {
      const v = (value as Record<string, unknown>)[key];
      if (v !== undefined) {
        sorted[key] = canonicalizeJson(v);
      }
    }
    return sorted;
  }
  return value;
}

/** Serializes a {@link SvppSessionFile} to deterministic, pretty-printed JSON. */
export function serializeSvppSession(session: SvppSessionFile): string {
  return `${JSON.stringify(canonicalizeJson(session), null, 2)}\n`;
}

/** Parses and validates a `.svpp-session` JSON string into a {@link SvppSessionFile}. */
export function parseSvppSession(text: string): SvppSessionFile {
  const parsed = JSON.parse(text) as Partial<SvppSessionFile>;
  if (parsed.schema !== "svpp.session/1" || !Array.isArray(parsed.signals)) {
    throw new Error("Invalid .svpp-session file (expected schema svpp.session/1)");
  }
  return {
    schema: "svpp.session/1",
    version: 1,
    source_path: typeof parsed.source_path === "string" ? parsed.source_path : null,
    demo_key: typeof parsed.demo_key === "string" ? parsed.demo_key : null,
    signals: parsed.signals.map(String),
    groups: Array.isArray(parsed.groups) ? parsed.groups : [],
    signalConfigs: parsed.signalConfigs && typeof parsed.signalConfigs === "object" ? parsed.signalConfigs : {},
    expandedBuses: Array.isArray(parsed.expandedBuses) ? parsed.expandedBuses.map(String) : [],
    markers: Array.isArray(parsed.markers) ? parsed.markers : [],
    radix: parsed.radix as Radix | undefined,
    viewport: parsed.viewport,
    theme: parsed.theme as ThemeMode | undefined,
    layoutPreset: parsed.layoutPreset as LayoutPreset | undefined,
    showSvaOverlay: typeof parsed.showSvaOverlay === "boolean" ? parsed.showSvaOverlay : true,
    showUpfOverlay: typeof parsed.showUpfOverlay === "boolean" ? parsed.showUpfOverlay : true,
  };
}
