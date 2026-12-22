"use client";

import React, { useEffect, useRef, useState } from "react";
import {
  basenameOfPath,
  buildApiHeaders,
  formatBytes,
  getOrCreateDeviceId,
  loadDeviceAuthBackup,
  saveDeviceAuthBackup,
  type ClientSessionState,
} from "@/lib/client-api";
import { splitSqlStatements } from "@/lib/sql-splitter";
import type { QueryResultPayload, SchemaInfo, TableSchema, WireCell } from "@/lib/types";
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

type OutputFormat = "table" | "csv" | "json";

const HISTORY_KEY = "tdb-net-terminal-history";

function formatCellText(cell: WireCell): string {
  if (cell.type === "NULL" || cell.value === null) return "NULL";
  if (cell.type === "BOOL") return cell.value ? "TRUE" : "FALSE";
  return String(cell.value);
}

function escapeCsvField(val: string): string {
  if (/[",\n\r]/.test(val)) {
    return `"${val.replace(/"/g, '""')}"`;
  }
  return val;
}

function formatSqlLiteral(cell: WireCell): string {
  if (cell.type === "NULL" || cell.value === null) return "NULL";
  if (cell.type === "BOOL") return cell.value ? "TRUE" : "FALSE";
  if (cell.type === "INT64" || cell.type === "DOUBLE") return String(cell.value);
  return `'${String(cell.value).replace(/'/g, "''")}'`;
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

function formatCsv(columns: string[], rows: WireCell[][]): string {
  const header = columns.map(escapeCsvField).join(",");
  const lines = rows.map((r) =>
    r.map((cell) => escapeCsvField(cell.type === "NULL" || cell.value === null ? "" : formatCellText(cell))).join(",")
  );
  return [header, ...lines].join("\n");
}

function formatJson(columns: string[], rows: WireCell[][]): string {
  const objs = rows.map((r) => {
    const obj: Record<string, unknown> = {};
    columns.forEach((col, i) => {
      const cell = r[i];
      obj[col] = !cell || cell.type === "NULL" ? null : cell.value;
    });
    return obj;
  });
  return JSON.stringify(objs, null, 2);
}

function downloadTextFile(filename: string, content: string, mimeType: string) {
  const blob = new Blob([content], { type: mimeType });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  a.style.display = "none";
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

function buildCreateTableDdl(t: TableSchema): string {
  const cols = t.columns
    .map(
      (c) =>
        `  ${c.name} ${c.type}${c.primaryKey ? " PRIMARY KEY" : ""}${!c.nullable && !c.primaryKey ? " NOT NULL" : ""}`
    )
    .join(",\n");
  return `CREATE TABLE ${t.name} (\n${cols}\n);`;
}

function tokenizeArgs(input: string): string[] {
  const tokens: string[] = [];
  let cur = "";
  let quote: '"' | "'" | null = null;
  for (let i = 0; i < input.length; i++) {
    const ch = input[i];
    if (quote) {
      if (ch === quote) {
        quote = null;
      } else {
        cur += ch;
      }
    } else if (ch === '"' || ch === "'") {
      quote = ch;
    } else if (/\s/.test(ch)) {
      if (cur.length > 0) {
        tokens.push(cur);
        cur = "";
      }
    } else {
      cur += ch;
    }
  }
  if (cur.length > 0) tokens.push(cur);
  return tokens;
}

const HELP_TEXT = `Dot-commands:
  .tables                      List all tables in the database
  .schema [table]              Show DDL schema for one table or all tables
  .checkpoint                  Flush dirty pages and checkpoint WAL (admin)
  .stats                       Display storage and buffer pool statistics
  .tdb-user <u> <p> <role>     Create or update a global parent user (tdb only)
  .tdb-switch <u> <p>          Switch to a global parent user
  .help                        Show this help message
  .exit / .quit                Exit TinyDB cleanly

Slash-commands:
  /clear (/cls)                Clear the terminal screen
  /connect <path>              Connect or switch to another database file
  /savedb <name>               Save temp tinydb.db as <name>.db (or rename DB)
  /desc <table> (/describe)    Show columns, types, constraints, and indexes
  /indexes [table] (/idx)      List B+ Tree indexes for one or all tables
  /count [table]               Show row counts for one or all tables
  /explain <sql>               Show Volcano execution plan without running SQL
  /dump [table] [file.sql]     Export DDL + INSERT statements (admin)
  /format <table|csv|json>     Set query result output format
  /timing [on|off]             Toggle or show execution timing footer
  /wal                         Show WAL LSNs and startup recovery statistics
  /history [clear] (/hist)     Show or clear session SQL history
  /run [file] (/source)        Execute SQL statements/commands from a file
  /export <file.csv> <sql>     Export SELECT query results to CSV
  /create-user <u> <p> <r> [{}] Create or update a DB user (admin)
  /alter-user <u> <p> <a> <v>  Alter user role or password (admin)
  /user                        List database users and roles (admin)
  /switch-user <u> <p>         Switch to another user account
  /whoami                      Show current authenticated user and role
  /help (/?)                   Show this help message
  /exit / /quit                Exit TinyDB cleanly

Web extras: .ping | .status | .new | .save | .saveas <path> | .begin/.commit/.rollback | .theme [light|dark]
Terminate SQL statements with ';'. Any other input runs directly as SQL.`;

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
      text: `Tdb Net Terminal — connected to ${session.host}:${session.port} as ${session.dbUser || session.user}. Type .help or /help for commands.`,
    },
  ]);
  const [input, setInput] = useState("");
  const [running, setRunning] = useState(false);
  const [outputFormat, setOutputFormat] = useState<OutputFormat>("table");
  const [showTiming, setShowTiming] = useState<boolean>(true);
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
  const sqlFileInputRef = useRef<HTMLInputElement>(null);

  const dbLabel = basenameOfPath(session.activeDb).replace(/\.db$/i, "") || "tinydb";
  const principalLabel = session.dbUser ? session.dbUser : `${session.user}@tdb`;
  const promptPrefix = `tinydb (${dbLabel}, ${principalLabel}) >`;

  useEffect(() => {
    if (scrollRef.current) {
      scrollRef.current.scrollTop = scrollRef.current.scrollHeight;
    }
  }, [entries]);

  const appendEntry = (kind: TerminalEntry["kind"], text: string) => {
    setEntries((prev) => [
      ...prev.slice(-399),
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

  const executeQueryRaw = async (sqlText: string): Promise<QueryResultPayload | null> => {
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
      return null;
    }
    return data.result;
  };

  const renderQueryResult = (r: QueryResultPayload) => {
    if (r.kind === "error") {
      appendEntry("error", `ERROR (${r.errorCode ?? -1}): ${r.message || "Unknown error"}`);
      return;
    }
    if (r.kind === "result_set") {
      const cols = r.columns ?? [];
      const rows = r.rows ?? [];
      let formatted = "";
      if (outputFormat === "csv") {
        formatted = formatCsv(cols, rows);
      } else if (outputFormat === "json") {
        formatted = formatJson(cols, rows);
      } else {
        formatted = formatAsciiTable(cols, rows);
      }
      const footer = showTiming
        ? `\n(${rows.length} row(s), ${r.usedIndex ? "INDEX SCAN" : "SEQ SCAN"}, ${r.elapsedMs.toFixed(2)} ms)`
        : "";
      appendEntry("output", `${formatted}${footer}`);
      return;
    }
    const timingSuffix = showTiming ? ` (${r.elapsedMs.toFixed(2)} ms)` : "";
    appendEntry(
      "output",
      `${r.message || `${r.affectedRows ?? 0} row(s) affected`}${timingSuffix}`
    );
  };

  const runSql = async (sqlText: string) => {
    const r = await executeQueryRaw(sqlText);
    if (!r) return;
    renderQueryResult(r);
    if (/\b(create|drop|alter)\b/i.test(sqlText)) {
      await onRefreshSchema();
    }
  };

  const handleSqlFileSelected = async (e: React.ChangeEvent<HTMLInputElement>) => {
    const file = e.target.files?.[0];
    e.target.value = "";
    if (!file) return;

    setRunning(true);
    try {
      const text = await file.text();
      appendEntry("info", `Running SQL script: ${file.name} (${formatBytes(file.size)})`);
      const statements = splitSqlStatements(text);
      if (statements.length === 0) {
        appendEntry("info", "(no SQL statements found in file)");
        return;
      }
      for (const stmt of statements) {
        await runSql(stmt);
      }
      appendEntry("info", `Completed ${statements.length} statement(s) from ${file.name}.`);
    } catch (err) {
      appendEntry("error", err instanceof Error ? err.message : "Failed to run SQL file");
    } finally {
      setRunning(false);
    }
  };

  const handleCommand = async (raw: string) => {
    const trimmed = raw.trim();
    if (!trimmed) return;

    appendEntry("input", `${promptPrefix} ${trimmed}`);
    pushHistory(trimmed);
    setInput("");

    if (trimmed.startsWith(".") || trimmed.startsWith("/")) {
      const withoutPrefix = trimmed.slice(1).trim();
      const spaceIdx = withoutPrefix.search(/\s/);
      const cmd = (spaceIdx >= 0 ? withoutPrefix.slice(0, spaceIdx) : withoutPrefix).toLowerCase();
      const arg = spaceIdx >= 0 ? withoutPrefix.slice(spaceIdx + 1).trim() : "";
      const args = tokenizeArgs(arg);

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

          case "exit":
          case "quit":
            appendEntry("info", "Closing active database session...");
            onSessionChange({
              ...session,
              activeDb: "",
              isTemporary: false,
              dbUser: undefined,
              dbRole: undefined,
            });
            break;

          case "history":
          case "hist":
            if (args[0]?.toLowerCase() === "clear") {
              setHistory([]);
              try {
                window.localStorage.removeItem(HISTORY_KEY);
              } catch {
                // Ignore storage errors.
              }
              appendEntry("info", "Command history cleared.");
            } else if (history.length === 0) {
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
                tables.map((t) => `${t.name} (${t.columns.length} columns)`).join("\n")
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
              const ddlBlocks = filtered.map((t) => {
                const tableIndexes = (schema?.indexes ?? [])
                  .filter((idx) => idx.tableName.toLowerCase() === t.name.toLowerCase())
                  .map(
                    (idx) =>
                      `CREATE ${idx.unique ? "UNIQUE " : ""}INDEX ${idx.name} ON ${idx.tableName} (${idx.columnName});`
                  );
                return [buildCreateTableDdl(t), ...tableIndexes].join("\n");
              });
              appendEntry("output", ddlBlocks.join("\n\n"));
            }
            break;
          }

          case "desc":
          case "describe": {
            if (!arg) {
              appendEntry("error", "Usage: /desc <table>");
              break;
            }
            const table = (schema?.tables ?? []).find(
              (t) => t.name.toLowerCase() === arg.toLowerCase()
            );
            if (!table) {
              appendEntry("error", `Table not found: ${arg}`);
              break;
            }
            const rows: WireCell[][] = table.columns.map((c) => [
              { type: "VARCHAR", value: c.name },
              { type: "VARCHAR", value: c.type },
              { type: "VARCHAR", value: c.nullable ? "YES" : "NO" },
              {
                type: "VARCHAR",
                value: c.primaryKey ? "PRIMARY KEY" : c.indexed ? "INDEXED" : "-",
              },
            ]);
            const idxs = (schema?.indexes ?? []).filter(
              (idx) => idx.tableName.toLowerCase() === table.name.toLowerCase()
            );
            const idxSection =
              idxs.length > 0
                ? "\nIndexes:\n" +
                  idxs
                    .map(
                      (i) =>
                        `  - ${i.name} (${i.columnName}) [${i.keyType}]${i.unique ? " UNIQUE" : ""}`
                    )
                    .join("\n")
                : "";
            appendEntry(
              "output",
              `${formatAsciiTable(["Column", "Type", "Nullable", "Constraint"], rows)}${idxSection}`
            );
            break;
          }

          case "indexes":
          case "idx": {
            const allIdxs = schema?.indexes ?? [];
            const idxs = arg
              ? allIdxs.filter((i) => i.tableName.toLowerCase() === arg.toLowerCase())
              : allIdxs;
            if (idxs.length === 0) {
              appendEntry("info", arg ? `(no indexes on table ${arg})` : "(no indexes)");
            } else {
              const rows: WireCell[][] = idxs.map((i) => [
                { type: "VARCHAR", value: i.name },
                { type: "VARCHAR", value: i.tableName },
                { type: "VARCHAR", value: i.columnName },
                { type: "VARCHAR", value: i.keyType },
                { type: "VARCHAR", value: i.unique ? "YES" : "NO" },
              ]);
              appendEntry(
                "output",
                formatAsciiTable(["Index", "Table", "Column", "Key Type", "Unique"], rows)
              );
            }
            break;
          }

          case "count": {
            const tables = schema?.tables ?? [];
            const targets = arg
              ? tables.filter((t) => t.name.toLowerCase() === arg.toLowerCase())
              : tables;
            if (targets.length === 0) {
              appendEntry("info", arg ? `Table not found: ${arg}` : "(no user tables)");
              break;
            }
            const countRows: WireCell[][] = [];
            for (const t of targets) {
              const r = await executeQueryRaw(`SELECT COUNT(*) FROM ${t.name};`);
              if (r && r.kind === "result_set" && r.rows && r.rows[0]?.[0]) {
                countRows.push([
                  { type: "VARCHAR", value: t.name },
                  r.rows[0][0],
                ]);
              } else {
                countRows.push([
                  { type: "VARCHAR", value: t.name },
                  { type: "VARCHAR", value: r?.message || "ERR" },
                ]);
              }
            }
            appendEntry("output", formatAsciiTable(["Table", "Row Count"], countRows));
            break;
          }

          case "explain": {
            if (!arg) {
              appendEntry("error", "Usage: /explain <sql>");
              break;
            }
            const sqlToExplain = /^explain\b/i.test(arg) ? arg : `EXPLAIN ${arg}`;
            await runSql(sqlToExplain);
            break;
          }

          case "dump": {
            const tables = schema?.tables ?? [];
            let targetTableName = "";
            let exportFilename = "";
            if (args.length === 1) {
              if (args[0].toLowerCase().endsWith(".sql")) {
                exportFilename = args[0];
              } else {
                targetTableName = args[0];
              }
            } else if (args.length >= 2) {
              targetTableName = args[0];
              exportFilename = args[1];
            }

            const targets = targetTableName
              ? tables.filter((t) => t.name.toLowerCase() === targetTableName.toLowerCase())
              : tables;
            if (targets.length === 0) {
              appendEntry("error", targetTableName ? `Table not found: ${targetTableName}` : "(no user tables to dump)");
              break;
            }

            const lines: string[] = [
              `-- TinyDB SQL Dump (${basenameOfPath(session.activeDb)})`,
              `-- Generated ${new Date().toISOString()}`,
              "",
            ];
            for (const t of targets) {
              lines.push(buildCreateTableDdl(t));
              const idxs = (schema?.indexes ?? []).filter(
                (i) => i.tableName.toLowerCase() === t.name.toLowerCase()
              );
              for (const idx of idxs) {
                lines.push(
                  `CREATE ${idx.unique ? "UNIQUE " : ""}INDEX ${idx.name} ON ${idx.tableName} (${idx.columnName});`
                );
              }
              const r = await executeQueryRaw(`SELECT * FROM ${t.name};`);
              if (r && r.kind === "result_set" && r.rows) {
                for (const row of r.rows) {
                  const vals = row.map(formatSqlLiteral).join(", ");
                  lines.push(`INSERT INTO ${t.name} VALUES (${vals});`);
                }
              }
              lines.push("");
            }
            const dumpSql = lines.join("\n");
            if (exportFilename) {
              const safeName = exportFilename.toLowerCase().endsWith(".sql")
                ? exportFilename
                : `${exportFilename}.sql`;
              downloadTextFile(safeName, dumpSql, "text/sql;charset=utf-8");
              appendEntry("output", `Exported SQL dump (${targets.length} table(s)) to ${safeName}`);
            } else {
              appendEntry("output", dumpSql);
            }
            break;
          }

          case "export": {
            if (args.length < 2) {
              appendEntry("error", "Usage: /export <file.csv> <sql>");
              break;
            }
            const rawFile = args[0];
            const firstSpace = arg.search(/\s/);
            const exportSql = firstSpace >= 0 ? arg.slice(firstSpace + 1).trim() : "";
            if (!exportSql) {
              appendEntry("error", "Usage: /export <file.csv> <sql>");
              break;
            }
            const r = await executeQueryRaw(exportSql);
            if (!r) break;
            if (r.kind === "error") {
              appendEntry("error", `ERROR (${r.errorCode ?? -1}): ${r.message || "Export query failed"}`);
              break;
            }
            if (r.kind !== "result_set") {
              appendEntry("error", "Export requires a SELECT query that returns rows.");
              break;
            }
            const csv = formatCsv(r.columns ?? [], r.rows ?? []);
            const filename = rawFile.toLowerCase().endsWith(".csv") ? rawFile : `${rawFile}.csv`;
            downloadTextFile(filename, csv, "text/csv;charset=utf-8");
            appendEntry(
              "output",
              `Exported ${r.rows?.length ?? 0} row(s) to ${filename}`
            );
            break;
          }

          case "format": {
            const next = arg.toLowerCase();
            if (next === "table" || next === "csv" || next === "json") {
              setOutputFormat(next);
              appendEntry("info", `Output format set to ${next}`);
            } else if (!next) {
              appendEntry("info", `Current output format: ${outputFormat} (options: table | csv | json)`);
            } else {
              appendEntry("error", "Usage: /format <table|csv|json>");
            }
            break;
          }

          case "timing": {
            const next = arg.toLowerCase();
            if (next === "on") {
              setShowTiming(true);
              appendEntry("info", "Execution timing: ON");
            } else if (next === "off") {
              setShowTiming(false);
              appendEntry("info", "Execution timing: OFF");
            } else if (!next) {
              setShowTiming((v) => {
                appendEntry("info", `Execution timing: ${!v ? "ON" : "OFF"}`);
                return !v;
              });
            } else {
              appendEntry("error", "Usage: /timing [on|off]");
            }
            break;
          }

          case "stats": {
            const tables = schema?.tables ?? [];
            const indexes = schema?.indexes ?? [];
            const pageCount = schema ? Math.ceil(schema.sizeBytes / 4096) : 0;
            appendEntry(
              "output",
              [
                `Database:       ${session.activeDb}${session.isTemporary ? " [TEMP]" : ""}`,
                `File Size:      ${schema ? formatBytes(schema.sizeBytes) : "unknown"} (~${pageCount} x 4KB pages)`,
                `Tables:         ${tables.length}`,
                `B+ Tree Indexes:${indexes.length}`,
                `Server Target:  ${session.host}:${session.port}`,
                `Engine Mode:    C++23 MVCC + ARIES WAL (Java 25 FFM)`,
              ].join("\n")
            );
            break;
          }

          case "wal": {
            appendEntry(
              "output",
              [
                `WAL File:       ${session.activeDb ? `${session.activeDb}.wal` : "(none)"}`,
                `Recovery Mode:  ARIES 3-Phase (Analysis / Redo / Undo)`,
                `Self-Contained: Enabled (recovers max_lsn & max_txn_id from .db pages)`,
                `Clean Close:    Auto-checkpoints and removes empty .db.wal`,
                `Tip:            Run .checkpoint to flush dirty buffers immediately.`,
              ].join("\n")
            );
            break;
          }

          case "whoami":
          case "status":
          case "db":
            appendEntry(
              "output",
              [
                `Parent User: ${session.user} (${session.role})`,
                `Active DB User: ${session.dbUser ? `${session.dbUser} (${session.dbRole})` : "(using parent principal)"}`,
                `Target:      ${session.host}:${session.port}`,
                `Database:    ${session.activeDb}${session.isTemporary ? " [TEMP]" : ""}`,
                `Size:        ${schema ? formatBytes(schema.sizeBytes) : "unknown"}`,
                `Format:      ${outputFormat} | Timing: ${showTiming ? "ON" : "OFF"} | Theme: ${theme}`,
              ].join("\n")
            );
            break;

          case "tdb-user": {
            if (args.length < 3) {
              appendEntry("error", "Usage: .tdb-user <username> <password> <admin|editor|viewer>");
              break;
            }
            const [u, p, role] = args;
            const res = await fetch("/api/users/create", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({
                username: u,
                password: p,
                role: role.toLowerCase(),
                deviceId: getOrCreateDeviceId(),
                authBackup: loadDeviceAuthBackup(),
              }),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              message?: string;
              authSnapshot?: string;
              error?: string;
            };
            if (!data.ok) {
              appendEntry("error", data.error || "Failed to create parent user");
            } else {
              if (data.authSnapshot) saveDeviceAuthBackup(data.authSnapshot);
              appendEntry("output", data.message || `Created parent user '${u}' (${role})`);
            }
            break;
          }

          case "tdb-switch": {
            if (args.length < 2) {
              appendEntry("error", "Usage: .tdb-switch <username> <password>");
              break;
            }
            const [u, p] = args;
            const res = await fetch("/api/auth/login", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({
                username: u,
                password: p,
                host: session.host,
                port: session.port,
                mode: "login",
                deviceId: getOrCreateDeviceId(),
                authBackup: loadDeviceAuthBackup(),
              }),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              sessionId?: string;
              user?: string;
              role?: string;
              authSnapshot?: string;
              hosted?: boolean;
              error?: string;
            };
            if (!data.ok || !data.sessionId) {
              appendEntry("error", data.error || "Failed to switch global parent user");
            } else {
              if (data.authSnapshot) saveDeviceAuthBackup(data.authSnapshot);
              onSessionChange({
                ...session,
                sessionId: data.sessionId,
                user: data.user || u,
                role: data.role || "parent_superuser",
                dbUser: undefined,
                dbRole: undefined,
                hosted: data.hosted ?? session.hosted,
              });
              appendEntry("output", `Switched global parent user to ${data.user || u} (${data.role})`);
            }
            break;
          }

          case "create-user": {
            if (args.length < 3) {
              appendEntry("error", "Usage: /create-user <username> <password> <admin|editor|viewer> [{table1,table2}]");
              break;
            }
            const [u, p, role, rawTables = ""] = args;
            const cleanedTables = rawTables.replace(/^\{|\}$/g, "").trim();
            const res = await fetch("/api/db/users", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({
                username: u,
                password: p,
                role: role.toLowerCase(),
                allowedTables: cleanedTables,
              }),
            });
            const data = (await res.json()) as { ok?: boolean; message?: string; error?: string };
            if (!data.ok) {
              appendEntry("error", data.error || "Failed to create database user");
            } else {
              appendEntry("output", data.message || `Created database user '${u}' (${role})`);
            }
            break;
          }

          case "alter-user": {
            if (args.length < 4) {
              appendEntry("error", "Usage: /alter-user <username> <password> <role|password> <new_value>");
              break;
            }
            const [u, currentPass, attrRaw, newVal] = args;
            const attr = attrRaw.toLowerCase();
            if (attr === "username") {
              appendEntry(
                "error",
                "Renaming username is not supported over wire yet; use /create-user to add a new username."
              );
              break;
            }
            if (attr !== "role" && attr !== "password") {
              appendEntry("error", "Attribute must be 'role' or 'password'.");
              break;
            }
            // Fetch current user metadata so we preserve existing role/tables when changing password.
            const listRes = await fetch("/api/db/users", {
              method: "GET",
              headers: buildApiHeaders(session),
              cache: "no-store",
            });
            const listData = (await listRes.json()) as {
              ok?: boolean;
              users?: Array<{ username: string; role: string; allowedTables: string[] }>;
            };
            const existing = listData.users?.find((usr) => usr.username === u);
            const targetRole = attr === "role" ? newVal.toLowerCase() : existing?.role || "viewer";
            const targetPassword = attr === "password" ? newVal : currentPass;
            const targetTables =
              targetRole === "admin" ? "" : (existing?.allowedTables ?? []).join(",");

            const res = await fetch("/api/db/users", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({
                username: u,
                password: targetPassword,
                role: targetRole,
                allowedTables: targetTables,
              }),
            });
            const data = (await res.json()) as { ok?: boolean; message?: string; error?: string };
            if (!data.ok) {
              appendEntry("error", data.error || "Failed to alter database user");
            } else {
              appendEntry("output", `Updated user '${u}' (${attr} updated).`);
            }
            break;
          }

          case "user":
          case "users": {
            const res = await fetch("/api/db/users", {
              method: "GET",
              headers: buildApiHeaders(session),
              cache: "no-store",
            });
            const data = (await res.json()) as {
              ok?: boolean;
              users?: Array<{ username: string; role: string; allowedTables: string[] }>;
              error?: string;
            };
            if (!data.ok) {
              appendEntry("error", data.error || "Failed to list database users");
              break;
            }
            const users = data.users ?? [];
            if (users.length === 0) {
              appendEntry("info", "(no database-specific users in __tinydb_users)");
            } else {
              const rows: WireCell[][] = users.map((u) => [
                { type: "VARCHAR", value: u.username },
                { type: "VARCHAR", value: u.role },
                {
                  type: "VARCHAR",
                  value: u.allowedTables.length > 0 ? u.allowedTables.join(", ") : "ALL",
                },
              ]);
              appendEntry(
                "output",
                formatAsciiTable(["Username", "Role", "Allowed Tables"], rows)
              );
            }
            break;
          }

          case "switch-user": {
            if (args.length < 1) {
              appendEntry("error", "Usage: /switch-user <username> <password>");
              break;
            }
            const [u, p = ""] = args;
            const isResetToParent = u === session.user && !p;
            const res = await fetch("/api/db/users", {
              method: "PUT",
              headers: buildApiHeaders(session),
              body: JSON.stringify({
                username: u,
                password: p,
                resetToParent: isResetToParent,
                parentRole: isResetToParent ? session.role : "",
              }),
            });
            const data = (await res.json()) as {
              ok?: boolean;
              username?: string;
              role?: string;
              error?: string;
            };
            if (!data.ok) {
              appendEntry("error", data.error || "Failed to switch database user");
            } else if (isResetToParent) {
              onSessionChange({ ...session, dbUser: undefined, dbRole: undefined });
              appendEntry("output", `Switched back to parent user ${session.user} (${session.role})`);
            } else {
              onSessionChange({
                ...session,
                dbUser: data.username || u,
                dbRole: data.role || "viewer",
              });
              appendEntry("output", `Switched database user to ${data.username || u} (${data.role})`);
            }
            break;
          }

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

          case "open":
          case "connect": {
            if (!arg) {
              appendEntry("error", `Usage: ${cmd === "connect" ? "/connect" : ".open"} <path/to/file.db>`);
              break;
            }
            const res = await fetch("/api/db/open", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({ dbPath: arg, createIfMissing: cmd === "connect" }),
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
                dbUser: undefined,
                dbRole: undefined,
              });
              await onRefreshSchema();
              appendEntry("output", `Connected to ${data.activePath}`);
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
                dbUser: undefined,
                dbRole: undefined,
              });
              await onRefreshSchema();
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

          case "saveas":
          case "savedb": {
            if (!arg) {
              onOpenSaveAs();
              break;
            }
            const targetDbPath = arg.toLowerCase().endsWith(".db") ? arg : `${arg}.db`;
            const res = await fetch("/api/db/save", {
              method: "POST",
              headers: buildApiHeaders(session),
              body: JSON.stringify({ targetDbPath }),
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
              appendEntry("error", data.error || "Save failed");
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
          case "source":
            if (arg || cmd === "source") {
              appendEntry("info", "Select a local .sql file to execute...");
              sqlFileInputRef.current?.click();
            } else {
              await onRunEditorSql();
              appendEntry("info", "Executed SQL editor buffer.");
            }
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
      <input
        ref={sqlFileInputRef}
        type="file"
        accept=".sql,.txt,text/sql,text/plain"
        className="hidden"
        onChange={(e) => void handleSqlFileSelected(e)}
      />

      {/* Output Scrollback */}
      <div ref={scrollRef} className="min-h-0 flex-1 space-y-1.5 overflow-auto p-3">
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
        <span className="shrink-0 font-semibold" style={{ color: "var(--accent)" }}>
          {promptPrefix}
        </span>
        <input
          ref={inputRef}
          type="text"
          value={input}
          onChange={(e) => setInput(e.target.value)}
          onKeyDown={handleKeyDown}
          disabled={running}
          placeholder="Type .help, /help, or SQL (Enter to run, Up/Down for history)"
          className="h-full min-w-0 flex-1 border-0 bg-transparent font-mono text-[12px] outline-none"
          style={{ color: "var(--text-primary)" }}
          autoComplete="off"
          spellCheck={false}
        />
      </div>
    </div>
  );
}
