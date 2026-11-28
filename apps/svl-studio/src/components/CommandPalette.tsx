// Universal `Cmd+K` / `Ctrl+K` fuzzy Command Palette.

import { useEffect, useMemo, useRef, useState } from "react";
import { trapFocusKeyDown } from "../focusTrap";

export interface PaletteCommand {
  id: string;
  group: string;
  label: string;
  shortcut?: string;
  detail?: string;
  disabled?: boolean;
  run: () => void;
}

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
  const inputRef = useRef<HTMLInputElement>(null);
  const dialogRef = useRef<HTMLDivElement>(null);
  const prevFocus = useRef<HTMLElement | null>(null);
  const onCloseRef = useRef(onClose);
  onCloseRef.current = onClose;

  useEffect(() => {
    if (open) {
      prevFocus.current = document.activeElement as HTMLElement | null;
      setQuery("");
      setActiveIdx(0);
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

  const filtered = useMemo(() => {
    const q = query.trim().toLowerCase();
    const list = commands.filter((c) => !c.disabled);
    if (!q) return list;
    const tokens = q.split(/\s+/);
    return list.filter((c) => {
      const hay = `${c.group} ${c.label} ${c.detail ?? ""}`.toLowerCase();
      return tokens.every((t) => hay.includes(t));
    });
  }, [commands, query]);

  useEffect(() => {
    if (activeIdx >= filtered.length) setActiveIdx(0);
  }, [filtered.length, activeIdx]);

  if (!open) return null;

  const execute = (cmd: PaletteCommand | undefined) => {
    if (!cmd || cmd.disabled) return;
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
            setActiveIdx((i) => (filtered.length ? (i + 1) % filtered.length : 0));
          } else if (e.key === "ArrowUp") {
            e.preventDefault();
            setActiveIdx((i) => (filtered.length ? (i - 1 + filtered.length) % filtered.length : 0));
          } else if (e.key === "Enter") {
            e.preventDefault();
            execute(filtered[activeIdx]);
          }
        }}
      >
        <div className="palette-head">
          <input
            ref={inputRef}
            className="palette-input"
            type="text"
            role="combobox"
            aria-expanded="true"
            aria-controls="palette-listbox"
            aria-label="Search commands"
            placeholder="Type a command, demo, signal, layout preset, or Ollama action…"
            value={query}
            onChange={(e) => {
              setQuery(e.target.value);
              setActiveIdx(0);
            }}
          />
          <span className="muted small mono">Esc</span>
        </div>

        <div id="palette-listbox" className="palette-list" role="listbox" aria-label="Matching commands">
          {filtered.length === 0 ? (
            <p className="empty small">No matching commands.</p>
          ) : (
            filtered.map((cmd, idx) => (
              <div
                key={cmd.id}
                role="option"
                aria-selected={idx === activeIdx}
                className={`palette-item ${idx === activeIdx ? "active" : ""}`}
                onMouseEnter={() => setActiveIdx(idx)}
                onClick={() => execute(cmd)}
              >
                <span className="palette-group">{cmd.group}</span>
                <span className="palette-label">{cmd.label}</span>
                {cmd.detail && <span className="muted small mono ellipsis">{cmd.detail}</span>}
                <span className="spacer" />
                {cmd.shortcut && <kbd className="palette-kbd mono">{cmd.shortcut}</kbd>}
              </div>
            ))
          )}
        </div>
      </div>
    </div>
  );
}
