// CodeMirror 6 SystemVerilog Source Viewer with:
// - SystemVerilog syntax highlighting (keywords, literals, system tasks, comments)
// - Active driver/X-origin focus line tint + gutter arrow marker (`▶`)
// - Causal cone signal line highlight
// - Live inline signal values `@ C1` synced to TraceView cursor

import { useEffect, useMemo, useRef, useState } from "react";
import { Compartment, EditorState, RangeSetBuilder } from "@codemirror/state";
import {
  Decoration,
  type DecorationSet,
  EditorView,
  gutter,
  GutterMarker,
  lineNumbers,
  ViewPlugin,
  type ViewUpdate,
  WidgetType,
} from "@codemirror/view";
import type {
  BreakpointEntry,
  CodeTraceAction,
  CodeTraceResult,
  PacketBranchOutcome,
  SignalSummary,
  SourceOutlinePayload,
  ThemeMode,
} from "../types";
import { DEFAULT_THEME_ID, getThemeById } from "../themes";
import {
  SourceBrowserSidebar,
  SourceContextMenu,
  SourceTraceResultsStrip,
  type SourceContextMenuState,
} from "./SourceCodeBrowser";

const SV_KEYWORDS = new Set([
  "module", "endmodule", "input", "output", "inout", "logic", "wire", "reg", "tri", "bit",
  "parameter", "localparam", "always_ff", "always_comb", "always_latch", "always", "initial",
  "assign", "begin", "end", "if", "else", "case", "casex", "casez", "endcase", "default",
  "posedge", "negedge", "or", "and", "for", "while", "function", "endfunction", "task", "endtask",
  "assert", "assume", "cover", "property", "sequence", "disable", "iff", "signed", "unsigned",
]);

function escapeRegExp(s: string): string {
  return s.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
}

class ActiveDriverGutterMarker extends GutterMarker {
  toDOM(): HTMLElement {
    const span = document.createElement("span");
    span.className = "cm-driver-arrow";
    span.title = "Active driver / X-origin source line";
    span.textContent = "▶";
    return span;
  }
}

const activeMarker = new ActiveDriverGutterMarker();

class BreakpointGutterMarker extends GutterMarker {
  constructor(readonly enabled: boolean, readonly lineNum: number) {
    super();
  }
  eq(other: BreakpointGutterMarker): boolean {
    return this.enabled === other.enabled && this.lineNum === other.lineNum;
  }
  toDOM(): HTMLElement {
    const span = document.createElement("span");
    span.className = `cm-bp-dot ${this.enabled ? "enabled" : "disabled"}`;
    span.dataset.testid = `source-bp-dot-${this.lineNum}`;
    span.title = this.enabled
      ? `Active breakpoint at line ${this.lineNum} (click to remove)`
      : `Disabled breakpoint at line ${this.lineNum}`;
    span.textContent = "●";
    return span;
  }
}

class InlineValueWidget extends WidgetType {
  constructor(
    readonly compact: string,
    readonly fullTooltip: string,
    readonly hasX: boolean,
  ) {
    super();
  }
  eq(other: InlineValueWidget): boolean {
    return (
      this.compact === other.compact &&
      this.fullTooltip === other.fullTooltip &&
      this.hasX === other.hasX
    );
  }
  toDOM(): HTMLElement {
    const span = document.createElement("span");
    span.className = `cm-trace-inline mono ${this.hasX ? "cm-trace-inline-x" : ""}`;
    span.title = this.fullTooltip;
    span.textContent = this.compact;
    return span;
  }
}

function buildSvSyntaxPlugin() {
  return ViewPlugin.fromClass(
    class {
      decorations: DecorationSet;
      constructor(view: EditorView) {
        this.decorations = this.compute(view);
      }
      update(u: ViewUpdate) {
        if (u.docChanged || u.viewportChanged) this.decorations = this.compute(u.view);
      }
      compute(view: EditorView): DecorationSet {
        const builder = new RangeSetBuilder<Decoration>();
        const doc = view.state.doc;
        const from = view.viewport.from;
        const to = Math.min(doc.length, view.viewport.to || doc.length);
        const slice = doc.sliceString(from, to);
        const tokenRe = /\/\/[^\n]*|\b\d+'[bhdBHD][0-9a-fA-FxXzZ_]+\b|\$[a-zA-Z_]\w*|\b[a-zA-Z_]\w*\b/g;
        let m: RegExpExecArray | null;
        while ((m = tokenRe.exec(slice)) !== null) {
          const tok = m[0];
          const start = from + m.index;
          const end = start + tok.length;
          if (tok.startsWith("//")) {
            builder.add(start, end, Decoration.mark({ class: "cm-sv-comment" }));
          } else if (tok.startsWith("$")) {
            builder.add(start, end, Decoration.mark({ class: "cm-sv-sys" }));
          } else if (/^\d+'/.test(tok)) {
            builder.add(start, end, Decoration.mark({ class: "cm-sv-lit" }));
          } else if (SV_KEYWORDS.has(tok)) {
            builder.add(start, end, Decoration.mark({ class: "cm-sv-kw" }));
          }
        }
        return builder.finish();
      }
    },
    { decorations: (v) => v.decorations },
  );
}

/**
 * CodeMirror 6 SystemVerilog source viewer (`svSource`) with syntax highlighting,
 * causal-cone overlays, live inline signal values at C1, breakpoint gutters,
 * and symbol cross-probing.
 */
export function SourceView({
  file,
  text,
  focusLine,
  sourceFiles,
  sourceOutline = null,
  codeTrace = null,
  causalSignals,
  branchOutcomes = [],
  liveSignals,
  breakpoints = [],
  c1,
  theme = DEFAULT_THEME_ID,
  onSelectFile,
  onJumpBranch,
  onToggleLineBreakpoint,
  onAddSignalToWave,
  onAttachSources,
  onTraceCodeSymbol,
  onTraceXOrigin,
  onClearCodeTrace,
}: {
  file: string | null;
  text: string;
  focusLine: number;
  sourceFiles: string[];
  sourceOutline?: SourceOutlinePayload | null;
  codeTrace?: CodeTraceResult | null;
  causalSignals: string[];
  branchOutcomes?: PacketBranchOutcome[];
  liveSignals: SignalSummary[];
  breakpoints?: BreakpointEntry[];
  c1: number | null;
  theme?: ThemeMode;
  onSelectFile: (path: string) => void;
  onJumpBranch?: (file: string, line: number) => void;
  onToggleLineBreakpoint?: (file: string, line: number) => void;
  onAddSignalToWave?: (path: string) => void;
  onAttachSources?: (kind: "folder" | "file") => void;
  onTraceCodeSymbol?: (
    action: CodeTraceAction,
    symbol: string,
    file: string | null,
    line: number,
  ) => void;
  onTraceXOrigin?: (signal: string) => void;
  onClearCodeTrace?: () => void;
}) {
  const hostRef = useRef<HTMLDivElement>(null);
  const viewRef = useRef<EditorView | null>(null);
  const gotoInputRef = useRef<HTMLInputElement>(null);
  const gotoRafRef = useRef<number | null>(null);
  const [gotoOpen, setGotoOpen] = useState(false);
  const [gotoDraft, setGotoDraft] = useState("");
  const [browserOpen, setBrowserOpen] = useState(() => sourceFiles.length > 1);
  const [activeToken, setActiveToken] = useState<{ token: string; line: number } | null>(null);
  const [contextMenu, setContextMenu] = useState<SourceContextMenuState | null>(null);
  const overlayComp = useRef(new Compartment());
  const themeComp = useRef(new Compartment());
  const lastScrolledFocusRef = useRef<{ file: string | null; line: number; docText: string } | null>(
    null,
  );
  const prevFileCountRef = useRef(sourceFiles.length);

  useEffect(() => {
    if (prevFileCountRef.current <= 1 && sourceFiles.length > 1) {
      setBrowserOpen(true);
    }
    prevFileCountRef.current = sourceFiles.length;
  }, [sourceFiles.length]);

  const cmThemeExtension = useMemo(() => {
    const isDark = getThemeById(theme).colorScheme === "dark";
    return EditorView.theme(
      {
        "&": { backgroundColor: "var(--surface)", color: "var(--text)" },
        ".cm-gutters": {
          backgroundColor: "var(--surface-2)",
          color: "var(--muted)",
          borderRight: "1px solid var(--border)",
        },
        ".cm-activeLine": { backgroundColor: "var(--hover)" },
        ".cm-selectionBackground, ::selection": { backgroundColor: "var(--accent-soft)" },
      },
      { dark: isDark },
    );
  }, [theme]);

  const liveByLeaf = useMemo(() => {
    const m = new Map<string, SignalSummary>();
    for (const s of liveSignals) {
      if (s.name !== "clk") m.set(s.name, s);
    }
    return m;
  }, [liveSignals]);

  const causalLeafRe = useMemo(() => {
    const leaves = Array.from(
      new Set(causalSignals.map((s) => s.split(".").pop()?.trim() ?? "").filter(Boolean)),
    );
    if (!leaves.length) return null;
    return new RegExp(`\\b(${leaves.map(escapeRegExp).join("|")})\\b`);
  }, [causalSignals]);

  const overlayExtension = useMemo(() => {
    const leafKeys = Array.from(liveByLeaf.keys());
    const liveRe = leafKeys.length ? new RegExp(`\\b(${leafKeys.map(escapeRegExp).join("|")})\\b`, "g") : null;

    const decos = EditorView.decorations.compute(["doc"], (state) => {
      const builder = new RangeSetBuilder<Decoration>();
      const doc = state.doc;
      for (let lno = 1; lno <= doc.lines; lno++) {
        const line = doc.line(lno);
        const codePart = line.text.split("//")[0] ?? line.text;
        const isFocus = focusLine > 0 && lno === focusLine;
        const isCausal = !!causalLeafRe && causalLeafRe.test(codePart);

        if (isFocus) {
          builder.add(line.from, line.from, Decoration.line({ class: "focus" }));
        } else if (isCausal) {
          builder.add(line.from, line.from, Decoration.line({ class: "causal-line" }));
        }

        if (liveRe && (isFocus || isCausal)) {
          liveRe.lastIndex = 0;
          const matched: string[] = [];
          let anyX = false;
          let m: RegExpExecArray | null;
          while ((m = liveRe.exec(codePart)) !== null) {
            const name = m[1];
            const info = liveByLeaf.get(name);
            if (info && !matched.some((e) => e.startsWith(`${name}=`))) {
              matched.push(`${name}=${info.value_at_c1}`);
              if (info.has_x) anyX = true;
            }
          }
          if (matched.length > 0) {
            const fullTooltip = `${matched.join(", ")} @ t=${c1 ?? 0}`;
            const visible = matched.slice(0, 2).join(" · ");
            const extra = matched.length > 2 ? ` +${matched.length - 2}` : "";
            const compact = `${visible}${extra} @t=${c1 ?? 0}`;
            builder.add(
              line.to,
              line.to,
              Decoration.widget({ widget: new InlineValueWidget(compact, fullTooltip, anyX), side: 1 }),
            );
          }
        }
      }
      return builder.finish();
    });

    const bpByLine = new Map<number, BreakpointEntry>();
    for (const bp of breakpoints) {
      if (bp.kind === "line" && bp.line && (!file || !bp.file || bp.file === file)) {
        bpByLine.set(bp.line, bp);
      }
    }

    const bpGutter = gutter({
      class: "cm-bp-gutter",
      lineMarker: (view, line) => {
        const lno = view.state.doc.lineAt(line.from).number;
        const bp = bpByLine.get(lno);
        return bp ? new BreakpointGutterMarker(bp.enabled, lno) : null;
      },
      domEventHandlers: {
        mousedown(view, line) {
          if (!onToggleLineBreakpoint || !file) return false;
          const lno = view.state.doc.lineAt(line.from).number;
          onToggleLineBreakpoint(file, lno);
          return true;
        },
      },
    });

    const driverGutter = gutter({
      class: "cm-driver-gutter",
      lineMarker: (view, line) => {
        const lno = view.state.doc.lineAt(line.from).number;
        return focusLine > 0 && lno === focusLine ? activeMarker : null;
      },
    });

    return [decos, bpGutter, driverGutter];
  }, [focusLine, causalLeafRe, liveByLeaf, c1, breakpoints, file, onToggleLineBreakpoint]);

  const extractTokenAtPos = (view: EditorView, pos: number): { token: string; line: number } => {
    const doc = view.state.doc;
    const clamped = Math.max(0, Math.min(doc.length, pos));
    const ln = doc.lineAt(clamped);
    const col = clamped - ln.from;
    const lineText = ln.text;
    let s = col;
    let e = col;
    while (s > 0 && /[A-Za-z0-9_$.]/.test(lineText[s - 1])) s--;
    while (e < lineText.length && /[A-Za-z0-9_$.]/.test(lineText[e])) e++;
    const raw = lineText.slice(s, e).replace(/^\.+|\.+$/g, "");
    if (!raw || /^\d/.test(raw) || SV_KEYWORDS.has(raw)) {
      return { token: "", line: ln.number };
    }
    return { token: raw, line: ln.number };
  };

  const resolveSignalForToken = (token: string): SignalSummary | null => {
    if (!token) return null;
    const exact = liveSignals.find((s) => s.path === token || s.path.endsWith(`.${token}`));
    if (exact) return exact;
    const leaf = token.split(".").pop() ?? token;
    return liveSignals.find((s) => s.name === leaf || s.path.endsWith(`.${leaf}`)) ?? null;
  };

  const tokenHandlersRef = useRef<{
    onTraceCodeSymbol?: typeof onTraceCodeSymbol;
    file: string | null;
    focusLine: number;
    resolveSignalForToken: typeof resolveSignalForToken;
  }>({ onTraceCodeSymbol, file, focusLine, resolveSignalForToken });
  tokenHandlersRef.current = { onTraceCodeSymbol, file, focusLine, resolveSignalForToken };

  useEffect(() => {
    return () => {
      if (gotoRafRef.current !== null) {
        cancelAnimationFrame(gotoRafRef.current);
        gotoRafRef.current = null;
      }
    };
  }, []);

  useEffect(() => {
    const host = hostRef.current;
    if (!host) return;
    const interactionExt = [
      EditorView.updateListener.of((update) => {
        if (!update.selectionSet) return;
        const sel = update.state.selection.main;
        const doc = update.state.doc;
        if (sel.from !== sel.to) {
          const slice = doc.sliceString(sel.from, sel.to).trim();
          const ln = doc.lineAt(sel.from).number;
          if (/^[A-Za-z_$][A-Za-z0-9_$.]*$/.test(slice) && !SV_KEYWORDS.has(slice)) {
            setActiveToken({ token: slice, line: ln });
            return;
          }
        }
        const extracted = extractTokenAtPos(update.view, sel.head);
        setActiveToken(extracted.token ? extracted : null);
      }),
      EditorView.domEventHandlers({
        mousedown(e, view) {
          if (e.button === 0 && (e.metaKey || e.ctrlKey)) {
            const pos = view.posAtCoords({ x: e.clientX, y: e.clientY });
            if (pos !== null) {
              const { token, line } = extractTokenAtPos(view, pos);
              if (token && tokenHandlersRef.current.onTraceCodeSymbol) {
                e.preventDefault();
                tokenHandlersRef.current.onTraceCodeSymbol(
                  "declaration",
                  token,
                  tokenHandlersRef.current.file,
                  line,
                );
                return true;
              }
            }
          }
          return false;
        },
        contextmenu(e, view) {
          e.preventDefault();
          const pos = view.posAtCoords({ x: e.clientX, y: e.clientY });
          const sel = view.state.selection.main;
          let token = "";
          const curFocusLine = tokenHandlersRef.current.focusLine;
          let line = curFocusLine > 0 ? curFocusLine : 1;
          if (pos !== null) {
            const extracted = extractTokenAtPos(view, pos);
            token = extracted.token;
            line = extracted.line;
          } else if (sel.from !== sel.to) {
            token = view.state.doc.sliceString(sel.from, sel.to).trim();
            line = view.state.doc.lineAt(sel.from).number;
          }
          if (token) {
            setActiveToken({ token, line });
          }
          const matched = tokenHandlersRef.current.resolveSignalForToken(token);
          setContextMenu({
            x: e.clientX,
            y: e.clientY,
            token,
            line,
            resolvedPath: matched?.path ?? null,
            valueAtC1: matched?.value_at_c1 ?? null,
          });
          return true;
        },
      }),
    ];

    const state = EditorState.create({
      doc: text || "// No SystemVerilog source attached to this waveform.\n",
      extensions: [
        EditorState.readOnly.of(true),
        EditorView.editable.of(false),
        lineNumbers(),
        buildSvSyntaxPlugin(),
        themeComp.current.of(cmThemeExtension),
        overlayComp.current.of(overlayExtension),
        ...interactionExt,
      ],
    });
    const view = new EditorView({ state, parent: host });
    viewRef.current = view;
    return () => {
      view.destroy();
      viewRef.current = null;
      lastScrolledFocusRef.current = null;
    };
  }, [text]);

  useEffect(() => {
    const view = viewRef.current;
    if (!view) return;
    view.dispatch({ effects: themeComp.current.reconfigure(cmThemeExtension) });
  }, [cmThemeExtension]);

  useEffect(() => {
    const view = viewRef.current;
    if (!view) return;
    view.dispatch({ effects: overlayComp.current.reconfigure(overlayExtension) });
  }, [overlayExtension]);

  useEffect(() => {
    const view = viewRef.current;
    if (!view) return;
    const prev = lastScrolledFocusRef.current;
    if (prev && prev.file === file && prev.line === focusLine && prev.docText === text) {
      return;
    }
    lastScrolledFocusRef.current = { file, line: focusLine, docText: text };
    if (focusLine > 0 && focusLine <= view.state.doc.lines) {
      const line = view.state.doc.line(focusLine);
      try {
        view.dispatch({ effects: EditorView.scrollIntoView(line.from, { y: "center" }) });
      } catch {
        // jsdom has no layout metrics
      }
    }
  }, [file, focusLine, text]);

  const focusedSignal = useMemo(() => {
    if (liveSignals.length === 0 || !text) return null;
    const lines = text.split("\n");
    const idx = Math.max(0, Math.min(lines.length - 1, focusLine - 1));
    const code = (lines[idx] ?? "").split("//")[0] ?? "";
    for (const sig of liveSignals) {
      if (!sig.name) continue;
      if (new RegExp(`\\b${escapeRegExp(sig.name)}\\b`).test(code)) {
        return sig;
      }
    }
    return null;
  }, [liveSignals, text, focusLine]);

  const resolveSignalAtSelection = (): SignalSummary | null => {
    const view = viewRef.current;
    if (view) {
      const sel = view.state.selection.main;
      const doc = view.state.doc;
      let token = "";
      if (sel.from !== sel.to) {
        token = doc.sliceString(sel.from, sel.to).trim();
      } else {
        const line = doc.lineAt(sel.head);
        const col = sel.head - line.from;
        const left = line.text.slice(0, col).match(/[a-zA-Z_]\w*$/)?.[0] ?? "";
        const right = line.text.slice(col).match(/^[a-zA-Z0-9_]+/)?.[0] ?? "";
        token = left + right;
      }
      if (token) {
        const hit = liveSignals.find((s) => s.name === token || s.path === token);
        if (hit) return hit;
      }
    }
    return focusedSignal;
  };

  const resolveCurrentLine = (): number => {
    const view = viewRef.current;
    if (view) {
      const head = view.state.selection.main.head;
      const lno = view.state.doc.lineAt(head).number;
      if (head === 0 && focusLine > 1 && focusLine <= view.state.doc.lines) {
        return focusLine;
      }
      return lno;
    }
    return focusLine > 0 ? focusLine : 1;
  };

  const commitGoToLine = (raw: string) => {
    const parsed = Number.parseInt(raw.trim(), 10);
    setGotoOpen(false);
    setGotoDraft("");
    if (!Number.isFinite(parsed) || parsed < 1) {
      viewRef.current?.focus();
      return;
    }
    const view = viewRef.current;
    if (view) {
      const clamped = Math.max(1, Math.min(view.state.doc.lines, parsed));
      const line = view.state.doc.line(clamped);
      try {
        view.dispatch({
          selection: { anchor: line.from },
          effects: EditorView.scrollIntoView(line.from, { y: "center" }),
        });
      } catch {
        view.dispatch({ selection: { anchor: line.from } });
      }
      view.focus();
      if (file && onJumpBranch) onJumpBranch(file, clamped);
    } else if (file && onJumpBranch) {
      onJumpBranch(file, parsed);
    }
  };

  const onSourceKeyDown = (e: React.KeyboardEvent<HTMLDivElement>) => {
    const mod = e.metaKey || e.ctrlKey;
    const lower = e.key.toLowerCase();

    // F9 or Cmd/Ctrl+Shift+B -> toggle breakpoint on current line
    if (
      (e.key === "F9" || (mod && e.shiftKey && lower === "b")) &&
      onToggleLineBreakpoint &&
      file
    ) {
      e.preventDefault();
      e.stopPropagation();
      onToggleLineBreakpoint(file, resolveCurrentLine());
      return;
    }

    // Cmd/Ctrl+G -> open inline Go-to-Line prompt
    if (mod && !e.shiftKey && !e.altKey && lower === "g") {
      e.preventDefault();
      e.stopPropagation();
      setGotoDraft(String(resolveCurrentLine()));
      setGotoOpen(true);
      if (gotoRafRef.current !== null) {
        cancelAnimationFrame(gotoRafRef.current);
      }
      gotoRafRef.current = requestAnimationFrame(() => {
        gotoRafRef.current = null;
        gotoInputRef.current?.focus();
        gotoInputRef.current?.select();
      });
      return;
    }

    // Alt+Left / Alt+Right -> switch open RTL source files
    if (e.altKey && !mod && (e.key === "ArrowLeft" || e.key === "ArrowRight") && sourceFiles.length > 1) {
      e.preventDefault();
      e.stopPropagation();
      const idx = file ? sourceFiles.indexOf(file) : -1;
      const cur = idx >= 0 ? idx : 0;
      const dir = e.key === "ArrowRight" ? 1 : -1;
      const next = sourceFiles[(cur + dir + sourceFiles.length) % sourceFiles.length];
      if (next) onSelectFile(next);
      return;
    }

    if ((e.ctrlKey || e.altKey) && !e.metaKey && lower === "w" && onAddSignalToWave) {
      const sig = resolveSignalAtSelection();
      if (sig) {
        e.preventDefault();
        e.stopPropagation();
        onAddSignalToWave(sig.path);
      }
      return;
    }

    // F12 -> Go to Declaration; Alt+D -> Trace Drivers; Alt+L -> Trace Loads
    if (onTraceCodeSymbol) {
      const tok = activeToken?.token || resolveSignalAtSelection()?.name || "";
      const ln = activeToken?.line ?? resolveCurrentLine();
      if (e.key === "F12" && tok) {
        e.preventDefault();
        e.stopPropagation();
        onTraceCodeSymbol("declaration", tok, file, ln);
        return;
      }
      if (e.altKey && !mod && lower === "d" && tok) {
        e.preventDefault();
        e.stopPropagation();
        onTraceCodeSymbol("drivers", tok, file, ln);
        return;
      }
      if (e.altKey && !mod && lower === "l" && tok) {
        e.preventDefault();
        e.stopPropagation();
        onTraceCodeSymbol("loads", tok, file, ln);
      }
    }
  };

  const activeTokenSignal = useMemo(
    () => (activeToken?.token ? resolveSignalForToken(activeToken.token) : null),
    [activeToken, liveSignals],
  );
  const symbolForToolbar = activeToken?.token || focusedSignal?.name || null;
  const signalForToolbar = activeTokenSignal ?? focusedSignal;
  const hasAttachedSource = Boolean(text) || sourceFiles.length > 0;

  const fileParts = useMemo(() => {
    if (!file) return { dir: "", base: "No source file" };
    const idx = file.lastIndexOf("/");
    if (idx < 0) return { dir: "", base: file };
    return { dir: file.slice(0, idx + 1), base: file.slice(idx + 1) };
  }, [file]);

  return (
    <div
      className="source-wrap"
      data-testid="source-view"
      tabIndex={-1}
      onKeyDown={onSourceKeyDown}
    >
      <div className="source-bar" data-testid="source-bar">
        <div className="source-bar-main">
          {sourceFiles.length > 0 && (
            <button
              type="button"
              className={`source-file-pill source-browser-toggle mono ${browserOpen ? "on" : ""}`}
              data-testid="source-browser-toggle"
              title={browserOpen ? "Hide Code Browser sidebar" : "Show Code Browser sidebar"}
              onClick={() => setBrowserOpen((o) => !o)}
            >
              Files ({sourceFiles.length})
            </button>
          )}
          {sourceFiles.length > 1 && sourceFiles.length <= 4 && !browserOpen ? (
            <div className="source-file-switcher">
              {sourceFiles.map((f) => (
                <button
                  key={f}
                  type="button"
                  className={`source-file-pill mono ${f === file ? "on" : ""}`}
                  title={f}
                  onClick={() => onSelectFile(f)}
                >
                  {f.split("/").pop() ?? f}
                </button>
              ))}
            </div>
          ) : (
            <span className="source-file-label mono small ellipsis" title={file ?? ""}>
              {fileParts.dir && <span className="source-file-dir">{fileParts.dir}</span>}
              <span className="strong">{fileParts.base}</span>
            </span>
          )}
          <div className="source-meta-group">
            {gotoOpen && (
              <form
                className="trace-group-inline-form"
                data-testid="source-goto-form"
                onSubmit={(e) => {
                  e.preventDefault();
                  commitGoToLine(gotoDraft);
                }}
              >
                <input
                  ref={gotoInputRef}
                  type="text"
                  inputMode="numeric"
                  className="trace-group-input mono small"
                  data-testid="source-goto-input"
                  aria-label="Go to line number"
                  placeholder="Line #"
                  value={gotoDraft}
                  onChange={(e) => setGotoDraft(e.target.value)}
                  onKeyDown={(e) => {
                    e.stopPropagation();
                    if (e.key === "Escape") {
                      e.preventDefault();
                      setGotoOpen(false);
                      setGotoDraft("");
                      viewRef.current?.focus();
                    }
                  }}
                />
              </form>
            )}
            {onTraceCodeSymbol && symbolForToolbar && (
              <div className="source-trace-actions" data-testid="source-symbol-actions">
                {activeToken?.token && (
                  <span className="source-token-chip mono" title={signalForToolbar?.path ?? activeToken.token}>
                    {activeToken.token}
                    {signalForToolbar ? `=${signalForToolbar.value_at_c1}` : ""}
                  </span>
                )}
                <button
                  type="button"
                  className="source-file-pill source-action-pill mono"
                  data-testid="source-trace-drivers-btn"
                  title={`Trace Drivers for ${symbolForToolbar} @ C1 (Alt+D)`}
                  onClick={() =>
                    onTraceCodeSymbol(
                      "drivers",
                      symbolForToolbar,
                      file,
                      activeToken?.line ?? (focusLine || 1),
                    )
                  }
                >
                  Drivers
                </button>
                <button
                  type="button"
                  className="source-file-pill source-action-pill mono"
                  data-testid="source-trace-loads-btn"
                  title={`Trace Loads (Fan-Out) for ${symbolForToolbar} @ C1 (Alt+L)`}
                  onClick={() =>
                    onTraceCodeSymbol(
                      "loads",
                      symbolForToolbar,
                      file,
                      activeToken?.line ?? (focusLine || 1),
                    )
                  }
                >
                  Loads
                </button>
                <button
                  type="button"
                  className="source-file-pill source-action-pill mono"
                  data-testid="source-go-decl-btn"
                  title={`Go to Declaration of ${symbolForToolbar} (F12)`}
                  onClick={() =>
                    onTraceCodeSymbol(
                      "declaration",
                      symbolForToolbar,
                      file,
                      activeToken?.line ?? (focusLine || 1),
                    )
                  }
                >
                  Decl
                </button>
              </div>
            )}
            {onAddSignalToWave && signalForToolbar && (
              <button
                type="button"
                className="source-file-pill source-action-pill mono"
                data-testid="source-add-wave-btn"
                title={`Add ${signalForToolbar.path} to waveform (Ctrl+W)`}
                onClick={() => onAddSignalToWave(signalForToolbar.path)}
              >
                + Wave ({signalForToolbar.name})
              </button>
            )}
            {onAttachSources && (
              <button
                type="button"
                className="source-file-pill source-action-pill mono"
                data-testid="source-attach-rtl-btn"
                title="Attach RTL folder onto the loaded waveform"
                onClick={() => onAttachSources("folder")}
              >
                Attach RTL…
              </button>
            )}
            {focusLine > 0 && onToggleLineBreakpoint && file && (
              <button
                type="button"
                className={`source-file-pill source-action-pill mono ${
                  breakpoints.some(
                    (b) => b.kind === "line" && b.line === focusLine && (!b.file || b.file === file),
                  )
                    ? "bp-active"
                    : ""
                }`}
                data-testid="source-toggle-bp-btn"
                title={`Toggle line breakpoint at ${file}:${focusLine}`}
                onClick={() => onToggleLineBreakpoint(file, focusLine)}
              >
                {breakpoints.some(
                  (b) => b.kind === "line" && b.line === focusLine && (!b.file || b.file === file),
                )
                  ? `● BP :${focusLine}`
                  : `○ BP :${focusLine}`}
              </button>
            )}
            {focusLine > 0 && (
              <span className="source-live-badge mono" data-testid="source-live-badge">
                line {focusLine} · C1={c1 ?? "—"}
              </span>
            )}
          </div>
        </div>
        {branchOutcomes.length > 0 && (
          <div className="source-branch-strip">
            <span className="source-branch-heading">Branches</span>
            <div className="source-branch-pills" data-testid="source-branch-pills">
              {branchOutcomes.slice(0, 3).map((br, idx) => {
                const loc = br.loc ?? "";
                const colon = loc.lastIndexOf(":");
                const bFile = colon > 0 ? loc.slice(0, colon) : (file ?? "");
                const bLine = colon > 0 ? Number(loc.slice(colon + 1)) : 0;
                return (
                  <button
                    key={`${loc}-${idx}`}
                    type="button"
                    className={`source-file-pill source-branch-pill mono ${br.taken ? "on" : ""}`}
                    title={`Jump to ${br.kind} (${br.condition}) = ${br.evaluated} [${br.taken ? "taken" : "not taken"}]`}
                    onClick={() => {
                      if (onJumpBranch && bFile && Number.isFinite(bLine) && bLine > 0) {
                        onJumpBranch(bFile, bLine);
                      }
                    }}
                  >
                    {br.kind}({br.condition})={br.taken ? "T" : "F"}
                    {bLine > 0 ? ` :${bLine}` : ""}
                  </button>
                );
              })}
            </div>
          </div>
        )}
      </div>
      <div className="source-workspace-body">
        {browserOpen && sourceFiles.length > 0 && (
          <SourceBrowserSidebar
            outline={sourceOutline}
            sourceFiles={sourceFiles}
            activeFile={file}
            onSelectLocation={(f, ln) => {
              if (onJumpBranch) onJumpBranch(f, ln);
              else onSelectFile(f);
            }}
            onAttachSources={onAttachSources}
          />
        )}
        <div className="source-editor-col">
          {!hasAttachedSource && onAttachSources && (
            <div className="source-empty-attach" data-testid="source-empty-attach">
              <div className="source-empty-title">No SystemVerilog source attached</div>
              <div className="source-empty-sub">
                Attach an RTL folder or .f filelist to browse code and trace drivers &amp; loads on
                this waveform.
              </div>
              <div className="source-empty-actions">
                <button
                  type="button"
                  className="btn-primary small"
                  onClick={() => onAttachSources("folder")}
                >
                  Attach RTL Folder…
                </button>
                <button
                  type="button"
                  className="btn-ghost small"
                  onClick={() => onAttachSources("file")}
                >
                  Attach Filelist (.f) / File…
                </button>
              </div>
            </div>
          )}
          <div ref={hostRef} className="cm-source-host" />
          {codeTrace && (
            <SourceTraceResultsStrip
              trace={codeTrace}
              activeFile={file}
              activeLine={focusLine}
              onJumpHit={(hit) => {
                if (hit.file && hit.line > 0) {
                  if (onJumpBranch) onJumpBranch(hit.file, hit.line);
                  else onSelectFile(hit.file);
                }
              }}
              onClose={onClearCodeTrace}
            />
          )}
        </div>
      </div>
      <SourceContextMenu
        menu={contextMenu}
        file={file}
        c1={c1}
        onClose={() => setContextMenu(null)}
        onTraceCodeSymbol={onTraceCodeSymbol}
        onTraceXOrigin={onTraceXOrigin}
        onAddSignalToWave={onAddSignalToWave}
        onToggleLineBreakpoint={onToggleLineBreakpoint}
      />
    </div>
  );
}
