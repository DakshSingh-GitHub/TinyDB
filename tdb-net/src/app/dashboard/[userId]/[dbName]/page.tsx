"use client";

import React, { useEffect, useState } from "react";
import Link from "next/link";
import { useParams, useRouter } from "next/navigation";
import { Workbench } from "@/components/Workbench";
import { TinyDBLogo } from "@/components/TinyDBLogo";
import {
  buildApiHeaders,
  buildDbWorkbenchRoute,
  dbSlugFromPath,
  loadSavedSession,
  loadSavedTarget,
  parseTargetString,
  saveSession,
  type ClientSessionState,
  type GoogleAccountInfo,
} from "@/lib/client-api";
import { signOutFirebaseClient } from "@/lib/firebase-client";

export default function DatabaseWorkbenchPage() {
  const params = useParams<{ userId: string; dbName: string }>();
  const router = useRouter();
  const routeDbName = decodeURIComponent(params?.dbName || "");

  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const [session, setSession] = useState<ClientSessionState | null>(null);

  useEffect(() => {
    let cancelled = false;

    const init = async () => {
      setLoading(true);
      setError(null);

      const saved = loadSavedSession();
      const targetParsed = saved
        ? { host: saved.host, port: saved.port }
        : parseTargetString(loadSavedTarget()) || { host: "127.0.0.1", port: 9090 };

      try {
        // 1. Validate / hydrate auth session
        const statusRes = await fetch("/api/auth/status", {
          method: "POST",
          headers: buildApiHeaders({ host: targetParsed.host, port: targetParsed.port }),
          body: JSON.stringify({ host: targetParsed.host, port: targetParsed.port }),
          cache: "no-store",
        });
        const statusData = (await statusRes.json()) as {
          ok?: boolean;
          hosted?: boolean;
          mode?: string;
          authenticated?: boolean;
          initialized?: boolean;
          googleUser?: GoogleAccountInfo;
        };
        if (cancelled) return;

        let activeSession: ClientSessionState | null = null;

        if (statusData.ok && statusData.hosted && statusData.mode === "google") {
          if (!statusData.authenticated || !statusData.googleUser) {
            saveSession(null);
            router.replace("/dashboard");
            return;
          }
          if (saved && saved.googleUser?.uid === statusData.googleUser.uid && saved.sessionId) {
            activeSession = {
              ...saved,
              hosted: true,
              authProvider: "google",
              googleUser: statusData.googleUser,
            };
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
            if (!restoreData.ok || !restoreData.sessionId) {
              saveSession(null);
              router.replace("/dashboard");
              return;
            }
            activeSession = {
              sessionId: restoreData.sessionId,
              user: restoreData.user || "tdb",
              role: restoreData.role || "parent_superuser",
              host: restoreData.host || targetParsed.host,
              port: restoreData.port || targetParsed.port,
              activeDb: "",
              isTemporary: false,
              hosted: true,
              authProvider: "google",
              googleUser: restoreData.googleUser ?? statusData.googleUser,
            };
          }
        } else {
          if (!saved || (statusData.ok && !statusData.initialized)) {
            saveSession(null);
            router.replace("/dashboard");
            return;
          }
          activeSession = saved;
        }

        if (cancelled || !activeSession) return;

        // 2. Ensure the database from the URL route is open on the backend session
        const requestedFileName = routeDbName.toLowerCase().endsWith(".db")
          ? routeDbName
          : `${routeDbName}.db`;
        const currentSlug = activeSession.activeDb
          ? dbSlugFromPath(activeSession.activeDb)
          : "";
        const targetDbPath =
          currentSlug === routeDbName && activeSession.activeDb
            ? activeSession.activeDb
            : requestedFileName;

        const openRes = await fetch("/api/db/open", {
          method: "POST",
          headers: buildApiHeaders(activeSession),
          body: JSON.stringify({ dbPath: targetDbPath, createIfMissing: false }),
        });
        const openData = (await openRes.json()) as {
          ok?: boolean;
          activePath?: string;
          isTemporary?: boolean;
          error?: string;
        };
        if (cancelled) return;

        if (!openData.ok || !openData.activePath) {
          setError(
            openData.error || `Database '${requestedFileName}' could not be opened.`
          );
          setLoading(false);
          return;
        }

        const readySession: ClientSessionState = {
          ...activeSession,
          activeDb: openData.activePath,
          isTemporary: Boolean(openData.isTemporary),
        };
        saveSession(readySession);
        setSession(readySession);
      } catch (err) {
        if (!cancelled) {
          setError(err instanceof Error ? err.message : "Failed to load database.");
        }
      } finally {
        if (!cancelled) setLoading(false);
      }
    };

    void init();
    return () => {
      cancelled = true;
    };
  }, [routeDbName, router]);

  const handleSessionUpdate = (next: ClientSessionState) => {
    setSession(next);
    saveSession(next);

    if (!next.activeDb) {
      router.push("/dashboard");
      return;
    }

    const nextSlug = dbSlugFromPath(next.activeDb);
    if (nextSlug && nextSlug !== routeDbName) {
      router.replace(buildDbWorkbenchRoute(next, next.activeDb));
    }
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
        // Ignore network errors.
      }
    }
    await signOutFirebaseClient();
    saveSession(null);
    setSession(null);
    router.replace("/dashboard");
  };

  if (loading) {
    return (
      <div
        className="flex h-full flex-col items-center justify-center gap-3 font-mono text-[12px]"
        style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-secondary)" }}
      >
        <TinyDBLogo size={32} className="rounded-[8px]" />
        <span>Opening {routeDbName}.db...</span>
      </div>
    );
  }

  if (error || !session) {
    return (
      <div
        className="flex h-full flex-col items-center justify-center p-4"
        style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
      >
        <div className="tdb-panel w-full max-w-[440px] space-y-3 p-5 text-center">
          <div className="text-[14px] font-semibold">Unable to open database</div>
          <p className="m-0 font-mono text-[12px]" style={{ color: "var(--status-err-text)" }}>
            {error || `Database '${routeDbName}.db' not found.`}
          </p>
          <div className="pt-2">
            <Link
              href="/dashboard"
              className="tdb-btn tdb-btn-primary inline-flex h-[30px] items-center px-4 text-[12px] no-underline"
            >
              Back to Dashboard
            </Link>
          </div>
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
