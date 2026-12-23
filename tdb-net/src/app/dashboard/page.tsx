"use client";

import React, { useEffect, useState } from "react";
import { LoginScreen } from "@/components/LoginScreen";
import { FolderDbPicker } from "@/components/FolderDbPicker";
import { Workbench } from "@/components/Workbench";
import { ThemeToggleButton } from "@/components/ThemeProvider";
import { TinyDBLogo } from "@/components/TinyDBLogo";
import {
  buildApiHeaders,
  loadSavedSession,
  loadSavedTarget,
  parseTargetString,
  saveSession,
  type ClientSessionState,
  type GoogleAccountInfo,
} from "@/lib/client-api";
import { signOutFirebaseClient } from "@/lib/firebase-client";
import { LogOut } from "lucide-react";

export default function DashboardPage() {
  const [hydrated, setHydrated] = useState(false);
  const [session, setSession] = useState<ClientSessionState | null>(null);

  useEffect(() => {
    let cancelled = false;
    const hydrate = async () => {
      const saved = loadSavedSession();
      const targetParsed = saved
        ? { host: saved.host, port: saved.port }
        : parseTargetString(loadSavedTarget()) || { host: "127.0.0.1", port: 9090 };

      try {
        const res = await fetch("/api/auth/status", {
          method: "POST",
          headers: buildApiHeaders({ host: targetParsed.host, port: targetParsed.port }),
          body: JSON.stringify({
            host: targetParsed.host,
            port: targetParsed.port,
          }),
          cache: "no-store",
        });
        const data = (await res.json()) as {
          ok?: boolean;
          hosted?: boolean;
          mode?: string;
          authenticated?: boolean;
          initialized?: boolean;
          googleUser?: GoogleAccountInfo;
        };
        if (cancelled) return;

        if (data.ok && data.hosted && data.mode === "google") {
          if (!data.authenticated || !data.googleUser) {
            // Hosted Google session cookie missing or expired: prompt for Google Sign-In.
            saveSession(null);
            setSession(null);
          } else if (saved && saved.googleUser?.uid === data.googleUser.uid) {
            const upgraded: ClientSessionState = {
              ...saved,
              hosted: true,
              authProvider: "google",
              googleUser: data.googleUser,
            };
            saveSession(upgraded);
            setSession(upgraded);
          } else {
            // Valid Google __session cookie exists (e.g., new tab or another browser window):
            // auto-restore the owner 'tdb' workspace session.
            const restoreRes = await fetch("/api/auth/google", {
              method: "POST",
              headers: buildApiHeaders({ host: targetParsed.host, port: targetParsed.port }),
              body: JSON.stringify({
                switchToOwner: true,
                host: targetParsed.host,
                port: targetParsed.port,
              }),
            });
            const restoreData = (await restoreRes.json()) as {
              ok?: boolean;
              sessionId?: string;
              user?: string;
              role?: string;
              host?: string;
              port?: number;
              googleUser?: GoogleAccountInfo;
            };
            if (!cancelled && restoreData.ok && restoreData.sessionId) {
              const restored: ClientSessionState = {
                sessionId: restoreData.sessionId,
                user: restoreData.user || "tdb",
                role: restoreData.role || "parent_superuser",
                host: restoreData.host || targetParsed.host,
                port: restoreData.port || targetParsed.port,
                activeDb: "",
                isTemporary: false,
                hosted: true,
                authProvider: "google",
                googleUser: restoreData.googleUser ?? data.googleUser,
              };
              saveSession(restored);
              setSession(restored);
            } else if (!cancelled) {
              saveSession(null);
              setSession(null);
            }
          }
        } else if (!saved) {
          setSession(null);
        } else if (data.ok && !data.initialized) {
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
    await signOutFirebaseClient();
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
              {session.googleUser?.email
                ? `${session.user} (${session.googleUser.email})`
                : `${session.user}@${session.host}:${session.port}`}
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
