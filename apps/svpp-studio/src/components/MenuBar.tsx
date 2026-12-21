// Unified macOS-native dense top MenuBar & Toolbar shell with
// D3 `SvppLogo`, Portal-rendered keyboard-navigable menus (never occluded
// behind Dockview pane headers), and responsive inline segmented toolbar slot.

import { useEffect, useLayoutEffect, useMemo, useRef, useState } from "react";
import { backend, isTauriRuntime } from "../backend";
import { SvppLogo } from "./Logo";
import { PortalMenu } from "./PortalMenu";

/** Single menu action entry or divider rendered inside {@link MenuBar}. */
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

/** Top-level dropdown menu definition for {@link MenuBar}. */
export interface MenuDef {
  label: string;
  items: MenuItem[];
}

/**
 * Top application menu bar and inline toolbar host with portal-rendered
 * keyboard-navigable menus and macOS titlebar inset support.
 */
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

  const refreshHandlerRef = useRef<(() => void) | undefined>(undefined);
  const saveLayoutHandlerRef = useRef<(() => void) | undefined>(undefined);

  // Enrich the app's File menu with App Sandbox native Open Folder & Save Layout As items
  // while leaving minimal unit-test menu fixtures and all Track 4 PortalMenu contracts intact.
  const effectiveMenus: MenuDef[] = useMemo(() => {
    refreshHandlerRef.current = undefined;
    saveLayoutHandlerRef.current = undefined;
    return menus.map((m) => {
      if (m.label !== "File") return m;
      const refreshItem = m.items.find((it) => !("sep" in it) && it.label === "Refresh Workspace");
      const saveItem = m.items.find(
        (it) =>
          !("sep" in it) &&
          (it.label.startsWith("Save Waveform Layout") ||
            it.label.startsWith("Save svWave Layout")),
      );
      const hasOpenFile = m.items.some((it) => !("sep" in it) && it.label.startsWith("Open File"));
      const hasOpenFolder = m.items.some(
        (it) => !("sep" in it) && it.label.startsWith("Open Folder"),
      );
      const hasSaveAs = m.items.some(
        (it) => !("sep" in it) && it.label.startsWith("Save Layout As"),
      );
      if (refreshItem && !("sep" in refreshItem)) {
        refreshHandlerRef.current = refreshItem.onClick;
      }
      if (saveItem && !("sep" in saveItem)) {
        saveLayoutHandlerRef.current = saveItem.onClick;
      }
      if (!hasOpenFile || (hasOpenFolder && hasSaveAs)) {
        return m;
      }
      const nextItems: MenuItem[] = [];
      for (const it of m.items) {
        nextItems.push(it);
        if (!("sep" in it) && !hasOpenFolder && it.label.startsWith("Open File")) {
          nextItems.push({
            label: "Open Folder…",
            keys: "⇧⌘O",
            onClick: () => {
              void (async () => {
                const folder = await backend.pickNativeFolder();
                if (folder) {
                  await backend.openFolder(folder);
                  refreshHandlerRef.current?.();
                }
              })();
            },
          });
        }
        if (
          !("sep" in it) &&
          !hasSaveAs &&
          (it.label.startsWith("Save Waveform Layout") ||
            it.label.startsWith("Save svWave Layout"))
        ) {
          nextItems.push({
            label: "Save Layout As…",
            keys: "⇧⌘S",
            onClick: () => {
              if (saveLayoutHandlerRef.current) {
                saveLayoutHandlerRef.current();
              } else if (isTauriRuntime()) {
                void backend.saveLayoutAs();
              }
            },
          });
        }
      }
      return { ...m, items: nextItems };
    });
  }, [menus]);

  // Listen for native macOS NSMenu / Finder openURLs custom events dispatched by WKWebView host.
  useEffect(() => {
    const onNativeWorkspaceChanged = () => {
      refreshHandlerRef.current?.();
    };
    const onNativeSaveLayout = () => {
      if (saveLayoutHandlerRef.current) {
        saveLayoutHandlerRef.current();
      } else if (isTauriRuntime()) {
        void backend.saveLayoutAs();
      }
    };
    window.addEventListener("svpp:native-workspace-changed", onNativeWorkspaceChanged);
    window.addEventListener("svpp:native-save-layout", onNativeSaveLayout);
    return () => {
      window.removeEventListener("svpp:native-workspace-changed", onNativeWorkspaceChanged);
      window.removeEventListener("svpp:native-save-layout", onNativeSaveLayout);
    };
  }, []);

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
    if (!effectiveMenus.length) return;
    const next = effectiveMenus[(curIdx + delta + effectiveMenus.length) % effectiveMenus.length];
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
  const openIdx = open ? effectiveMenus.findIndex((m) => m.label === open) : -1;
  const activeMenu = openIdx >= 0 ? effectiveMenus[openIdx] : null;

  const isInteractiveTitlebarTarget = (target: EventTarget | null): boolean => {
    const el =
      target instanceof Element
        ? target
        : target instanceof Node
          ? target.parentElement
          : null;
    if (!el) return false;
    return Boolean(
      el.closest(
        'button, input, select, textarea, a, label, [role="menuitem"], [role="button"], .ico-btn, .seg-group, .menubar-menus, .driver-pill, .cursor-pill, .sim-clock-pill',
      ),
    );
  };

  const postNativeWindowAction = (action: "startDragging" | "toggleZoom" | "toggleFullScreen") => {
    if (!macOverlay) return;
    if (
      action === "startDragging" &&
      typeof document !== "undefined" &&
      document.documentElement?.dataset?.fullscreen === "true"
    ) {
      return;
    }
    const w = window as unknown as {
      webkit?: { messageHandlers?: { svppWindow?: { postMessage: (msg: unknown) => void } } };
    };
    w.webkit?.messageHandlers?.svppWindow?.postMessage({ action });
  };

  return (
    <header
      className={`menubar unified-toolbar ${macOverlay ? "mac-overlay" : ""}`}
      data-testid="unified-top-toolbar"
      onMouseDown={(e) => {
        if (e.button === 0 && e.detail <= 1 && !isInteractiveTitlebarTarget(e.target)) {
          postNativeWindowAction("startDragging");
        }
      }}
      onDoubleClick={(e) => {
        if (!isInteractiveTitlebarTarget(e.target)) {
          postNativeWindowAction("toggleZoom");
        }
      }}
      {...dragProps}
    >
      <div className="menubar-leading">
        <span className="menubar-brand" title="SV++ Verification Workbench" {...dragProps}>
          <SvppLogo size={22} />
          <span className="brand-name strong">SV++</span>
        </span>
        <div ref={menusRef} role="menubar" aria-label="Main menu" className="menubar-menus">
          {effectiveMenus.map((m, idx) => (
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
