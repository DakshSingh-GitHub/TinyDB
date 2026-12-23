"use client";

import React, { useCallback, useEffect, useState } from "react";
import Link from "next/link";
import { RefreshCw, Terminal, AlertCircle, CheckCircle2 } from "lucide-react";
import { ThemeToggleButton } from "./ThemeProvider";
import { TinyDBLogo } from "./TinyDBLogo";
import {
  buildApiHeaders,
  getOrCreateDeviceId,
  loadDeviceAuthBackup,
  loadSavedTarget,
  parseTargetString,
  saveDeviceAuthBackup,
  saveTarget,
  type ClientSessionState,
  type GoogleAccountInfo,
} from "@/lib/client-api";
import { signInWithGooglePopup } from "@/lib/firebase-client";

interface LoginScreenProps {
  onAuthenticated: (session: ClientSessionState) => void;
}

type PingState =
  | { status: "checking" }
  | { status: "connected"; elapsedMs: number }
  | { status: "offline"; message: string };

type AuthModeState = {
  checking: boolean;
  hosted: boolean;
  initialized: boolean;
};

export function LoginScreen({ onAuthenticated }: LoginScreenProps) {
  const [target, setTarget] = useState("127.0.0.1:9090");
  const [username, setUsername] = useState("tdb");
  const [password, setPassword] = useState("");
  const [confirmPassword, setConfirmPassword] = useState("");
  const [ping, setPing] = useState<PingState>({ status: "checking" });
  const [authMode, setAuthMode] = useState<AuthModeState>({
    checking: true,
    hosted: false,
    initialized: false,
  });
  const [submitting, setSubmitting] = useState(false);
  const [googleSubmitting, setGoogleSubmitting] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const checkAuthStatus = useCallback(async (targetStr: string) => {
    const parsed = parseTargetString(targetStr);
    if (!parsed) return;
    setAuthMode((prev) => ({ ...prev, checking: true }));
    try {
      const deviceId = getOrCreateDeviceId();
      const authBackup = loadDeviceAuthBackup();
      const res = await fetch("/api/auth/status", {
        method: "POST",
        headers: buildApiHeaders({ host: parsed.host, port: parsed.port }),
        body: JSON.stringify({
          host: parsed.host,
          port: parsed.port,
          deviceId,
          authBackup,
        }),
        cache: "no-store",
      });
      const data = (await res.json()) as {
        ok?: boolean;
        hosted?: boolean;
        initialized?: boolean;
      };
      if (data.ok) {
        const initialized = Boolean(data.initialized);
        setAuthMode({
          checking: false,
          hosted: Boolean(data.hosted),
          initialized,
        });
        if (!initialized) {
          setUsername("tdb");
        }
      } else {
        setAuthMode({ checking: false, hosted: false, initialized: true });
      }
    } catch {
      setAuthMode({ checking: false, hosted: false, initialized: true });
    }
  }, []);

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
    void checkAuthStatus(saved);
  }, [runPing, checkAuthStatus]);

  const isFirstTimeSetup = !authMode.checking && !authMode.hosted && !authMode.initialized;

  const handleGoogleSignIn = async () => {
    setError(null);
    const parsed = parseTargetString(target);
    if (!parsed) {
      setError("Server Target must be in host:port format (e.g. 127.0.0.1:9090).");
      return;
    }

    saveTarget(target);
    setGoogleSubmitting(true);
    try {
      const popupResult = await signInWithGooglePopup();
      const res = await fetch("/api/auth/google", {
        method: "POST",
        headers: buildApiHeaders({ host: parsed.host, port: parsed.port }),
        body: JSON.stringify({
          idToken: popupResult.idToken,
          host: parsed.host,
          port: parsed.port,
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        hosted?: boolean;
        sessionId?: string;
        user?: string;
        role?: string;
        host?: string;
        port?: number;
        googleUser?: GoogleAccountInfo;
        error?: string;
      };
      if (!data.ok || !data.sessionId) {
        setError(data.error || "Google authentication failed.");
        return;
      }

      onAuthenticated({
        sessionId: data.sessionId,
        user: data.user || "tdb",
        role: data.role || "parent_superuser",
        host: data.host || parsed.host,
        port: data.port || parsed.port,
        activeDb: "",
        isTemporary: false,
        hosted: true,
        authProvider: "google",
        googleUser: data.googleUser ?? {
          uid: popupResult.uid,
          email: popupResult.email ?? undefined,
          name: popupResult.displayName ?? undefined,
          picture: popupResult.photoURL ?? undefined,
        },
      });
    } catch (err) {
      const msg = err instanceof Error ? err.message : "Google sign-in failed.";
      if (msg.includes("auth/popup-closed-by-user")) {
        setError("Google sign-in popup was closed before completing.");
      } else if (msg.includes("auth/unauthorized-domain")) {
        setError(
          "This domain is not yet authorized in Firebase Authentication (add tinydb-net.web.app under Authentication → Settings → Authorized domains)."
        );
      } else {
        setError(msg);
      }
    } finally {
      setGoogleSubmitting(false);
    }
  };

  const handleSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setError(null);

    const parsed = parseTargetString(target);
    if (!parsed) {
      setError("Server Target must be in host:port format (e.g. 127.0.0.1:9090).");
      return;
    }
    const effectiveUser = isFirstTimeSetup ? "tdb" : username.trim();
    if (!effectiveUser || !password) {
      setError("Username and password are required.");
      return;
    }
    if (isFirstTimeSetup) {
      if (password.length < 4) {
        setError("Please choose a password of at least 4 characters.");
        return;
      }
      if (password !== confirmPassword) {
        setError("Passwords do not match.");
        return;
      }
    }

    saveTarget(target);
    setSubmitting(true);
    try {
      const deviceId = getOrCreateDeviceId();
      const authBackup = loadDeviceAuthBackup();
      const res = await fetch("/api/auth/login", {
        method: "POST",
        headers: buildApiHeaders({ host: parsed.host, port: parsed.port }),
        body: JSON.stringify({
          username: effectiveUser,
          password,
          host: parsed.host,
          port: parsed.port,
          mode: isFirstTimeSetup ? "setup" : "login",
          deviceId,
          authBackup,
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        hosted?: boolean;
        sessionId?: string;
        user?: string;
        role?: string;
        host?: string;
        port?: number;
        authSnapshot?: string;
        error?: string;
      };

      if (!data.ok || !data.sessionId) {
        setError(data.error || "Authentication failed.");
        return;
      }

      if (data.authSnapshot) {
        saveDeviceAuthBackup(data.authSnapshot);
      }

      onAuthenticated({
        sessionId: data.sessionId,
        user: data.user || effectiveUser,
        role: data.role || "parent_superuser",
        host: data.host || parsed.host,
        port: data.port || parsed.port,
        activeDb: "",
        isTemporary: false,
        hosted: Boolean(data.hosted),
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
            <span className="text-[12px] font-semibold">
              {authMode.hosted
                ? "Sign in to Tdb Net"
                : isFirstTimeSetup
                  ? "Create Master Password"
                  : "Connect to TinyDB Server"}
            </span>
            <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
              {authMode.hosted
                ? "Cloud Workspace"
                : isFirstTimeSetup
                  ? "First-Time Setup"
                  : "TCP Binary Wire v1"}
            </span>
          </div>

          <form onSubmit={handleSubmit} className="space-y-3 p-4">
            {isFirstTimeSetup && (
              <div
                className="rounded-[6px] p-2.5 text-[12px]"
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  border: "1px solid var(--border)",
                  color: "var(--text-secondary)",
                }}
              >
                <div className="font-semibold" style={{ color: "var(--text-primary)" }}>
                  Welcome to Tdb Net — Set your password
                </div>
                <p className="mt-0.5 mb-0 text-[11.5px]">
                  {authMode.hosted
                    ? "Create a private master password for this device. Your credentials are isolated to this browser and never shared with other visitors."
                    : "No master.auth was found on this server yet. Create a password for master user tdb to initialize it."}
                </p>
              </div>
            )}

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
                    void checkAuthStatus(target);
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
                    void checkAuthStatus(target);
                  }}
                  className="tdb-btn h-[28px]"
                  title="Send PING frame to verify TCP connectivity"
                >
                  <RefreshCw className="h-3.5 w-3.5" />
                  Ping
                </button>
              </div>
              <p className="mt-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                Keep <code>127.0.0.1:9090</code> for the built-in web server (or local{" "}
                <code>tinydb-server</code>), or enter an external TCP tunnel address.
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
                    Open Server &amp; Port 9090 Setup Guide (/install)
                  </Link>
                </div>
              </div>
            )}

            {/* Hosted Mode: 1-Step Google Sign-In */}
            {authMode.hosted ? (
              <div className="space-y-3 pt-1">
                <div
                  className="rounded-[6px] p-3 text-[12px]"
                  style={{
                    backgroundColor: "var(--bg-subtle)",
                    border: "1px solid var(--border)",
                    color: "var(--text-secondary)",
                  }}
                >
                  <div className="font-semibold" style={{ color: "var(--text-primary)" }}>
                    Access your TinyDB databases from anywhere
                  </div>
                  <p className="mt-1 mb-0 text-[11.5px] leading-relaxed">
                    Sign in with Google to sign directly into your private{" "}
                    <code className="font-mono">tdb</code> workspace. Your{" "}
                    <code className="font-mono">master.auth</code> and{" "}
                    <code className="font-mono">.db</code> files stay synced across all your devices.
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

                <button
                  type="button"
                  disabled={googleSubmitting || authMode.checking}
                  onClick={() => void handleGoogleSignIn()}
                  className="tdb-btn tdb-btn-primary flex h-[36px] w-full items-center justify-center gap-2 text-[13px] font-medium"
                >
                  <svg className="h-4 w-4 shrink-0" viewBox="0 0 24 24" aria-hidden="true">
                    <path
                      fill="currentColor"
                      d="M21.35 11.1h-9.18v2.92h5.27c-.23 1.5-1.74 4.4-5.27 4.4-3.17 0-5.76-2.62-5.76-5.85s2.59-5.85 5.76-5.85c1.81 0 3.02.77 3.71 1.43l2.53-2.44C16.79 4.2 14.69 3.3 12.17 3.3 7.21 3.3 3.2 7.31 3.2 12.27s4.01 8.97 8.97 8.97c5.18 0 8.61-3.64 8.61-8.77 0-.59-.06-1.04-.14-1.37z"
                    />
                  </svg>
                  {googleSubmitting ? "Signing in with Google..." : "Continue with Google"}
                </button>

                <div
                  className="flex items-center justify-between pt-2"
                  style={{ borderTop: "1px solid var(--border)" }}
                >
                  <Link
                    href="/install"
                    className="text-[12px] underline"
                    style={{ color: "var(--text-secondary)" }}
                  >
                    Installation &amp; Setup Guide
                  </Link>
                  <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
                    Firebase Auth + Cloud Sync
                  </span>
                </div>
              </div>
            ) : (
              <>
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
                    value={isFirstTimeSetup ? "tdb" : username}
                    onChange={(e) => setUsername(e.target.value)}
                    readOnly={isFirstTimeSetup}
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
                    {isFirstTimeSetup ? "New Master Password" : "Password"}
                  </label>
                  <input
                    id="tdb-password"
                    type="password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    placeholder={
                      isFirstTimeSetup
                        ? "Create a master password for tdb"
                        : "Enter password"
                    }
                    className="tdb-input w-full font-mono"
                    autoComplete={isFirstTimeSetup ? "new-password" : "current-password"}
                  />
                </div>

                {/* Confirm Password on First-Time Setup */}
                {isFirstTimeSetup && (
                  <div>
                    <label
                      htmlFor="tdb-password-confirm"
                      className="mb-1 block text-[12px] font-medium"
                      style={{ color: "var(--text-secondary)" }}
                    >
                      Confirm Password
                    </label>
                    <input
                      id="tdb-password-confirm"
                      type="password"
                      value={confirmPassword}
                      onChange={(e) => setConfirmPassword(e.target.value)}
                      placeholder="Re-enter your new master password"
                      className="tdb-input w-full font-mono"
                      autoComplete="new-password"
                    />
                  </div>
                )}

                {!isFirstTimeSetup && (
                  <p className="mt-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                    Authenticates against ~/.tinydb/master.auth on the target server.
                  </p>
                )}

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
                    Installation &amp; Setup Guide
                  </Link>
                  <button
                    type="submit"
                    disabled={submitting || authMode.checking}
                    className="tdb-btn tdb-btn-primary h-[28px] px-4"
                  >
                    {submitting
                      ? isFirstTimeSetup
                        ? "Creating..."
                        : "Connecting..."
                      : isFirstTimeSetup
                        ? "Create Password & Connect"
                        : "Connect"}
                  </button>
                </div>
              </>
            )}
          </form>
        </div>
      </main>
    </div>
  );
}
