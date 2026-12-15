"use client";

import React, { useState } from "react";
import {
  ChevronDown,
  ChevronRight,
  Database,
  Table2,
  KeyRound,
  ListTree,
  Eye,
  RefreshCw,
} from "lucide-react";
import { basenameOfPath, formatBytes } from "@/lib/client-api";
import type { SchemaInfo } from "@/lib/types";

interface SchemaExplorerProps {
  schema: SchemaInfo | null;
  loading: boolean;
  onRefresh: () => void;
  onInsertTableQuery: (tableName: string) => void;
}

export function SchemaExplorer({
  schema,
  loading,
  onRefresh,
  onInsertTableQuery,
}: SchemaExplorerProps) {
  const [tablesOpen, setTablesOpen] = useState(true);
  const [indexesOpen, setIndexesOpen] = useState(true);
  const [viewsOpen, setViewsOpen] = useState(false);
  const [expandedTables, setExpandedTables] = useState<Record<string, boolean>>({});

  const toggleTable = (name: string) => {
    setExpandedTables((prev) => ({ ...prev, [name]: !prev[name] }));
  };

  const tables = schema?.tables ?? [];
  const indexes = schema?.indexes ?? [];
  const views = schema?.views ?? [];

  return (
    <aside
      className="flex h-full min-h-0 flex-col select-none"
      style={{
        backgroundColor: "var(--bg-frame)",
        color: "var(--text-primary)",
      }}
    >
      {/* Active DB Info Header */}
      <div
        className="shrink-0 p-2.5"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex items-center justify-between gap-1.5">
          <div className="flex min-w-0 items-center gap-1.5">
            <Database className="h-3.5 w-3.5 shrink-0" />
            <span className="truncate font-mono text-[12px] font-semibold">
              {schema ? basenameOfPath(schema.activePath) : "No Database"}
            </span>
            {schema?.isTemporary && (
              <span
                className="shrink-0 px-1 py-0.5 font-mono text-[10px] font-semibold"
                style={{
                  backgroundColor: "var(--status-warn-bg)",
                  color: "var(--status-warn)",
                  border: "1px solid var(--status-warn)",
                  borderRadius: "2px",
                }}
              >
                TEMP
              </span>
            )}
          </div>
          <button
            type="button"
            onClick={onRefresh}
            disabled={loading}
            className="tdb-btn h-[22px] px-1.5"
            title="Refresh schema"
          >
            <RefreshCw className={`h-3 w-3 ${loading ? "animate-spin" : ""}`} />
          </button>
        </div>

        {schema && (
          <div className="mt-1 space-y-0.5 font-mono text-[11px]" style={{ color: "var(--text-secondary)" }}>
            <div className="truncate" title={schema.activePath}>
              {schema.activePath}
            </div>
            <div>
              Size: {formatBytes(schema.sizeBytes)} | {tables.length} table(s)
            </div>
          </div>
        )}
      </div>

      {/* Object Tree */}
      <div className="min-h-0 flex-1 overflow-auto p-1.5 text-[12px]">
        {/* Tables Section */}
        <div>
          <button
            type="button"
            onClick={() => setTablesOpen((o) => !o)}
            className="flex w-full items-center gap-1 px-1.5 py-1 text-left font-semibold hover:bg-[var(--bg-hover)]"
          >
            {tablesOpen ? (
              <ChevronDown className="h-3.5 w-3.5 shrink-0" />
            ) : (
              <ChevronRight className="h-3.5 w-3.5 shrink-0" />
            )}
            <Table2 className="h-3.5 w-3.5 shrink-0" />
            <span>Tables ({tables.length})</span>
          </button>

          {tablesOpen && (
            <div className="pl-3">
              {tables.length === 0 ? (
                <div className="px-2 py-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  No user tables
                </div>
              ) : (
                tables.map((t) => {
                  const isExp = Boolean(expandedTables[t.name]);
                  return (
                    <div key={t.name}>
                      <div
                        onClick={() => toggleTable(t.name)}
                        onDoubleClick={() => onInsertTableQuery(t.name)}
                        title="Double-click to insert SELECT * FROM table LIMIT 100;"
                        className="flex cursor-pointer items-center gap-1 px-1.5 py-1 font-mono text-[12px] hover:bg-[var(--bg-hover)]"
                      >
                        {isExp ? (
                          <ChevronDown className="h-3 w-3 shrink-0" />
                        ) : (
                          <ChevronRight className="h-3 w-3 shrink-0" />
                        )}
                        <Table2 className="h-3 w-3 shrink-0" style={{ color: "var(--accent)" }} />
                        <span className="truncate">{t.name}</span>
                        <span
                          className="ml-auto text-[10px]"
                          style={{ color: "var(--text-muted)" }}
                        >
                          {t.columns.length}c
                        </span>
                      </div>

                      {isExp && (
                        <div className="pl-5">
                          {t.columns.map((col) => (
                            <div
                              key={col.name}
                              className="flex items-center gap-1.5 px-1.5 py-0.5 font-mono text-[11px]"
                            >
                              {col.primaryKey ? (
                                <KeyRound
                                  className="h-3 w-3 shrink-0"
                                  style={{ color: "var(--accent)" }}
                                />
                              ) : (
                                <span
                                  className="inline-block h-1.5 w-1.5 shrink-0"
                                  style={{ backgroundColor: "var(--border-strong)" }}
                                />
                              )}
                              <span className="truncate">{col.name}</span>
                              <span
                                className="ml-auto shrink-0 text-[10px]"
                                style={{ color: "var(--text-secondary)" }}
                              >
                                {col.type}
                                {col.primaryKey ? " PK" : ""}
                                {!col.primaryKey && col.indexed ? " IDX" : ""}
                              </span>
                            </div>
                          ))}
                        </div>
                      )}
                    </div>
                  );
                })
              )}
            </div>
          )}
        </div>

        {/* Indexes Section */}
        <div className="mt-1">
          <button
            type="button"
            onClick={() => setIndexesOpen((o) => !o)}
            className="flex w-full items-center gap-1 px-1.5 py-1 text-left font-semibold hover:bg-[var(--bg-hover)]"
          >
            {indexesOpen ? (
              <ChevronDown className="h-3.5 w-3.5 shrink-0" />
            ) : (
              <ChevronRight className="h-3.5 w-3.5 shrink-0" />
            )}
            <ListTree className="h-3.5 w-3.5 shrink-0" />
            <span>Indexes ({indexes.length})</span>
          </button>

          {indexesOpen && (
            <div className="pl-4">
              {indexes.length === 0 ? (
                <div className="px-2 py-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  No indexes
                </div>
              ) : (
                indexes.map((idx) => (
                  <div
                    key={`${idx.tableName}.${idx.name}`}
                    className="flex items-center justify-between gap-1 px-1.5 py-0.5 font-mono text-[11px]"
                    title={`${idx.tableName}(${idx.columnName}) [${idx.keyType}]`}
                  >
                    <span className="truncate">{idx.name}</span>
                    <span className="shrink-0 text-[10px]" style={{ color: "var(--text-muted)" }}>
                      {idx.tableName}.{idx.columnName}
                      {idx.unique ? " UQ" : ""}
                    </span>
                  </div>
                ))
              )}
            </div>
          )}
        </div>

        {/* Views Section */}
        <div className="mt-1">
          <button
            type="button"
            onClick={() => setViewsOpen((o) => !o)}
            className="flex w-full items-center gap-1 px-1.5 py-1 text-left font-semibold hover:bg-[var(--bg-hover)]"
          >
            {viewsOpen ? (
              <ChevronDown className="h-3.5 w-3.5 shrink-0" />
            ) : (
              <ChevronRight className="h-3.5 w-3.5 shrink-0" />
            )}
            <Eye className="h-3.5 w-3.5 shrink-0" />
            <span>Views ({views.length})</span>
          </button>

          {viewsOpen && (
            <div className="pl-4">
              {views.length === 0 ? (
                <div className="px-2 py-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  No views
                </div>
              ) : (
                views.map((v) => (
                  <div key={v.name} className="truncate px-1.5 py-0.5 font-mono text-[11px]">
                    {v.name}
                  </div>
                ))
              )}
            </div>
          )}
        </div>
      </div>

      {/* Explorer Hint Footer */}
      <div
        className="shrink-0 px-2.5 py-1 text-[11px]"
        style={{
          borderTop: "1px solid var(--border)",
          color: "var(--text-muted)",
        }}
      >
        Double-click a table to query rows
      </div>
    </aside>
  );
}
