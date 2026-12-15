"use client";

import React from "react";
import type { QueryResultPayload, SchemaInfo, WireCell, WireEventLog } from "@/lib/types";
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
}

function renderCell(cell: WireCell) {
  if (cell.type === "NULL" || cell.value === null) {
    return (
      <span className="italic" style={{ color: "var(--text-muted)" }}>
        NULL
      </span>
    );
  }
  if (cell.type === "BOOL") {
    return <span>{cell.value ? "TRUE" : "FALSE"}</span>;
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
}: ResultsPaneProps) {
  const tabBtn = (id: OutputTab, label: string, count?: number) => {
    const active = activeTab === id;
    return (
      <button
        type="button"
        onClick={() => onSelectTab(id)}
        className="flex h-full items-center gap-1.5 px-3 text-[12px] font-medium"
        style={{
          backgroundColor: active ? "var(--bg-surface)" : "transparent",
          color: active ? "var(--text-primary)" : "var(--text-secondary)",
          borderRight: "1px solid var(--border)",
          borderBottom: active ? "2px solid var(--accent)" : "2px solid transparent",
        }}
      >
        <span>{label}</span>
        {count !== undefined && (
          <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
            ({count})
          </span>
        )}
      </button>
    );
  };

  return (
    <div
      className="flex h-full min-h-0 flex-col"
      style={{ backgroundColor: "var(--bg-surface)", color: "var(--text-primary)" }}
    >
      {/* Output Tab Strip */}
      <div
        className="flex h-7 shrink-0 items-center justify-between"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex h-full items-center">
          {tabBtn("results", "Results", lastResultSet?.rows?.length)}
          {tabBtn("messages", "Messages", messages.length)}
          {tabBtn("schema", "Schema Preview", schema?.tables.length)}
          {tabBtn("terminal", "Terminal")}
          {showWireInspector && tabBtn("wire", "Wire Inspector", wireLogs.length)}
        </div>

        {/* Right execution readout */}
        {lastResultSet && activeTab === "results" && (
          <div
            className="flex items-center gap-3 pr-3 font-mono text-[11px]"
            style={{ color: "var(--text-secondary)" }}
          >
            <span
              className="px-1.5 py-0.5 font-semibold"
              style={{
                backgroundColor: lastResultSet.usedIndex
                  ? "var(--status-ok-bg)"
                  : "var(--bg-frame)",
                color: lastResultSet.usedIndex
                  ? "var(--status-ok-text)"
                  : "var(--text-secondary)",
                border: "1px solid var(--border)",
                borderRadius: "2px",
              }}
            >
              {lastResultSet.usedIndex ? "INDEX SCAN" : "SEQ SCAN"}
            </span>
            <span>{lastResultSet.rows?.length ?? 0} row(s)</span>
            <span>{lastResultSet.elapsedMs.toFixed(2)} ms</span>
            {lastResultSet.wireBytes !== undefined && (
              <span>{lastResultSet.wireBytes} B</span>
            )}
          </div>
        )}
      </div>

      {/* Tab Body */}
      <div className="min-h-0 flex-1 overflow-auto">
        {activeTab === "results" && (
          <>
            {!lastResultSet ? (
              <div
                className="p-4 font-mono text-[12px]"
                style={{ color: "var(--text-muted)" }}
              >
                No result set yet. Execute a SELECT query to inspect rows.
              </div>
            ) : (
              <table className="w-full border-collapse text-left font-mono text-[12px]">
                <thead className="sticky top-0 z-10">
                  <tr
                    style={{
                      backgroundColor: "var(--bg-menubar)",
                      borderBottom: "1px solid var(--border)",
                    }}
                  >
                    <th
                      className="w-10 px-2 py-1 text-right text-[11px] font-normal"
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
                        className="px-2.5 py-1 font-semibold whitespace-nowrap"
                        style={{ borderRight: "1px solid var(--border)" }}
                      >
                        {col}
                      </th>
                    ))}
                  </tr>
                </thead>
                <tbody>
                  {(lastResultSet.rows ?? []).length === 0 ? (
                    <tr>
                      <td
                        colSpan={(lastResultSet.columns?.length ?? 0) + 1}
                        className="px-3 py-4 text-center text-[12px]"
                        style={{ color: "var(--text-muted)" }}
                      >
                        0 rows returned
                      </td>
                    </tr>
                  ) : (
                    (lastResultSet.rows ?? []).map((row, ri) => (
                      <tr
                        key={ri}
                        style={{
                          backgroundColor:
                            ri % 2 === 1 ? "var(--bg-subtle)" : "var(--bg-surface)",
                          borderBottom: "1px solid var(--border)",
                        }}
                      >
                        <td
                          className="px-2 py-1 text-right text-[11px]"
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
                              className={`px-2.5 py-1 whitespace-nowrap ${numeric ? "text-right" : ""}`}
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
                          ? `OK — ${m.rows?.length ?? 0} row(s) (${m.usedIndex ? "INDEX SCAN" : "SEQ SCAN"})`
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
                    style={{
                      border: "1px solid var(--border)",
                      borderRadius: "2px",
                    }}
                  >
                    <div
                      className="px-2.5 py-1 font-semibold"
                      style={{
                        backgroundColor: "var(--bg-menubar)",
                        borderBottom: "1px solid var(--border)",
                      }}
                    >
                      TABLE {t.name}
                    </div>
                    <table className="w-full border-collapse text-left text-[11.5px]">
                      <thead>
                        <tr
                          style={{
                            backgroundColor: "var(--bg-frame)",
                            borderBottom: "1px solid var(--border)",
                          }}
                        >
                          <th className="px-2.5 py-1">Column</th>
                          <th className="px-2.5 py-1">Type</th>
                          <th className="px-2.5 py-1">Nullable</th>
                          <th className="px-2.5 py-1">Key / Index</th>
                        </tr>
                      </thead>
                      <tbody>
                        {t.columns.map((c) => (
                          <tr key={c.name} style={{ borderBottom: "1px solid var(--border)" }}>
                            <td className="px-2.5 py-1">{c.name}</td>
                            <td className="px-2.5 py-1">{c.type}</td>
                            <td className="px-2.5 py-1">{c.nullable ? "YES" : "NO"}</td>
                            <td className="px-2.5 py-1">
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
                  backgroundColor: "var(--bg-menubar)",
                  borderBottom: "1px solid var(--border)",
                }}
              >
                <th className="px-2.5 py-1">Time</th>
                <th className="px-2.5 py-1">OpCode</th>
                <th className="px-2.5 py-1">Target</th>
                <th className="px-2.5 py-1">Status</th>
                <th className="px-2.5 py-1 text-right">Elapsed</th>
                <th className="px-2.5 py-1">Detail</th>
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
                    <td className="px-2.5 py-1 whitespace-nowrap" style={{ color: "var(--text-muted)" }}>
                      {ev.timestamp}
                    </td>
                    <td className="px-2.5 py-1 font-semibold">{ev.op}</td>
                    <td className="px-2.5 py-1">{ev.target}</td>
                    <td
                      className="px-2.5 py-1 font-semibold"
                      style={{
                        color:
                          ev.status === "OK"
                            ? "var(--status-ok-text)"
                            : "var(--status-err-text)",
                      }}
                    >
                      {ev.status}
                    </td>
                    <td className="px-2.5 py-1 text-right">{ev.elapsedMs.toFixed(2)} ms</td>
                    <td className="px-2.5 py-1 truncate max-w-[360px]" title={ev.detail}>
                      {ev.detail}
                    </td>
                  </tr>
                ))
              )}
            </tbody>
          </table>
        )}
      </div>
    </div>
  );
}
