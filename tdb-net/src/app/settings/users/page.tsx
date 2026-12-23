"use client";

import React, { useCallback, useEffect, useState } from "react";
import { RefreshCw, ShieldCheck, UserPlus, Users } from "lucide-react";
import { SettingsShell } from "@/components/SettingsShell";
import {
  buildApiHeaders,
  getOrCreateDeviceId,
  loadDeviceAuthBackup,
  saveDeviceAuthBackup,
  type ClientSessionState,
} from "@/lib/client-api";

interface ParentUserEntry {
  username: string;
  role: string;
}

function ManageUsersContent({
  session,
  onSessionChange,
}: {
  session: ClientSessionState;
  onSessionChange: (next: ClientSessionState) => void;
}) {
  const [users, setUsers] = useState<ParentUserEntry[]>([]);
  const [loading, setLoading] = useState(true);
  const [switchTarget, setSwitchTarget] = useState("");
  const [switchPassword, setSwitchPassword] = useState("");
  const [switching, setSwitching] = useState(false);
  const [switchError, setSwitchError] = useState<string | null>(null);
  const [statusMessage, setStatusMessage] = useState<string | null>(null);

  const [newUsername, setNewUsername] = useState("");
  const [newPassword, setNewPassword] = useState("");
  const [newRole, setNewRole] = useState<"admin" | "editor" | "viewer">("editor");
  const [creating, setCreating] = useState(false);
  const [createError, setCreateError] = useState<string | null>(null);

  const loadUsers = useCallback(async () => {
    setLoading(true);
    try {
      const res = await fetch("/api/users/list", {
        method: "POST",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        body: JSON.stringify({
          deviceId: getOrCreateDeviceId(),
          authBackup: loadDeviceAuthBackup(),
        }),
        cache: "no-store",
      });
      const data = (await res.json()) as { ok?: boolean; users?: ParentUserEntry[] };
      if (data.ok && Array.isArray(data.users)) {
        setUsers(data.users);
      } else {
        setUsers([{ username: session.user, role: session.role }]);
      }
    } catch {
      setUsers([{ username: session.user, role: session.role }]);
    } finally {
      setLoading(false);
    }
  }, [session.host, session.port, session.sessionId, session.user, session.role]);

  useEffect(() => {
    void loadUsers();
  }, [loadUsers]);

  const handleSwitchBackToOwner = async () => {
    setSwitchError(null);
    setStatusMessage(null);
    setSwitching(true);
    try {
      const res = await fetch("/api/auth/google", {
        method: "POST",
        headers: buildApiHeaders({ host: session.host, port: session.port }),
        body: JSON.stringify({
          switchToOwner: true,
          host: session.host,
          port: session.port,
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        sessionId?: string;
        user?: string;
        role?: string;
        error?: string;
      };
      if (!data.ok || !data.sessionId) {
        setSwitchError(data.error || "Failed to switch to workspace owner.");
        return;
      }
      onSessionChange({
        ...session,
        sessionId: data.sessionId,
        user: data.user || "tdb",
        role: data.role || "parent_superuser",
        dbUser: undefined,
        dbRole: undefined,
      });
      setSwitchTarget("");
      setSwitchPassword("");
      setStatusMessage("Switched active user back to workspace owner 'tdb'.");
    } catch (err) {
      setSwitchError(err instanceof Error ? err.message : "Failed to switch user.");
    } finally {
      setSwitching(false);
    }
  };

  const handleSwitchSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setSwitchError(null);
    setStatusMessage(null);
    if (!switchTarget.trim() || !switchPassword) {
      setSwitchError("Password is required.");
      return;
    }
    setSwitching(true);
    try {
      const res = await fetch("/api/auth/login", {
        method: "POST",
        headers: buildApiHeaders({ host: session.host, port: session.port }),
        body: JSON.stringify({
          username: switchTarget.trim(),
          password: switchPassword,
          host: session.host,
          port: session.port,
          mode: "login",
          deviceId: getOrCreateDeviceId(),
          authBackup: loadDeviceAuthBackup(),
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        sessionId?: string;
        user?: string;
        role?: string;
        authSnapshot?: string;
        error?: string;
      };
      if (!data.ok || !data.sessionId) {
        setSwitchError(data.error || "Invalid password.");
        return;
      }
      if (data.authSnapshot) {
        saveDeviceAuthBackup(data.authSnapshot);
      }
      onSessionChange({
        ...session,
        sessionId: data.sessionId,
        user: data.user || switchTarget.trim(),
        role: data.role || "editor",
        dbUser: undefined,
        dbRole: undefined,
      });
      setStatusMessage(`Switched active user to '${data.user || switchTarget.trim()}' (${data.role}).`);
      setSwitchTarget("");
      setSwitchPassword("");
    } catch (err) {
      setSwitchError(err instanceof Error ? err.message : "Failed to switch user.");
    } finally {
      setSwitching(false);
    }
  };

  const handleCreateUser = async (e: React.FormEvent) => {
    e.preventDefault();
    setCreateError(null);
    setStatusMessage(null);
    if (!newUsername.trim() || !newPassword) {
      setCreateError("Username and password are required.");
      return;
    }
    setCreating(true);
    try {
      const res = await fetch("/api/users/create", {
        method: "POST",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        body: JSON.stringify({
          username: newUsername.trim(),
          password: newPassword,
          role: newRole,
          deviceId: getOrCreateDeviceId(),
          authBackup: loadDeviceAuthBackup(),
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        message?: string;
        authSnapshot?: string;
        error?: string;
      };
      if (!data.ok) {
        setCreateError(data.error || "Failed to create user.");
        return;
      }
      if (data.authSnapshot) {
        saveDeviceAuthBackup(data.authSnapshot);
      }
      setStatusMessage(data.message || `Created user '${newUsername.trim()}' (${newRole}).`);
      setNewUsername("");
      setNewPassword("");
      await loadUsers();
    } catch (err) {
      setCreateError(err instanceof Error ? err.message : "Failed to create user.");
    } finally {
      setCreating(false);
    }
  };

  return (
    <div className="space-y-4">
      {/* Connected Identity Card */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <span className="inline-flex items-center gap-2">
            <ShieldCheck className="h-4 w-4" style={{ color: "var(--accent)" }} />
            Connected Account
          </span>
          <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
            {session.authProvider === "google" ? "Google Cloud Auth" : `${session.host}:${session.port}`}
          </span>
        </div>
        <div className="grid grid-cols-1 gap-3 p-4 text-[12px] sm:grid-cols-3">
          <div>
            <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
              Signed-in Identity
            </div>
            <div className="mt-0.5 font-semibold">
              {session.googleUser?.name || session.user}
            </div>
            {session.googleUser?.email && (
              <div className="font-mono text-[11px]" style={{ color: "var(--text-secondary)" }}>
                {session.googleUser.email}
              </div>
            )}
          </div>
          <div>
            <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
              Active TinyDB User
            </div>
            <div className="mt-0.5 font-mono font-semibold">{session.user}</div>
          </div>
          <div>
            <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
              Effective Role
            </div>
            <div className="mt-0.5 font-mono uppercase" style={{ color: "var(--accent)" }}>
              {session.role}
            </div>
          </div>
        </div>
      </div>

      {statusMessage && (
        <div
          className="rounded-[6px] px-3 py-2 text-[12px]"
          style={{
            backgroundColor: "var(--status-ok-bg)",
            border: "1px solid var(--status-ok-border)",
            color: "var(--status-ok-text)",
          }}
        >
          {statusMessage}
        </div>
      )}

      {/* Parent Users List & Switch */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <span className="inline-flex items-center gap-2">
            <Users className="h-4 w-4" style={{ color: "var(--accent)" }} />
            Parent Users (master.auth)
          </span>
          <button
            type="button"
            onClick={() => void loadUsers()}
            disabled={loading}
            className="tdb-btn h-[24px] px-2 text-[11px]"
          >
            <RefreshCw className={`h-3 w-3 ${loading ? "animate-spin" : ""}`} />
            Refresh
          </button>
        </div>

        <div className="space-y-3 p-4">
          <div className="text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
            Click any user below to switch your active workspace session.
          </div>

          <div className="space-y-1.5">
            {users.map((u) => {
              const isCurrent = u.username === session.user && !session.dbUser;
              const isSelected = switchTarget === u.username;
              return (
                <button
                  key={u.username}
                  type="button"
                  onClick={() => {
                    if (isCurrent) return;
                    if (session.authProvider === "google" && u.username === "tdb") {
                      void handleSwitchBackToOwner();
                      return;
                    }
                    setSwitchTarget(u.username);
                    setSwitchPassword("");
                    setSwitchError(null);
                  }}
                  className="flex w-full items-center justify-between gap-2 rounded-[6px] px-3 py-2 text-left transition-colors"
                  style={{
                    backgroundColor: isSelected ? "var(--bg-hover)" : "var(--bg-surface)",
                    border: `1px solid ${isSelected ? "var(--accent)" : "var(--border)"}`,
                    cursor: isCurrent ? "default" : "pointer",
                  }}
                >
                  <div className="flex items-center gap-2 font-mono text-[12.5px] font-semibold">
                    <span>{u.username}</span>
                    {isCurrent && (
                      <span
                        className="rounded-[4px] px-1.5 py-0.5 text-[10px]"
                        style={{
                          backgroundColor: "var(--status-ok-bg)",
                          color: "var(--status-ok-text)",
                          border: "1px solid var(--status-ok-border)",
                        }}
                      >
                        ACTIVE
                      </span>
                    )}
                  </div>
                  <span
                    className="rounded-[4px] px-2 py-0.5 font-mono text-[10.5px] uppercase"
                    style={{
                      backgroundColor: "var(--bg-subtle)",
                      border: "1px solid var(--border)",
                      color: "var(--text-secondary)",
                    }}
                  >
                    {u.role}
                  </span>
                </button>
              );
            })}
          </div>

          {switchTarget && (
            <form
              onSubmit={handleSwitchSubmit}
              className="space-y-2 rounded-[6px] p-3"
              style={{
                backgroundColor: "var(--bg-subtle)",
                border: "1px solid var(--border)",
              }}
            >
              <div className="text-[12px] font-medium">
                Enter password for <code className="font-mono">{switchTarget}</code>
              </div>
              <div className="flex gap-2">
                <input
                  type="password"
                  value={switchPassword}
                  onChange={(e) => setSwitchPassword(e.target.value)}
                  placeholder={`Password for ${switchTarget}`}
                  className="tdb-input flex-1 font-mono"
                  autoFocus
                />
                <button
                  type="submit"
                  disabled={switching || !switchPassword}
                  className="tdb-btn tdb-btn-primary h-[28px] px-3"
                >
                  {switching ? "Switching..." : "Switch"}
                </button>
              </div>
              {switchError && (
                <div className="text-[11.5px]" style={{ color: "var(--status-err-text)" }}>
                  {switchError}
                </div>
              )}
            </form>
          )}
        </div>
      </div>

      {/* Create Parent User */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center gap-2 px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <UserPlus className="h-4 w-4" style={{ color: "var(--accent)" }} />
          Create Parent User
        </div>
        <form onSubmit={handleCreateUser} className="space-y-3 p-4">
          <div className="grid grid-cols-1 gap-3 sm:grid-cols-3">
            <div>
              <label className="mb-1 block text-[11.5px] font-medium" style={{ color: "var(--text-secondary)" }}>
                Username
              </label>
              <input
                type="text"
                value={newUsername}
                onChange={(e) => setNewUsername(e.target.value)}
                placeholder="e.g. analyst"
                className="tdb-input w-full font-mono"
              />
            </div>
            <div>
              <label className="mb-1 block text-[11.5px] font-medium" style={{ color: "var(--text-secondary)" }}>
                Password
              </label>
              <input
                type="password"
                value={newPassword}
                onChange={(e) => setNewPassword(e.target.value)}
                placeholder="User password"
                className="tdb-input w-full font-mono"
              />
            </div>
            <div>
              <label className="mb-1 block text-[11.5px] font-medium" style={{ color: "var(--text-secondary)" }}>
                Role
              </label>
              <select
                value={newRole}
                onChange={(e) => setNewRole(e.target.value as "admin" | "editor" | "viewer")}
                className="tdb-input w-full font-mono"
              >
                <option value="admin">admin</option>
                <option value="editor">editor</option>
                <option value="viewer">viewer</option>
              </select>
            </div>
          </div>

          {createError && (
            <div className="text-[12px]" style={{ color: "var(--status-err-text)" }}>
              {createError}
            </div>
          )}

          <div className="flex justify-end">
            <button
              type="submit"
              disabled={creating || !newUsername.trim() || !newPassword}
              className="tdb-btn tdb-btn-primary h-[28px] px-4"
            >
              {creating ? "Creating..." : "Create User"}
            </button>
          </div>
        </form>
      </div>
    </div>
  );
}

export default function ManageUsersPage() {
  return (
    <SettingsShell
      title="Manage User"
      description="View your connected account, switch active TinyDB parent users, and add new users to your synced master.auth."
    >
      {({ session, onSessionChange }) => (
        <ManageUsersContent session={session} onSessionChange={onSessionChange} />
      )}
    </SettingsShell>
  );
}
