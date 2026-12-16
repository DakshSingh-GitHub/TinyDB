"use client";

import React, { useEffect, useMemo, useRef, useState } from "react";
import {
  ChevronDown,
  ChevronRight,
  Database,
  Table2,
  KeyRound,
  ListTree,
  Eye,
  RefreshCw,
  Search,
  X,
} from "lucide-react";
import { basenameOfPath, formatBytes } from "@/lib/client-api";
import type { IndexSchema, SchemaInfo } from "@/lib/types";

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
  const [indexesOpen, setIndexesOpen] = useState(false);
  const [viewsOpen, setViewsOpen] = useState(false);
  const [expandedTables, setExpandedTables] = useState<Record<string, boolean>>({});
  const [filterText, setFilterText] = useState("");
  const filterInputRef = useRef<HTMLInputElement>(null);

  // Cmd+K / Ctrl+K focuses object filter
  useEffect(() => {
    const onKeyDown = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "k") {
        e.preventDefault();
        filterInputRef.current?.focus();
        filterInputRef.current?.select();
      }
    };
    window.addEventListener("keydown", onKeyDown);
    return () => window.removeEventListener("keydown", onKeyDown);
  }, []);

  const toggleTable = (name: string) => {
    setExpandedTables((prev) => ({ ...prev, [name]: !prev[name] }));
  };

  const tables = schema?.tables ?? [];
  const indexes = schema?.indexes ?? [];
  const views = schema?.views ?? [];

  const query = filterText.trim().toLowerCase();

  const filteredTables = useMemo(() => {
    if (!query) return tables;
    return tables.filter(
      (t) =>
        t.name.toLowerCase().includes(query) ||
        t.columns.some((c) => c.name.toLowerCase().includes(query))
    );
  }, [tables, query]);

  const filteredIndexes = useMemo(() => {
    if (!query) return indexes;
    return indexes.filter(
      (idx) =>
        idx.name.toLowerCase().includes(query) ||
        idx.tableName.toLowerCase().includes(query) ||
        idx.columnName.toLowerCase().includes(query)
    );
  }, [indexes, query]);

  const filteredViews = useMemo(() => {
    if (!query) return views;
    return views.filter((v) => v.name.toLowerCase().includes(query));
  }, [views, query]);

  const indexesByTable = useMemo(() => {
    const map = new Map<string, IndexSchema[]>();
    for (const idx of indexes) {
      const list = map.get(idx.tableName) ?? [];
      list.push(idx);
      map.set(idx.tableName, list);
    }
    return map;
  }, [indexes]);

  const renderIndexRow = (idx: IndexSchema, subtitle: string) => (
    <div
      key={`${idx.tableName}.${idx.name}`}
      className="flex items-center justify-between gap-2 rounded-[4px] px-1.5 py-1 hover:bg-[var(--bg-hover)]"
      title={`${idx.name} on ${idx.tableName}(${idx.columnName}) [${idx.keyType}]`}
    >
      <div className="min-w-0 flex-1">
        <div className="truncate font-mono text-[11px]" style={{ color: "var(--text-primary)" }}>
          {idx.name}
        </div>
        <div className="truncate font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
          {subtitle}
        </div>
      </div>
      <span
        className="shrink-0 rounded-[4px] px-1.5 py-0.5 font-mono text-[9.5px] font-semibold"
        style={{
          backgroundColor: idx.unique ? "var(--accent-tint)" : "var(--bg-subtle)",
          color: idx.unique ? "var(--accent)" : "var(--text-secondary)",
          border: "1px solid var(--border)",
        }}
      >
        {idx.unique ? "UQ" : "IDX"}
      </span>
    </div>
  );

  return (
    <aside
      className="flex h-full min-h-0 flex-col select-none"
      style={{
        backgroundColor: "var(--bg-frame)",
        color: "var(--text-primary)",
      }}
    >
      {/* Active DB Card */}
      <div className="shrink-0 p-2 pb-1.5">
        <div
          className="rounded-[6px] p-2.5"
          style={{
            backgroundColor: "var(--bg-surface)",
            border: "1px solid var(--border)",
          }}
        >
          <div className="flex items-center justify-between gap-1.5">
            <div className="flex min-w-0 items-center gap-1.5">
              <Database className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--accent)" }} />
              <span className="truncate font-mono text-[12px] font-semibold">
                {schema ? basenameOfPath(schema.activePath) : "No Database"}
              </span>
              {schema?.isTemporary && (
                <span
                  className="shrink-0 rounded-[4px] px-1.5 py-0.5 font-mono text-[9.5px] font-semibold"
                  style={{
                    backgroundColor: "var(--status-warn-bg)",
                    color: "var(--status-warn-text)",
                    border: "1px solid var(--status-warn-border)",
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
              className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] shrink-0 p-0"
              title="Refresh schema"
              aria-label="Refresh schema"
            >
              <RefreshCw className={`h-3 w-3 ${loading ? "animate-spin" : ""}`} />
            </button>
          </div>

          {schema && (
            <div className="mt-1.5 space-y-0.5">
              <div className="text-[11px]" style={{ color: "var(--text-secondary)" }}>
                {formatBytes(schema.sizeBytes)} · {tables.length}{" "}
                {tables.length === 1 ? "table" : "tables"}
              </div>
              <div
                className="truncate font-mono text-[10.5px]"
                style={{ color: "var(--text-muted)" }}
                title={schema.activePath}
              >
                {schema.activePath}
              </div>
            </div>
          )}
        </div>

        {/* Object Filter Input */}
        <div className="relative mt-2">
          <Search
            className="pointer-events-none absolute left-2.5 top-1/2 h-3.5 w-3.5 -translate-y-1/2"
            style={{ color: "var(--text-muted)" }}
          />
          <input
            ref={filterInputRef}
            type="text"
            value={filterText}
            onChange={(e) => setFilterText(e.target.value)}
            placeholder="Filter objects... (Cmd+K)"
            aria-label="Filter objects"
            className="tdb-input h-[28px] w-full pl-8 pr-7 text-[11.5px]"
          />
          {filterText && (
            <button
              type="button"
              onClick={() => setFilterText("")}
              className="absolute right-1.5 top-1/2 flex h-4 w-4 -translate-y-1/2 items-center justify-center rounded-[4px] hover:bg-[var(--bg-hover)]"
              style={{ color: "var(--text-muted)" }}
              aria-label="Clear filter"
            >
              <X className="h-3 w-3" />
            </button>
          )}
        </div>
      </div>

      {/* Object Tree */}
      <div className="min-h-0 flex-1 overflow-auto px-2 pb-4 pt-1 text-[12px]">
        {/* Tables Section */}
        <div>
          <button
            type="button"
            onClick={() => setTablesOpen((o) => !o)}
            className="flex w-full items-center gap-1.5 rounded-[5px] px-1.5 py-1 text-left text-[11.5px] font-semibold hover:bg-[var(--bg-hover)]"
            style={{ color: "var(--text-secondary)" }}
          >
            {tablesOpen ? (
              <ChevronDown className="h-3.5 w-3.5 shrink-0" />
            ) : (
              <ChevronRight className="h-3.5 w-3.5 shrink-0" />
            )}
            <Table2 className="h-3.5 w-3.5 shrink-0" />
            <span>Tables ({filteredTables.length})</span>
          </button>

          {tablesOpen && (
            <div className="mt-0.5 space-y-0.5 pl-2">
              {filteredTables.length === 0 ? (
                <div className="px-2 py-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  {query ? "No matching tables" : "No user tables"}
                </div>
              ) : (
                filteredTables.map((t) => {
                  const isExp = Boolean(expandedTables[t.name]);
                  const tableIndexes = indexesByTable.get(t.name) ?? [];
                  return (
                    <div key={t.name}>
                      <div
                        onClick={() => toggleTable(t.name)}
                        onDoubleClick={() => onInsertTableQuery(t.name)}
                        title="Click to expand columns · Double-click to query rows"
                        className="flex cursor-pointer items-center gap-1.5 rounded-[5px] px-1.5 py-1 font-mono text-[12px] hover:bg-[var(--bg-hover)]"
                      >
                        {isExp ? (
                          <ChevronDown className="h-3 w-3 shrink-0" style={{ color: "var(--text-muted)" }} />
                        ) : (
                          <ChevronRight className="h-3 w-3 shrink-0" style={{ color: "var(--text-muted)" }} />
                        )}
                        <Table2 className="h-3 w-3 shrink-0" style={{ color: "var(--accent)" }} />
                        <span className="truncate">{t.name}</span>
                        <span
                          className="ml-auto shrink-0 text-[10px]"
                          style={{ color: "var(--text-muted)" }}
                        >
                          {t.columns.length}c
                        </span>
                      </div>

                      {isExp && (
                        <div
                          className="ml-3 mt-0.5 space-y-0.5 pl-2"
                          style={{ borderLeft: "1px solid var(--border)" }}
                        >
                          {t.columns.map((col) => (
                            <div
                              key={col.name}
                              className="flex items-center gap-1.5 rounded-[4px] px-1.5 py-0.5 font-mono text-[11px]"
                            >
                              {col.primaryKey ? (
                                <KeyRound
                                  className="h-3 w-3 shrink-0"
                                  style={{ color: "var(--accent)" }}
                                />
                              ) : (
                                <span
                                  className="inline-block h-1.5 w-1.5 shrink-0 rounded-full"
                                  style={{ backgroundColor: "var(--border-strong)" }}
                                />
                              )}
                              <span className="truncate" style={{ color: "var(--text-primary)" }}>
                                {col.name}
                              </span>
                              <span
                                className="ml-auto shrink-0 text-[10px]"
                                style={{ color: "var(--text-muted)" }}
                              >
                                {col.type}
                                {col.primaryKey ? " · PK" : ""}
                                {!col.primaryKey && col.indexed ? " · IDX" : ""}
                              </span>
                            </div>
                          ))}

                          {/* Table-scoped indexes */}
                          {tableIndexes.length > 0 && (
                            <div className="mt-1 pt-1" style={{ borderTop: "1px dashed var(--border)" }}>
                              <div
                                className="px-1.5 pb-0.5 text-[10px] font-medium uppercase tracking-wider"
                                style={{ color: "var(--text-muted)" }}
                              >
                                Indexes ({tableIndexes.length})
                              </div>
                              {tableIndexes.map((idx) => renderIndexRow(idx, idx.columnName))}
                            </div>
                          )}
                        </div>
                      )}
                    </div>
                  );
                })
              )}
            </div>
          )}
        </div>

        {/* Top-level Indexes Section (collapsed by default) */}
        <div className="mt-2">
          <button
            type="button"
            onClick={() => setIndexesOpen((o) => !o)}
            className="flex w-full items-center gap-1.5 rounded-[5px] px-1.5 py-1 text-left text-[11.5px] font-semibold hover:bg-[var(--bg-hover)]"
            style={{ color: "var(--text-secondary)" }}
          >
            {indexesOpen ? (
              <ChevronDown className="h-3.5 w-3.5 shrink-0" />
            ) : (
              <ChevronRight className="h-3.5 w-3.5 shrink-0" />
            )}
            <ListTree className="h-3.5 w-3.5 shrink-0" />
            <span>Indexes ({filteredIndexes.length})</span>
          </button>

          {indexesOpen && (
            <div className="mt-0.5 space-y-0.5 pl-3">
              {filteredIndexes.length === 0 ? (
                <div className="px-2 py-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  {query ? "No matching indexes" : "No indexes"}
                </div>
              ) : (
                filteredIndexes.map((idx) =>
                  renderIndexRow(idx, `${idx.tableName}.${idx.columnName}`)
                )
              )}
            </div>
          )}
        </div>

        {/* Views Section */}
        <div className="mt-2">
          <button
            type="button"
            onClick={() => setViewsOpen((o) => !o)}
            className="flex w-full items-center gap-1.5 rounded-[5px] px-1.5 py-1 text-left text-[11.5px] font-semibold hover:bg-[var(--bg-hover)]"
            style={{ color: "var(--text-secondary)" }}
          >
            {viewsOpen ? (
              <ChevronDown className="h-3.5 w-3.5 shrink-0" />
            ) : (
              <ChevronRight className="h-3.5 w-3.5 shrink-0" />
            )}
            <Eye className="h-3.5 w-3.5 shrink-0" />
            <span>Views ({filteredViews.length})</span>
          </button>

          {viewsOpen && (
            <div className="mt-0.5 space-y-0.5 pl-3">
              {filteredViews.length === 0 ? (
                <div className="px-2 py-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  {query ? "No matching views" : "No views"}
                </div>
              ) : (
                filteredViews.map((v) => (
                  <div
                    key={v.name}
                    className="truncate rounded-[4px] px-1.5 py-0.5 font-mono text-[11px] hover:bg-[var(--bg-hover)]"
                    title={v.definition}
                  >
                    {v.name}
                  </div>
                ))
              )}
            </div>
          )}
        </div>
      </div>
    </aside>
  );
}
