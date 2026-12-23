"use client";

import React, { useEffect, useState } from "react";
import Link from "next/link";
import {
  ArrowRight,
  ArrowUp,
  Check,
  Copy,
  Cpu,
  ShieldCheck,
  Terminal,
} from "lucide-react";
import { TinyDBLogo } from "@/components/TinyDBLogo";
import { UserMenu } from "@/components/UserMenu";
import {
  buildApiHeaders,
  loadSavedSession,
  loadSavedTarget,
  parseTargetString,
  saveSession,
  type ClientSessionState,
  type GoogleAccountInfo,
} from "@/lib/client-api";
import {
  BentoCapabilitiesGrid,
  ConnectedPipeline,
  EngineInternalsGrid,
  LayeredArchitectureVisual,
  WorkbenchHeroPreview,
} from "@/components/LandingVisuals";

const BENCHMARKS = [
  {
    workload: "Sequential Inserts (10k rows, batched)",
    ops: "10,000",
    throughput: "979 ops/s",
    p50: "987.2 µs",
    p99: "1,586.4 µs",
  },
  {
    workload: "Indexed Point Lookups (PK B+ Tree)",
    ops: "5,000",
    throughput: "4,217 ops/s",
    p50: "230.3 µs",
    p99: "359.5 µs",
  },
  {
    workload: "Indexed Range Scans (25-row windows)",
    ops: "1,000",
    throughput: "2,523 ops/s",
    p50: "371.5 µs",
    p99: "574.0 µs",
  },
  {
    workload: "Transactional Point Updates",
    ops: "2,000",
    throughput: "3,979 ops/s",
    p50: "244.2 µs",
    p99: "395.5 µs",
  },
];

const SPECS = [
  { label: "Storage & Query Engine", value: "TinyDB C++23 via Java FFM" },
  { label: "Wire Protocol Server", value: "tinydb-server (TCP :9090)" },
  { label: "Page & Buffer Pool", value: "4,096 B SlottedPage · Clock Eviction" },
  { label: "Crash Recovery", value: "ARIES 3-Phase + IEEE 802.3 CRC32 WAL" },
  { label: "Authentication Store", value: "~/.tinydb/master.auth (0600)" },
  { label: "Workbench Frontend", value: "Next.js App Router + TypeScript" },
];

const SERVER_CMD = "./tinydb-server --port 9090";

export default function LandingPage() {
  const [copiedHeroCmd, setCopiedHeroCmd] = useState(false);
  const [copiedNavCmd, setCopiedNavCmd] = useState(false);
  const [session, setSession] = useState<ClientSessionState | null>(null);

  useEffect(() => {
    let cancelled = false;
    const checkSession = async () => {
      const saved = loadSavedSession();
      const parsed = saved
        ? { host: saved.host, port: saved.port }
        : parseTargetString(loadSavedTarget()) || { host: "127.0.0.1", port: 9090 };
      try {
        const res = await fetch("/api/auth/status", {
          method: "POST",
          headers: buildApiHeaders({ host: parsed.host, port: parsed.port }),
          body: JSON.stringify({ host: parsed.host, port: parsed.port }),
          cache: "no-store",
        });
        const data = (await res.json()) as {
          ok?: boolean;
          hosted?: boolean;
          mode?: string;
          authenticated?: boolean;
          googleUser?: GoogleAccountInfo;
        };
        if (cancelled) return;
        if (data.ok && data.hosted && data.mode === "google") {
          if (!data.authenticated || !data.googleUser) {
            setSession(null);
          } else {
            const active: ClientSessionState = saved
              ? { ...saved, hosted: true, authProvider: "google", googleUser: data.googleUser }
              : {
                  sessionId: "",
                  user: "tdb",
                  role: "parent_superuser",
                  host: parsed.host,
                  port: parsed.port,
                  activeDb: "",
                  isTemporary: false,
                  hosted: true,
                  authProvider: "google",
                  googleUser: data.googleUser,
                };
            setSession(active);
          }
        } else {
          setSession(saved);
        }
      } catch {
        if (!cancelled) setSession(saved);
      }
    };
    void checkSession();
    return () => {
      cancelled = true;
    };
  }, []);

  const copyCommand = async (which: "hero" | "nav") => {
    try {
      await navigator.clipboard.writeText(SERVER_CMD);
      if (which === "hero") {
        setCopiedHeroCmd(true);
        window.setTimeout(() => setCopiedHeroCmd(false), 1600);
      } else {
        setCopiedNavCmd(true);
        window.setTimeout(() => setCopiedNavCmd(false), 1600);
      }
    } catch {
      // Clipboard unavailable.
    }
  };

  return (
    <div
      className="flex h-full flex-col"
      style={{ backgroundColor: "var(--landing-bg)", color: "var(--text-primary)" }}
    >
      {/* Scrollable Viewport */}
      <main id="top" className="tdb-scroll-container min-h-0 flex-1 overflow-y-auto">
        {/* A. Minimal Floating Header */}
        <div className="tdb-safe-top sticky top-0 z-30 px-3 pt-3 sm:px-6">
          <header
            className="mx-auto flex min-h-12 max-w-[1140px] items-center justify-between gap-2 rounded-[10px] px-3 py-1.5 backdrop-blur-md sm:gap-3 sm:px-3.5"
            style={{
              backgroundColor: "color-mix(in srgb, var(--landing-surface) 84%, transparent)",
              border: "1px solid var(--landing-border)",
            }}
          >
            <div className="flex min-w-0 items-center gap-2">
              <TinyDBLogo size={22} />
              <span className="truncate text-[13px] font-semibold tracking-tight">Tdb Net</span>
              <span
                className="hidden rounded-[4px] px-1.5 py-0.5 font-mono text-[10px] font-medium sm:inline-block"
                style={{
                  backgroundColor: "var(--landing-surface-2)",
                  color: "var(--text-secondary)",
                  border: "1px solid var(--landing-border)",
                }}
              >
                v1.0
              </span>
            </div>

            <nav className="hidden items-center gap-1 md:flex" aria-label="Primary navigation">
              <a
                href="#features"
                className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium no-underline transition-colors duration-150 hover:bg-white/5"
                style={{ color: "var(--text-secondary)" }}
              >
                Features
              </a>
              <a
                href="#architecture"
                className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium no-underline transition-colors duration-150 hover:bg-white/5"
                style={{ color: "var(--text-secondary)" }}
              >
                Architecture
              </a>
              <a
                href="#benchmarks"
                className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium no-underline transition-colors duration-150 hover:bg-white/5"
                style={{ color: "var(--text-secondary)" }}
              >
                Benchmarks
              </a>
            </nav>

            <div className="flex items-center gap-2">
              <button
                type="button"
                onClick={() => void copyCommand("nav")}
                title="Copy server command"
                className="hidden h-[28px] cursor-pointer items-center gap-1.5 rounded-[6px] px-2.5 font-mono text-[11px] transition-colors duration-150 sm:inline-flex"
                style={{
                  backgroundColor: "var(--landing-surface-2)",
                  color: "var(--text-secondary)",
                  border: "1px solid var(--landing-border)",
                }}
              >
                <Terminal className="h-3 w-3" style={{ color: "var(--landing-cobalt)" }} />
                <span>{copiedNavCmd ? "Copied" : "Install"}</span>
                {copiedNavCmd ? (
                  <Check className="h-3 w-3" style={{ color: "var(--landing-emerald)" }} />
                ) : (
                  <Copy className="h-3 w-3 opacity-60" />
                )}
              </button>

              <Link
                href="/dashboard"
                className="inline-flex min-h-[30px] items-center gap-1.5 rounded-[6px] px-2.5 text-[12px] font-semibold text-white no-underline transition-opacity duration-150 hover:opacity-90 sm:px-3"
                style={{ backgroundColor: "var(--landing-cobalt)" }}
              >
                <span className="sm:hidden">Workbench</span>
                <span className="hidden sm:inline">Open Workbench</span>
                <ArrowRight className="h-3.5 w-3.5" />
              </Link>

              <UserMenu
                session={session}
                onLogout={
                  session
                    ? async () => {
                        try {
                          await fetch("/api/auth/logout", { method: "POST" });
                        } catch {
                          // Ignore network errors.
                        }
                        saveSession(null);
                        setSession(null);
                      }
                    : undefined
                }
              />
            </div>
          </header>
        </div>

        {/* B. Interactive Split Hero (Dot-matrix + Radial top-lighting behind hero only) */}
        <section className="tdb-hero-backdrop border-b" style={{ borderColor: "var(--landing-border)" }}>
          <div className="mx-auto grid max-w-[1140px] grid-cols-1 items-center gap-10 px-4 py-14 sm:px-6 lg:grid-cols-[1.02fr_0.98fr] lg:py-20">
            {/* Left Column */}
            <div className="space-y-6">
              <div className="space-y-4">
                <div
                  className="inline-flex items-center gap-2 rounded-full px-3 py-1 font-mono text-[10.5px] font-medium tracking-wide"
                  style={{
                    backgroundColor: "var(--landing-surface)",
                    color: "var(--text-secondary)",
                    border: "1px solid var(--landing-border-strong)",
                  }}
                >
                  <span className="h-1.5 w-1.5 rounded-full" style={{ backgroundColor: "var(--landing-emerald)" }} />
                  ZERO-DEPENDENCY C++23 ENGINE • TCP WIRE v1
                </div>

                <h1 className="m-0 text-[30px] font-semibold leading-[1.12] tracking-[-0.03em] sm:text-[40px]">
                  Inspect, Query, and Debug TinyDB Over a Native Binary Wire.
                </h1>

                <p
                  className="m-0 max-w-[540px] text-[14px] leading-relaxed"
                  style={{ color: "var(--text-secondary)" }}
                >
                  A desktop-grade SQL workbench paired with TinyDB&apos;s from-scratch C++23 storage engine, ARIES
                  crash-recovery WAL, and Page-0 catalog inspection over port{" "}
                  <code className="font-mono text-[12.5px]">9090</code>.
                </p>
              </div>

              {/* CTAs */}
              <div className="flex flex-wrap items-center gap-3">
                <Link
                  href="/dashboard"
                  className="inline-flex h-[36px] items-center gap-2 rounded-[7px] px-4 text-[13px] font-semibold text-white no-underline transition-opacity duration-150 hover:opacity-90"
                  style={{ backgroundColor: "var(--landing-cobalt)" }}
                >
                  <span>Open Workbench</span>
                  <ArrowRight className="h-3.5 w-3.5" />
                </Link>

                <button
                  type="button"
                  onClick={() => void copyCommand("hero")}
                  className="inline-flex min-h-[38px] max-w-full cursor-pointer items-center gap-2.5 overflow-x-auto rounded-[7px] px-3.5 font-mono text-[12px] transition-colors duration-150"
                  style={{
                    backgroundColor: "var(--landing-surface)",
                    color: "var(--text-primary)",
                    border: "1px solid var(--landing-border-strong)",
                  }}
                >
                  <span style={{ color: "var(--landing-cobalt)" }}>$</span>
                  <span>{SERVER_CMD}</span>
                  {copiedHeroCmd ? (
                    <Check className="h-3.5 w-3.5" style={{ color: "var(--landing-emerald)" }} />
                  ) : (
                    <Copy className="h-3.5 w-3.5" style={{ color: "var(--text-muted)" }} />
                  )}
                </button>
              </div>

              {/* Telemetry Strip */}
              <div
                className="grid grid-cols-2 divide-y rounded-[8px] sm:grid-cols-4 sm:divide-x sm:divide-y-0"
                style={{
                  backgroundColor: "var(--landing-surface)",
                  border: "1px solid var(--landing-border)",
                }}
              >
                <div className="px-3.5 py-2.5" style={{ borderColor: "var(--landing-border)" }}>
                  <div className="font-mono text-[12.5px] font-semibold">4,096 B</div>
                  <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
                    Slotted Pages
                  </div>
                </div>
                <div className="px-3.5 py-2.5" style={{ borderColor: "var(--landing-border)" }}>
                  <div className="font-mono text-[12.5px] font-semibold">ARIES WAL</div>
                  <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
                    CRC32 Recovery
                  </div>
                </div>
                <div className="px-3.5 py-2.5" style={{ borderColor: "var(--landing-border)" }}>
                  <div className="font-mono text-[12.5px] font-semibold">B+ Tree</div>
                  <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
                    O(log N) Indexes
                  </div>
                </div>
                <div className="px-3.5 py-2.5" style={{ borderColor: "var(--landing-border)" }}>
                  <div className="font-mono text-[12.5px] font-semibold" style={{ color: "var(--landing-emerald)" }}>
                    4,217 ops/s
                  </div>
                  <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
                    PK Lookups
                  </div>
                </div>
              </div>
            </div>

            {/* Right Column: Interactive Workbench Showcase */}
            <WorkbenchHeroPreview />
          </div>
        </section>

        {/* Main Content Sections */}
        <div className="mx-auto max-w-[1140px] space-y-20 px-4 py-16 sm:px-6">
          {/* C. Asymmetric Bento Grid ("Workbench Capabilities") */}
          <section id="features" className="space-y-6 scroll-mt-20">
            <div className="flex flex-col gap-2 sm:flex-row sm:items-end sm:justify-between">
              <div className="space-y-1.5">
                <div
                  className="font-mono text-[11px] font-semibold uppercase tracking-wider"
                  style={{ color: "var(--landing-cobalt)" }}
                >
                  Workbench Capabilities
                </div>
                <h2 className="m-0 text-[24px] font-semibold tracking-[-0.03em]">
                  Built for Tactile SQL &amp; Wire Debugging
                </h2>
              </div>
              <p className="m-0 max-w-[440px] text-[12.5px]" style={{ color: "var(--text-secondary)" }}>
                Purpose-built for TinyDB&apos;s SQL dialect, Page-0 catalog, WAL checkpoints, and binary TCP protocol.
              </p>
            </div>

            <BentoCapabilitiesGrid />
          </section>

          {/* D. Connected Pipeline ("End-to-End Workbench Flow") */}
          <section className="space-y-4">
            <ConnectedPipeline />
          </section>

          {/* E. Interactive Architecture Explorer ("Under the Hood") */}
          <section id="architecture" className="space-y-6 scroll-mt-20">
            <div className="flex flex-col gap-2 sm:flex-row sm:items-end sm:justify-between">
              <div className="space-y-1.5">
                <div
                  className="font-mono text-[11px] font-semibold uppercase tracking-wider"
                  style={{ color: "var(--landing-cobalt)" }}
                >
                  Under the Hood
                </div>
                <h2 className="m-0 text-[24px] font-semibold tracking-[-0.03em]">
                  How TinyDB Actually Implements It
                </h2>
              </div>
              <p className="m-0 max-w-[480px] text-[12.5px]" style={{ color: "var(--text-secondary)" }}>
                Click any layer in the strict acyclic 5-layer stack to inspect its C++23 / Page-0 memory layout and
                wire boundary.
              </p>
            </div>

            <LayeredArchitectureVisual />
          </section>

          {/* Engine Internals Deep Dive */}
          <section id="internals" className="space-y-5 scroll-mt-20">
            <div className="flex items-center gap-2">
              <Cpu className="h-4 w-4" style={{ color: "var(--landing-cobalt)" }} />
              <h3 className="m-0 text-[16px] font-semibold tracking-[-0.02em]">
                Storage, Recovery, Indexing &amp; Execution Primitives
              </h3>
            </div>

            <EngineInternalsGrid />
          </section>

          {/* Benchmarks & Runtime Specifications */}
          <section id="benchmarks" className="space-y-6 scroll-mt-20">
            <div className="flex flex-col gap-2 sm:flex-row sm:items-end sm:justify-between">
              <div className="space-y-1.5">
                <div
                  className="font-mono text-[11px] font-semibold uppercase tracking-wider"
                  style={{ color: "var(--landing-cobalt)" }}
                >
                  Performance &amp; Specs
                </div>
                <h2 className="m-0 text-[24px] font-semibold tracking-[-0.03em]">
                  Measured Engine Benchmarks &amp; Runtime Stack
                </h2>
              </div>
              <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
                tinydb_bench · 10,000 rows · 512-frame BufferPool · Apple Silicon
              </span>
            </div>

            <div className="grid grid-cols-1 gap-4 lg:grid-cols-[1.2fr_0.8fr]">
              <div className="tdb-bento-card overflow-hidden">
                <div
                  className="px-4 py-2.5 text-[12px] font-semibold"
                  style={{
                    backgroundColor: "var(--landing-surface-2)",
                    borderBottom: "1px solid var(--landing-border)",
                    color: "var(--text-secondary)",
                  }}
                >
                  Throughput &amp; Latency (Debug Build)
                </div>
                <div className="overflow-x-auto">
                  <table className="w-full border-collapse text-left text-[12px]">
                    <thead>
                      <tr style={{ backgroundColor: "var(--landing-bg)", borderBottom: "1px solid var(--landing-border)" }}>
                        <th className="px-4 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                          Workload
                        </th>
                        <th className="px-3 py-2 text-right font-semibold" style={{ color: "var(--text-secondary)" }}>
                          Ops
                        </th>
                        <th className="px-3 py-2 text-right font-semibold" style={{ color: "var(--text-secondary)" }}>
                          Throughput
                        </th>
                        <th className="px-3 py-2 text-right font-semibold" style={{ color: "var(--text-secondary)" }}>
                          p50
                        </th>
                        <th className="px-4 py-2 text-right font-semibold" style={{ color: "var(--text-secondary)" }}>
                          p99
                        </th>
                      </tr>
                    </thead>
                    <tbody>
                      {BENCHMARKS.map((row) => (
                        <tr key={row.workload} style={{ borderBottom: "1px solid var(--landing-border)" }}>
                          <td className="px-4 py-2.5 font-medium">{row.workload}</td>
                          <td className="px-3 py-2.5 text-right font-mono" style={{ color: "var(--text-secondary)" }}>
                            {row.ops}
                          </td>
                          <td className="px-3 py-2.5 text-right font-mono font-semibold" style={{ color: "var(--landing-emerald)" }}>
                            {row.throughput}
                          </td>
                          <td className="px-3 py-2.5 text-right font-mono">{row.p50}</td>
                          <td className="px-4 py-2.5 text-right font-mono" style={{ color: "var(--text-secondary)" }}>
                            {row.p99}
                          </td>
                        </tr>
                      ))}
                    </tbody>
                  </table>
                </div>
              </div>

              <div className="tdb-bento-card overflow-hidden">
                <div
                  className="flex items-center justify-between px-4 py-2.5 text-[12px] font-semibold"
                  style={{
                    backgroundColor: "var(--landing-surface-2)",
                    borderBottom: "1px solid var(--landing-border)",
                    color: "var(--text-secondary)",
                  }}
                >
                  <span>Runtime Specifications</span>
                  <ShieldCheck className="h-3.5 w-3.5" style={{ color: "var(--landing-cobalt)" }} />
                </div>
                <div className="divide-y" style={{ borderColor: "var(--landing-border)" }}>
                  {SPECS.map((spec) => (
                    <div
                      key={spec.label}
                      className="flex flex-wrap items-center justify-between gap-x-3 gap-y-1 px-4 py-2.5 text-[12px]"
                      style={{ borderColor: "var(--landing-border)" }}
                    >
                      <span style={{ color: "var(--text-secondary)" }}>{spec.label}</span>
                      <span className="text-right font-mono text-[11px] font-medium">{spec.value}</span>
                    </div>
                  ))}
                </div>
              </div>
            </div>
          </section>

          {/* Quickstart CTA Banner */}
          <section className="tdb-bento-card flex flex-col items-start justify-between gap-4 p-6 sm:flex-row sm:items-center">
            <div className="space-y-1">
              <h2 className="m-0 text-[18px] font-semibold tracking-[-0.02em]">
                Ready to connect to <code className="font-mono">tinydb-server</code>?
              </h2>
              <p className="m-0 text-[12.5px]" style={{ color: "var(--text-secondary)" }}>
                Start the TCP wire server on port 9090 and open the Tdb Net SQL workbench in seconds.
              </p>
            </div>
            <div className="flex flex-wrap items-center gap-2.5">
              <Link
                href="/install"
                className="inline-flex h-[32px] items-center gap-1.5 rounded-[7px] px-3.5 text-[12px] font-medium no-underline transition-colors duration-150"
                style={{
                  backgroundColor: "var(--landing-surface-2)",
                  color: "var(--text-primary)",
                  border: "1px solid var(--landing-border-strong)",
                }}
              >
                <Terminal className="h-3.5 w-3.5" />
                <span>Setup Guide</span>
              </Link>
              <Link
                href="/dashboard"
                className="inline-flex h-[32px] items-center gap-1.5 rounded-[7px] px-4 text-[12px] font-semibold text-white no-underline transition-opacity duration-150 hover:opacity-90"
                style={{ backgroundColor: "var(--landing-cobalt)" }}
              >
                <span>Open Workbench</span>
                <ArrowRight className="h-3.5 w-3.5" />
              </Link>
            </div>
          </section>
        </div>

        {/* Footer */}
        <footer
          style={{
            backgroundColor: "var(--landing-surface)",
            borderTop: "1px solid var(--landing-border)",
          }}
        >
          <div className="mx-auto max-w-[1140px] px-4 py-10 sm:px-6">
            <div className="grid grid-cols-1 gap-8 sm:grid-cols-2 lg:grid-cols-4">
              <div className="space-y-2.5">
                <div className="flex items-center gap-2">
                  <TinyDBLogo size={20} />
                  <span className="text-[13px] font-semibold">Tdb Net</span>
                  <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
                    v1.0
                  </span>
                </div>
                <p className="m-0 text-[12px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
                  Desktop-grade SQL workbench and binary TCP wire bridge for the TinyDB C++23 relational database engine.
                </p>
              </div>

              <div className="space-y-2">
                <div className="font-mono text-[11px] font-semibold uppercase" style={{ color: "var(--text-muted)" }}>
                  Application
                </div>
                <ul className="m-0 list-none space-y-1.5 p-0 text-[12px]">
                  <li>
                    <Link href="/dashboard" className="no-underline hover:underline" style={{ color: "var(--text-secondary)" }}>
                      SQL Workbench
                    </Link>
                  </li>
                  <li>
                    <Link href="/install" className="no-underline hover:underline" style={{ color: "var(--text-secondary)" }}>
                      Server &amp; Port 9090 Setup
                    </Link>
                  </li>
                  <li>
                    <a href="#features" className="no-underline hover:underline" style={{ color: "var(--text-secondary)" }}>
                      Capabilities
                    </a>
                  </li>
                </ul>
              </div>

              <div className="space-y-2">
                <div className="font-mono text-[11px] font-semibold uppercase" style={{ color: "var(--text-muted)" }}>
                  Engine Internals
                </div>
                <ul className="m-0 list-none space-y-1.5 p-0 text-[12px]">
                  <li>
                    <a href="#architecture" className="no-underline hover:underline" style={{ color: "var(--text-secondary)" }}>
                      5-Layer Architecture
                    </a>
                  </li>
                  <li>
                    <a href="#internals" className="no-underline hover:underline" style={{ color: "var(--text-secondary)" }}>
                      4KB SlottedPage &amp; ARIES WAL
                    </a>
                  </li>
                  <li>
                    <a href="#benchmarks" className="no-underline hover:underline" style={{ color: "var(--text-secondary)" }}>
                      Benchmarks &amp; Specs
                    </a>
                  </li>
                </ul>
              </div>

              <div className="space-y-2">
                <div className="font-mono text-[11px] font-semibold uppercase" style={{ color: "var(--text-muted)" }}>
                  Runtime
                </div>
                <div className="space-y-1 font-mono text-[11px]" style={{ color: "var(--text-secondary)" }}>
                  <div>Core: C++23 (libtinydb)</div>
                  <div>Bridge: Java 25 FFM · TCP :9090</div>
                  <div>Auth: ~/.tinydb/master.auth</div>
                </div>
              </div>
            </div>

            <div
              className="mt-8 flex flex-wrap items-center justify-between gap-3 pt-5 text-[11.5px]"
              style={{
                borderTop: "1px solid var(--landing-border)",
                color: "var(--text-muted)",
              }}
            >
              <span>Tdb Net · TinyDB Relational Database Engine</span>
              <a
                href="#top"
                className="inline-flex items-center gap-1 font-mono text-[11px] no-underline hover:underline"
                style={{ color: "var(--text-secondary)" }}
              >
                <ArrowUp className="h-3 w-3" />
                Back to top
              </a>
            </div>
          </div>
        </footer>
      </main>
    </div>
  );
}
