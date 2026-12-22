"use client";

import React, { useCallback, useEffect, useState } from "react";
import Link from "next/link";
import { RefreshCw, Terminal, AlertCircle, CheckCircle2 } from "lucide-react";
import { ThemeToggleButton } from "./ThemeProvider";
import { TinyDBLogo } from "./TinyDBLogo";
import {
  buildApiHeaders,
  loadSavedTarget,
  parseTargetString,
  saveTarget,
  type ClientSessionState,
} from "@/lib/client-api";

interface LoginScreenProps {
  onAuthenticated: (session: ClientSessionState) => void;
}

type PingState =
  | { status: "checking" }
  | { status: "connected"; elapsedMs: number }
  | { status: "offline"; message: string };

export function LoginScreen({ onAuthenticated }: LoginScreenProps) {
  const [target, setTarget] = useState("127.0.0.1:9090");
  const [username, setUsername] = useState("tdb");
  const [password, setPassword] = useState("");
  const [ping, setPing] = useState<PingState>({ status: "checking" });
  const [submitting, setSubmitting] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const runPing = useCallback(async (targetStr: string) => {
    const parsed = parseTargetString(targetStr);
    if (!parsed) {
      setPing({ status: "offline", message: "Enter target as host:port (e.g. 127.0.0.1:9090)" });
      return;
    }
    setPing({ status: "checking" });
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
        setPing({ status: "connected", elapsedMs: data.elapsedMs ?? 0 });
      } else {
        setPing({
          status: "offline",
          message: data.error || `No response from ${parsed.host}:${parsed.port}`,
        });
      }
    } catch (err) {
      setPing({
        status: "offline",
        message: err instanceof Error ? err.message : "Health check failed",
      });
    }
  }, []);

  useEffect(() => {
    const saved = loadSavedTarget();
    setTarget(saved);
    void runPing(saved);
  }, [runPing]);

  const handleSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setError(null);

    const parsed = parseTargetString(target);
    if (!parsed) {
      setError("Server Target must be in host:port format (e.g. 127.0.0.1:9090).");
      return;
    }
    if (!username.trim() || !password) {
      setError("Username and password are required.");
      return;
    }

    saveTarget(target);
    setSubmitting(true);
    try {
      const res = await fetch("/api/auth/login", {
        method: "POST",
        headers: buildApiHeaders({ host: parsed.host, port: parsed.port }),
        body: JSON.stringify({
          username: username.trim(),
          password,
          host: parsed.host,
          port: parsed.port,
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        sessionId?: string;
        user?: string;
        role?: string;
        host?: string;
        port?: number;
        error?: string;
      };

      if (!data.ok || !data.sessionId) {
        setError(data.error || "Authentication failed.");
        return;
      }

      onAuthenticated({
        sessionId: data.sessionId,
        user: data.user || username.trim(),
        role: data.role || "parent_superuser",
        host: data.host || parsed.host,
        port: data.port || parsed.port,
        activeDb: "",
        isTemporary: false,
      });
    } catch (err) {
      setError(err instanceof Error ? err.message : "Unable to connect to TinyDB server.");
    } finally {
      setSubmitting(false);
    }
  };

  return (
    <div
      className="flex h-full flex-col"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {/* Top Menubar */}
      <header
        className="tdb-safe-top flex min-h-9 shrink-0 items-center justify-between gap-2 px-3 py-1"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex min-w-0 items-center gap-2">
          <TinyDBLogo size={18} />
          <span className="text-[12.5px] font-semibold tracking-tight">Tdb Net</span>
          <span
            className="hidden font-mono text-[11px] sm:inline"
            style={{ color: "var(--text-muted)" }}
          >
            TinyDB Workbench v1.0
          </span>
        </div>
        <div className="flex shrink-0 items-center gap-1.5 sm:gap-2">
          <Link href="/install" className="tdb-btn no-underline">
            <Terminal className="h-3.5 w-3.5" />
            <span className="sm:hidden">Guide</span>
            <span className="hidden sm:inline">Server &amp; Tunnel Guide</span>
          </Link>
          <ThemeToggleButton />
        </div>
      </header>

      {/* Centered Desktop Login Dialog (scrollable when mobile keyboard opens) */}
      <main className="tdb-safe-bottom flex min-h-0 flex-1 items-center justify-center overflow-y-auto p-3 sm:p-4">
        <div className="tdb-panel w-full max-w-[440px] overflow-hidden shadow-sm">
          {/* Dialog Title Bar */}
          <div
            className="flex items-center justify-between px-4 py-2.5"
            style={{
              backgroundColor: "var(--bg-subtle)",
              borderBottom: "1px solid var(--border)",
            }}
          >
            <span className="text-[12px] font-semibold">Connect to TinyDB Server</span>
            <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
              TCP Binary Wire v1
            </span>
          </div>

          <form onSubmit={handleSubmit} className="space-y-3 p-4">
            {/* Server Target + Live PING */}
            <div>
              <div className="mb-1 flex items-center justify-between">
                <label
                  htmlFor="tdb-target"
                  className="text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Server Target (host:port)
                </label>
                <span className="flex items-center gap-1 font-mono text-[11px]">
                  {ping.status === "checking" && (
                    <span style={{ color: "var(--text-secondary)" }}>PINGING...</span>
                  )}
                  {ping.status === "connected" && (
                    <span
                      className="flex items-center gap-1 font-semibold"
                      style={{ color: "var(--status-ok-text)" }}
                    >
                      <CheckCircle2 className="h-3 w-3" />
                      CONNECTED ({ping.elapsedMs}ms)
                    </span>
                  )}
                  {ping.status === "offline" && (
                    <span
                      className="flex items-center gap-1 font-semibold"
                      style={{ color: "var(--status-err-text)" }}
                    >
                      <AlertCircle className="h-3 w-3" />
                      OFFLINE
                    </span>
                  )}
                </span>
              </div>
              <div className="flex gap-1.5">
                <input
                  id="tdb-target"
                  type="text"
                  value={target}
                  onChange={(e) => setTarget(e.target.value)}
                  onBlur={() => {
                    saveTarget(target);
                    void runPing(target);
                  }}
                  placeholder="127.0.0.1:9090 or 0.tcp.ngrok.io:12345"
                  className="tdb-input flex-1 font-mono"
                  autoComplete="off"
                />
                <button
                  type="button"
                  onClick={() => {
                    saveTarget(target);
                    void runPing(target);
                  }}
                  className="tdb-btn h-[28px]"
                  title="Send PING frame to verify TCP connectivity"
                >
                  <RefreshCw className="h-3.5 w-3.5" />
                  Ping
                </button>
              </div>
              <p className="mt-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                Use <code>127.0.0.1:9090</code> locally, or your <code>ngrok</code> /{" "}
                <code>bore</code> TCP tunnel address on Vercel.
              </p>
            </div>

            {/* Auto-suggested /install notice when PING fails */}
            {ping.status === "offline" && (
              <div
                className="rounded-[6px] p-2.5 text-[12px]"
                style={{
                  backgroundColor: "var(--status-err-bg)",
                  border: "1px solid var(--status-err-border)",
                  color: "var(--status-err-text)",
                }}
              >
                <div className="font-semibold">Server unreachable on {target}</div>
                <div className="mt-0.5 font-mono text-[11px]">{ping.message}</div>
                <div className="mt-1.5">
                  <Link
                    href="/install"
                    className="font-medium underline"
                    style={{ color: "var(--status-err-text)" }}
                  >
                    Open Server &amp; Port 9090 Tunnel Setup Guide (/install)
                  </Link>
                </div>
              </div>
            )}

            {/* Username */}
            <div>
              <label
                htmlFor="tdb-username"
                className="mb-1 block text-[12px] font-medium"
                style={{ color: "var(--text-secondary)" }}
              >
                Username
              </label>
              <input
                id="tdb-username"
                type="text"
                value={username}
                onChange={(e) => setUsername(e.target.value)}
                className="tdb-input w-full font-mono"
                autoComplete="username"
              />
            </div>

            {/* Password */}
            <div>
              <label
                htmlFor="tdb-password"
                className="mb-1 block text-[12px] font-medium"
                style={{ color: "var(--text-secondary)" }}
              >
                Password
              </label>
              <input
                id="tdb-password"
                type="password"
                value={password}
                onChange={(e) => setPassword(e.target.value)}
                placeholder="Enter master password for tdb"
                className="tdb-input w-full font-mono"
                autoComplete="current-password"
              />
              <p className="mt-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                First-time login as <code>tdb</code> initializes <code>~/.tinydb/master.auth</code>{" "}
                automatically.
              </p>
            </div>

            {error && (
              <div
                className="rounded-[6px] p-2.5 text-[12px]"
                style={{
                  backgroundColor: "var(--status-err-bg)",
                  border: "1px solid var(--status-err-border)",
                  color: "var(--status-err-text)",
                }}
              >
                {error}
              </div>
            )}

            <div
              className="flex items-center justify-between pt-2"
              style={{ borderTop: "1px solid var(--border)" }}
            >
              <Link
                href="/install"
                className="text-[12px] underline"
                style={{ color: "var(--text-secondary)" }}
              >
                Installation &amp; Tunnel Help
              </Link>
              <button
                type="submit"
                disabled={submitting}
                className="tdb-btn tdb-btn-primary h-[28px] px-4"
              >
                {submitting ? "Connecting..." : "Connect"}
              </button>
            </div>
          </form>
        </div>
      </main>
    </div>
  );
}
