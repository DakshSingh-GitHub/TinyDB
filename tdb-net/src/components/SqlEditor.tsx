"use client";

import React, { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  SQL_KEYWORDS,
  SQL_TYPES,
  tokenizeSql,
  type SqlTokenKind,
} from "@/lib/sql-highlight";
import type { SchemaInfo } from "@/lib/types";

interface SqlEditorProps {
  value: string;
  onChange: (next: string) => void;
  onRunAll: () => void;
  onRunSelected: (selectedText: string) => void;
  textareaRef: React.RefObject<HTMLTextAreaElement | null>;
  schema?: SchemaInfo | null;
  autocompleteEnabled?: boolean;
  fontSize?: number;
  tabSize?: number;
  showLineNumbers?: boolean;
}

interface CompletionItem {
  label: string;
  kind: "TABLE" | "COLUMN" | "INDEX" | "KEYWORD" | "TYPE";
  detail?: string;
}

interface CompletionState {
  items: CompletionItem[];
  replaceStart: number;
  replaceEnd: number;
  activeIndex: number;
  top: number;
  left: number;
}

const TOKEN_STYLE: Record<SqlTokenKind, React.CSSProperties> = {
  keyword: { color: "var(--syn-keyword)", fontWeight: 600 },
  type: { color: "var(--syn-type)", fontWeight: 500 },
  string: { color: "var(--syn-string)" },
  quoted: { color: "var(--syn-type)" },
  number: { color: "var(--syn-number)" },
  comment: { color: "var(--syn-comment)", fontStyle: "italic" },
  operator: { color: "var(--syn-operator)" },
  plain: { color: "var(--text-primary)" },
};

const KIND_COLOR: Record<CompletionItem["kind"], string> = {
  TABLE: "var(--accent)",
  COLUMN: "var(--syn-type)",
  INDEX: "var(--syn-number)",
  KEYWORD: "var(--syn-keyword)",
  TYPE: "var(--syn-type)",
};

function computeCompletions(
  sql: string,
  cursor: number,
  schema: SchemaInfo | null | undefined,
  forceOpen: boolean
): { items: CompletionItem[]; replaceStart: number; replaceEnd: number } | null {
  const before = sql.slice(0, cursor);

  // Check for `tableName.prefix`
  const dotMatch = /([A-Za-z_][A-Za-z0-9_]*)\.([A-Za-z0-9_]*)$/.exec(before);
  if (dotMatch) {
    const tableName = dotMatch[1].toLowerCase();
    const colPrefix = dotMatch[2].toLowerCase();
    const replaceStart = cursor - dotMatch[2].length;
    const table = schema?.tables.find((t) => t.name.toLowerCase() === tableName);
    if (!table) return null;

    const items: CompletionItem[] = table.columns
      .filter((c) => c.name.toLowerCase().startsWith(colPrefix))
      .map((c) => ({
        label: c.name,
        kind: "COLUMN",
        detail: `${c.type}${c.primaryKey ? " PK" : c.indexed ? " IDX" : ""}`,
      }));
    return items.length > 0 ? { items: items.slice(0, 12), replaceStart, replaceEnd: cursor } : null;
  }

  // Regular identifier/keyword prefix
  const wordMatch = /([A-Za-z_][A-Za-z0-9_]*)$/.exec(before);
  const prefix = wordMatch ? wordMatch[1] : "";
  if (!forceOpen && prefix.length === 0) {
    return null;
  }

  const lowerPrefix = prefix.toLowerCase();
  const replaceStart = cursor - prefix.length;

  // Detect table-expecting context (e.g. after FROM, JOIN, INTO, UPDATE, TABLE)
  const contextBeforeWord = before.slice(0, replaceStart).trimEnd();
  const expectsTable = /\b(FROM|JOIN|INTO|UPDATE|TABLE|ON)\s*$/i.test(contextBeforeWord);

  const candidates: CompletionItem[] = [];
  const seen = new Set<string>();

  const pushUnique = (item: CompletionItem) => {
    const key = `${item.kind}:${item.label.toLowerCase()}`;
    if (seen.has(key)) return;
    seen.add(key);
    candidates.push(item);
  };

  // Tables
  for (const t of schema?.tables ?? []) {
    if (t.name.toLowerCase().startsWith(lowerPrefix)) {
      pushUnique({
        label: t.name,
        kind: "TABLE",
        detail: `${t.columns.length} col(s)`,
      });
    }
  }

  // Columns (when not strictly expecting a table name, or if prefix is non-empty)
  if (!expectsTable) {
    for (const t of schema?.tables ?? []) {
      for (const c of t.columns) {
        if (c.name.toLowerCase().startsWith(lowerPrefix)) {
          pushUnique({
            label: c.name,
            kind: "COLUMN",
            detail: `${t.name} (${c.type}${c.primaryKey ? " PK" : ""})`,
          });
        }
      }
    }
    for (const idx of schema?.indexes ?? []) {
      if (idx.name.toLowerCase().startsWith(lowerPrefix)) {
        pushUnique({
          label: idx.name,
          kind: "INDEX",
          detail: `${idx.tableName}.${idx.columnName}`,
        });
      }
    }
    for (const kw of SQL_KEYWORDS) {
      if (kw.toLowerCase().startsWith(lowerPrefix)) {
        pushUnique({ label: kw, kind: "KEYWORD" });
      }
    }
    for (const ty of SQL_TYPES) {
      if (ty.toLowerCase().startsWith(lowerPrefix)) {
        pushUnique({ label: ty, kind: "TYPE" });
      }
    }
  } else {
    // Still include matching keywords if user is typing e.g. IF EXISTS
    for (const kw of SQL_KEYWORDS) {
      if (lowerPrefix.length > 0 && kw.toLowerCase().startsWith(lowerPrefix)) {
        pushUnique({ label: kw, kind: "KEYWORD" });
      }
    }
  }

  if (candidates.length === 0) return null;
  // Don't pop up if the only match is already typed verbatim (unless forced with Ctrl+Space)
  if (
    !forceOpen &&
    candidates.length === 1 &&
    candidates[0].label.toLowerCase() === lowerPrefix
  ) {
    return null;
  }

  return { items: candidates.slice(0, 12), replaceStart, replaceEnd: cursor };
}

export function SqlEditor({
  value,
  onChange,
  onRunAll,
  onRunSelected,
  textareaRef,
  schema,
  autocompleteEnabled = true,
  fontSize = 12.5,
  tabSize = 2,
  showLineNumbers = true,
}: SqlEditorProps) {
  const gutterRef = useRef<HTMLDivElement>(null);
  const highlightRef = useRef<HTMLPreElement>(null);
  const containerRef = useRef<HTMLDivElement>(null);
  const [completion, setCompletion] = useState<CompletionState | null>(null);
  const [activeLine, setActiveLine] = useState<number>(0);
  const [scrollTop, setScrollTop] = useState<number>(0);

  const syncActiveLine = useCallback((text: string, cursor: number) => {
    const lineIdx = text.slice(0, cursor).split("\n").length - 1;
    setActiveLine(lineIdx);
  }, []);

  const lineCount = useMemo(() => {
    const count = value.split("\n").length;
    return Math.max(count, 20);
  }, [value]);

  const tokens = useMemo(() => tokenizeSql(value), [value]);

  const lineHeightPx = fontSize * 1.55;

  const updateCompletionForCursor = useCallback(
    (nextValue: string, cursor: number, forceOpen = false) => {
      if (!autocompleteEnabled) {
        setCompletion(null);
        return;
      }
      const result = computeCompletions(nextValue, cursor, schema, forceOpen);
      if (!result) {
        setCompletion(null);
        return;
      }

      const ta = textareaRef.current;
      const beforeCursor = nextValue.slice(0, cursor);
      const lines = beforeCursor.split("\n");
      const lineIdx = lines.length - 1;
      const colIdx = lines[lineIdx].length;

      const lineHeight = lineHeightPx;
      const charWidth = fontSize * 0.602;
      const rawTop = 8 + (lineIdx + 1) * lineHeight - (ta?.scrollTop ?? 0);
      const rawLeft = 12 + colIdx * charWidth - (ta?.scrollLeft ?? 0);

      const maxWidth = (containerRef.current?.clientWidth ?? 500) - 270;
      const maxHeight = (containerRef.current?.clientHeight ?? 300) - 180;

      setCompletion({
        ...result,
        activeIndex: 0,
        top: Math.max(8, Math.min(rawTop, Math.max(8, maxHeight))),
        left: Math.max(8, Math.min(rawLeft, Math.max(8, maxWidth))),
      });
    },
    [autocompleteEnabled, fontSize, lineHeightPx, schema, textareaRef]
  );

  useEffect(() => {
    if (!autocompleteEnabled) {
      setCompletion(null);
    }
  }, [autocompleteEnabled]);

  const acceptCompletion = useCallback(
    (item: CompletionItem) => {
      if (!completion) return;
      const next =
        value.slice(0, completion.replaceStart) +
        item.label +
        value.slice(completion.replaceEnd);
      const nextCursor = completion.replaceStart + item.label.length;
      onChange(next);
      setCompletion(null);
      requestAnimationFrame(() => {
        const ta = textareaRef.current;
        if (ta) {
          ta.focus();
          ta.selectionStart = ta.selectionEnd = nextCursor;
        }
      });
    },
    [completion, onChange, textareaRef, value]
  );

  useEffect(() => {
    const onDocDown = (e: MouseEvent) => {
      if (containerRef.current && !containerRef.current.contains(e.target as Node)) {
        setCompletion(null);
      }
    };
    document.addEventListener("mousedown", onDocDown);
    return () => document.removeEventListener("mousedown", onDocDown);
  }, []);

  const handleScroll = () => {
    const ta = textareaRef.current;
    if (!ta) return;
    setScrollTop(ta.scrollTop);
    if (gutterRef.current) {
      gutterRef.current.scrollTop = ta.scrollTop;
    }
    if (highlightRef.current) {
      highlightRef.current.scrollTop = ta.scrollTop;
      highlightRef.current.scrollLeft = ta.scrollLeft;
    }
    setCompletion(null);
  };

  const handleKeyDown = (e: React.KeyboardEvent<HTMLTextAreaElement>) => {
    // Ctrl+Space opens autocomplete manually
    if (e.ctrlKey && e.code === "Space") {
      e.preventDefault();
      updateCompletionForCursor(value, e.currentTarget.selectionStart, true);
      return;
    }

    // Cmd/Ctrl + Shift + Enter runs selected (or buffer)
    // Cmd/Ctrl + Enter runs all statements
    if ((e.metaKey || e.ctrlKey) && e.key === "Enter") {
      e.preventDefault();
      setCompletion(null);
      if (e.shiftKey) {
        const el = textareaRef.current;
        if (el && el.selectionStart !== el.selectionEnd) {
          const selected = value.slice(el.selectionStart, el.selectionEnd).trim();
          if (selected) {
            onRunSelected(selected);
            return;
          }
        }
        onRunSelected(value);
        return;
      }
      onRunAll();
      return;
    }

    // Autocomplete popup navigation
    if (completion && completion.items.length > 0) {
      if (e.key === "ArrowDown") {
        e.preventDefault();
        setCompletion((prev) =>
          prev
            ? { ...prev, activeIndex: (prev.activeIndex + 1) % prev.items.length }
            : null
        );
        return;
      }
      if (e.key === "ArrowUp") {
        e.preventDefault();
        setCompletion((prev) =>
          prev
            ? {
                ...prev,
                activeIndex:
                  (prev.activeIndex - 1 + prev.items.length) % prev.items.length,
              }
            : null
        );
        return;
      }
      if (e.key === "Enter" || e.key === "Tab") {
        e.preventDefault();
        acceptCompletion(completion.items[completion.activeIndex]);
        return;
      }
      if (e.key === "Escape") {
        e.preventDefault();
        setCompletion(null);
        return;
      }
    }

    // Tab inserts configured spaces when autocomplete is closed
    if (e.key === "Tab") {
      e.preventDefault();
      const el = e.currentTarget;
      const start = el.selectionStart;
      const end = el.selectionEnd;
      const indent = " ".repeat(tabSize);
      const next = value.slice(0, start) + indent + value.slice(end);
      onChange(next);
      requestAnimationFrame(() => {
        el.selectionStart = el.selectionEnd = start + indent.length;
      });
    }
  };

  return (
    <div
      className="flex h-full min-h-0 flex-1 overflow-hidden"
      style={{ backgroundColor: "var(--bg-surface)" }}
    >
      {/* Line Number Gutter */}
      {showLineNumbers && (
        <div
          ref={gutterRef}
          aria-hidden="true"
          className="w-11 shrink-0 select-none overflow-hidden py-2 pr-2.5 text-right font-mono leading-[1.55]"
          style={{
            fontSize: `${fontSize}px`,
            backgroundColor: "var(--bg-subtle)",
            borderRight: "1px solid var(--border)",
            color: "var(--text-muted)",
          }}
        >
          {Array.from({ length: lineCount }, (_, idx) => (
            <div
              key={idx}
              style={{
                color: idx === activeLine ? "var(--text-primary)" : "var(--text-muted)",
                fontWeight: idx === activeLine ? 600 : 400,
              }}
            >
              {idx + 1}
            </div>
          ))}
        </div>
      )}

      {/* Synchronized Highlight + Input + Autocomplete Stack */}
      <div ref={containerRef} className="relative h-full min-h-0 flex-1 overflow-hidden">
        {/* Subtle Active Line Highlight */}
        <div
          aria-hidden="true"
          className="pointer-events-none absolute left-0 right-0"
          style={{
            top: `${8 + activeLine * lineHeightPx - scrollTop}px`,
            height: `${lineHeightPx}px`,
            backgroundColor: "var(--bg-subtle)",
          }}
        />

        {/* Syntax-highlighted mirror layer */}
        <pre
          ref={highlightRef}
          aria-hidden="true"
          className="pointer-events-none relative z-[1] m-0 h-full w-full overflow-hidden whitespace-pre px-3 py-2 font-mono leading-[1.55]"
          style={{ tabSize, fontSize: `${fontSize}px` }}
        >
          {tokens.map((tok, idx) => (
            <span key={idx} style={TOKEN_STYLE[tok.kind]}>
              {tok.text}
            </span>
          ))}
          {value.endsWith("\n") ? "\n" : null}
        </pre>

        {/* Transparent-text interactive textarea */}
        <textarea
          ref={textareaRef}
          value={value}
          onChange={(e) => {
            const nextVal = e.target.value;
            const cursor = e.target.selectionStart;
            onChange(nextVal);
            syncActiveLine(nextVal, cursor);
            updateCompletionForCursor(nextVal, cursor, false);
          }}
          onScroll={handleScroll}
          onKeyDown={handleKeyDown}
          onKeyUp={(e) => syncActiveLine(value, e.currentTarget.selectionStart)}
          onClick={(e) => {
            setCompletion(null);
            syncActiveLine(value, e.currentTarget.selectionStart);
          }}
          onFocus={(e) => syncActiveLine(value, e.currentTarget.selectionStart)}
          wrap="off"
          spellCheck={false}
          autoCapitalize="off"
          autoCorrect="off"
          placeholder="-- Write SQL statements here. Press Cmd/Ctrl+Enter to execute."
          className="absolute inset-0 z-[2] h-full w-full resize-none overflow-auto border-0 bg-transparent px-3 py-2 font-mono leading-[1.55] text-transparent outline-none"
          style={{
            caretColor: "var(--text-primary)",
            tabSize,
            fontSize: `${fontSize}px`,
          }}
        />

        {/* Quiet bottom-right shortcut hint */}
        <div
          aria-hidden="true"
          className="pointer-events-none absolute bottom-2 right-3 z-[3] rounded-[4px] px-1.5 py-0.5 font-mono text-[10.5px]"
          style={{
            color: "var(--text-muted)",
            backgroundColor: "var(--bg-subtle)",
            border: "1px solid var(--border)",
          }}
        >
          Cmd+Enter to run
        </div>

        {/* Autocomplete Popup */}
        {completion && completion.items.length > 0 && (
          <div
            role="listbox"
            className="absolute z-30 max-h-[210px] w-[264px] overflow-y-auto py-1 font-mono text-[12px] shadow-sm"
            style={{
              top: completion.top,
              left: completion.left,
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border-strong)",
              borderRadius: "6px",
            }}
          >
            {completion.items.map((item, idx) => {
              const active = idx === completion.activeIndex;
              return (
                <button
                  key={`${item.kind}-${item.label}-${idx}`}
                  type="button"
                  role="option"
                  aria-selected={active}
                  onMouseDown={(e) => {
                    e.preventDefault();
                    acceptCompletion(item);
                  }}
                  className="flex w-full items-center justify-between gap-2 px-2 py-1 text-left"
                  style={{
                    backgroundColor: active ? "var(--bg-active)" : "transparent",
                    color: "var(--text-primary)",
                  }}
                >
                  <span className="flex min-w-0 items-center gap-2">
                    <span
                      className="w-14 shrink-0 text-[10px] font-semibold"
                      style={{ color: KIND_COLOR[item.kind] }}
                    >
                      {item.kind}
                    </span>
                    <span className="truncate">{item.label}</span>
                  </span>
                  {item.detail && (
                    <span
                      className="shrink-0 truncate text-[10px]"
                      style={{ color: "var(--text-muted)" }}
                    >
                      {item.detail}
                    </span>
                  )}
                </button>
              );
            })}
          </div>
        )}
      </div>
    </div>
  );
}
