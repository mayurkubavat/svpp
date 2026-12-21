// Strict SV++ waveform Drag-and-Drop MIME parsing & typing-target guards.

/** MIME type carrying a single dragged SV++ signal path payload. */
export const DND_SIGNAL_MIME = "application/x-svpp-signal";
/** MIME type carrying a JSON array of dragged SV++ signal paths. */
export const DND_SIGNALS_MIME = "application/x-svpp-signals";
/** MIME type identifying an in-viewer `svWave` trace drag source. */
export const DND_WAVE_TRACE_MIME = "application/x-svpp-wave-trace";
/** MIME type carrying the source signal path during vertical trace reordering. */
export const DND_REORDER_MIME = "application/x-svpp-reorder";

/** Complete allowlist of SV++ waveform Drag-and-Drop MIME types. */
export const ALLOWED_WAVE_DND_MIMES = [
  DND_SIGNAL_MIME,
  DND_SIGNALS_MIME,
  DND_WAVE_TRACE_MIME,
  DND_REORDER_MIME,
] as const;

/**
 * Strict DnD MIME check: returns true ONLY for SV++ signal/trace drags.
 * Never returns true for Dockview panel/tab drags so pane rearrangement is never hijacked.
 */
export function hasAllowedWaveDndMime(dt: DataTransfer | null | undefined): boolean {
  if (!dt) return false;
  const types = Array.from(dt.types ?? []);
  if (types.some((t) => (ALLOWED_WAVE_DND_MIMES as readonly string[]).includes(t))) {
    return true;
  }
  // jsdom test fallback where mock DataTransfer.types is not updated by setData()
  for (const mime of ALLOWED_WAVE_DND_MIMES) {
    try {
      if (dt.getData(mime)) return true;
    } catch {
      // ignore restricted dragover read
    }
  }
  return false;
}

/** Extracts dragged signal paths from an HTML5 `DataTransfer` payload. */
export function extractDroppedSignals(dt: DataTransfer | null): string[] {
  if (!dt) return [];
  for (const mime of [DND_SIGNALS_MIME, DND_SIGNAL_MIME]) {
    const raw = dt.getData(mime);
    if (!raw) continue;
    try {
      const parsed = JSON.parse(raw);
      if (Array.isArray(parsed)) {
        const list = parsed.filter((s): s is string => typeof s === "string" && s.length > 0);
        if (list.length > 0) return list;
      } else if (typeof parsed === "string" && parsed.trim().length > 0) {
        return [parsed.trim()];
      }
    } catch {
      const lines = raw
        .split(/\r?\n/)
        .map((s) => s.trim())
        .filter(Boolean);
      if (lines.length > 0) return lines;
    }
  }
  return [];
}

/** Extracts the source signal path being reordered within `svWave`, or `""` if none. */
export function extractReorderPath(dt: DataTransfer | null): string {
  if (!dt) return "";
  return dt.getData(DND_WAVE_TRACE_MIME) || dt.getData(DND_REORDER_MIME) || "";
}

/** Returns `true` when `target` is an editable form control or `contentEditable` element. */
export function isTypingElement(target: EventTarget | null): boolean {
  if (!(target instanceof HTMLElement)) return false;
  const tag = target.tagName;
  return tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT" || target.isContentEditable;
}
