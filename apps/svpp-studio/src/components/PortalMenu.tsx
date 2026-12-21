// Viewport-clamped Portal menu & context-menu primitive.
// Renders into `document.body` via `createPortal` at `z-index: 10000` so menus
// and popovers are NEVER clipped by ancestor `overflow` or occluded behind
// Dockview pane headers / drop-target containers.

import { useEffect, useLayoutEffect, useRef, useState } from "react";
import { createPortal } from "react-dom";

/** Bounding rectangle of an anchor element used to position a {@link PortalMenu}. */
export interface PortalAnchorRect {
  left: number;
  top: number;
  right: number;
  bottom: number;
  width: number;
  height: number;
}

/** Props for {@link PortalMenu}. */
export interface PortalMenuProps {
  open: boolean;
  onClose: () => void;
  anchorEl?: HTMLElement | null;
  anchorRect?: PortalAnchorRect | null;
  position?: { x: number; y: number } | null;
  placement?: "bottom-start" | "top-start" | "pointer";
  ignoreOutsideRef?: React.RefObject<HTMLElement | null>;
  returnFocusEl?: HTMLElement | null;
  closeOnOutsideClick?: boolean;
  closeOnEscape?: boolean;
  closeOnResize?: boolean;
  role?: string;
  ariaLabel?: string;
  testId?: string;
  className?: string;
  minWidth?: number;
  maxWidth?: number;
  zIndex?: number;
  menuRef?: React.MutableRefObject<HTMLDivElement | null>;
  onKeyDown?: React.KeyboardEventHandler<HTMLDivElement>;
  children: React.ReactNode;
}

const VIEWPORT_MARGIN = 6;
const ANCHOR_GAP = 3;

/**
 * Computes viewport-clamped `(left, top, maxHeight)` coordinates for a portal
 * menu, flipping above or below its anchor when space is constrained.
 */
export function computeClampedMenuPosition(params: {
  anchorRect?: PortalAnchorRect | null;
  position?: { x: number; y: number } | null;
  placement: "bottom-start" | "top-start" | "pointer";
  menuWidth: number;
  menuHeight: number;
  viewportWidth: number;
  viewportHeight: number;
  margin?: number;
}): { left: number; top: number; maxHeight?: number } {
  const {
    anchorRect,
    position,
    placement,
    menuWidth,
    menuHeight,
    viewportWidth,
    viewportHeight,
    margin = VIEWPORT_MARGIN,
  } = params;

  let left = margin;
  let top = margin;

  if (placement === "pointer" && position) {
    left = position.x;
    top = position.y;
  } else if (anchorRect) {
    left = anchorRect.left;
    if (placement === "top-start") {
      top = anchorRect.top - menuHeight - ANCHOR_GAP;
    } else {
      top = anchorRect.bottom + ANCHOR_GAP;
    }
  } else if (position) {
    left = position.x;
    top = position.y;
  }

  // Flip vertically if anchored below and overflowing bottom while space above is better.
  if (
    anchorRect &&
    placement === "bottom-start" &&
    viewportHeight > 0 &&
    menuHeight > 0 &&
    top + menuHeight > viewportHeight - margin
  ) {
    const aboveTop = anchorRect.top - menuHeight - ANCHOR_GAP;
    if (aboveTop >= margin) {
      top = aboveTop;
    }
  } else if (
    anchorRect &&
    placement === "top-start" &&
    viewportHeight > 0 &&
    menuHeight > 0 &&
    top < margin
  ) {
    const belowTop = anchorRect.bottom + ANCHOR_GAP;
    if (belowTop + menuHeight <= viewportHeight - margin) {
      top = belowTop;
    }
  }

  if (viewportWidth > 0 && menuWidth > 0) {
    const maxLeft = Math.max(margin, viewportWidth - menuWidth - margin);
    left = Math.min(Math.max(margin, left), maxLeft);
  } else {
    left = Math.max(0, left);
  }

  if (viewportHeight > 0 && menuHeight > 0) {
    const maxTop = Math.max(margin, viewportHeight - menuHeight - margin);
    top = Math.min(Math.max(margin, top), maxTop);
  } else {
    top = Math.max(0, top);
  }

  const maxHeight =
    viewportHeight > 0 ? Math.max(120, viewportHeight - margin * 2) : undefined;

  return { left: Math.round(left), top: Math.round(top), maxHeight };
}

/**
 * Viewport-clamped React portal menu rendered directly into `document.body`
 * at `z-index: 10000` so dropdowns and context menus are never occluded.
 */
export function PortalMenu({
  open,
  onClose,
  anchorEl = null,
  anchorRect = null,
  position = null,
  placement,
  ignoreOutsideRef,
  returnFocusEl,
  closeOnOutsideClick = true,
  closeOnEscape = true,
  closeOnResize = true,
  role = "menu",
  ariaLabel,
  testId = "portal-menu",
  className = "",
  minWidth,
  maxWidth,
  zIndex = 10000,
  menuRef,
  onKeyDown,
  children,
}: PortalMenuProps) {
  const internalRef = useRef<HTMLDivElement | null>(null);
  const resolvedPlacement: "bottom-start" | "top-start" | "pointer" =
    placement ?? (position ? "pointer" : "bottom-start");

  const [coords, setCoords] = useState<{ left: number; top: number; maxHeight?: number }>(() => {
    const rect = anchorRect ?? (anchorEl ? anchorEl.getBoundingClientRect() : null);
    return computeClampedMenuPosition({
      anchorRect: rect,
      position,
      placement: resolvedPlacement,
      menuWidth: minWidth ?? 220,
      menuHeight: 0,
      viewportWidth: typeof window !== "undefined" ? window.innerWidth : 0,
      viewportHeight: typeof window !== "undefined" ? window.innerHeight : 0,
    });
  });

  const setRefs = (el: HTMLDivElement | null) => {
    internalRef.current = el;
    if (menuRef) {
      menuRef.current = el;
    }
  };

  useLayoutEffect(() => {
    if (!open) return;
    const el = internalRef.current;
    const rect = anchorRect ?? (anchorEl ? anchorEl.getBoundingClientRect() : null);
    const measured = el ? el.getBoundingClientRect() : { width: minWidth ?? 220, height: 0 };
    const next = computeClampedMenuPosition({
      anchorRect: rect,
      position,
      placement: resolvedPlacement,
      menuWidth: measured.width || minWidth || 220,
      menuHeight: measured.height,
      viewportWidth: typeof window !== "undefined" ? window.innerWidth : 0,
      viewportHeight: typeof window !== "undefined" ? window.innerHeight : 0,
    });
    setCoords(next);
  }, [open, anchorEl, anchorRect, position?.x, position?.y, resolvedPlacement, minWidth]);

  useEffect(() => {
    if (!open) return;

    const isInsideIgnored = (target: EventTarget | null) => {
      if (!(target instanceof Node)) return false;
      if (internalRef.current?.contains(target)) return true;
      if (anchorEl?.contains(target)) return true;
      if (ignoreOutsideRef?.current?.contains(target)) return true;
      return false;
    };

    const onOutside = (e: Event) => {
      if (!closeOnOutsideClick) return;
      if (isInsideIgnored(e.target)) return;
      onClose();
    };

    const onEsc = (e: KeyboardEvent) => {
      if (!closeOnEscape || e.key !== "Escape") return;
      e.preventDefault();
      e.stopPropagation();
      const targetFocus = returnFocusEl ?? anchorEl;
      onClose();
      targetFocus?.focus();
    };

    const onWinResize = () => {
      if (!closeOnResize) return;
      onClose();
    };

    document.addEventListener("pointerdown", onOutside, true);
    document.addEventListener("mousedown", onOutside, true);
    document.addEventListener("keydown", onEsc, true);
    window.addEventListener("resize", onWinResize);
    return () => {
      document.removeEventListener("pointerdown", onOutside, true);
      document.removeEventListener("mousedown", onOutside, true);
      document.removeEventListener("keydown", onEsc, true);
      window.removeEventListener("resize", onWinResize);
    };
  }, [
    open,
    onClose,
    anchorEl,
    ignoreOutsideRef,
    returnFocusEl,
    closeOnOutsideClick,
    closeOnEscape,
    closeOnResize,
  ]);

  if (!open || typeof document === "undefined") return null;

  return createPortal(
    <div
      ref={setRefs}
      role={role}
      aria-label={ariaLabel}
      data-testid={testId}
      data-portal-menu="true"
      className={`portal-menu ${className}`.trim()}
      style={{
        position: "fixed",
        left: `${coords.left}px`,
        top: `${coords.top}px`,
        zIndex,
        minWidth: minWidth ? `${minWidth}px` : undefined,
        maxWidth: maxWidth ? `${maxWidth}px` : undefined,
        maxHeight: coords.maxHeight ? `${coords.maxHeight}px` : undefined,
      }}
      onKeyDown={onKeyDown}
    >
      {children}
    </div>,
    document.body,
  );
}
