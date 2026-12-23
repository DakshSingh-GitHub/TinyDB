"use client";

import React, { useEffect, useRef, useState } from "react";
import Link from "next/link";
import { useRouter } from "next/navigation";
import {
  ChevronDown,
  Database,
  LogIn,
  LogOut,
  Settings,
  User,
  Users,
} from "lucide-react";
import { saveSession, type ClientSessionState } from "@/lib/client-api";
import { signOutFirebaseClient } from "@/lib/firebase-client";

interface UserMenuProps {
  session: ClientSessionState | null;
  onLogout?: () => void | Promise<void>;
  loginHref?: string;
}

export function getDisplayUsername(session: ClientSessionState): string {
  const fullName = session.googleUser?.name?.trim();
  if (fullName) {
    return fullName.split(/\s+/)[0] || fullName;
  }
  const email = session.googleUser?.email?.trim();
  if (email) {
    return email.split("@")[0] || email;
  }
  return session.dbUser || session.user || "tdb";
}

export function UserMenu({ session, onLogout, loginHref = "/dashboard" }: UserMenuProps) {
  const router = useRouter();
  const [open, setOpen] = useState(false);
  const [loggingOut, setLoggingOut] = useState(false);
  const rootRef = useRef<HTMLDivElement>(null);

  useEffect(() => {
    const onDocDown = (e: MouseEvent) => {
      if (rootRef.current && !rootRef.current.contains(e.target as Node)) {
        setOpen(false);
      }
    };
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === "Escape") setOpen(false);
    };
    document.addEventListener("mousedown", onDocDown);
    document.addEventListener("keydown", onKeyDown);
    return () => {
      document.removeEventListener("mousedown", onDocDown);
      document.removeEventListener("keydown", onKeyDown);
    };
  }, []);

  if (!session) {
    return (
      <Link
        href={loginHref}
        className="tdb-btn tdb-btn-primary inline-flex h-[28px] items-center gap-1.5 px-3 text-[12px] font-medium no-underline"
      >
        <LogIn className="h-3.5 w-3.5" />
        <span>Login</span>
      </Link>
    );
  }

  const displayName = getDisplayUsername(session);

  const handleLogoutClick = async () => {
    setOpen(false);
    setLoggingOut(true);
    try {
      if (onLogout) {
        await onLogout();
      } else {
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
          // Ignore network errors during logout.
        }
        await signOutFirebaseClient();
        saveSession(null);
        router.push("/dashboard");
      }
    } finally {
      setLoggingOut(false);
    }
  };

  return (
    <div ref={rootRef} className="relative">
      <button
        type="button"
        onClick={() => setOpen((v) => !v)}
        aria-expanded={open}
        aria-haspopup="menu"
        className="inline-flex h-[28px] cursor-pointer items-center gap-1.5 rounded-[6px] px-2.5 text-[12px] font-medium transition-colors hover:bg-[var(--bg-hover)]"
        style={{
          backgroundColor: "var(--bg-surface)",
          border: "1px solid var(--border)",
          color: "var(--text-primary)",
        }}
      >
        <User className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--accent)" }} />
        <span className="max-w-[140px] truncate">Hello, {displayName}</span>
        <ChevronDown
          className={`h-3.5 w-3.5 shrink-0 transition-transform duration-150 ${open ? "rotate-180" : ""}`}
          style={{ color: "var(--text-muted)" }}
        />
      </button>

      {open && (
        <div
          role="menu"
          className="absolute right-0 top-[34px] z-50 w-[230px] overflow-hidden rounded-[8px] py-1 shadow-lg"
          style={{
            backgroundColor: "var(--bg-surface)",
            border: "1px solid var(--border)",
            color: "var(--text-primary)",
          }}
        >
          {/* Account summary */}
          <div
            className="px-3 py-2"
            style={{
              borderBottom: "1px solid var(--border)",
              backgroundColor: "var(--bg-subtle)",
            }}
          >
            <div className="truncate text-[12px] font-semibold">
              {session.googleUser?.name || session.user}
            </div>
            <div className="truncate font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
              {session.googleUser?.email || `${session.user}@${session.host}:${session.port}`}
            </div>
            <div className="mt-1 inline-flex items-center gap-1 font-mono text-[10px] uppercase" style={{ color: "var(--text-secondary)" }}>
              <span>{session.dbUser ? `${session.dbUser} (${session.dbRole})` : `${session.user} · ${session.role}`}</span>
            </div>
          </div>

          {/* Navigation routes */}
          <div className="py-1">
            <Link
              href="/settings/users"
              role="menuitem"
              onClick={() => setOpen(false)}
              className="flex items-center gap-2.5 px-3 py-1.5 text-[12px] no-underline transition-colors hover:bg-[var(--bg-hover)]"
              style={{ color: "var(--text-primary)" }}
            >
              <Users className="h-3.5 w-3.5" style={{ color: "var(--text-secondary)" }} />
              <span>Manage User</span>
            </Link>

            <Link
              href="/settings/databases"
              role="menuitem"
              onClick={() => setOpen(false)}
              className="flex items-center gap-2.5 px-3 py-1.5 text-[12px] no-underline transition-colors hover:bg-[var(--bg-hover)]"
              style={{ color: "var(--text-primary)" }}
            >
              <Database className="h-3.5 w-3.5" style={{ color: "var(--text-secondary)" }} />
              <span>Manage Databases</span>
            </Link>

            <Link
              href="/settings/general"
              role="menuitem"
              onClick={() => setOpen(false)}
              className="flex items-center gap-2.5 px-3 py-1.5 text-[12px] no-underline transition-colors hover:bg-[var(--bg-hover)]"
              style={{ color: "var(--text-primary)" }}
            >
              <Settings className="h-3.5 w-3.5" style={{ color: "var(--text-secondary)" }} />
              <span>General Settings</span>
            </Link>
          </div>

          <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />

          <button
            type="button"
            role="menuitem"
            disabled={loggingOut}
            onClick={() => void handleLogoutClick()}
            className="flex w-full cursor-pointer items-center gap-2.5 px-3 py-1.5 text-left text-[12px] transition-colors hover:bg-[var(--bg-hover)]"
            style={{ color: "var(--status-err-text)" }}
          >
            <LogOut className="h-3.5 w-3.5" />
            <span>{loggingOut ? "Logging out..." : "Logout"}</span>
          </button>
        </div>
      )}
    </div>
  );
}
