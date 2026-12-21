import { useCallback, useEffect, useState, type KeyboardEvent, type RefObject } from "react";

/** Configuration options for {@link useListKeyboardNav}. */
export interface UseListKeyboardNavOptions<T> {
  items: readonly T[];
  onActivate?: (item: T, index: number) => void;
  filterRef?: RefObject<HTMLInputElement | null>;
}

/** Return value of {@link useListKeyboardNav}. */
export interface UseListKeyboardNavResult {
  activeIdx: number;
  setActiveIdx: (idx: number) => void;
  onKeyDown: (e: KeyboardEvent<HTMLElement>) => void;
}

/**
 * Shared keyboard navigation hook for dockable inspector panels
 * (`svCov`, `svPower`, `svAssert`, `svDiag`, `svDebug`, `svUVM`, `svConsole`):
 * - ArrowDown / ArrowUp / Home / End walk rows with wrap/clamp
 * - Enter / Space activates the focused row (jump to source/wave, inspect)
 * - `/` or Cmd/Ctrl+F focuses an optional filter input
 */
export function useListKeyboardNav<T>({
  items,
  onActivate,
  filterRef,
}: UseListKeyboardNavOptions<T>): UseListKeyboardNavResult {
  const [activeIdx, setActiveIdx] = useState(0);

  useEffect(() => {
    setActiveIdx((prev) => {
      if (items.length === 0) return 0;
      return Math.max(0, Math.min(prev, items.length - 1));
    });
  }, [items.length]);

  const onKeyDown = useCallback(
    (e: KeyboardEvent<HTMLElement>) => {
      const target = e.target as HTMLElement | null;
      const tag = target?.tagName;
      const isInput = tag === "INPUT" || tag === "TEXTAREA" || tag === "SELECT";
      const mod = e.metaKey || e.ctrlKey;

      if (isInput) return;

      if (
        filterRef?.current &&
        ((!mod && !e.altKey && e.key === "/") || (mod && !e.altKey && e.key.toLowerCase() === "f"))
      ) {
        e.preventDefault();
        e.stopPropagation();
        filterRef.current.focus();
        filterRef.current.select();
        return;
      }

      if (mod || e.altKey || items.length === 0) return;

      if (e.key === "ArrowDown") {
        e.preventDefault();
        setActiveIdx((prev) => Math.min(items.length - 1, prev + 1));
        return;
      }
      if (e.key === "ArrowUp") {
        e.preventDefault();
        setActiveIdx((prev) => Math.max(0, prev - 1));
        return;
      }
      if (e.key === "Home") {
        e.preventDefault();
        setActiveIdx(0);
        return;
      }
      if (e.key === "End") {
        e.preventDefault();
        setActiveIdx(items.length - 1);
        return;
      }
      if ((e.key === "Enter" || e.key === " ") && onActivate) {
        const clamped = Math.max(0, Math.min(activeIdx, items.length - 1));
        const item = items[clamped];
        if (item !== undefined) {
          e.preventDefault();
          onActivate(item, clamped);
        }
      }
    },
    [items, activeIdx, onActivate, filterRef],
  );

  return { activeIdx, setActiveIdx, onKeyDown };
}
