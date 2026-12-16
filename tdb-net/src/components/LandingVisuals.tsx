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
            CONNECTED
          </span>
          <span
            className="rounded-[5px] px-2 py-0.5 font-mono text-[10px] font-medium"
            style={{
              backgroundColor: "rgba(59, 130, 246, 0.12)",
              color: "var(--landing-cobalt)",
              border: "1px solid rgba(59, 130, 246, 0.28)",
            }}
          >
            TX IDLE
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
                <span style={{ color: "var(--syn-comment)" }}>-- Point lookup routed via __pk_orders B+ Tree</span>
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
              230.3 µs · LSN 4096 {runCount > 1 ? `· run #${runCount}` : ""}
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
                    total_usd <span style={{ color: "var(--syn-type)" }}>DOUBLE</span>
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
              <div style={{ color: "var(--landing-cobalt)" }}>TX → OP_AUTH (0x01)</div>
              <div className="mt-0.5 text-[10px]" style={{ color: "var(--text-muted)" }}>
                hdr: 0x54 0x44 0x42 0x01 · ~/.tinydb/master.auth (0600)
              </div>
            </div>
            <span style={{ color: "var(--text-secondary)" }}>38 B</span>
          </div>
          <div
            className="flex items-center justify-between rounded-[6px] px-3 py-2"
            style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
          >
            <div>
              <div style={{ color: "var(--syn-keyword)" }}>TX → OP_QUERY (0x03)</div>
              <div className="mt-0.5 text-[10px]" style={{ color: "var(--text-muted)" }}>
                session #14 · MVCC snapshot · SQL payload
              </div>
            </div>
            <span style={{ color: "var(--text-secondary)" }}>74 B</span>
          </div>
          <div
            className="flex items-center justify-between rounded-[6px] px-3 py-2"
            style={{ backgroundColor: "rgba(16, 185, 129, 0.1)", border: "1px solid rgba(16, 185, 129, 0.25)" }}
          >
            <div>
              <div style={{ color: "var(--landing-emerald)" }}>RX ← FRAME_RESULT (0x81)</div>
              <div className="mt-0.5 text-[10px]" style={{ color: "var(--landing-emerald)" }}>
                230.3 µs · LSN 4096 · CRC32 OK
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
          <div style={{ color: "var(--text-secondary)" }}>orders  line_items  customers</div>
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>tinydb&gt;</span> .schema orders
          </div>
          <div style={{ color: "var(--text-secondary)" }}>
            CREATE TABLE orders (id INT64 PRIMARY KEY, customer VARCHAR, total_usd DOUBLE, status VARCHAR);
          </div>
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>tinydb&gt;</span> .ping
          </div>
          <div style={{ color: "var(--landing-emerald)" }}>
            PONG from 127.0.0.1:9090 (0.38 ms) · buffer_hit: 98.4%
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
      {/* 1. Multi-Tab SQL Workbench (Wide 2-col -> lg:col-span-4) */}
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
              <h3 className="m-0 text-[14px] font-semibold">Multi-Tab SQL Workbench</h3>
              <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                Syntax-highlighted scripts, schema-aware autocomplete, and active-line execution.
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
            className="flex items-center justify-between px-3 py-1.5"
            style={{ backgroundColor: "var(--landing-surface-2)", borderBottom: "1px solid var(--landing-border)" }}
          >
            <div className="flex items-center gap-2">
              <span className="font-medium" style={{ color: "var(--text-primary)" }}>
                01_migrate.sql
              </span>
              <span style={{ color: "var(--text-muted)" }}>02_audit.sql</span>
            </div>
            <div className="flex items-center gap-1.5">
              <span
                className="rounded px-1.5 py-0.5 text-[9.5px]"
                style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
              >
                BEGIN
              </span>
              <span
                className="rounded px-1.5 py-0.5 text-[9.5px]"
                style={{ backgroundColor: "rgba(16, 185, 129, 0.12)", color: "var(--landing-emerald)" }}
              >
                COMMIT
              </span>
            </div>
          </div>
          <div className="space-y-0.5 px-3 py-2.5 leading-relaxed">
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>BEGIN</span>;
            </div>
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>UPDATE</span> accounts{" "}
              <span style={{ color: "var(--syn-keyword)" }}>SET</span> balance = balance -{" "}
              <span style={{ color: "var(--syn-number)" }}>250</span>{" "}
              <span style={{ color: "var(--syn-keyword)" }}>WHERE</span> id ={" "}
              <span style={{ color: "var(--syn-number)" }}>101</span>;
            </div>
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>COMMIT</span>;{" "}
              <span style={{ color: "var(--syn-comment)" }}>-- fsync WAL LSN 4096</span>
            </div>
          </div>
        </div>
      </div>

      {/* 2. Explicit Transaction Control (1-col -> lg:col-span-2) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-2">
        <div className="space-y-1.5">
          <div className="flex items-center gap-2">
            <span
              className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              <GitCommitHorizontal className="h-3.5 w-3.5" />
            </span>
            <h3 className="m-0 text-[14px] font-semibold">Explicit Transaction Control</h3>
          </div>
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Switch between Auto-commit and explicit BEGIN / COMMIT / ROLLBACK blocks with live LSN tracking.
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
              {txMode === "explicit" ? "● LSN 4096 → 4112" : "○ Immediate fsync"}
            </span>
            <span className="inline-flex items-center gap-1" style={{ color: "var(--text-muted)" }}>
              <RotateCcw className="h-3 w-3" />
              CLR Undo
            </span>
          </div>
        </div>
      </div>

      {/* 3. Binary TCP Wire Bridge (1-col -> lg:col-span-2) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-2">
        <div className="space-y-1.5">
          <div className="flex items-center gap-2">
            <span
              className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              <Server className="h-3.5 w-3.5" />
            </span>
            <h3 className="m-0 text-[14px] font-semibold">Binary TCP Wire Bridge</h3>
          </div>
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Session-pooled connection to tinydb-server over port 9090 (localhost or ngrok/bore tunnel).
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
              Client :3000
            </span>
            <span style={{ color: "var(--landing-cobalt)" }}>⇄</span>
            <span
              className="rounded px-2 py-1"
              style={{ backgroundColor: "var(--landing-surface-2)", border: "1px solid var(--landing-border)" }}
            >
              TCP :9090
            </span>
          </div>
          <div className="flex items-center justify-between pt-0.5">
            <span className="inline-flex items-center gap-1.5" style={{ color: "var(--landing-emerald)" }}>
              <span className="tdb-ping-dot h-1.5 w-1.5 rounded-full" style={{ backgroundColor: "var(--landing-emerald)" }} />
              PING 0.38 ms
            </span>
            <span style={{ color: "var(--text-muted)" }}>ngrok / bore</span>
          </div>
        </div>
      </div>

      {/* 4. Schema & Index Inspection (Wide 2-col -> lg:col-span-4) */}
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
              <h3 className="m-0 text-[14px] font-semibold">Schema &amp; Index Inspection</h3>
              <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                Browse tables, primary keys, and B+ Tree indexes with ⌘K filtering and scan telemetry.
              </p>
            </div>
          </div>
          <div className="flex items-center gap-1.5 font-mono text-[10px]">
            <span
              className="rounded px-2 py-0.5"
              style={{ backgroundColor: "rgba(16, 185, 129, 0.12)", color: "var(--landing-emerald)" }}
            >
              INDEX SCAN
            </span>
            <span
              className="rounded px-2 py-0.5"
              style={{ backgroundColor: "var(--landing-surface-2)", color: "var(--text-secondary)" }}
            >
              SEQ SCAN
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
              Filter catalog objects...
            </span>
            <kbd className="rounded px-1.5 py-0.5 text-[9.5px]" style={{ border: "1px solid var(--landing-border)" }}>
              ⌘K
            </kbd>
          </div>
          <div className="grid grid-cols-3 divide-x px-3 py-2 text-[10.5px]" style={{ borderColor: "var(--landing-border)" }}>
            <div className="pr-2">
              <div style={{ color: "var(--text-primary)" }}>orders.id</div>
              <div style={{ color: "var(--syn-type)" }}>INT64 · PK</div>
            </div>
            <div className="px-2">
              <div style={{ color: "var(--text-primary)" }}>orders.customer</div>
              <div style={{ color: "var(--syn-type)" }}>VARCHAR(64)</div>
            </div>
            <div className="pl-2">
              <div style={{ color: "var(--text-primary)" }}>orders.total_usd</div>
              <div style={{ color: "var(--syn-type)" }}>DOUBLE</div>
            </div>
          </div>
        </div>
      </div>

      {/* 5. Integrated CLI Terminal (1.5-col -> lg:col-span-3) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-3">
        <div className="flex items-center gap-2.5">
          <span
            className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
            style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
          >
            <Terminal className="h-3.5 w-3.5" />
          </span>
          <div>
            <h3 className="m-0 text-[14px] font-semibold">Integrated CLI Terminal</h3>
            <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              Run dot-commands and ad-hoc SQL with persistent history.
            </p>
          </div>
        </div>

        <div
          className="mt-4 space-y-1 rounded-[7px] p-3 font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>&gt;</span> .tables
          </div>
          <div style={{ color: "var(--text-secondary)" }}>orders  customers  line_items</div>
          <div>
            <span style={{ color: "var(--landing-cobalt)" }}>&gt;</span> .indexes orders
          </div>
          <div style={{ color: "var(--landing-emerald)" }}>__pk_orders (UNIQUE B+Tree · root=page 3)</div>
        </div>
      </div>

      {/* 6. Local & Temporary Databases (1.5-col -> lg:col-span-3) */}
      <div className="tdb-bento-card flex flex-col justify-between p-5 lg:col-span-3">
        <div className="flex items-center gap-2.5">
          <span
            className="inline-flex h-7 w-7 items-center justify-center rounded-[6px]"
            style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
          >
            <Database className="h-3.5 w-3.5" />
          </span>
          <div>
            <h3 className="m-0 text-[14px] font-semibold">Local &amp; Temporary Databases</h3>
            <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              Open .db files, checkpoint WAL state, or promote temp databases.
            </p>
          </div>
        </div>

        <div
          className="mt-4 space-y-1.5 rounded-[7px] p-3 font-mono text-[11px]"
          style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
        >
          <div className="flex items-center justify-between">
            <span className="inline-flex items-center gap-1.5" style={{ color: "var(--text-secondary)" }}>
              <FolderOpen className="h-3 w-3" style={{ color: "var(--landing-cobalt)" }} />
              ~/.tinydb/tmp/scratch_01.db
            </span>
            <span
              className="rounded px-1.5 py-0.5 text-[9.5px]"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)" }}
            >
              Save As →
            </span>
          </div>
          <div className="flex items-center justify-between text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            <span>sample.db + sample.db.wal</span>
            <span style={{ color: "var(--landing-emerald)" }}>WAL Checkpointed</span>
          </div>
        </div>
      </div>
    </div>
  );
}

const PIPELINE_STEPS = [
  {
    step: "01",
    title: "Authenticate & Pool",
    detail: "TCP :9090 via ~/.tinydb/master.auth (0600) with MVCC sessions.",
  },
  {
    step: "02",
    title: "Inspect Page-0 Catalog",
    detail: "Load table schemas, column types, and B+ Tree root pointers.",
  },
  {
    step: "03",
    title: "Execute & Profile SQL",
    detail: "Route predicates to INDEX SCAN or SEQ SCAN with µs telemetry.",
  },
  {
    step: "04",
    title: "Checkpoint & Persist",
    detail: "Force WAL fsync on COMMIT or promote ~/.tinydb/tmp/ via Save As.",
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
          TCP Binary Wire v1 · Port 9090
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
    name: "Tdb Net Workbench",
    runtime: "Next.js App Router · TypeScript",
    icon: Layers,
    summary:
      "Multi-tab SQL editor, schema catalog explorer, explicit BEGIN/COMMIT/ROLLBACK controls, and Wire Inspector.",
    detail: "Communicates via Next.js API routes & persistent session pool to tinydb-server.",
    memorySpec: "UI State: Tabs · Results Grid · Wire Frame Log · ~/.tinydb/tmp/ browser",
  },
  {
    layer: "02",
    name: "TinyDB-Net Server & Native Bridge",
    runtime: "Java 25+ Virtual Threads · FFM (libtinydb)",
    icon: Server,
    summary:
      "tinydb-server listens on TCP :9090 with binary framing (tinydb-protocol) and per-connection MVCC sessions.",
    detail: "Calls the C++23 core directly over Java Foreign Function & Memory (FFM) with zero JNI boilerplate.",
    memorySpec: "Wire: [MAGIC 4B][LEN 4B][OP 1B][PAYLOAD...] · Auth: ~/.tinydb/master.auth (0600)",
  },
  {
    layer: "03",
    name: "SQL Compiler & Volcano Executor",
    runtime: "Lexer · Recursive-Descent Parser · Planner",
    icon: Cpu,
    summary:
      "Flattens AND predicates, selects IndexScanExecutor over SeqScanExecutor automatically, and streams pull iterators.",
    detail: "Limit → Project → Sort → Filter → IndexScan | SeqScan, with Halloween-safe DML materialization.",
    memorySpec: "AST → QueryEngine::build_scan_executor() → Volcano Tuple Pull (init/next)",
  },
  {
    layer: "04",
    name: "Disk-Backed B+ Tree & ARIES WAL",
    runtime: "tinydb::index · tinydb::transaction",
    icon: GitBranch,
    summary:
      "Composite (Value, RID) separator keys for O(log N) lookups + CRC32-verified WAL with 3-phase crash recovery.",
    detail: "No-Force commit fsync, inverse CLR undo chains on ROLLBACK, and Analysis/Redo/Undo startup recovery.",
    memorySpec: "WAL Header (60B): [lsn(8)][prev_lsn(8)][txn_id(8)][undo_next(8)][crc32(4)]",
  },
  {
    layer: "05",
    name: "4KB Slotted Heap Pages & Clock Buffer Pool",
    runtime: "SlottedPage · BufferPool (Clock) · DiskManager",
    icon: HardDrive,
    summary:
      "Fixed 4096-byte pages with universal 8-byte LSN at offset 0..7, RAII read/write latches, and WAL-before-data eviction.",
    detail: "In-place updates, tombstone compaction (0x8000), and second-chance Clock frame replacement.",
    memorySpec: "Page 0..4095: [LSN 0..7][Header 28B][Slot Array →] ... [← Tuples]",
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
          <span>Error propagation: tinydb::Result&lt;T&gt;</span>
          <span>Zero runtime deps</span>
        </div>
      </div>
    </div>
  );
}

export function EngineInternalsGrid() {
  return (
    <div className="grid grid-cols-1 gap-4 lg:grid-cols-2">
      {/* 1. 4KB Slotted Page Diagram */}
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
            <span className="text-[12.5px] font-semibold">4KB Slotted Heap Page (SlottedPage)</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            PAGE_SIZE = 4,096 B
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Every page places its 8-byte little-endian <code className="font-mono">LSN</code> at offset{" "}
            <code className="font-mono">0..7</code> so <code className="font-mono">BufferPool</code> enforces the WAL
            rule uniformly without inspecting page schemas.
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
                  lsn(8) pid(4) slots(2)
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
                  growable
                </div>
              </div>
              <div className="px-2 py-3" style={{ backgroundColor: "rgba(16, 185, 129, 0.1)" }}>
                <div className="font-semibold" style={{ color: "var(--landing-emerald)" }}>
                  ← Tuples
                </div>
                <div className="mt-0.5 text-[9.5px]" style={{ color: "var(--landing-emerald)" }}>
                  packed backward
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
              On-demand compaction
            </span>
          </div>
        </div>
      </article>

      {/* 2. Binary WAL & ARIES 3-Phase Recovery */}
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
            <span className="text-[12.5px] font-semibold">Binary WAL &amp; ARIES Crash Recovery</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            IEEE 802.3 CRC32
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Mutations log physiological <code className="font-mono">(page_id, slot_id)</code> records or full-page
            images for structural B+ Tree splits, with <code className="font-mono">fsync</code> on{" "}
            <code className="font-mono">COMMIT</code> (No-Force policy).
          </p>

          <div className="grid grid-cols-3 gap-2 font-mono text-[11px]">
            <div className="rounded-[6px] p-2.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              <div className="font-semibold" style={{ color: "var(--landing-cobalt)" }}>
                1. Analysis
              </div>
              <div className="mt-1 text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
                Builds dirty_page_table &amp; loser txns; skips torn tails.
              </div>
            </div>
            <div className="rounded-[6px] p-2.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              <div className="font-semibold" style={{ color: "var(--landing-emerald)" }}>
                2. Redo
              </div>
              <div className="mt-1 text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
                Replays records from min(rec_lsn) where lsn &gt; page.lsn.
              </div>
            </div>
            <div className="rounded-[6px] p-2.5" style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}>
              <div className="font-semibold" style={{ color: "var(--syn-number)" }}>
                3. Undo
              </div>
              <div className="mt-1 text-[10.5px]" style={{ color: "var(--text-secondary)" }}>
                Max-heap reverse-LSN rollback emitting CLR records.
              </div>
            </div>
          </div>

          <div
            className="overflow-x-auto rounded-[5px] px-2.5 py-1.5 font-mono text-[10px]"
            style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)", color: "var(--text-secondary)" }}
          >
            [MAGIC(4)][len(4)][lsn(8)][prev_lsn(8)][txn(8)][type(1)][clr(1)][undo_next(8)][pid(4)][slot(2)]...[crc32(4)]
          </div>
        </div>
      </article>

      {/* 3. Disk-Backed B+ Tree */}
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
            <span className="text-[12.5px] font-semibold">Disk-Backed B+ Tree Indexes</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            O(log N) Lookup
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            Internal routing nodes and doubly-linked leaf pages live inside 4KB buffer frames. Composite{" "}
            <code className="font-mono">(Value key, RID rid)</code> separators keep non-unique indexes strictly ordered.
          </p>
          <div
            className="flex flex-col items-center gap-2 rounded-[6px] p-3 font-mono text-[10.5px]"
            style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
          >
            <div
              className="rounded-[5px] px-3 py-1 font-semibold"
              style={{ backgroundColor: "rgba(59, 130, 246, 0.12)", color: "var(--landing-cobalt)", border: "1px solid rgba(59, 130, 246, 0.25)" }}
            >
              Root Internal Node [ (42, RID 1:3) | (108, RID 2:7) ]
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
                Leaf C
              </div>
            </div>
          </div>
        </div>
      </article>

      {/* 4. Volcano Pull Execution & Planner */}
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
            <span className="text-[12.5px] font-semibold">SQL Compiler &amp; Volcano Pipeline</span>
          </div>
          <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
            Pull Iterators
          </span>
        </div>
        <div className="space-y-3 p-4">
          <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
            <code className="font-mono">QueryEngine::build_scan_executor</code> flattens <code className="font-mono">AND</code>{" "}
            conjuncts, prefers equality over range bounds on indexed columns, and routes to{" "}
            <code className="font-mono">IndexScanExecutor</code> automatically.
          </p>
          <div
            className="space-y-1.5 rounded-[6px] p-3 font-mono text-[11px]"
            style={{ backgroundColor: "var(--landing-bg)", border: "1px solid var(--landing-border)" }}
          >
            <div>
              <span style={{ color: "var(--syn-keyword)" }}>LimitExecutor</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(LIMIT n)</span>
            </div>
            <div className="pl-3">
              └─ <span style={{ color: "var(--syn-keyword)" }}>ProjectExecutor</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(expressions &amp; aliases)</span>
            </div>
            <div className="pl-6">
              └─ <span style={{ color: "var(--syn-type)" }}>SortExecutor</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(ORDER BY ASC/DESC)</span>
            </div>
            <div className="pl-9">
              └─ <span style={{ color: "var(--syn-number)" }}>FilterExecutor</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>(3-valued NULL logic)</span>
            </div>
            <div className="pl-12">
              └─ <span style={{ color: "var(--landing-emerald)" }}>IndexScanExecutor</span>{" "}
              <span style={{ color: "var(--text-muted)" }}>| SeqScanExecutor</span>
            </div>
          </div>
        </div>
      </article>
    </div>
  );
}
