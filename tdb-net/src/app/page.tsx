"use client";

import React from "react";
import Link from "next/link";
import {
  ArrowRight,
  Database,
  FileCode2,
  GitCommitHorizontal,
  Layers,
  Server,
  Terminal,
} from "lucide-react";
import { ThemeToggleButton } from "@/components/ThemeProvider";

const CAPABILITIES = [
  {
    icon: FileCode2,
    title: "Multi-Tab SQL Workbench",
    tag: "Editor",
    description:
      "Write and run multi-statement SQL scripts with syntax highlighting, schema-aware autocomplete, active-line tracking, and Cmd+Enter / Cmd+Shift+Enter execution.",
  },
  {
    icon: GitCommitHorizontal,
    title: "Explicit Transaction Control",
    tag: "ACID",
    description:
      "Manage Auto-commit or explicit BEGIN, COMMIT, and ROLLBACK blocks from the toolbar with live TX ACTIVE state indicators and execution logs.",
  },
  {
    icon: Layers,
    title: "Schema & Index Inspection",
    tag: "Catalog",
    description:
      "Browse tables, columns, primary keys, and indexes with Cmd+K object filtering, typed result grids, INDEX SCAN vs SEQ SCAN telemetry, and click-to-copy cells.",
  },
  {
    icon: Server,
    title: "Binary TCP Wire Bridge",
    tag: "Port 9090",
    description:
      "Connects directly to tinydb-server over TCP port 9090 (localhost or ngrok/bore tunnel) with session pooling, PING health checks, and optional Wire Inspector frame logs.",
  },
  {
    icon: Terminal,
    title: "Integrated CLI Terminal",
    tag: "REPL",
    description:
      "Run dot/slash commands (.tables, .schema, .indexes, .ping, .save) or ad-hoc SQL queries directly inside the bottom inspection pane with persistent command history.",
  },
  {
    icon: Database,
    title: "Local & Temporary Databases",
    tag: "Storage",
    description:
      "Open existing .db files from any server folder, spin up temporary databases in ~/.tinydb/tmp/, checkpoint WAL state, or promote temp files via Save As.",
  },
];

const SPECS = [
  { label: "Storage & Query Engine", value: "TinyDB C++23 via FFM" },
  { label: "Wire Protocol Server", value: "tinydb-server (TCP :9090)" },
  { label: "Authentication Store", value: "~/.tinydb/master.auth (0600)" },
  { label: "Workbench Frontend", value: "Next.js App Router + TypeScript" },
];

export default function LandingPage() {
  return (
    <div
      className="flex h-full flex-col"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {/* Top Navbar */}
      <header
        className="flex h-10 shrink-0 items-center justify-between px-4"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex items-center gap-2.5">
          <Database className="h-4 w-4" style={{ color: "var(--accent)" }} />
          <span className="text-[13px] font-semibold tracking-tight">Tdb Net</span>
          <span
            className="rounded-[4px] px-1.5 py-0.5 font-mono text-[10px] font-medium"
            style={{
              backgroundColor: "var(--bg-surface)",
              color: "var(--text-secondary)",
              border: "1px solid var(--border)",
            }}
          >
            v1.0
          </span>
        </div>

        <nav className="flex items-center gap-2">
          <Link href="/install" className="tdb-btn tdb-btn-ghost no-underline">
            <Terminal className="h-3.5 w-3.5" />
            <span>Install Guide</span>
          </Link>
          <Link href="/dashboard" className="tdb-btn tdb-btn-primary no-underline">
            <span>Dashboard</span>
            <ArrowRight className="h-3.5 w-3.5" />
          </Link>
          <ThemeToggleButton />
        </nav>
      </header>

      {/* Main Content */}
      <main className="min-h-0 flex-1 overflow-auto p-6">
        <div className="mx-auto max-w-[960px] space-y-5">
          {/* Overview Panel */}
          <section className="tdb-panel overflow-hidden">
            <div
              className="flex items-center justify-between px-4 py-2"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="font-mono text-[11px] font-medium" style={{ color: "var(--text-secondary)" }}>
                TINYDB DESKTOP WORKBENCH
              </span>
              <span
                className="inline-flex items-center gap-1.5 font-mono text-[11px]"
                style={{ color: "var(--text-muted)" }}
              >
                <span
                  className="h-2 w-2 rounded-full"
                  style={{ backgroundColor: "var(--status-ok)" }}
                />
                TCP Binary Wire v1
              </span>
            </div>

            <div className="space-y-4 p-5">
              <div className="space-y-2">
                <h1 className="m-0 text-[20px] font-semibold tracking-tight">
                  Tdb Net — SQL Workbench for TinyDB
                </h1>
                <p
                  className="m-0 max-w-[700px] text-[13px] leading-relaxed"
                  style={{ color: "var(--text-secondary)" }}
                >
                  A lightweight, native-feeling database workbench for inspecting schemas, running
                  multi-statement SQL queries, managing explicit transactions, and monitoring binary
                  wire frames against a running TinyDB TCP server on port <code>9090</code>.
                </p>
              </div>

              <div className="flex flex-wrap items-center gap-2.5 pt-1">
                <Link href="/dashboard" className="tdb-btn tdb-btn-primary h-[30px] px-3.5 no-underline">
                  <span>Open Dashboard</span>
                  <ArrowRight className="h-3.5 w-3.5" />
                </Link>
                <Link href="/install" className="tdb-btn h-[30px] px-3.5 no-underline">
                  <Terminal className="h-3.5 w-3.5" />
                  <span>Server &amp; Port 9090 Setup</span>
                </Link>
              </div>
            </div>
          </section>

          {/* Capabilities Grid */}
          <section className="grid grid-cols-1 gap-3 md:grid-cols-2 lg:grid-cols-3">
            {CAPABILITIES.map((item) => {
              const Icon = item.icon;
              return (
                <div key={item.title} className="tdb-panel flex flex-col p-4">
                  <div className="flex items-center justify-between gap-2">
                    <div className="flex items-center gap-2">
                      <Icon className="h-4 w-4 shrink-0" style={{ color: "var(--accent)" }} />
                      <h2 className="m-0 text-[13px] font-semibold">{item.title}</h2>
                    </div>
                    <span
                      className="rounded-[4px] px-1.5 py-0.5 font-mono text-[10px]"
                      style={{
                        backgroundColor: "var(--bg-subtle)",
                        color: "var(--text-muted)",
                        border: "1px solid var(--border)",
                      }}
                    >
                      {item.tag}
                    </span>
                  </div>
                  <p
                    className="mb-0 mt-2 text-[12px] leading-relaxed"
                    style={{ color: "var(--text-secondary)" }}
                  >
                    {item.description}
                  </p>
                </div>
              );
            })}
          </section>

          {/* Technical Specifications */}
          <section className="tdb-panel overflow-hidden">
            <div
              className="px-4 py-2 text-[11.5px] font-semibold"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
                color: "var(--text-secondary)",
              }}
            >
              Architecture &amp; Runtime Specifications
            </div>
            <div className="grid grid-cols-1 divide-y sm:grid-cols-2 sm:divide-y-0" style={{ borderColor: "var(--border)" }}>
              {SPECS.map((spec, idx) => (
                <div
                  key={spec.label}
                  className="flex items-center justify-between gap-3 px-4 py-2.5 text-[12px]"
                  style={{
                    borderBottom: idx < 2 ? "1px solid var(--border)" : undefined,
                    borderRight: idx % 2 === 0 ? "1px solid var(--border)" : undefined,
                  }}
                >
                  <span style={{ color: "var(--text-secondary)" }}>{spec.label}</span>
                  <span className="font-mono text-[11.5px] font-medium">{spec.value}</span>
                </div>
              ))}
            </div>
          </section>
        </div>
      </main>
    </div>
  );
}
