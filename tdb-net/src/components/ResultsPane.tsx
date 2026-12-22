"use client";

import React, { useMemo, useRef, useState } from "react";
import { Check, Table2 } from "lucide-react";
import type { QueryResultPayload, SchemaInfo, WireCell, WireDataType, WireEventLog } from "@/lib/types";
import type { ClientSessionState } from "@/lib/client-api";
import { TerminalPane } from "./TerminalPane";

export type OutputTab = "results" | "messages" | "schema" | "terminal" | "wire";

interface ResultsPaneProps {
  activeTab: OutputTab;
  onSelectTab: (tab: OutputTab) => void;
  showWireInspector: boolean;
  lastResultSet: QueryResultPayload | null;
  messages: QueryResultPayload[];
  schema: SchemaInfo | null;
  wireLogs: WireEventLog[];
  session: ClientSessionState;
  onSessionChange: (next: ClientSessionState) => void;
  onRefreshSchema: () => Promise<void> | void;
  onRunEditorSql: () => Promise<void> | void;
  onOpenSaveAs: () => void;
  onQuickQueryTable?: (tableName: string) => void;
}

function cellTextValue(cell: WireCell): string {
  if (cell.type === "NULL" || cell.value === null) return "NULL";
  if (cell.type === "BOOL") return cell.value ? "TRUE" : "FALSE";
  return String(cell.value);
}

function renderCell(cell: WireCell) {
  if (cell.type === "NULL" || cell.value === null) {
    return (
      <span
        className="inline-block rounded-[4px] px-1.5 py-0.5 text-[10.5px] italic leading-none"
        style={{
          backgroundColor: "var(--bg-subtle)",
          color: "var(--text-muted)",
          border: "1px solid var(--border)",
        }}
      >
        NULL
      </span>
    );
  }
  if (cell.type === "BOOL") {
    return (
      <span
        className="font-semibold"
        style={{ color: cell.value ? "var(--status-ok-text)" : "var(--text-secondary)" }}
      >
        {cell.value ? "TRUE" : "FALSE"}
      </span>
    );
  }
  return <span>{String(cell.value)}</span>;
}

export function ResultsPane({
  activeTab,
  onSelectTab,
  showWireInspector,
  lastResultSet,
  messages,
  schema,
  wireLogs,
  session,
  onSessionChange,
  onRefreshSchema,
  onRunEditorSql,
  onOpenSaveAs,
  onQuickQueryTable,
}: ResultsPaneProps) {
  const [copyToast, setCopyToast] = useState<string | null>(null);
  const toastTimerRef = useRef<number | null>(null);

  const handleCopyCell = async (cell: WireCell) => {
    const text = cellTextValue(cell);
    try {
      await navigator.clipboard.writeText(text);
      const preview = text.length > 28 ? `${text.slice(0, 28)}...` : text;
      setCopyToast(`Copied "${preview}"`);
      if (toastTimerRef.current !== null) {
        window.clearTimeout(toastTimerRef.current);
      }
      toastTimerRef.current = window.setTimeout(() => {
        setCopyToast(null);
      }, 1800);
    } catch {
      // Clipboard unavailable.
    }
  };

  // Infer column types from first non-null row cell (or fallback to NULL)
  const columnTypes = useMemo<WireDataType[]>(() => {
    const cols = lastResultSet?.columns ?? [];
    const rows = lastResultSet?.rows ?? [];
    return cols.map((_, ci) => {
      for (const r of rows) {
        const cell = r[ci];
        if (cell && cell.type !== "NULL") return cell.type;
      }
      return "NULL";
    });
  }, [lastResultSet]);

  const tabBtn = (id: OutputTab, label: string, count?: number) => {
    const active = activeTab === id;
    return (
      <button
        type="button"
        onClick={() => onSelectTab(id)}
        className="relative flex h-full shrink-0 items-center gap-1.5 whitespace-nowrap px-3 text-[12px] font-medium transition-colors hover:text-[var(--text-primary)]"
        style={{
          backgroundColor: active ? "var(--bg-surface)" : "transparent",
          color: active ? "var(--text-primary)" : "var(--text-secondary)",
          borderRight: "1px solid var(--border)",
        }}
      >
        <span>{label}</span>
        {count !== undefined && (
          <span
            className="rounded-[4px] px-1 py-0.5 font-mono text-[10px] leading-none"
            style={{
              backgroundColor: active ? "var(--bg-hover)" : "transparent",
              color: "var(--text-muted)",
            }}
          >
            {count}
          </span>
        )}
        {active && (
          <span
            className="absolute bottom-0 left-0 right-0 h-[2px]"
            style={{ backgroundColor: "var(--accent)" }}
          />
        )}
      </button>
    );
  };

  const tables = schema?.tables ?? [];

  return (
    <div
      className="relative flex h-full min-h-0 flex-col"
      style={{ backgroundColor: "var(--bg-surface)", color: "var(--text-primary)" }}
    >
      {/* Output Tab Strip */}
      <div
        className="flex h-9 shrink-0 items-center justify-between gap-2 overflow-x-auto sm:h-8"
        style={{
          backgroundColor: "var(--bg-subtle)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex h-full shrink-0 items-center">
          {tabBtn("results", "Results", lastResultSet?.rows?.length)}
          {tabBtn("messages", "Messages", messages.length)}
          {tabBtn("schema", "Schema", schema?.tables.length)}
          {tabBtn("terminal", "Terminal")}
          {showWireInspector && tabBtn("wire", "Wire", wireLogs.length)}
        </div>

        {/* Right execution telemetry */}
        {lastResultSet && activeTab === "results" && (
          <div
            className="hidden shrink-0 items-center gap-2.5 pr-3 font-mono text-[11px] md:flex"
            style={{ color: "var(--text-secondary)" }}
          >
            <span>
              {lastResultSet.rows?.length ?? 0}{" "}
              {(lastResultSet.rows?.length ?? 0) === 1 ? "row" : "rows"}
            </span>
            <span style={{ color: "var(--text-muted)" }}>·</span>
            <span>{lastResultSet.elapsedMs.toFixed(2)} ms</span>
            {lastResultSet.wireBytes !== undefined && (
              <>
                <span style={{ color: "var(--text-muted)" }}>·</span>
                <span>{lastResultSet.wireBytes} B</span>
              </>
            )}
            <span
              className="rounded-[4px] px-1.5 py-0.5 text-[10px] font-semibold"
              style={{
                backgroundColor: lastResultSet.usedIndex
                  ? "var(--status-ok-bg)"
                  : "var(--bg-surface)",
                color: lastResultSet.usedIndex
                  ? "var(--status-ok-text)"
                  : "var(--text-secondary)",
                border: `1px solid ${
                  lastResultSet.usedIndex ? "var(--status-ok-border)" : "var(--border)"
                }`,
              }}
            >
              {lastResultSet.usedIndex ? "INDEX SCAN" : "SEQ SCAN"}
            </span>
          </div>
        )}
      </div>

      {/* Tab Body */}
      <div
        className="min-h-0 flex-1 overflow-auto"
        role="region"
        aria-label="Query output"
        tabIndex={0}
      >
        {activeTab === "results" && (
          <>
            {!lastResultSet ? (
              <div className="flex h-full flex-col items-center justify-center p-6 text-center">
                <div className="max-w-[460px] space-y-3">
                  <div className="text-[13px] font-medium" style={{ color: "var(--text-primary)" }}>
                    No query results yet
                  </div>
                  <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                    {tables.length > 0
                      ? "Run a SQL statement above, or select a table below to preview its first 50 rows."
                      : "Write a SQL query in the editor above and press Cmd+Enter to execute."}
                  </p>
                  {tables.length > 0 && onQuickQueryTable && (
                    <div className="flex flex-wrap items-center justify-center gap-1.5 pt-1">
                      {tables.map((t) => (
                        <button
                          key={t.name}
                          type="button"
                          onClick={() => onQuickQueryTable(t.name)}
                          className="tdb-btn h-[26px] gap-1.5 px-2.5 font-mono text-[11.5px]"
                          title={`Run SELECT * FROM ${t.name} LIMIT 50;`}
                        >
                          <Table2 className="h-3 w-3" style={{ color: "var(--accent)" }} />
                          <span>{t.name}</span>
                        </button>
                      ))}
                    </div>
                  )}
                </div>
              </div>
            ) : (
              <table className="w-full border-collapse text-left font-mono text-[12px]">
                <thead className="sticky top-0 z-10">
                  <tr
                    style={{
                      backgroundColor: "var(--bg-subtle)",
                      borderBottom: "1px solid var(--border)",
                    }}
                  >
                    <th
                      className="w-10 px-2.5 py-1.5 text-right text-[10.5px] font-normal"
                      style={{
                        color: "var(--text-muted)",
                        borderRight: "1px solid var(--border)",
                      }}
                    >
                      #
                    </th>
                    {(lastResultSet.columns ?? []).map((col, ci) => (
                      <th
                        key={`${col}-${ci}`}
                        className="px-3 py-1.5 font-semibold whitespace-nowrap"
                        style={{ borderRight: "1px solid var(--border)" }}
                      >
                        <div className="flex items-baseline gap-1.5">
                          <span style={{ color: "var(--text-primary)" }}>{col}</span>
                          {columnTypes[ci] && columnTypes[ci] !== "NULL" && (
                            <span
                              className="text-[9.5px] font-normal uppercase"
                              style={{ color: "var(--text-muted)" }}
                            >
                              {columnTypes[ci]}
                            </span>
                          )}
                        </div>
                      </th>
                    ))}
                  </tr>
                </thead>
                <tbody>
                  {(lastResultSet.rows ?? []).length === 0 ? (
                    <tr>
                      <td
                        colSpan={(lastResultSet.columns?.length ?? 0) + 1}
                        className="px-3 py-6 text-center text-[12px]"
                        style={{ color: "var(--text-muted)" }}
                      >
                        0 rows returned
                      </td>
                    </tr>
                  ) : (
                    (lastResultSet.rows ?? []).map((row, ri) => (
                      <tr
                        key={ri}
                        className="hover:bg-[var(--bg-hover)]"
                        style={{
                          backgroundColor:
                            ri % 2 === 1 ? "var(--bg-subtle)" : "var(--bg-surface)",
                          borderBottom: "1px solid var(--border)",
                        }}
                      >
                        <td
                          className="px-2.5 py-1.5 text-right text-[10.5px] select-none"
                          style={{
                            color: "var(--text-muted)",
                            borderRight: "1px solid var(--border)",
                          }}
                        >
                          {ri + 1}
                        </td>
                        {row.map((cell, ci) => {
                          const numeric = cell.type === "INT64" || cell.type === "DOUBLE";
                          return (
                            <td
                              key={ci}
                              onClick={() => void handleCopyCell(cell)}
                              title="Click to copy cell value"
                              className={`cursor-pointer px-3 py-1.5 whitespace-nowrap ${
                                numeric ? "text-right" : ""
                              }`}
                              style={{ borderRight: "1px solid var(--border)" }}
                            >
                              {renderCell(cell)}
                            </td>
                          );
                        })}
                      </tr>
                    ))
                  )}
                </tbody>
              </table>
            )}
          </>
        )}

        {activeTab === "messages" && (
          <div className="divide-y font-mono text-[12px]" style={{ borderColor: "var(--border)" }}>
            {messages.length === 0 ? (
              <div className="p-4" style={{ color: "var(--text-muted)" }}>
                Execution log is empty.
              </div>
            ) : (
              messages.map((m, idx) => {
                const isErr = m.kind === "error";
                return (
                  <div
                    key={idx}
                    className="px-3 py-2"
                    style={{
                      backgroundColor: isErr ? "var(--status-err-bg)" : "transparent",
                      borderBottom: "1px solid var(--border)",
                    }}
                  >
                    <div className="flex items-center justify-between gap-2">
                      <span
                        className="font-semibold"
                        style={{
                          color: isErr ? "var(--status-err-text)" : "var(--status-ok-text)",
                        }}
                      >
                        {isErr
                          ? `ERROR (code ${m.errorCode ?? -1})`
                          : m.kind === "result_set"
                          ? `OK — ${m.rows?.length ?? 0} row(s) (${
                              m.usedIndex ? "INDEX SCAN" : "SEQ SCAN"
                            })`
                          : `OK — ${m.message || `${m.affectedRows ?? 0} row(s) affected`}`}
                      </span>
                      <span className="text-[11px]" style={{ color: "var(--text-secondary)" }}>
                        {m.elapsedMs.toFixed(2)} ms
                      </span>
                    </div>
                    {m.sql && (
                      <div
                        className="mt-0.5 truncate text-[11px]"
                        style={{ color: "var(--text-secondary)" }}
                        title={m.sql}
                      >
                        &gt; {m.sql}
                      </div>
                    )}
                    {isErr && m.message && (
                      <div
                        className="mt-1 text-[11px]"
                        style={{ color: "var(--status-err-text)" }}
                      >
                        {m.message}
                      </div>
                    )}
                  </div>
                );
              })
            )}
          </div>
        )}

        {activeTab === "schema" && (
          <div className="p-3 font-mono text-[12px]">
            {!schema || schema.tables.length === 0 ? (
              <div style={{ color: "var(--text-muted)" }}>
                No tables in active database. Run CREATE TABLE to define a schema.
              </div>
            ) : (
              <div className="space-y-3">
                {schema.tables.map((t) => (
                  <div
                    key={t.name}
                    className="overflow-hidden rounded-[6px]"
                    style={{ border: "1px solid var(--border)" }}
                  >
                    <div
                      className="px-3 py-1.5 text-[11.5px] font-semibold"
                      style={{
                        backgroundColor: "var(--bg-subtle)",
                        borderBottom: "1px solid var(--border)",
                      }}
                    >
                      TABLE {t.name}
                    </div>
                    <table className="w-full border-collapse text-left text-[11.5px]">
                      <thead>
                        <tr
                          style={{
                            backgroundColor: "var(--bg-surface)",
                            borderBottom: "1px solid var(--border)",
                            color: "var(--text-secondary)",
                          }}
                        >
                          <th className="px-3 py-1.5 font-medium">Column</th>
                          <th className="px-3 py-1.5 font-medium">Type</th>
                          <th className="px-3 py-1.5 font-medium">Nullable</th>
                          <th className="px-3 py-1.5 font-medium">Key / Index</th>
                        </tr>
                      </thead>
                      <tbody>
                        {t.columns.map((c) => (
                          <tr key={c.name} style={{ borderBottom: "1px solid var(--border)" }}>
                            <td className="px-3 py-1.5">{c.name}</td>
                            <td className="px-3 py-1.5" style={{ color: "var(--text-secondary)" }}>
                              {c.type}
                            </td>
                            <td className="px-3 py-1.5" style={{ color: "var(--text-secondary)" }}>
                              {c.nullable ? "YES" : "NO"}
                            </td>
                            <td className="px-3 py-1.5">
                              {c.primaryKey ? "PRIMARY KEY" : c.indexed ? "INDEXED" : "-"}
                            </td>
                          </tr>
                        ))}
                      </tbody>
                    </table>
                  </div>
                ))}
              </div>
            )}
          </div>
        )}

        {activeTab === "terminal" && (
          <TerminalPane
            session={session}
            schema={schema}
            onSessionChange={onSessionChange}
            onRefreshSchema={onRefreshSchema}
            onRunEditorSql={onRunEditorSql}
            onOpenSaveAs={onOpenSaveAs}
          />
        )}

        {activeTab === "wire" && showWireInspector && (
          <table className="w-full border-collapse text-left font-mono text-[11.5px]">
            <thead>
              <tr
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  borderBottom: "1px solid var(--border)",
                }}
              >
                <th className="px-3 py-1.5">Time</th>
                <th className="px-3 py-1.5">OpCode</th>
                <th className="px-3 py-1.5">Target</th>
                <th className="px-3 py-1.5">Status</th>
                <th className="px-3 py-1.5 text-right">Elapsed</th>
                <th className="px-3 py-1.5">Detail</th>
              </tr>
            </thead>
            <tbody>
              {wireLogs.length === 0 ? (
                <tr>
                  <td colSpan={6} className="px-3 py-4 text-center" style={{ color: "var(--text-muted)" }}>
                    No wire frames captured yet.
                  </td>
                </tr>
              ) : (
                wireLogs.map((ev) => (
                  <tr key={ev.id} style={{ borderBottom: "1px solid var(--border)" }}>
                    <td className="px-3 py-1.5 whitespace-nowrap" style={{ color: "var(--text-muted)" }}>
                      {ev.timestamp}
                    </td>
                    <td className="px-3 py-1.5 font-semibold">{ev.op}</td>
                    <td className="px-3 py-1.5">{ev.target}</td>
                    <td
                      className="px-3 py-1.5 font-semibold"
                      style={{
                        color:
                          ev.status === "OK"
                            ? "var(--status-ok-text)"
                            : "var(--status-err-text)",
                      }}
                    >
                      {ev.status}
                    </td>
                    <td className="px-3 py-1.5 text-right">{ev.elapsedMs.toFixed(2)} ms</td>
                    <td className="px-3 py-1.5 truncate max-w-[360px]" title={ev.detail}>
                      {ev.detail}
                    </td>
                  </tr>
                ))
              )}
            </tbody>
          </table>
        )}
      </div>

      {/* Click-to-copy cell toast */}
      {copyToast && (
        <div
          role="status"
          className="pointer-events-none absolute bottom-3 right-3 z-20 flex items-center gap-1.5 rounded-[6px] px-2.5 py-1.5 font-mono text-[11px] shadow-sm"
          style={{
            backgroundColor: "var(--bg-surface)",
            color: "var(--text-primary)",
            border: "1px solid var(--border-strong)",
          }}
        >
          <Check className="h-3.5 w-3.5" style={{ color: "var(--status-ok-text)" }} />
          <span>{copyToast}</span>
        </div>
      )}
    </div>
  );
}
