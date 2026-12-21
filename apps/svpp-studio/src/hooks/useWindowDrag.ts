/**
 * Unmount-safe window pointer drag listener hook.
 *
 * Manages `window` `mousemove` and `mouseup` listeners for splitters and
 * custom scrollbar thumbs so closing or unmounting a pane mid-drag never
 * leaks global event listeners.
 */

import { useCallback, useEffect, useRef } from "react";

/** Handlers supplied when starting a window-level pointer drag gesture. */
export interface WindowDragHandlers {
  /** Invoked on every `window` `mousemove` while the drag is active. */
  onMove: (ev: MouseEvent) => void;
  /** Optional callback invoked when the drag ends via `mouseup` or unmount cleanup. */
  onEnd?: (ev?: MouseEvent) => void;
}

/** Return value of {@link useWindowDrag}. */
export interface WindowDragController {
  /** Begins a window-level drag, cancelling any prior active drag first. */
  startDrag: (handlers: WindowDragHandlers) => void;
  /** Immediately detaches active window listeners without waiting for `mouseup`. */
  cancelDrag: () => void;
}

/**
 * Registers unmount-safe `window` `mousemove`/`mouseup` drag listeners.
 *
 * @returns Controller with `startDrag` and `cancelDrag` callbacks.
 */
export function useWindowDrag(): WindowDragController {
  const cleanupRef = useRef<(() => void) | null>(null);

  const cancelDrag = useCallback(() => {
    const cleanup = cleanupRef.current;
    cleanupRef.current = null;
    cleanup?.();
  }, []);

  const startDrag = useCallback(
    ({ onMove, onEnd }: WindowDragHandlers) => {
      cancelDrag();
      const handleMove = (ev: MouseEvent) => {
        onMove(ev);
      };
      const detach = () => {
        window.removeEventListener("mousemove", handleMove);
        window.removeEventListener("mouseup", handleUp);
      };
      const handleUp = (ev: MouseEvent) => {
        detach();
        if (cleanupRef.current === cancel) {
          cleanupRef.current = null;
        }
        onEnd?.(ev);
      };
      const cancel = () => {
        detach();
        onEnd?.();
      };
      cleanupRef.current = cancel;
      window.addEventListener("mousemove", handleMove);
      window.addEventListener("mouseup", handleUp);
    },
    [cancelDrag],
  );

  useEffect(() => {
    return () => {
      cancelDrag();
    };
  }, [cancelDrag]);

  return { startDrag, cancelDrag };
}
