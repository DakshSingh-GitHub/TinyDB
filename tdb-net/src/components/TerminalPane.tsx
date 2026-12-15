"use client";

import React, { useEffect, useRef, useState } from "react";
import { buildApiHeaders, formatBytes, type ClientSessionState } from "@/lib/client-api";
import type { QueryResultPayload, SchemaInfo, WireCell } from "@/lib/types";
import { useTheme } from "./ThemeProvider";

interface TerminalEntry {
  id: string;
  kind: "input" | "output" | "error" | "info";
  text: string;
}

interface TerminalPaneProps {
  session: ClientSessionState;
  schema: SchemaInfo | null;
  onSessionChange: (next: ClientSessionState) => void;
  onRefreshSchema: () => Promise<void> | void;
  onRunEditorSql: () => Promise<void> | void;
  onOpenSaveAs: () => void;
}

const HISTORY_KEY = "tdb-net-terminal-history";

function formatCellText(cell: WireCell): string {
  if (cell.type === "NULL" || cell.value === null) return "NULL";
  if (cell.type === "BOOL") return cell.value ? "TRUE" : "FALSE";
  return String(cell.value);
}

function formatAsciiTable(columns: string[], rows: WireCell[][]): string {
  if (columns.length === 0) return "(empty result set)";
  const strRows = rows.map((r) => r.map(formatCellText));
  const widths = columns.map((col, ci) => {
    let maxW = col.length;
    for (const r of strRows) {
      if ((r[ci]?.length ?? 0) > maxW) maxW = r[ci].length;
    }
    return Math.min(maxW, 48);
  });

  const pad = (val: string, w: number) =>
    val.length > w ? val.slice(0, Math.max(0, w - 1)) + "…" : val.padEnd(w, " ");

  const sep = "+" + widths.map((w) => "-".repeat(w + 2)).join("+") + "+";
  const header = "| " + columns.map((c, i) => pad(c, widths[i])).join(" | ") + " |";
  const body = strRows.map(
    (r) => "| " + columns.map((_, i) => pad(r[i] ?? "", widths[i])).join(" | ") + " |"
  );

  return [sep, header, sep, ...body, sep].join("\n");
}

const HELP_TEXT = `Dot (.) & Slash (/) Commands:
  .help   | /help              Show this help
  .tables | /tables            List tables in active database
  .schema | /schema [table]    Show schema for all tables or one table
  .indexes| /indexes           List indexes in active database
  .status | /status | .db      Show active DB, user, and connection info
  .ping   | /ping              Send PING frame to TinyDB server
  .open <path> | /open <path>  Open an existing .db file
  .new    | /new               Create a new temporary database
  .save   | /save              Checkpoint active DB (or Save As if TEMP)
  .saveas <path>               Save active DB to a permanent .db path
  .begin / .commit / .rollback Transaction control
  .run    | /run               Execute current SQL editor buffer
  .theme [light|dark]          Toggle or set Light/Dark theme
  .history| /history           Show command history
  .clear  | /clear             Clear terminal output

Any other input is executed directly as SQL against the active database.`;

export function TerminalPane({
  session,
  schema,
  onSessionChange,
  onRefreshSchema,
  onRunEditorSql,
  onOpenSaveAs,
}: TerminalPaneProps) {
  const { theme, setTheme, toggleTheme } = useTheme();
  const [entries, setEntries] = useState<TerminalEntry[]>([
    {
      id: "welcome",
      kind: "info",
      text: `Tdb Net Terminal — connected to ${session.host}:${session.port} as ${session.user}. Type .help or /help for commands.`,
    },
  ]);
  const [input, setInput] = useState("");
  const [running, setRunning] = useState(false);
  const [history, setHistory] = useState<string[]>(() => {
    if (typeof window === "undefined") return [];
    try {
      const raw = window.localStorage.getItem(HISTORY_KEY);
      return raw ? (JSON.parse(raw) as string[]) : [];
    } catch {
      return [];
    }
  });
  const [historyIdx, setHistoryIdx] = useState<number>(-1);
  const scrollRef = useRef<HTMLDivElement>(null);
  const inputRef = useRef<HTMLInputElement>(null);

  useEffect(() => {
    if (scrollRef.current) {
      scrollRef.current.scrollTop = scrollRef.current.scrollHeight;
    }
  }, [entries]);

  const appendEntry = (kind: TerminalEntry["kind"], text: string) => {
    setEntries((prev) => [
      ...prev.slice(-299),
      { id: `${Date.now()}-${Math.random().toString(36).slice(2, 7)}`, kind, text },
    ]);
  };

  const pushHistory = (cmd: string) => {
    setHistory((prev) => {
      const next = prev[0] === cmd ? prev : [cmd, ...prev].slice(0, 100);
      try {
        window.localStorage.setItem(HISTORY_KEY, JSON.stringify(next));
      } catch {
        // Ignore storage errors.
      }
      return next;
    });
    setHistoryIdx(-1);
  };

  const runSql = async (sqlText: string) => {
    const res = await fetch("/api/query", {
      method: "POST",
      headers: buildApiHeaders(session),
      body: JSON.stringify({ sql: sqlText }),
    });
    const data = (await res.json()) as {
      ok?: boolean;
      result?: QueryResultPayload;
      error?: string;
    };
    if (!data.result) {
      appendEntry("error", data.error || "Query execution failed");
      return;
    }
    const r = data.result;
    if (r.kind === "error") {
      appendEntry("error", `ERROR (${r.errorCode ?? -1}): ${r.message || "Unknown error"}`);
      return;
    }
    if (r.kind === "result_set") {
      const tableText = formatAsciiTable(r.columns ?? [], r.rows ?? []);
      appendEntry(
        "output",
        `${tableText}\n(${r.rows?.length ?? 0} row(s), ${r.usedIndex ? "INDEX SCAN" : "SEQ SCAN"}, ${r.elapsedMs.toFixed(2)} ms)`
      );
      return;
    }
    appendEntry(
      "output",
      `${r.message || `${r.affectedRows ?? 0} row(s) affected`} (${r.elapsedMs.toFixed(2)} ms)`
    );
    if (/\b(create|drop|alter)\b/i.test(sqlText)) {
      await onRefreshSchema();
    }
  };

  const handleCommand = async (raw: string) => {
    const trimmed = raw.trim();
    if (!trimmed) return;

    appendEntry("input", `tdb> ${trimmed}`);
    pushHistory(trimmed);
    setInput("");

    // Normalize leading . or / command
    if (trimmed.startsWith(".") || trimmed.startsWith("/")) {
      const withoutPrefix = trimmed.slice(1).trim();
      const spaceIdx = withoutPrefix.search(/\s/);
      const cmd = (spaceIdx >= 0 ? withoutPrefix.slice(0, spaceIdx) : withoutPrefix).toLowerCase();
      const arg = spaceIdx >= 0 ? withoutPrefix.slice(spaceIdx + 1).trim() : "";

      setRunning(true);
      try {
        switch (cmd) {
          case "help":
          case "?":
            appendEntry("info", HELP_TEXT);
            break;

          case "clear":
          case "cls":
            setEntries([]);
            break;

          case "history":
            if (history.length === 0) {
              appendEntry("info", "(no command history)");
            } else {
              appendEntry(
                "output",
                [...history]
                  .reverse()
                  .map((h, i) => `${i + 1}: ${h}`)
                  .join("\n")
              );
            }
            break;

          case "tables": {
            const tables = schema?.tables ?? [];
            if (tables.length === 0) {
              appendEntry("info", "(no user tables)");
            } else {
              appendEntry(
                "output",
                tables
                  .map((t) => `${t.name} (${t.columns.length} columns)`)
                  .join("\n")
              );
            }
            break;
          }

          case "indexes": {
            const idxs = schema?.indexes ?? [];
            if (idxs.length === 0) {
              appendEntry("info", "(no indexes)");
            } else {
              appendEntry(
                "output",
                idxs
                  .map(
                    (i) =>
                      `${i.name} ON ${i.tableName}(${i.columnName}) [${i.keyType}]${i.unique ? " UNIQUE" : ""}`
                  )
                  .join("\n")
              );
            }
            break;
          }

          case "schema": {
            const tables = schema?.tables ?? [];
            const filtered = arg
              ? tables.filter((t) => t.name.toLowerCase() === arg.toLowerCase())
              : tables;
            if (filtered.length === 0) {
              appendEntry("info", arg ? `Table not found: ${arg}` : "(no user tables)");
            } else {
              const out = filtered
                .map((t) => {
                  const cols = t.columns
                    .map(
                      (c) =>
                        `  ${c.name} ${c.type}${c.primaryKey ? " PRIMARY KEY" : ""}${!c.primaryKey && c.indexed ? " INDEXED" : ""}${!c.nullable ? " NOT NULL" : ""}`
                    )
                    .join("\n");
                  return `TABLE ${t.name} (\n${cols}\n);`;
                })
                .join("\n\n");
              appendEntry("output", out);
            }
            break;
          }

          case "status":
          case "db":
          case "whoami":
            appendEntry(
              "output",
              [
                `User:   ${session.user} (${session.role})`,
                `Target: ${session.host}:${session.port}`,
                `DB:     ${session.activeDb}${session.isTemporary ? " [TEMP]" : ""}`,
                `Size:   ${schema ? formatBytes(schema.sizeBytes) : "unknown"}`,
                `Theme:  ${theme}`,
              ].join("\n")
            );
            break;

          case "ping": {
            const res = await fetch("/api/health", {
              headers: buildApiHeaders(session),
              cache: "no-store",
            });
            const data = (await res.json()) as {
              ok?: boolean;
              elapsedMs?: number;
              error?: string;
            };
            if (data.ok) {
              appendEntry("output", `PONG from ${session.host}:${session.port} (${data.elapsedMs} ms)`);
            } else {
              appendEntry("error", data.error || "PING failed");
            }
            break;
          }

          case "open": {
            if (!arg) {
              appendEntry("error", "Usage: .open <path/to/file.db>");
              break;
            }
            const res = await fetch("/api/db/open", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({ dbPath: arg, createIfMissing: false }),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              activePath?: string;
              isTemporary?: boolean;
              error?: string;
            };
            if (!data.ok || !data.activePath) {
              appendEntry("error", data.error || "Failed to open database");
            } else {
              onSessionChange({
                ...session,
                activeDb: data.activePath,
                isTemporary: Boolean(data.isTemporary),
              });
              appendEntry("output", `Opened ${data.activePath}`);
            }
            break;
          }

          case "new": {
            const res = await fetch("/api/db/open", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({ dbPath: "", createIfMissing: true }),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              activePath?: string;
              isTemporary?: boolean;
              error?: string;
            };
            if (!data.ok || !data.activePath) {
              appendEntry("error", data.error || "Failed to create temporary database");
            } else {
              onSessionChange({
                ...session,
                activeDb: data.activePath,
                isTemporary: Boolean(data.isTemporary),
              });
              appendEntry("output", `Created temporary database ${data.activePath}`);
            }
            break;
          }

          case "save":
          case "checkpoint": {
            if (session.isTemporary && cmd === "save") {
              onOpenSaveAs();
              appendEntry("info", "Opened Save As dialog for temporary database.");
              break;
            }
            const res = await fetch("/api/db/save", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({}),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              message?: string;
              error?: string;
            };
            if (data.ok) {
              appendEntry("output", data.message || "Checkpoint completed");
              await onRefreshSchema();
            } else {
              appendEntry("error", data.error || "Checkpoint failed");
            }
            break;
          }

          case "saveas": {
            if (!arg) {
              onOpenSaveAs();
              break;
            }
            const res = await fetch("/api/db/save", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({ targetDbPath: arg }),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              activePath?: string;
              isTemporary?: boolean;
              error?: string;
            };
            if (data.ok && data.activePath) {
              onSessionChange({
                ...session,
                activeDb: data.activePath,
                isTemporary: Boolean(data.isTemporary),
              });
              appendEntry("output", `Saved database to ${data.activePath}`);
            } else {
              appendEntry("error", data.error || "Save As failed");
            }
            break;
          }

          case "begin":
            await runSql("BEGIN;");
            break;
          case "commit":
            await runSql("COMMIT;");
            break;
          case "rollback":
            await runSql("ROLLBACK;");
            break;

          case "run":
            await onRunEditorSql();
            appendEntry("info", "Executed SQL editor buffer.");
            break;

          case "theme":
            if (arg === "light" || arg === "dark") {
              setTheme(arg);
              appendEntry("info", `Theme set to ${arg}`);
            } else {
              toggleTheme();
              appendEntry("info", `Theme toggled (was ${theme})`);
            }
            break;

          default:
            appendEntry(
              "error",
              `Unknown command: ${trimmed}. Type .help or /help for available commands.`
            );
        }
      } catch (err) {
        appendEntry("error", err instanceof Error ? err.message : "Command failed");
      } finally {
        setRunning(false);
      }
      return;
    }

    // Execute raw SQL statement
    setRunning(true);
    try {
      await runSql(trimmed);
    } catch (err) {
      appendEntry("error", err instanceof Error ? err.message : "SQL execution failed");
    } finally {
      setRunning(false);
    }
  };

  const handleKeyDown = (e: React.KeyboardEvent<HTMLInputElement>) => {
    if (e.key === "Enter") {
      e.preventDefault();
      if (!running) void handleCommand(input);
      return;
    }
    if (e.key === "ArrowUp") {
      e.preventDefault();
      if (history.length === 0) return;
      const nextIdx = Math.min(historyIdx + 1, history.length - 1);
      setHistoryIdx(nextIdx);
      setInput(history[nextIdx]);
      return;
    }
    if (e.key === "ArrowDown") {
      e.preventDefault();
      if (historyIdx <= 0) {
        setHistoryIdx(-1);
        setInput("");
      } else {
        const nextIdx = historyIdx - 1;
        setHistoryIdx(nextIdx);
        setInput(history[nextIdx]);
      }
    }
  };

  return (
    <div
      className="flex h-full min-h-0 flex-col font-mono text-[12px]"
      style={{ backgroundColor: "var(--bg-surface)", color: "var(--text-primary)" }}
      onClick={() => inputRef.current?.focus()}
    >
      {/* Output Scrollback */}
      <div ref={scrollRef} className="min-h-0 flex-1 overflow-auto p-3 space-y-1.5">
        {entries.map((entry) => (
          <pre
            key={entry.id}
            className="m-0 whitespace-pre-wrap break-words font-mono text-[12px] leading-[1.45]"
            style={{
              color:
                entry.kind === "error"
                  ? "var(--status-err-text)"
                  : entry.kind === "input"
                  ? "var(--accent)"
                  : entry.kind === "info"
                  ? "var(--text-secondary)"
                  : "var(--text-primary)",
            }}
          >
            {entry.text}
          </pre>
        ))}
      </div>

      {/* Prompt Input Bar */}
      <div
        className="flex h-8 shrink-0 items-center gap-2 px-3"
        style={{
          backgroundColor: "var(--bg-frame)",
          borderTop: "1px solid var(--border)",
        }}
      >
        <span className="font-semibold" style={{ color: "var(--accent)" }}>
          tdb&gt;
        </span>
        <input
          ref={inputRef}
          type="text"
          value={input}
          onChange={(e) => setInput(e.target.value)}
          onKeyDown={handleKeyDown}
          disabled={running}
          placeholder="Type .help, /tables, or SQL (Enter to run, Up/Down for history)"
          className="h-full flex-1 border-0 bg-transparent font-mono text-[12px] outline-none"
          style={{ color: "var(--text-primary)" }}
          autoComplete="off"
          spellCheck={false}
        />
      </div>
    </div>
  );
}
