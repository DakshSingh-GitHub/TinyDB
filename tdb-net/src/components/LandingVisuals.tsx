"use client";

import React, { useEffect, useState } from "react";
import {
  Activity,
  Binary,
  Check,
  CheckCircle2,
  Cpu,
  Database,
  FileCode2,
  FolderOpen,
  GitBranch,
  GitCommitHorizontal,
  HardDrive,
  Layers,
  Lock,
  Play,
  RotateCcw,
  Search,
  Server,
  ShieldCheck,
  Terminal,
} from "lucide-react";

type PreviewTab = "sql" | "wire" | "cli";

export function WorkbenchHeroPreview() {
  const [activeTab, setActiveTab] = useState<PreviewTab>("sql");
  const [isFlashing, setIsFlashing] = useState(false);
  const [runCount, setRunCount] = useState(1);

  useEffect(() => {
    if (!isFlashing) return;
    const timer = window.setTimeout(() => setIsFlashing(false), 750);
    return () => window.clearTimeout(timer);
  }, [isFlashing]);

  const handleRunQuery = () => {
    setActiveTab("sql");
    setRunCount((prev) => prev + 1);
    setIsFlashing(true);
  };

  return (
    <div
      className="tdb-bento-card overflow-hidden shadow-2xl"
      style={{
        backgroundColor: "var(--landing-surface)",
        borderColor: "var(--landing-border-strong)",
      }}
    >
      {/* Window Titlebar */}
      <div
        className="flex flex-wrap items-center justify-between gap-2 px-3.5 py-2.5"
        style={{
          backgroundColor: "var(--landing-surface-2)",
          borderBottom: "1px solid var(--landing-border)",
        }}
      >
        <div className="flex items-center gap-2.5">
          <div className="flex items-center gap-1.5" aria-hidden="true">
            <span className="h-2.5 w-2.5 rounded-full bg-white/15" />
            <span className="h-2.5 w-2.5 rounded-full bg-white/15" />
            <span className="h-2.5 w-2.5 rounded-full bg-white/15" />
          </div>
          <span className="font-mono text-[11px] font-medium" style={{ color: "var(--text-secondary)" }}>
            127.0.0.1:9090 · sample.db
          </span>
        </div>

        <div className="flex items-center gap-2">
          <span
            className="inline-flex items-center gap-1.5 rounded-[5px] px-2 py-0.5 font-mono text-[10px] font-medium"
            style={{
              backgroundColor: "rgba(16, 185, 129, 0.12)",
              color: "var(--landing-emerald)",
              border: "1px solid rgba(16, 185, 129, 0.28)",
            }}
          >
            <span className="tdb-ping-dot h-1.5 w-1.5 rounded-full" style={{ backgroundColor: "var(--landing-emerald)" }} />
            TLS 1.3
          </span>
          <span
            className="rounded-[5px] px-2 py-0.5 font-mono text-[10px] font-medium"
            style={{
              backgroundColor: "rgba(59, 130, 246, 0.12)",
              color: "var(--landing-cobalt)",
              border: "1px solid rgba(59, 130, 246, 0.28)",
            }}
          >
            MVCC · SSI
          </span>
        </div>
      </div>

      {/* Mode Tabs + Run Query Action */}
      <div
        className="flex flex-wrap items-center justify-between gap-2 px-3 py-1.5"
        style={{
          backgroundColor: "var(--landing-bg)",
          borderBottom: "1px solid var(--landing-border)",
        }}
      >
        <div className="flex items-center gap-1" role="tablist" aria-label="Workbench preview mode">
          {(
            [
              { id: "sql", label: "01_orders.sql", icon: FileCode2 },
              { id: "wire", label: "Wire Inspector", icon: Binary },
              { id: "cli", label: "CLI REPL", icon: Terminal },
            ] as const
          ).map((tab) => {
            const Icon = tab.icon;
            const selected = activeTab === tab.id;
            return (
              <button
                key={tab.id}
                type="button"
                role="tab"
                aria-selected={selected}
                onClick={() => setActiveTab(tab.id)}
                className="inline-flex h-[26px] cursor-pointer items-center gap-1.5 rounded-[6px] px-2.5 font-mono text-[11px] font-medium transition-colors duration-150"
                style={{
                  backgroundColor: selected ? "var(--landing-surface-2)" : "transparent",
                  color: selected ? "var(--text-primary)" : "var(--text-secondary)",
                  border: selected ? "1px solid var(--landing-border-strong)" : "1px solid transparent",
                }}
              >
                <Icon className="h-3 w-3" style={{ color: selected ? "var(--landing-cobalt)" : "var(--text-muted)" }} />
                <span>{tab.label}</span>
              </button>
            );
          })}
        </div>

        <button
          type="button"
          onClick={handleRunQuery}
          className="inline-flex h-[26px] cursor-pointer items-center gap-1.5 rounded-[6px] px-2.5 font-mono text-[11px] font-medium text-white transition-all duration-150"
          style={{
            backgroundColor: "var(--landing-cobalt)",
            border: "1px solid rgba(255, 255, 255, 0.14)",
          }}
        >
          <Play className="h-2.5 w-2.5 fill-current" />
          <span>Run Query</span>
          <kbd className="rounded bg-black/25 px-1 py-0.2 text-[9.5px] font-normal">⌘↵</kbd>
        </button>
      </div>

      {/* Tab Body */}
      {activeTab === "sql" && (
        <div>
          <div
            className="grid grid-cols-[28px_1fr] gap-2 px-3.5 py-3.5 font-mono text-[11.5px] leading-[1.65]"
            style={{ borderBottom: "1px solid var(--landing-border)" }}
          >
            <div className="select-none text-right" style={{ color: "var(--text-muted)" }}>
              <div>1</div>
              <div>2</div>
              <div>3</div>
              <div>4</div>
              <div>5</div>
            </div>
            <div className="overflow-x-auto whitespace-pre">
              <div>
                <span style={{ color: "var(--syn-comment)" }}>-- Exact NUMERIC(12,2) + packed PK B+ Tree lookup</span>
              </div>
              <div>
                <span style={{ color: "var(--syn-keyword)" }}>SELECT</span> id, customer, total_usd, status
              </div>
              <div>
                <span style={{ color: "var(--syn-keyword)" }}>FROM</span> orders
              </div>
              <div>
                <span style={{ color: "var(--syn-keyword)" }}>WHERE</span> id{" "}
                <span style={{ color: "var(--syn-operator)" }}>=</span>{" "}
                <span style={{ color: "var(--syn-number)" }}>42</span>{" "}
                <span style={{ color: "var(--syn-keyword)" }}>AND</span> status{" "}
                <span style={{ color: "var(--syn-operator)" }}>=</span>{" "}
                <span style={{ color: "var(--syn-string)" }}>&apos;SETTLED&apos;</span>;
              </div>
              <div>
                <span style={{ color: "var(--syn-keyword)" }}>COMMIT</span>;
              </div>
            </div>
          </div>

          {/* Telemetry Bar (flashes emerald on Run Query) */}
          <div
            className="flex flex-wrap items-center justify-between gap-2 px-3.5 py-2 font-mono text-[10.5px] transition-colors duration-200"
            style={{
              backgroundColor: isFlashing ? "rgba(16, 185, 129, 0.16)" : "var(--landing-surface-2)",
              borderBottom: "1px solid var(--landing-border)",
            }}
          >
            <div className="flex flex-wrap items-center gap-2">
              <span className="inline-flex items-center gap-1 font-medium" style={{ color: "var(--landing-emerald)" }}>
                <CheckCircle2 className="h-3 w-3" />
                1 row returned
              </span>
              <span style={{ color: "var(--text-muted)" }}>|</span>
              <span style={{ color: "var(--landing-emerald)" }}>INDEX SCAN (__pk_orders)</span>
            </div>
            <span style={{ color: isFlashing ? "var(--landing-emerald)" : "var(--text-secondary)" }}>
              2.6 µs p50 · LSN 4096 {runCount > 1 ? `· run #${runCount}` : ""}
            </span>
          </div>

          {/* Result Grid */}
          <div className="overflow-x-auto">
            <table className="w-full border-collapse text-left font-mono text-[11px]">
              <thead>
                <tr style={{ backgroundColor: "var(--landing-bg)", borderBottom: "1px solid var(--landing-border)" }}>
                  <th className="px-3.5 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                    id <span style={{ color: "var(--syn-type)" }}>INT64</span>
                  </th>
                  <th className="px-3.5 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                    customer <span style={{ color: "var(--syn-type)" }}>VARCHAR</span>
                  </th>
                  <th className="px-3.5 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                    total_usd <span style={{ color: "var(--syn-type)" }}>NUMERIC</span>
                  </th>
                  <th className="px-3.5 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                    status <span style={{ color: "var(--syn-type)" }}>VARCHAR</span>
                  </th>
                </tr>
              </thead>
              <tbody>
                <tr>
                  <td className="px-3.5 py-2.5" style={{ color: "var(--syn-number)" }}>
                    42
                  </td>
                  <td className="px-3.5 py-2.5">Acme Robotics</td>
                  <td className="px-3.5 py-2.5" style={{ color: "var(--syn-number)" }}>
                    1480.50
                  </td>
                  <td className="px-3.5 py-2.5" style={{ color: "var(--landing-emerald)" }}>
                    SETTLED
                  </td>
                </tr>
              </tbody>
            </table>
          </div>
        </div>
      )}

      {activeTab === "wire" && (
        <div className="space-y-2 p-3.5 font-mono text-[11px]">
          <div
            className="flex items-center justify-between rounded-[6px] px-3 py-2"
            style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
          >
            <div>
              <div style={{ color: "var(--landing-cobalt)" }}>TX → AUTH (0x05)</div>
              <div className="mt-0.5 text-[10px]" style={{ color: "var(--text-muted)" }}>
                hdr: 0x54 0x01 0x05 [len:4B] · TLS 1.3 · master.auth
              </div>
            </div>
            <span style={{ color: "var(--text-secondary)" }}>38 B</span>
          </div>
          <div
            className="flex items-center justify-between rounded-[6px] px-3 py-2"
            style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
          >
            <div>
              <div style={{ color: "var(--syn-keyword)" }}>TX → QUERY_STREAM (0x11) / PREPARE (0x0E)</div>
              <div className="mt-0.5 text-[10px]" style={{ color: "var(--text-muted)" }}>
                session #14 · MVCC SSI · 4 MiB batch cap
              </div>
            </div>
            <span style={{ color: "var(--text-secondary)" }}>74 B</span>
          </div>
          <div
            className="flex items-center justify-between rounded-[6px] px-3 py-2"
            style={{ backgroundColor: "rgba(16, 185, 129, 0.1)", border: "1px solid rgba(16, 185, 129, 0.25)" }}
          >
            <div>
              <div style={{ color: "var(--landing-emerald)" }}>RX ← RESULT_SET (0x82) / BATCH_DATA (0x8C)</div>
              <div className="mt-0.5 text-[10px]" style={{ color: "var(--landing-emerald)" }}>
                2.6 µs p50 · LSN 4096 · Slice-by-8 CRC32 OK
              </div>
            </div>
            <span style={{ color: "var(--landing-emerald)" }}>128 B</span>
          </div>
        </div>
      )}

      {activeTab === "cli" && (
        <div className="space-y-1.5 p-4 font-mono text-[11px] leading-relaxed">
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>tinydb&gt;</span> .tables
          </div>
          <div style={{ color: "var(--text-secondary)" }}>orders  line_items  customers  (views: v_settled)</div>
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>tinydb&gt;</span> /explain SELECT * FROM orders WHERE id = 42;
          </div>
          <div style={{ color: "var(--text-secondary)" }}>
            IndexScan(__pk_orders) [rows=1, cost=2.0] · plan_cache=HIT
          </div>
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>tinydb&gt;</span> .stats
          </div>
          <div style={{ color: "var(--landing-emerald)" }}>
            ARC hit: 98.9% · shards: 16 · format: TDB1
          </div>
        </div>
      )}
    </div>
  );
}

export function BentoCapabilitiesGrid() {
  const [txMode, setTxMode] = useState<"auto" | "explicit">("explicit");

  return (
    <div className="grid grid-cols-1 gap-4 lg:grid-cols-6">
      {/* 1. Multi-Tab SQL Workbench & Phase 9 SQL (Wide 2-col -> lg:col-span-4) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-4">
        <div className="flex flex-wrap items-start justify-between gap-2">
          <div className="flex items-center gap-2.5">
            <span
              className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              <FileCode2 className="h-3.5 w-3.5" />
            </span>
            <div>
              <h3 className="m-0 text-[14px] font-semibold">Full-Surface SQL Workbench</h3>
              <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                Syntax-highlighted tabs for JOINs, CTEs, set ops, window functions, triggers, and BM25 full-text search.
              </p>
            </div>
          </div>
          <div className="flex items-center gap-1.5 font-mono text-[10px]">
            <kbd
              className="rounded px-1.5 py-0.5"
              style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
            >
              ⌘↵
            </kbd>
            <kbd
              className="rounded px-1.5 py-0.5"
              style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
            >
              ⌘⇧↵
            </kbd>
          </div>
        </div>

        <div
          className="mt-4 overflow-hidden rounded-[7px] font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div
            className="flex flex-wrap items-center justify-between gap-2 px-3 py-1.5"
            style={{ backgroundColor: "var(--landing-surface-2)", borderBottom: "1px solid var(--landing-border)" }}
          >
            <div className="flex items-center gap-2">
              <span className="font-medium" style={{ color: "var(--text-primary)" }}>
                01_analytics.sql
              </span>
              <span style={{ color: "var(--text-muted)" }}>02_fts_search.sql</span>
            </div>
            <div className="flex items-center gap-1.5 text-[9.5px]">
              <span
                className="rounded px-1.5 py-0.5"
                style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
              >
                11 TYPES
              </span>
              <span
                className="rounded px-1.5 py-0.5"
                style={{ backgroundColor: "rgba(16, 185, 129, 0.12)", color: "var(--landing-emerald)" }}
              >
                OVER() · FTS
              </span>
            </div>
          </div>
          <div className="space-y-0.5 overflow-x-auto whitespace-pre px-3 py-2.5 leading-relaxed">
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>SELECT</span> customer, total_usd,{" "}
              <span style={{ color: "var(--syn-keyword)" }}>RANK</span>(){" "}
              <span style={{ color: "var(--syn-keyword)" }}>OVER</span> (
              <span style={{ color: "var(--syn-keyword)" }}>ORDER BY</span> total_usd{" "}
              <span style={{ color: "var(--syn-keyword)" }}>DESC</span>) <span style={{ color: "var(--syn-keyword)" }}>AS</span> rnk
            </div>
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>FROM</span> v_settled_orders{" "}
              <span style={{ color: "var(--syn-keyword)" }}>WHERE</span> MATCH(notes,{" "}
              <span style={{ color: "var(--syn-string)" }}>&apos;acid mvcc&apos;</span>) &gt;{" "}
              <span style={{ color: "var(--syn-number)" }}>0</span>;
            </div>
            <div>
              <span style={{ color: "var(--syn-comment)" }}>-- Supports NUMERIC(p,s), UUID, JSON, BLOB, DATE, TIMESTAMP, SERIAL</span>
            </div>
          </div>
        </div>
      </div>

      {/* 2. MVCC, SSI & 2PC Transaction Control (1-col -> lg:col-span-2) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-2">
        <div className="space-y-1.5">
          <div className="flex items-center gap-2">
            <span
              className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              <GitCommitHorizontal className="h-3.5 w-3.5" />
            </span>
            <h3 className="m-0 text-[14px] font-semibold">MVCC, SSI &amp; 2PC Control</h3>
          </div>
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Row-level snapshots, Cahill SSI write-skew detection, SAVEPOINTs, and crash-surviving 2PC.
          </p>
        </div>

        <div
          className="mt-4 space-y-2.5 rounded-[7px] p-3 font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div className="grid grid-cols-2 gap-1 rounded-[5px] p-0.5" style={{ backgroundColor: "var(--landing-surface-2)" }}>
            <button
              type="button"
              onClick={() => setTxMode("auto")}
              className="cursor-pointer rounded-[4px] py-1 text-[10.5px] font-medium transition-colors duration-150"
              style={{
                backgroundColor: txMode === "auto" ? "var(--landing-surface)" : "transparent",
                color: txMode === "auto" ? "var(--text-primary)" : "var(--text-muted)",
              }}
            >
              AUTO-COMMIT
            </button>
            <button
              type="button"
              onClick={() => setTxMode("explicit")}
              className="cursor-pointer rounded-[4px] py-1 text-[10.5px] font-medium transition-colors duration-150"
              style={{
                backgroundColor: txMode === "explicit" ? "var(--landing-cobalt)" : "transparent",
                color: txMode === "explicit" ? "#ffffff" : "var(--text-muted)",
              }}
            >
              TX ACTIVE
            </button>
          </div>
          <div className="flex items-center justify-between text-[10.5px]">
            <span style={{ color: txMode === "explicit" ? "var(--landing-emerald)" : "var(--text-secondary)" }}>
              {txMode === "explicit" ? "● SIREAD · 2PC ready" : "○ Group fdatasync"}
            </span>
            <span className="inline-flex items-center gap-1" style={{ color: "var(--text-muted)" }}>
              <RotateCcw className="h-3 w-3" />
              CLR Undo
            </span>
          </div>
        </div>
      </div>

      {/* 3. Multi-DB TLS 1.3 Wire & PG Adapter (1-col -> lg:col-span-2) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-2">
        <div className="space-y-1.5">
          <div className="flex items-center gap-2">
            <span
              className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              <Server className="h-3.5 w-3.5" />
            </span>
            <h3 className="m-0 text-[14px] font-semibold">Multi-DB TLS 1.3 Wire</h3>
          </div>
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Concurrent per-DB multiplexing over :9090, optional PG wire (--pg-port), and native tinydb serve.
          </p>
        </div>

        <div
          className="mt-4 space-y-2.5 rounded-[7px] p-3 font-mono text-[10.5px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div className="flex items-center justify-between gap-2">
            <span
              className="rounded px-2 py-1"
              style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
            >
              JDBC / Web
            </span>
            <span style={{ color: "var(--landing-cobalt)" }}>⇄</span>
            <span
              className="rounded px-2 py-1"
              style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
            >
              TLS :9090
            </span>
          </div>
          <div className="flex items-center justify-between pt-0.5">
            <span className="inline-flex items-center gap-1.5" style={{ color: "var(--landing-emerald)" }}>
              <span className="tdb-ping-dot h-1.5 w-1.5 rounded-full" style={{ backgroundColor: "var(--landing-emerald)" }} />
              4 MiB Stream Cap
            </span>
            <span style={{ color: "var(--text-muted)" }}>PG wire opt.</span>
          </div>
        </div>
      </div>

      {/* 4. Catalog, Views & Index Inspection (Wide 2-col -> lg:col-span-4) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-4">
        <div className="flex flex-wrap items-start justify-between gap-2">
          <div className="flex items-center gap-2.5">
            <span
              className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              <Layers className="h-3.5 w-3.5" />
            </span>
            <div>
              <h3 className="m-0 text-[14px] font-semibold">Catalog, Views &amp; Index Inspection</h3>
              <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                Browse tables, composite keys, B+ Tree &amp; FULLTEXT indexes, and persistent VIEWs with ⌘K filtering.
              </p>
            </div>
          </div>
          <div className="flex items-center gap-1.5 font-mono text-[10px]">
            <span
              className="rounded px-2 py-0.5"
              style={{ backgroundColor: "rgba(16, 185, 129, 0.12)", color: "var(--landing-emerald)" }}
            >
              INDEX-ONLY
            </span>
            <span
              className="rounded px-2 py-0.5"
              style={{ backgroundColor: "var(--landing-surface-2)", color: "var(--text-secondary)" }}
            >
              SEQ / FTS
            </span>
          </div>
        </div>

        <div
          className="mt-4 overflow-hidden rounded-[7px] font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div
            className="flex items-center justify-between px-3 py-1.5"
            style={{ backgroundColor: "var(--landing-surface-2)", borderBottom: "1px solid var(--landing-border)" }}
          >
            <span className="inline-flex items-center gap-1.5" style={{ color: "var(--text-muted)" }}>
              <Search className="h-3 w-3" />
              Filter tables, indexes &amp; views...
            </span>
            <kbd className="rounded px-1.5 py-0.5 text-[9.5px]" style={{ border: "1px solid var(--landing-border)" }}>
              ⌘K
            </kbd>
          </div>
          <div className="grid grid-cols-3 divide-x px-3 py-2 text-[10.5px]" style={{ borderColor: "var(--landing-border)" }}>
            <div className="pr-2">
              <div style={{ color: "var(--text-primary)" }}>orders.id</div>
              <div style={{ color: "var(--syn-type)" }}>UUID · PK</div>
            </div>
            <div className="px-2">
              <div style={{ color: "var(--text-primary)" }}>orders.total_usd</div>
              <div style={{ color: "var(--syn-type)" }}>NUMERIC(12,2)</div>
            </div>
            <div className="pl-2">
              <div style={{ color: "var(--text-primary)" }}>v_settled</div>
              <div style={{ color: "var(--landing-emerald)" }}>VIEW · TDB4</div>
            </div>
          </div>
        </div>
      </div>

      {/* 5. Built-In RBAC & Integrated CLI Terminal (1.5-col -> lg:col-span-3) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-3">
        <div className="flex items-center gap-2.5">
          <span
            className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
            style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
          >
            <Terminal className="h-3.5 w-3.5" />
          </span>
          <div>
            <h3 className="m-0 text-[14px] font-semibold">CLI Parity &amp; Embedded RBAC</h3>
            <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              25+ dot/slash commands plus PBKDF2-SHA256 users &amp; table allowlists inside the .db file.
            </p>
          </div>
        </div>

        <div
          className="mt-4 space-y-1 rounded-[7px] p-3 font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>&gt;</span> /create-user analyst editor orders
          </div>
          <div style={{ color: "var(--landing-emerald)" }}>Stored in __tinydb_users (PBKDF2-HMAC-SHA256)</div>
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>&gt;</span> .indexes orders
          </div>
          <div style={{ color: "var(--text-secondary)" }}>__pk_orders (PACKED) · idx_notes_fts (BM25)</div>
        </div>
      </div>

      {/* 6. Encryption at Rest, Compaction & Cloud Sync (1.5-col -> lg:col-span-3) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-3">
        <div className="flex items-center gap-2.5">
          <span
            className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
            style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
          >
            <Lock className="h-3.5 w-3.5" />
          </span>
          <div>
            <h3 className="m-0 text-[14px] font-semibold">Encrypted Files &amp; Cloud Sync</h3>
            <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              Optional AES-256-GCM at rest, VACUUM FULL compaction, Google Auth, and Cloud Storage sync.
            </p>
          </div>
        </div>

        <div
          className="mt-4 space-y-1.5 rounded-[7px] p-3 font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div className="flex items-center justify-between gap-2">
            <span className="inline-flex items-center gap-1.5 truncate" style={{ color: "var(--text-secondary)" }}>
              <FolderOpen className="h-3 w-3 shrink-0" style={{ color: "var(--landing-cobalt)" }} />
              vault.db (TDBE / TWE1)
            </span>
            <span
              className="shrink-0 rounded px-1.5 py-0.5 text-[9.5px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              AES-256-GCM
            </span>
          </div>
          <div className="flex items-center justify-between text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            <span>VACUUM FULL + free-page list</span>
            <span style={{ color: "var(--landing-emerald)" }}>GCS Synced</span>
          </div>
        </div>
      </div>
    </div>
  );
}

const PIPELINE_STEPS = [
  {
    step: "01",
    title: "Authenticate & Multiplex",
    detail: "TLS 1.3 TCP :9090 or PG wire routed to a per-DB ManagedEngine with RBAC.",
  },
  {
    step: "02",
    title: "Inspect TDB3/TDB4 Catalog",
    detail: "Load Page-0 schemas, constraints, composite keys, VIEWs, TRIGGERs, and FTS indexes.",
  },
  {
    step: "03",
    title: "Optimize & Execute",
    detail: "Cost-based DP joins, IndexOnlyScan, vectorized ColumnBatch, or streaming cursors.",
  },
  {
    step: "04",
    title: "Group Commit & Compact",
    detail: "Dual-buffer WAL with fdatasync, ARIES CLR recovery, or VACUUM FULL file shrink.",
  },
];

export function ConnectedPipeline() {
  return (
    <div className="tdb-bento-card p-5 sm:p-6">
      <div className="mb-5 flex flex-wrap items-center justify-between gap-2">
        <span className="font-mono text-[11px] font-semibold uppercase tracking-wider" style={{ color: "var(--text-secondary)" }}>
          End-to-End Workbench Flow
        </span>
        <span className="font-mono text-[11px]" style={{ color: "var(--landing-emerald)" }}>
          TLS 1.3 Binary Wire (:9090) · PG Wire (--pg-port)
        </span>
      </div>

      <div className="relative grid grid-cols-1 gap-4 lg:grid-cols-4 lg:gap-5">
        {PIPELINE_STEPS.map((item, idx) => (
          <div key={item.step} className="relative flex flex-col">
            {/* Connector SVG between desktop nodes */}
            {idx < PIPELINE_STEPS.length - 1 && (
              <svg
                className="pointer-events-none absolute -right-5 top-4 hidden h-4 w-5 lg:block"
                viewBox="0 0 20 16"
                fill="none"
                aria-hidden="true"
              >
                <line
                  x1="0"
                  y1="8"
                  x2="20"
                  y2="8"
                  stroke="var(--landing-cobalt)"
                  strokeWidth="1.5"
                  strokeDasharray="4 4"
                  className="tdb-flow-dash"
                />
              </svg>
            )}

            <div
              className="flex h-full flex-col justify-between rounded-[8px] p-3.5"
              style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
            >
              <div>
                <div className="flex items-center justify-between">
                  <span
                    className="inline-flex h-6 items-center rounded-[5px] px-2 font-mono text-[10.5px] font-semibold"
                    style={{
                      backgroundColor: "rgba(59, 130, 246, 0.12)",
                      color: "var(--landing-cobalt)",
                    }}
                  >
                    {item.step}
                  </span>
                  <Check className="h-3.5 w-3.5" style={{ color: "var(--landing-emerald)" }} />
                </div>
                <div className="mt-2.5 text-[13px] font-semibold">{item.title}</div>
                <p className="mb-0 mt-1 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
                  {item.detail}
                </p>
              </div>
            </div>
          </div>
        ))}
      </div>
    </div>
  );
}

const ARCHITECTURE_LAYERS = [
  {
    layer: "01",
    name: "Tdb Net Studio & Cloud Sync",
    runtime: "Next.js 15 · React 19 · TypeScript · Firebase",
    icon: Layers,
    summary:
      "Multi-tab SQL editor, SchemaExplorer (tables, indexes, views), CLI-parity terminal, and session-pooled binary wire client.",
    detail: "Supports Google Sign-In, isolated device master.auth, upload/download of .db files, and debounced Cloud Storage sync.",
    memorySpec: "Studio: tinydb-wire.ts (11 types, PREPARE, STREAM) · TLS 1.3 via session-pool.ts",
  },
  {
    layer: "02",
    name: "Multi-DB Server, JDBC & Native Wire",
    runtime: "Java 25 FFM · jlink JRE · tinydb serve",
    icon: Server,
    summary:
      "ConcurrentHashMap<Path, ManagedEngine> isolates multiple live databases per server with TLS 1.3 on :9090 and optional PG wire.",
    detail: "Ships a full JDBC driver (PreparedStatement, batch, generated keys, DatabaseMetaData) plus a headless zero-JVM C++23 tinydb serve.",
    memorySpec: "Wire Header (7B): [0x54 'T'][0x01 VER][OP 1B][LEN 4B] · 4 MiB streaming batches",
  },
  {
    layer: "03",
    name: "Cost-Based Optimizer & Hybrid Executor",
    runtime: "__tinydb_stats · DP Joins · Vectorized + Volcano",
    icon: Cpu,
    summary:
      "Equi-depth histograms drive System-R bitmask DP join ordering, IndexOnlyScan, descending index-order LIMIT, and external merge sort.",
    detail: "Pairs a 64-entry LRU plan cache and next_into() zero-copy Volcano operators with a 1,024-row vectorized ColumnBatch path.",
    memorySpec: "SQL: JOIN · CTE · SetOps · Views · Windows · Correlated · Triggers · BM25 FTS",
  },
  {
    layer: "04",
    name: "MVCC / SSI, In-Place B+ Trees & ARIES WAL",
    runtime: "Per-Session Locks · tinydb::index · tinydb::transaction",
    icon: GitBranch,
    summary:
      "Replaced global Database::mutex_ with schema_latch_ + session_mutex_ for true multi-core execution with SSI write-skew detection and 2PC.",
    detail: "In-place slotted & packed fixed-width B+ Tree pages emit ~75 B physiological WAL records with dual-buffer fdatasync group commit.",
    memorySpec: "WAL (60B overhead): [TWAL(4)][len(4)][lsn(8)][prev(8)][txn(8)][undo(8)][crc32(4)]",
  },
  {
    layer: "05",
    name: "Sharded Buffer Pool, Overflow & AES-256-GCM",
    runtime: "ARC / Clock · FlatPageTable · mmap · DiskManager",
    icon: HardDrive,
    summary:
      "Up to 16 cache-line-aligned shards with open-addressing FlatPageTable, 8-entry thread-local read cache, and optional read-only mmap.",
    detail: "4 KB slotted pages spill large rows into overflow chains, reclaim dropped pages (TDB1), and verify Slice-by-8 CRC32 at I/O boundary.",
    memorySpec: "Disk: TDB1 (TDB3/TDB4 tails) · Encrypted: TDBE (.db) + TWE1 (.wal) AES-256-GCM",
  },
];

export function LayeredArchitectureVisual() {
  const [selectedLayer, setSelectedLayer] = useState(0);
  const current = ARCHITECTURE_LAYERS[selectedLayer];

  return (
    <div className="grid grid-cols-1 gap-4 lg:grid-cols-[1.1fr_0.9fr]">
      {/* Interactive Stack */}
      <div className="space-y-2">
        {ARCHITECTURE_LAYERS.map((item, idx) => {
          const Icon = item.icon;
          const active = idx === selectedLayer;
          return (
            <button
              key={item.layer}
              type="button"
              onClick={() => setSelectedLayer(idx)}
              className="tdb-bento-card flex w-full cursor-pointer items-center justify-between gap-3 px-4 py-3 text-left transition-all duration-150"
              style={{
                backgroundColor: active ? "var(--landing-surface-2)" : "var(--landing-surface)",
                borderColor: active ? "var(--landing-cobalt)" : "var(--landing-border)",
              }}
            >
              <div className="flex min-w-0 items-center gap-3">
                <span
                  className="inline-flex h-6 w-6 shrink-0 items-center justify-center rounded-[5px] font-mono text-[11px] font-semibold"
                  style={{
                    backgroundColor: active ? "var(--landing-cobalt)" : "var(--landing-bg)",
                    color: active ? "#ffffff" : "var(--text-secondary)",
                    border: active ? "none" : "1px solid var(--landing-border)",
                  }}
                >
                  {item.layer}
                </span>
                <div className="min-w-0">
                  <div className="flex items-center gap-2">
                    <Icon className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--landing-cobalt)" }} />
                    <span className="truncate text-[13px] font-semibold">{item.name}</span>
                  </div>
                  <div className="truncate font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
                    {item.runtime}
                  </div>
                </div>
              </div>
              <span
                className="shrink-0 font-mono text-[10.5px]"
                style={{ color: active ? "var(--landing-cobalt)" : "var(--text-muted)" }}
              >
                {active ? "Inspecting" : "Inspect →"}
              </span>
            </button>
          );
        })}
      </div>

      {/* Selected Layer Inspector */}
      <div className="tdb-bento-card flex flex-col justify-between overflow-hidden">
        <div>
          <div
            className="flex items-center justify-between px-4 py-2.5"
            style={{
              backgroundColor: "var(--landing-surface-2)",
              borderBottom: "1px solid var(--landing-border)",
            }}
          >
            <span className="font-mono text-[11px] font-semibold" style={{ color: "var(--text-secondary)" }}>
              LAYER {current.layer} SPECIFICATION
            </span>
            <span
              className="rounded-[4px] px-1.5 py-0.5 font-mono text-[10px]"
              style={{
                backgroundColor: "rgba(59, 130, 246, 0.12)",
                color: "var(--landing-cobalt)",
              }}
            >
              Acyclic Boundary
            </span>
          </div>
          <div className="space-y-3 p-5">
            <h3 className="m-0 text-[16px] font-semibold tracking-tight">{current.name}</h3>
            <p className="m-0 font-mono text-[11.5px]" style={{ color: "var(--landing-cobalt)" }}>
              {current.runtime}
            </p>
            <p className="m-0 text-[12.5px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
              {current.summary}
            </p>
            <div
              className="rounded-[6px] p-3 font-mono text-[11px] leading-relaxed"
              style={{
                backgroundColor: "var(--landing-bg)",
                border: "1px solid var(--landing-border)",
                color: "var(--text-primary)",
              }}
            >
              {current.detail}
            </div>
            <div
              className="rounded-[6px] px-3 py-2 font-mono text-[10.5px]"
              style={{
                backgroundColor: "rgba(16, 185, 129, 0.08)",
                border: "1px solid rgba(16, 185, 129, 0.22)",
                color: "var(--landing-emerald)",
              }}
            >
              {current.memorySpec}
            </div>
          </div>
        </div>
        <div
          className="flex items-center justify-between px-4 py-2 font-mono text-[10.5px]"
          style={{
            backgroundColor: "var(--landing-surface-2)",
            borderTop: "1px solid var(--landing-border)",
            color: "var(--text-muted)",
          }}
        >
          <span>Error model: std::expected&lt;T, Error&gt;</span>
          <span>Zero runtime deps</span>
        </div>
      </div>
    </div>
  );
}

export function EngineInternalsGrid() {
  return (
    <div className="grid grid-cols-1 gap-4 lg:grid-cols-2">
      {/* 1. 4KB Slotted Page, Overflow & Sharded Pool */}
      <article className="tdb-bento-card overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5"
          style={{
            backgroundColor: "var(--landing-surface-2)",
            borderBottom: "1px solid var(--landing-border)",
          }}
        >
          <div className="flex items-center gap-2">
            <Database className="h-3.5 w-3.5" style={{ color: "var(--landing-cobalt)" }} />
            <span className="text-[12.5px] font-semibold">4KB Slotted Pages, Overflow &amp; Sharded Pool</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            TDB1 · TDBE
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Up to 16 cache-line-aligned <code className="font-mono">BufferPool</code> shards pair{" "}
            <code className="font-mono">ARC</code>/<code className="font-mono">Clock</code> eviction with an
            open-addressing <code className="font-mono">FlatPageTable</code>, disk-boundary Slice-by-8 CRC32, and
            optional <code className="font-mono">mmap</code> reads.
          </p>

          <div
            className="overflow-hidden rounded-[6px] font-mono text-[10.5px]"
            style={{ border: "1px solid var(--landing-border-strong)" }}
          >
            <div className="grid grid-cols-[1.1fr_1fr_0.9fr_1.2fr] text-center">
              <div
                className="px-2 py-3"
                style={{
                  backgroundColor: "rgba(59, 130, 246, 0.12)",
                  borderRight: "1px solid var(--landing-border)",
                }}
              >
                <div className="font-semibold" style={{ color: "var(--landing-cobalt)" }}>
                  Header (28B)
                </div>
                <div className="mt-0.5 text-[9.5px]" style={{ color: "var(--text-secondary)" }}>
                  lsn(8) pid(4) crc(2)
                </div>
              </div>
              <div
                className="px-2 py-3"
                style={{
                  backgroundColor: "var(--landing-surface-2)",
                  borderRight: "1px solid var(--landing-border)",
                }}
              >
                <div className="font-semibold">Slot Array →</div>
                <div className="mt-0.5 text-[9.5px]" style={{ color: "var(--text-secondary)" }}>
                  [off, len] × N (4B)
                </div>
              </div>
              <div
                className="px-2 py-3"
                style={{
                  backgroundColor: "var(--landing-bg)",
                  borderRight: "1px solid var(--landing-border)",
                }}
              >
                <div className="font-semibold" style={{ color: "var(--text-muted)" }}>
                  Free Space
                </div>
                <div className="mt-0.5 text-[9.5px]" style={{ color: "var(--text-muted)" }}>
                  reclaimable
                </div>
              </div>
              <div className="px-2 py-3" style={{ backgroundColor: "rgba(16, 185, 129, 0.1)" }}>
                <div className="font-semibold" style={{ color: "var(--landing-emerald)" }}>
                  ← Tuples / Stub
                </div>
                <div className="mt-0.5 text-[9.5px]" style={{ color: "var(--landing-emerald)" }}>
                  overflow &gt;2 KB
                </div>
              </div>
            </div>
          </div>

          <div className="flex flex-wrap gap-2 font-mono text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
            <span className="rounded-[4px] px-2 py-0.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              0x8000 TOMBSTONE
            </span>
            <span className="rounded-[4px] px-2 py-0.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              0x4000 FORWARDED
            </span>
            <span className="rounded-[4px] px-2 py-0.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              0x0004 OVERFLOW
            </span>
            <span className="rounded-[4px] px-2 py-0.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              AES-256-GCM 4128B slot
            </span>
          </div>
        </div>
      </article>

      {/* 2. Binary WAL, Group Commit & ARIES 3-Phase Recovery */}
      <article className="tdb-bento-card overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5"
          style={{
            backgroundColor: "var(--landing-surface-2)",
            borderBottom: "1px solid var(--landing-border)",
          }}
        >
          <div className="flex items-center gap-2">
            <ShieldCheck className="h-3.5 w-3.5" style={{ color: "var(--landing-cobalt)" }} />
            <span className="text-[12.5px] font-semibold">Group-Commit WAL &amp; ARIES Recovery</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            Slice-by-8 CRC32
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Physiological B+ Tree leaf records (~75 B vs 8.2 KB full-page images) append into dual 256 KiB buffers with{" "}
            <code className="font-mono">fdatasync</code> group commit and optional <code className="font-mono">TWE1</code>{" "}
            authenticated encryption.
          </p>

          <div className="grid grid-cols-3 gap-2 font-mono text-[11px]">
            <div className="rounded-[6px] p-2.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              <div className="font-semibold" style={{ color: "var(--landing-cobalt)" }}>
                1. Analysis
              </div>
              <div className="mt-1 text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
                Restores DPT, losers &amp; in-doubt 2PC locks; skips torn tails.
              </div>
            </div>
            <div className="rounded-[6px] p-2.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              <div className="font-semibold" style={{ color: "var(--landing-emerald)" }}>
                2. Redo
              </div>
              <div className="mt-1 text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
                Replays heap, overflow &amp; B+ Tree deltas where lsn &gt; page.lsn.
              </div>
            </div>
            <div className="rounded-[6px] p-2.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              <div className="font-semibold" style={{ color: "var(--syn-number)" }}>
                3. Undo
              </div>
              <div className="mt-1 text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
                Reverse-LSN rollback emitting inverse CLR &amp; B+ Tree records.
              </div>
            </div>
          </div>

          <div
            className="overflow-x-auto rounded-[5px] px-2.5 py-1.5 font-mono text-[10px]"
            style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)", color: "var(--text-secondary)" }}
          >
            [TWAL(4)][len(4)][lsn(8)][prev(8)][txn(8)][type(1)][clr(1)][undo(8)][pid(4)][slot(2)][blen/alen(8)][crc32(4)]
          </div>
        </div>
      </article>

      {/* 3. In-Place B+ Trees & BM25 Full-Text Search */}
      <article className="tdb-bento-card overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5"
          style={{
            backgroundColor: "var(--landing-surface-2)",
            borderBottom: "1px solid var(--landing-border)",
          }}
        >
          <div className="flex items-center gap-2">
            <GitBranch className="h-3.5 w-3.5" style={{ color: "var(--landing-cobalt)" }} />
            <span className="text-[12.5px] font-semibold">In-Place B+ Trees &amp; BM25 Full-Text</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            PACKED · SLOTTED
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            <code className="font-mono">PACKED_FIXED</code> (14 B leaf / 18 B internal) and zero-alloc{" "}
            <code className="font-mono">SLOTTED</code> pages enable in-place splits, descending range scans,{" "}
            <code className="font-mono">IndexOnlyScan</code>, and inverted <code className="font-mono">FULLTEXT</code>{" "}
            BM25 indexes.
          </p>
          <div
            className="flex flex-col items-center gap-2 rounded-[6px] p-3 font-mono text-[10.5px]"
            style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
          >
            <div
              className="rounded-[5px] px-3 py-1 font-semibold"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)", border: "1px solid rgba(59, 130, 246, 0.25)" }}
            >
              Shared Latch Root [ (42, RID 1:3) | (108, RID 2:7) ]
            </div>
            <div className="flex w-full items-center justify-around text-[10px]" style={{ color: "var(--text-muted)" }}>
              <span>↙</span>
              <span>↓</span>
              <span>↘</span>
            </div>
            <div className="grid w-full grid-cols-3 gap-2 text-center">
              <div className="rounded-[5px] px-2 py-1.5" style={{ backgroundColor: "var(--landing-surface)", border: "1px solid var(--landing-border)" }}>
                Leaf A ↔
              </div>
              <div className="rounded-[5px] px-2 py-1.5" style={{ backgroundColor: "var(--landing-surface)", border: "1px solid var(--landing-border)" }}>
                Leaf B ↔
              </div>
              <div className="rounded-[5px] px-2 py-1.5" style={{ backgroundColor: "var(--landing-surface)", border: "1px solid var(--landing-border)" }}>
                FTS (tok, RID)
              </div>
            </div>
          </div>
        </div>
      </article>

      {/* 4. Hybrid Execution: Cost-Based Volcano & Vectorized */}
      <article className="tdb-bento-card overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5"
          style={{
            backgroundColor: "var(--landing-surface-2)",
            borderBottom: "1px solid var(--landing-border)",
          }}
        >
          <div className="flex items-center gap-2">
            <Activity className="h-3.5 w-3.5" style={{ color: "var(--landing-cobalt)" }} />
            <span className="text-[12.5px] font-semibold">Cost-Based Planner &amp; Vectorized Path</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            1,024-row Batch
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            <code className="font-mono">ANALYZE</code> histograms power DP join ordering and compiled plan caching.
            Analytical scans route to vectorized <code className="font-mono">ColumnBatch</code> (25.18 ms / 50k rows);
            OLTP uses zero-copy <code className="font-mono">next_into()</code>.
          </p>
          <div
            className="space-y-1.5 rounded-[6px] p-3 font-mono text-[11px]"
            style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
          >
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>Limit / Offset</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(index-order DESC pushdown)</span>
            </div>
            <div className="pl-3">
              └─ <span style={{ color: "var(--syn-keyword)" }}>Window / SetOp / Distinct</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(OVER, UNION, EXCEPT)</span>
            </div>
            <div className="pl-6">
              └─ <span style={{ color: "var(--syn-type)" }}>HashAgg / HashJoin (DP)</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(work_mem Sort spill)</span>
            </div>
            <div className="pl-9">
              └─ <span style={{ color: "var(--landing-emerald)" }}>IndexOnlyScan | IndexScan</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>| ColumnBatch (1,024 rows)</span>
            </div>
          </div>
        </div>
      </article>
    </div>
  );
}
