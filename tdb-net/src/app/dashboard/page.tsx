"use client";

import React, { useEffect, useState } from "react";
import { LoginScreen } from "@/components/LoginScreen";
import { FolderDbPicker } from "@/components/FolderDbPicker";
import { Workbench } from "@/components/Workbench";
import { ThemeToggleButton } from "@/components/ThemeProvider";
import { TinyDBLogo } from "@/components/TinyDBLogo";
import {
  buildApiHeaders,
  getOrCreateDeviceId,
  loadDeviceAuthBackup,
  loadSavedSession,
  saveSession,
  type ClientSessionState,
} from "@/lib/client-api";
import { LogOut } from "lucide-react";

export default function DashboardPage() {
  const [hydrated, setHydrated] = useState(false);
  const [session, setSession] = useState<ClientSessionState | null>(null);

  useEffect(() => {
    let cancelled = false;
    const hydrate = async () => {
      const saved = loadSavedSession();
      if (!saved) {
        if (!cancelled) setHydrated(true);
        return;
      }

      try {
        const res = await fetch("/api/auth/status", {
          method: "POST",
          headers: buildApiHeaders({ host: saved.host, port: saved.port }),
          body: JSON.stringify({
            host: saved.host,
            port: saved.port,
            deviceId: getOrCreateDeviceId(),
            authBackup: loadDeviceAuthBackup(),
          }),
          cache: "no-store",
        });
        const data = (await res.json()) as {
          ok?: boolean;
          hosted?: boolean;
          initialized?: boolean;
        };
        if (cancelled) return;

        if (data.ok && !data.initialized) {
          // Stale cached session from before per-device master.auth was initialized:
          // clear it so the user is cleanly prompted to create their master password.
          saveSession(null);
          setSession(null);
        } else {
          const upgraded: ClientSessionState =
            data.ok && typeof data.hosted === "boolean"
              ? { ...saved, hosted: data.hosted }
              : saved;
          saveSession(upgraded);
          setSession(upgraded);
        }
      } catch {
        if (!cancelled) setSession(saved);
      } finally {
        if (!cancelled) setHydrated(true);
      }
    };

    void hydrate();
    return () => {
      cancelled = true;
    };
  }, []);

  const handleAuthenticated = (next: ClientSessionState) => {
    setSession(next);
    saveSession(next);
  };

  const handleSessionUpdate = (next: ClientSessionState) => {
    setSession(next);
    saveSession(next);
  };

  const handleLogout = async () => {
    if (session) {
      try {
        await fetch("/api/auth/logout", {
          method: "POST",
          headers: {
            "x-tinydb-session": session.sessionId,
            "x-tinydb-host": session.host,
            "x-tinydb-port": String(session.port),
          },
        });
      } catch {
        // Ignore network errors on logout.
      }
    }
    setSession(null);
    saveSession(null);
  };

  if (!hydrated) {
    return (
      <div
        className="flex h-full flex-col items-center justify-center gap-3 font-mono text-[12px]"
        style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-secondary)" }}
      >
        <TinyDBLogo size={32} className="rounded-[8px]" />
        <span>Initializing Tdb Net...</span>
      </div>
    );
  }

  if (!session) {
    return <LoginScreen onAuthenticated={handleAuthenticated} />;
  }

  if (!session.activeDb) {
    return (
      <div className="flex h-full flex-col" style={{ backgroundColor: "var(--bg-frame)" }}>
        <header
          className="flex h-9 shrink-0 items-center justify-between px-3"
          style={{
            backgroundColor: "var(--bg-menubar)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <div className="flex items-center gap-2">
            <TinyDBLogo size={18} />
            <span className="text-[12.5px] font-semibold">Tdb Net</span>
            <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
              {session.user}@{session.host}:{session.port}
            </span>
          </div>
          <div className="flex items-center gap-2">
            <ThemeToggleButton />
            <button type="button" onClick={() => void handleLogout()} className="tdb-btn">
              <LogOut className="h-3.5 w-3.5" />
              Logout
            </button>
          </div>
        </header>
        <div className="min-h-0 flex-1 overflow-auto">
          <FolderDbPicker
            session={session}
            onOpened={(activePath, isTemporary) => {
              handleSessionUpdate({ ...session, activeDb: activePath, isTemporary });
            }}
          />
        </div>
      </div>
    );
  }

  return (
    <Workbench
      session={session}
      onSessionChange={handleSessionUpdate}
      onLogout={() => void handleLogout()}
    />
  );
}
