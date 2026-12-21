// Universal `Cmd+K` / `Ctrl+K` fuzzy Command Palette.

import { useEffect, useMemo, useRef, useState } from "react";
import { trapFocusKeyDown } from "../focusTrap";

/** Single command entry displayed in {@link CommandPalette}. */
export interface PaletteCommand {
  id: string;
  group: string;
  label: string;
  shortcut?: string;
  detail?: string;
  disabled?: boolean;
  run: () => void;
}

const RECENT_KEY = "svpp-palette-recent";
const MAX_RECENT = 4;

function loadRecentIds(): string[] {
  try {
    const raw = window.localStorage?.getItem(RECENT_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed) ? parsed.filter((x): x is string => typeof x === "string").slice(0, MAX_RECENT) : [];
  } catch {
    return [];
  }
}

function saveRecentId(id: string): string[] {
  const next = [id, ...loadRecentIds().filter((x) => x !== id)].slice(0, MAX_RECENT);
  try {
    window.localStorage?.setItem(RECENT_KEY, JSON.stringify(next));
  } catch {
    // ignore private-mode or jsdom storage errors
  }
  return next;
}

/** Split a shortcut string like "Ctrl+Shift+A" or "⇧⌘R" into discrete keycap tokens. */
function splitShortcut(shortcut: string): string[] {
  const trimmed = shortcut.trim();
  if (!trimmed) return [];
  if (trimmed.includes("+")) {
    return trimmed.split("+").map((p) => p.trim()).filter(Boolean);
  }
  if (/^[⌘⇧⌥⌃]+.+/.test(trimmed)) {
    const mods = trimmed.match(/^[⌘⇧⌥⌃]+/)?.[0].split("") ?? [];
    const rest = trimmed.slice(mods.length);
    return rest ? [...mods, rest] : mods;
  }
  return [trimmed];
}

interface PaletteSection {
  title: string;
  isRecent?: boolean;
  items: { cmd: PaletteCommand; index: number }[];
}

/**
 * Universal `Cmd+K` / `Ctrl+K` fuzzy command palette modal with recent
 * command persistence and keyboard focus trapping.
 */
export function CommandPalette({
  open,
  commands,
  onClose,
}: {
  open: boolean;
  commands: PaletteCommand[];
  onClose: () => void;
}) {
  const [query, setQuery] = useState("");
  const [activeIdx, setActiveIdx] = useState(0);
  const [recentIds, setRecentIds] = useState<string[]>(() => loadRecentIds());
  const inputRef = useRef<HTMLInputElement>(null);
  const dialogRef = useRef<HTMLDivElement>(null);
  const listRef = useRef<HTMLDivElement>(null);
  const prevFocus = useRef<HTMLElement | null>(null);
  const onCloseRef = useRef(onClose);
  onCloseRef.current = onClose;

  useEffect(() => {
    if (open) {
      prevFocus.current = document.activeElement as HTMLElement | null;
      setQuery("");
      setActiveIdx(0);
      setRecentIds(loadRecentIds());
      inputRef.current?.focus();
      const onGlobalKey = (e: KeyboardEvent) => {
        if (e.key === "Escape") {
          e.preventDefault();
          e.stopPropagation();
          onCloseRef.current();
        } else if (e.key === "Tab") {
          if (trapFocusKeyDown(dialogRef.current, e)) e.stopPropagation();
        }
      };
      window.addEventListener("keydown", onGlobalKey, true);
      return () => window.removeEventListener("keydown", onGlobalKey, true);
    } else if (prevFocus.current) {
      if (document.contains(prevFocus.current)) prevFocus.current.focus();
      prevFocus.current = null;
    }
  }, [open]);

  const { sections, flat } = useMemo(() => {
    const q = query.trim().toLowerCase();
    const enabled = commands.filter((c) => !c.disabled);
    const matching = !q
      ? enabled
      : enabled.filter((c) => {
          const tokens = q.split(/\s+/);
          const hay = `${c.group} ${c.label} ${c.detail ?? ""}`.toLowerCase();
          return tokens.every((t) => hay.includes(t));
        });

    const outSections: PaletteSection[] = [];
    const outFlat: PaletteCommand[] = [];
    const recentSet = new Set<string>();

    if (!q && recentIds.length > 0) {
      const byId = new Map(matching.map((c) => [c.id, c]));
      const recItems: { cmd: PaletteCommand; index: number }[] = [];
      for (const id of recentIds) {
        const cmd = byId.get(id);
        if (cmd) {
          recentSet.add(cmd.id);
          recItems.push({ cmd, index: outFlat.length });
          outFlat.push(cmd);
        }
      }
      if (recItems.length > 0) {
        outSections.push({ title: "Recent", isRecent: true, items: recItems });
      }
    }

    const groupOrder: string[] = [];
    const byGroup = new Map<string, PaletteCommand[]>();
    for (const cmd of matching) {
      if (recentSet.has(cmd.id)) continue;
      if (!byGroup.has(cmd.group)) {
        groupOrder.push(cmd.group);
        byGroup.set(cmd.group, []);
      }
      byGroup.get(cmd.group)!.push(cmd);
    }

    for (const group of groupOrder) {
      const cmds = byGroup.get(group)!;
      const items = cmds.map((cmd) => {
        const idx = outFlat.length;
        outFlat.push(cmd);
        return { cmd, index: idx };
      });
      outSections.push({ title: group, items });
    }

    return { sections: outSections, flat: outFlat };
  }, [commands, query, recentIds]);

  useEffect(() => {
    if (activeIdx >= flat.length) setActiveIdx(0);
  }, [flat.length, activeIdx]);

  useEffect(() => {
    if (!open || !listRef.current) return;
    const active = flat[activeIdx];
    if (!active) return;
    const el = listRef.current.querySelector<HTMLElement>(`#cmd-${CSS.escape(active.id)}`);
    el?.scrollIntoView?.({ block: "nearest" });
  }, [open, activeIdx, flat]);

  if (!open) return null;

  const execute = (cmd: PaletteCommand | undefined) => {
    if (!cmd || cmd.disabled) return;
    setRecentIds(saveRecentId(cmd.id));
    onClose();
    cmd.run();
  };

  return (
    <div
      className="palette-backdrop"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div
        ref={dialogRef}
        className="palette-modal"
        role="dialog"
        aria-modal="true"
        aria-label="Command palette"
        onKeyDown={(e) => {
          if (e.key === "Escape") {
            e.preventDefault();
            e.stopPropagation();
            onClose();
          } else if (e.key === "ArrowDown") {
            e.preventDefault();
            setActiveIdx((i) => (flat.length ? (i + 1) % flat.length : 0));
          } else if (e.key === "ArrowUp") {
            e.preventDefault();
            setActiveIdx((i) => (flat.length ? (i - 1 + flat.length) % flat.length : 0));
          } else if (e.key === "Enter") {
            e.preventDefault();
            execute(flat[activeIdx]);
          }
        }}
      >
        <div className="palette-head">
          <svg
            className="palette-search-icon"
            width="14"
            height="14"
            viewBox="0 0 14 14"
            aria-hidden="true"
            fill="none"
            stroke="currentColor"
            strokeWidth="1.5"
            strokeLinecap="round"
          >
            <circle cx="6" cy="6" r="4.2" />
            <path d="M9.2 9.2L12.4 12.4" />
          </svg>
          <input
            ref={inputRef}
            className="palette-input"
            type="text"
            role="combobox"
            aria-expanded="true"
            aria-controls="palette-listbox"
            aria-activedescendant={flat[activeIdx] ? `cmd-${flat[activeIdx].id}` : undefined}
            aria-label="Search commands"
            placeholder="Type a command, demo, signal, layout preset, or Ollama action…"
            value={query}
            onChange={(e) => {
              setQuery(e.target.value);
              setActiveIdx(0);
            }}
          />
          {query && (
            <button
              type="button"
              tabIndex={-1}
              className="palette-clear"
              aria-label="Clear search"
              onClick={() => {
                setQuery("");
                setActiveIdx(0);
                inputRef.current?.focus();
              }}
            >
              ×
            </button>
          )}
          <kbd className="palette-kbd mono">Esc</kbd>
        </div>

        <div ref={listRef} id="palette-listbox" className="palette-list" role="listbox" aria-label="Matching commands">
          {flat.length === 0 ? (
            <p className="empty small">No matching commands.</p>
          ) : (
            sections.map((sec) => (
              <div key={sec.title} className="palette-section" role="group" aria-label={sec.title}>
                <div className="palette-section-head" role="presentation">
                  {sec.isRecent && (
                    <svg
                      width="11"
                      height="11"
                      viewBox="0 0 12 12"
                      aria-hidden="true"
                      fill="none"
                      stroke="currentColor"
                      strokeWidth="1.4"
                      strokeLinecap="round"
                    >
                      <circle cx="6" cy="6" r="4.5" />
                      <path d="M6 3.5V6l1.8 1.1" />
                    </svg>
                  )}
                  <span>{sec.title}</span>
                </div>
                {sec.items.map(({ cmd, index }) => {
                  const isActive = index === activeIdx;
                  const keys = cmd.shortcut ? splitShortcut(cmd.shortcut) : [];
                  return (
                    <div
                      key={cmd.id}
                      id={`cmd-${cmd.id}`}
                      role="option"
                      aria-selected={isActive}
                      className={`palette-item ${isActive ? "active" : ""}`}
                      onMouseEnter={() => setActiveIdx(index)}
                      onClick={() => execute(cmd)}
                    >
                      <span className="palette-label">{cmd.label}</span>
                      {cmd.detail && <span className="palette-detail muted small mono ellipsis">{cmd.detail}</span>}
                      <span className="spacer" />
                      {keys.length > 0 ? (
                        <span className="palette-keys">
                          {keys.map((k, ki) => (
                            <kbd key={`${k}-${ki}`} className="palette-kbd mono">
                              {k}
                            </kbd>
                          ))}
                        </span>
                      ) : (
                        isActive && <span className="palette-enter-hint mono" aria-hidden="true">↵</span>
                      )}
                    </div>
                  );
                })}
              </div>
            ))
          )}
        </div>

        <div className="palette-footer">
          <span className="palette-hints">
            <span className="palette-hint">
              <kbd className="palette-kbd mono">↑</kbd>
              <kbd className="palette-kbd mono">↓</kbd>
              Navigate
            </span>
            <span className="palette-hint">
              <kbd className="palette-kbd mono">↵</kbd>
              Run
            </span>
            <span className="palette-hint">
              <kbd className="palette-kbd mono">Esc</kbd>
              Close
            </span>
          </span>
          <span className="palette-count muted mono">
            {flat.length} {flat.length === 1 ? "command" : "commands"}
          </span>
        </div>
      </div>
    </div>
  );
}
