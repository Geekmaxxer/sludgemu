import { useEffect, useRef, useState } from "react";
import type { ReactNode } from "react";
import { cn } from "@/lib/utils";

interface VirtualListProps<T> {
  items: T[];
  rowHeight: number;
  className?: string;
  empty?: ReactNode;
  renderRow: (item: T, index: number) => ReactNode;
}

/**
 * Fixed-height windowing with overscan. The scroll root is always mounted
 * (also while the list is empty), so the ResizeObserver is attached from
 * the first frame and an empty-to-nonempty transition measures correctly.
 * No polling: scroll and resize observers are the only inputs.
 */
export function VirtualList<T>({ items, rowHeight, className, empty, renderRow }: VirtualListProps<T>) {
  const rootRef = useRef<HTMLDivElement | null>(null);
  const [scrollTop, setScrollTop] = useState(0);
  const [viewportHeight, setViewportHeight] = useState(0);

  useEffect(() => {
    const el = rootRef.current;
    if (!el) return;
    const observer = new ResizeObserver(() => setViewportHeight(el.clientHeight));
    observer.observe(el);
    setViewportHeight(el.clientHeight);
    return () => observer.disconnect();
  }, []);

  const overscan = 4;
  const start = Math.max(0, Math.floor(scrollTop / rowHeight) - overscan);
  const end = Math.min(items.length, Math.ceil((scrollTop + viewportHeight) / rowHeight) + overscan);
  const rows: ReactNode[] = [];
  for (let i = start; i < end; i++) {
    const item = items[i];
    rows.push(
      <div
        key={i}
        className="absolute inset-x-0"
        style={{
          height: rowHeight,
          transform: "translateY(" + i * rowHeight + "px)",
        }}
      >
        {renderRow(item, i)}
      </div>
    );
  }

  return (
    <div
      ref={rootRef}
      className={cn("relative overflow-y-auto", className)}
      onScroll={(e) => setScrollTop(e.currentTarget.scrollTop)}
    >
      {items.length === 0 ? (
        empty
      ) : (
        <div className="relative w-full" style={{ height: items.length * rowHeight }}>
          {rows}
        </div>
      )}
    </div>
  );
}
