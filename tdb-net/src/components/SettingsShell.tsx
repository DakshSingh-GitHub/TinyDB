"use client";

import React, { useEffect, useState } from "react";
import Link from "next/link";
import { usePathname, useRouter } from "next/navigation";
import { ArrowLeft, Database, Settings, Users } from "lucide-react";
import { TinyDBLogo } from "./TinyDBLogo";
import { UserMenu } from "./UserMenu";
import {
  buildApiHeaders,
  buildDbWorkbenchRoute,
  loadSavedSession,
  loadSavedTarget,
  parseTargetString,
  saveSession,
  type ClientSessionState,
  type GoogleAccountInfo,
} from "@/lib/client-api";
import { signOutFirebaseClient } from "@/lib/firebase-client";

interface SettingsShellProps {
  title: string;
  description: string;
  children: (ctx: {
    session: ClientSessionState;
    onSessionChange: (next: ClientSessionState) => void;
  }) => React.ReactNode;
}

const NAV_ITEMS = [
  { href: "/settings/users", label: "Manage User", icon: Users },
  { href: "/settings/databases", label: "Manage Databases", icon: Database },
  { href: "/settings/general", label: "General Settings", icon: Settings },
];

export function SettingsShell({ title, description, children }: SettingsShellProps) {
  const pathname = usePathname();
  const router = useRouter();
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
          body: JSON.stringify({ host: targetParsed.host, port: targetParsed.port }),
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
                activeDb: saved?.activeDb || "",
                isTemporary: saved?.isTemporary || false,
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
        } else {
          setSession(saved);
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

  const handleSessionChange = (next: ClientSessionState) => {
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
        // Ignore errors.
      }
    }
    await signOutFirebaseClient();
    saveSession(null);
    setSession(null);
    router.push("/dashboard");
  };

  return (
    <div
      className="flex h-full flex-col"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {/* Top Bar */}
      <header
        className="tdb-safe-top flex min-h-10 shrink-0 items-center justify-between gap-2 px-3 py-1 sm:px-4"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex min-w-0 items-center gap-2.5">
          <Link href="/dashboard" className="flex items-center gap-2 no-underline" style={{ color: "var(--text-primary)" }}>
            <TinyDBLogo size={18} />
            <span className="text-[12.5px] font-semibold tracking-tight">Tdb Net</span>
          </Link>
          <span style={{ color: "var(--border)" }}>/</span>
          <Link
            href={session?.activeDb ? buildDbWorkbenchRoute(session, session.activeDb) : "/dashboard"}
            className="tdb-btn inline-flex h-[26px] items-center gap-1 px-2 text-[11.5px] no-underline"
          >
            <ArrowLeft className="h-3 w-3" />
            <span>{session?.activeDb ? "Back to Workbench" : "Back to Dashboard"}</span>
          </Link>
        </div>

        <UserMenu session={session} onLogout={handleLogout} />
      </header>

      {/* Main Content */}
      <main className="tdb-safe-bottom min-h-0 flex-1 overflow-y-auto px-3 py-5 sm:px-6">
        <div className="mx-auto grid max-w-[980px] grid-cols-1 gap-5 md:grid-cols-[210px_1fr]">
          {/* Sidebar Navigation */}
          <aside className="space-y-1">
            <div
              className="px-2.5 pb-1 font-mono text-[10.5px] font-semibold uppercase tracking-wider"
              style={{ color: "var(--text-muted)" }}
            >
              Workspace
            </div>
            <nav className="flex flex-row gap-1 overflow-x-auto md:flex-col">
              {NAV_ITEMS.map((item) => {
                const Icon = item.icon;
                const active = pathname === item.href;
                return (
                  <Link
                    key={item.href}
                    href={item.href}
                    className="flex shrink-0 items-center gap-2 rounded-[6px] px-2.5 py-2 text-[12.5px] font-medium no-underline transition-colors"
                    style={{
                      backgroundColor: active ? "var(--bg-surface)" : "transparent",
                      border: active ? "1px solid var(--border)" : "1px solid transparent",
                      color: active ? "var(--text-primary)" : "var(--text-secondary)",
                    }}
                  >
                    <Icon
                      className="h-4 w-4 shrink-0"
                      style={{ color: active ? "var(--accent)" : "var(--text-muted)" }}
                    />
                    <span>{item.label}</span>
                  </Link>
                );
              })}
            </nav>
          </aside>

          {/* Active Page */}
          <section className="min-w-0 space-y-4">
            <div>
              <h1 className="m-0 text-[18px] font-semibold tracking-tight">{title}</h1>
              <p className="mt-1 mb-0 text-[12.5px]" style={{ color: "var(--text-secondary)" }}>
                {description}
              </p>
            </div>

            {!hydrated ? (
              <div
                className="tdb-panel p-6 text-center font-mono text-[12px]"
                style={{ color: "var(--text-secondary)" }}
              >
                Loading workspace session...
              </div>
            ) : !session ? (
              <div className="tdb-panel space-y-3 p-6 text-center">
                <div className="text-[13.5px] font-semibold">Sign in required</div>
                <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                  Please log in to manage your TinyDB users, databases, and preferences.
                </p>
                <div className="pt-1">
                  <Link
                    href="/dashboard"
                    className="tdb-btn tdb-btn-primary inline-flex h-[30px] items-center px-4 text-[12px] no-underline"
                  >
                    Go to Login
                  </Link>
                </div>
              </div>
            ) : (
              children({ session, onSessionChange: handleSessionChange })
            )}
          </section>
        </div>
      </main>
    </div>
  );
}
