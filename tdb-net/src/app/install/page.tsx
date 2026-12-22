"use client";

import React, { useEffect, useState } from "react";
import Link from "next/link";
import {
  ArrowLeft,
  ArrowRight,
  Check,
  Copy,
  RefreshCw,
  AlertCircle,
  CheckCircle2,
  Globe,
  Laptop,
  Network,
} from "lucide-react";
import { ThemeToggleButton } from "@/components/ThemeProvider";
import { TinyDBLogo } from "@/components/TinyDBLogo";
import {
  buildApiHeaders,
  loadSavedTarget,
  parseTargetString,
  saveTarget,
} from "@/lib/client-api";

function CommandBlock({ label, command }: { label: string; command: string }) {
  const [copied, setCopied] = useState(false);

  const handleCopy = async () => {
    try {
      await navigator.clipboard.writeText(command);
      setCopied(true);
      setTimeout(() => setCopied(false), 1500);
    } catch {
      // Clipboard not available.
    }
  };

  return (
    <div className="tdb-panel overflow-hidden">
      <div
        className="flex items-center justify-between px-3.5 py-2"
        style={{
          backgroundColor: "var(--bg-subtle)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <span className="text-[12px] font-semibold">{label}</span>
        <button type="button" onClick={() => void handleCopy()} className="tdb-btn h-[22px] px-2">
          {copied ? <Check className="h-3 w-3" /> : <Copy className="h-3 w-3" />}
          {copied ? "Copied" : "Copy"}
        </button>
      </div>
      <pre className="m-0 overflow-x-auto p-3 font-mono text-[12px] leading-relaxed">
        <code>{command}</code>
      </pre>
    </div>
  );
}

function ModeTag({
  tone,
  children,
}: {
  tone: "web" | "local" | "advanced";
  children: React.ReactNode;
}) {
  const styles: Record<"web" | "local" | "advanced", React.CSSProperties> = {
    web: {
      backgroundColor: "var(--status-ok-bg)",
      border: "1px solid var(--status-ok-border)",
      color: "var(--status-ok-text)",
    },
    local: {
      backgroundColor: "var(--bg-subtle)",
      border: "1px solid var(--border)",
      color: "var(--text-primary)",
    },
    advanced: {
      backgroundColor: "var(--status-warn-bg)",
      border: "1px solid var(--status-warn-border)",
      color: "var(--status-warn-text)",
    },
  };

  return (
    <span
      className="inline-flex items-center rounded-[4px] px-2 py-0.5 font-mono text-[10.5px] font-semibold tracking-wide uppercase"
      style={styles[tone]}
    >
      {children}
    </span>
  );
}

export default function InstallPage() {
  const [target, setTarget] = useState("127.0.0.1:9090");
  const [testing, setTesting] = useState(false);
  const [result, setResult] = useState<{
    ok: boolean;
    message: string;
    elapsedMs?: number;
  } | null>(null);

  useEffect(() => {
    setTarget(loadSavedTarget());
  }, []);

  const testConnection = async () => {
    const parsed = parseTargetString(target);
    if (!parsed) {
      setResult({ ok: false, message: "Enter a valid host:port target (e.g. 127.0.0.1:9090)." });
      return;
    }
    saveTarget(target);
    setTesting(true);
    setResult(null);
    try {
      const res = await fetch("/api/health", {
        method: "GET",
        headers: buildApiHeaders({ host: parsed.host, port: parsed.port }),
        cache: "no-store",
      });
      const data = (await res.json()) as {
        ok?: boolean;
        elapsedMs?: number;
        error?: string;
      };
      if (data.ok) {
        setResult({
          ok: true,
          message: `CONNECTED to ${parsed.host}:${parsed.port} (PONG received)`,
          elapsedMs: data.elapsedMs,
        });
      } else {
        setResult({
          ok: false,
          message: data.error || `OFFLINE — unable to reach ${parsed.host}:${parsed.port}`,
          elapsedMs: data.elapsedMs,
        });
      }
    } catch (err) {
      setResult({
        ok: false,
        message: err instanceof Error ? err.message : "Connection test failed",
      });
    } finally {
      setTesting(false);
    }
  };

  return (
    <div
      className="flex h-full flex-col"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {/* Top Header */}
      <header
        className="tdb-safe-top flex min-h-9 shrink-0 flex-wrap items-center justify-between gap-2 px-3 py-1.5"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex min-w-0 items-center gap-2">
          <TinyDBLogo size={18} />
          <span className="text-[12.5px] font-semibold">Tdb Net</span>
          <span
            className="hidden truncate font-mono text-[11px] md:inline"
            style={{ color: "var(--text-muted)" }}
          >
            /install — Web &amp; Local Setup Guide
          </span>
        </div>
        <div className="flex items-center gap-1.5 sm:gap-2">
          <Link href="/" className="tdb-btn tdb-btn-ghost no-underline">
            Overview
          </Link>
          <Link href="/dashboard" className="tdb-btn no-underline">
            <ArrowLeft className="h-3.5 w-3.5" />
            <span className="sm:hidden">Dashboard</span>
            <span className="hidden sm:inline">Back to Dashboard</span>
          </Link>
          <ThemeToggleButton />
        </div>
      </header>

      {/* Main Content */}
      <main className="tdb-safe-bottom min-h-0 flex-1 overflow-auto p-3 sm:p-5">
        <div className="mx-auto max-w-[820px] space-y-5">
          {/* Option 1: Hosted Web Version (No Setup Needed) */}
          <section className="tdb-panel space-y-3 p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <div className="flex items-center gap-2">
                <Globe className="h-4 w-4" style={{ color: "var(--status-ok-text)" }} />
                <h1 className="m-0 text-[15px] font-semibold">
                  Using the Tdb Net Web Version
                </h1>
              </div>
              <ModeTag tone="web">Web Version · No Local Install Needed</ModeTag>
            </div>
            <p className="m-0 text-[12.5px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
              <strong>You do not need to build or install anything</strong> to use{" "}
              <code>tinydb-net</code> in your browser. The hosted web workbench already runs a
              bundled <code>tinydb-server</code> on <code>127.0.0.1:9090</code> inside the server
              container.
            </p>
            <ol
              className="m-0 list-decimal space-y-1 pl-5 text-[12px] leading-relaxed"
              style={{ color: "var(--text-secondary)" }}
            >
              <li>
                Open the <strong>Dashboard</strong> and leave Server Target as{" "}
                <code>127.0.0.1:9090</code>.
              </li>
              <li>
                On your first visit, create a private master password for your device (isolated to
                your browser).
              </li>
              <li>
                Open the sample database, create a new database, or upload an existing{" "}
                <code>.db</code> file from your computer.
              </li>
              <li>
                Download your updated <code>.db</code> file or export any query tab as{" "}
                <code>.sql</code> directly to your local machine from the <strong>File</strong>{" "}
                menu or SQL toolbar.
              </li>
            </ol>
            <div className="pt-1">
              <Link href="/dashboard" className="tdb-btn tdb-btn-primary inline-flex no-underline">
                Open Web Workbench
                <ArrowRight className="h-3.5 w-3.5" />
              </Link>
            </div>
          </section>

          {/* Live Port 9090 Connection Tester */}
          <section className="tdb-panel p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <h2 className="m-0 text-[14px] font-semibold">Test :9090 Connection</h2>
              <ModeTag tone="web">Web &amp; Local</ModeTag>
            </div>
            <p className="mt-1 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              Verify that <code>tinydb-server</code> is reachable (keep{" "}
              <code>127.0.0.1:9090</code> for the built-in web server or a local server, or test an
              external TCP tunnel address).
            </p>
            <div className="mt-3 flex flex-wrap items-center gap-2">
              <input
                type="text"
                value={target}
                onChange={(e) => setTarget(e.target.value)}
                onKeyDown={(e) => {
                  if (e.key === "Enter") void testConnection();
                }}
                placeholder="127.0.0.1:9090"
                className="tdb-input w-full min-w-0 font-mono sm:min-w-[260px] sm:flex-1"
              />
              <button
                type="button"
                disabled={testing}
                onClick={() => void testConnection()}
                className="tdb-btn tdb-btn-primary h-[28px] px-3"
              >
                <RefreshCw className={`h-3.5 w-3.5 ${testing ? "animate-spin" : ""}`} />
                Test :9090 Connection
              </button>
            </div>
            {result && (
              <div
                className="mt-3 flex items-center gap-2 rounded-[6px] p-2.5 font-mono text-[12px]"
                style={{
                  backgroundColor: result.ok ? "var(--status-ok-bg)" : "var(--status-err-bg)",
                  border: `1px solid ${result.ok ? "var(--status-ok-border)" : "var(--status-err-border)"}`,
                  color: result.ok ? "var(--status-ok-text)" : "var(--status-err-text)",
                }}
              >
                {result.ok ? (
                  <CheckCircle2 className="h-4 w-4 shrink-0" />
                ) : (
                  <AlertCircle className="h-4 w-4 shrink-0" />
                )}
                <span>
                  {result.message}
                  {result.elapsedMs !== undefined ? ` (${result.elapsedMs} ms)` : ""}
                </span>
              </div>
            )}
          </section>

          {/* Option 2: Local Machine Setup */}
          <section className="space-y-3">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <div className="flex items-center gap-2">
                <Laptop className="h-4 w-4" style={{ color: "var(--text-secondary)" }} />
                <h2 className="m-0 text-[14px] font-semibold">
                  Installing TinyDB (tdb CLI &amp; Server) on Your Local Machine
                </h2>
              </div>
              <ModeTag tone="local">Local Machine Only · Optional</ModeTag>
            </div>
            <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              Skip this entire section if you only want the web workbench. Follow these steps if you
              want the native <code>tdb</code> CLI, <code>libtinydb</code> shared library, or a
              local <code>tinydb-server</code> running directly on your own macOS/Linux machine
              (requires C++23 compiler, CMake, Java 25+, and Maven).
            </p>

            <CommandBlock
              label="Quick Install — Build tdb CLI + libtinydb + tinydb-server"
              command={`git clone https://github.com/Daksh-1208/TinyDB.git
cd TinyDB
./install.sh`}
            />

            <CommandBlock
              label="Manual Build — Native Engine & Server (if not using install.sh)"
              command={`# 1. Build C++23 engine & tdb CLI
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# 2. Build & start tinydb-server on port 9090
mvn -f tinydb-net/pom.xml package -DskipTests
./tinydb-net/bin/tinydb-server.sh \\
  --db ~/.tinydb/default.db \\
  --host 127.0.0.1 \\
  --port 9090`}
            />
          </section>

          {/* Option 3: Remote Tunnel (Advanced) */}
          <section className="space-y-3">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <div className="flex items-center gap-2">
                <Network className="h-4 w-4" style={{ color: "var(--status-warn-text)" }} />
                <h2 className="m-0 text-[14px] font-semibold">
                  Connect Hosted Web UI to Your Local Machine (TCP Tunnel)
                </h2>
              </div>
              <ModeTag tone="advanced">Advanced · Optional</ModeTag>
            </div>
            <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
              Only needed if you run <code>tinydb-server</code> locally on your laptop and want the
              hosted <code>tinydb-net</code> web UI to query your local files directly without
              uploading them. Start <code>ngrok</code> or <code>bore</code>, then paste the
              forwarding <code>host:port</code> into <strong>Server Target</strong> on the Login
              screen:
            </p>
            <CommandBlock
              label="Option A — ngrok TCP tunnel"
              command={`ngrok tcp 9090
# Copy forwarding target, e.g.: 0.tcp.ngrok.io:14321`}
            />
            <CommandBlock
              label="Option B — bore (open-source Rust TCP tunnel)"
              command={`bore local 9090 --to bore.pub
# Copy forwarding target, e.g.: bore.pub:41234`}
            />
          </section>
        </div>
      </main>
    </div>
  );
}
