// Unified macOS-native dense top MenuBar & Toolbar shell with
// D3 `SvppLogo`, Portal-rendered keyboard-navigable menus (never occluded
// behind Dockview pane headers), and responsive inline segmented toolbar slot.

import { useLayoutEffect, useRef, useState } from "react";
import { SvppLogo } from "./Logo";
import { PortalMenu } from "./PortalMenu";

export type MenuItem =
  | {
      label: string;
      hint?: string;
      keys?: string;
      title?: string;
      onClick?: () => void;
      disabled?: boolean;
      checked?: boolean;
    }
  | { sep: true };

export interface MenuDef {
  label: string;
  items: MenuItem[];
}

export function MenuBar({
  menus,
  macOverlay,
  children,
}: {
  menus: MenuDef[];
  macOverlay?: boolean;
  children?: React.ReactNode;
}) {
  const [open, setOpen] = useState<string | null>(null);
  const menusRef = useRef<HTMLDivElement | null>(null);
  const titleRefs = useRef<Record<string, HTMLButtonElement | null>>({});
  const popRef = useRef<HTMLDivElement | null>(null);
  const focusPopOnOpen = useRef<"first" | "last" | null>(null);

  const enabledItems = () => [
    ...(popRef.current?.querySelectorAll<HTMLButtonElement>(".menu-item:not(:disabled)") ?? []),
  ];

  useLayoutEffect(() => {
    if (!open || !focusPopOnOpen.current) return;
    const edge = focusPopOnOpen.current;
    focusPopOnOpen.current = null;
    const items = enabledItems();
    if (!items.length) return;
    (edge === "first" ? items[0] : items[items.length - 1]).focus();
  }, [open]);

  const moveTopMenu = (curIdx: number, delta: number, openAndFocus: boolean) => {
    if (!menus.length) return;
    const next = menus[(curIdx + delta + menus.length) % menus.length];
    if (openAndFocus) {
      focusPopOnOpen.current = "first";
      setOpen(next.label);
    } else {
      titleRefs.current[next.label]?.focus();
    }
  };

  const onTitleKeyDown = (m: MenuDef, idx: number, e: React.KeyboardEvent<HTMLButtonElement>) => {
    if (e.key === "ArrowRight") {
      e.preventDefault();
      moveTopMenu(idx, 1, open !== null);
    } else if (e.key === "ArrowLeft") {
      e.preventDefault();
      moveTopMenu(idx, -1, open !== null);
    } else if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      const edge = e.key === "ArrowDown" ? "first" : "last";
      if (open === m.label) {
        const items = enabledItems();
        if (items.length) (edge === "first" ? items[0] : items[items.length - 1]).focus();
      } else {
        focusPopOnOpen.current = edge;
        setOpen(m.label);
      }
    }
  };

  const onPopKeyDown = (idx: number, e: React.KeyboardEvent<HTMLDivElement>) => {
    if (e.key === "ArrowRight") {
      e.preventDefault();
      moveTopMenu(idx, 1, true);
      return;
    }
    if (e.key === "ArrowLeft") {
      e.preventDefault();
      moveTopMenu(idx, -1, true);
      return;
    }
    if (e.key === "Tab") {
      setOpen(null);
      return;
    }
    if (e.key !== "ArrowDown" && e.key !== "ArrowUp" && e.key !== "Home" && e.key !== "End") return;
    e.preventDefault();
    const items = enabledItems();
    if (!items.length) return;
    const cur = items.indexOf(document.activeElement as HTMLButtonElement);
    const next =
      e.key === "Home"
        ? 0
        : e.key === "End"
          ? items.length - 1
          : e.key === "ArrowDown"
            ? (cur + 1) % items.length
            : (cur - 1 + items.length) % items.length;
    items[next]?.focus();
  };

  const dragProps = macOverlay ? { "data-tauri-drag-region": "" } : {};
  const openIdx = open ? menus.findIndex((m) => m.label === open) : -1;
  const activeMenu = openIdx >= 0 ? menus[openIdx] : null;

  return (
    <header
      className={`menubar unified-toolbar ${macOverlay ? "mac-overlay" : ""}`}
      data-testid="unified-top-toolbar"
      {...dragProps}
    >
      <div className="menubar-leading">
        <span className="menubar-brand" title="SV++ Verification Workbench" {...dragProps}>
          <SvppLogo size={22} />
          <span className="brand-name strong">SV++</span>
        </span>
        <div ref={menusRef} role="menubar" aria-label="Main menu" className="menubar-menus">
          {menus.map((m, idx) => (
            <div key={m.label} className="menu">
              <button
                ref={(el) => {
                  titleRefs.current[m.label] = el;
                }}
                type="button"
                className={`menu-title ${open === m.label ? "on" : ""}`}
                data-testid={`menu-trigger-${m.label}`}
                role="menuitem"
                aria-haspopup="true"
                aria-expanded={open === m.label}
                onClick={() => setOpen((o) => (o === m.label ? null : m.label))}
                onMouseEnter={() => open && setOpen(m.label)}
                onKeyDown={(e) => onTitleKeyDown(m, idx, e)}
              >
                {m.label}
              </button>
            </div>
          ))}
        </div>
      </div>
      <span className="vsep menubar-vsep" />
      <div className="unified-toolbar-body" role="toolbar" aria-label="Workbench controls">
        {children}
      </div>

      {activeMenu && (
        <PortalMenu
          open={true}
          onClose={() => setOpen(null)}
          anchorEl={titleRefs.current[activeMenu.label]}
          ignoreOutsideRef={menusRef}
          returnFocusEl={titleRefs.current[activeMenu.label]}
          role="menu"
          ariaLabel={activeMenu.label}
          testId={`menu-dropdown-${activeMenu.label}`}
          className="menu-pop"
          minWidth={230}
          menuRef={popRef}
          onKeyDown={(e) => onPopKeyDown(openIdx, e)}
        >
          {activeMenu.items.map((it, i) =>
            "sep" in it ? (
              <div key={i} className="menu-sep" role="separator" />
            ) : (
              <button
                key={i}
                type="button"
                role="menuitem"
                className="menu-item"
                disabled={it.disabled}
                title={it.title}
                onClick={() => {
                  setOpen(null);
                  it.onClick?.();
                }}
              >
                <span className="menu-check">{it.checked ? "✓" : ""}</span>
                <span>{it.label}</span>
                {it.hint && <span className="menu-hint mono">{it.hint}</span>}
                {it.keys && <span className="menu-keys mono">{it.keys}</span>}
              </button>
            ),
          )}
        </PortalMenu>
      )}
    </header>
  );
}
