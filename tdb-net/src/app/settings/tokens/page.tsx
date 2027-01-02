"use client";

import React, { useCallback, useEffect, useState } from "react";
import { Check, Copy, KeyRound, Plus, RefreshCw, ShieldAlert, Trash2 } from "lucide-react";
import { SettingsShell } from "@/components/SettingsShell";
import {
  buildApiHeaders,
  type ClientSessionState,
} from "@/lib/client-api";
import type { DbFileEntry } from "@/lib/types";

type PatRole = "admin" | "editor" | "viewer";

interface PublicPatRecord {
  id: string;
  uid: string;
  name: string;
  tokenPrefix: string;
  dbScope: string;
  role: PatRole;
  allowedTables: string[];
  createdAt: string;
  expiresAt: string | null;
  lastUsedAt: string | null;
  revoked: boolean;
}

function formatDateShort(iso: string | null): string {
  if (!iso) return "Never";
  const d = new Date(iso);
  if (!Number.isFinite(d.getTime())) return iso;
  return d.toLocaleDateString(undefined, { year: "numeric", month: "short", day: "numeric" });
}

function ApiTokensContent({ session }: { session: ClientSessionState }) {
  const [tokens, setTokens] = useState<PublicPatRecord[]>([]);
  const [databases, setDatabases] = useState<DbFileEntry[]>([]);
  const [loading, setLoading] = useState(true);
  const [creating, setCreating] = useState(false);
  const [revokingId, setRevokingId] = useState<string | null>(null);
  const [error, setError] = useState<string | null>(null);

  const [name, setName] = useState("");
  const [dbScope, setDbScope] = useState("*");
  const [role, setRole] = useState<PatRole>("editor");
  const [allowedTablesInput, setAllowedTablesInput] = useState("");
  const [expiryDays, setExpiryDays] = useState<string>("30");

  const [createdToken, setCreatedToken] = useState<{
    rawToken: string;
    record: PublicPatRecord;
  } | null>(null);
  const [copiedField, setCopiedField] = useState<string | null>(null);

  const origin =
    typeof window !== "undefined" ? window.location.origin : "https://tdb-studio.web.app";

  const loadData = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const [tokRes, dbRes] = await Promise.all([
        fetch("/api/tokens", { cache: "no-store" }),
        fetch("/api/folder/list", {
          method: "POST",
          headers: buildApiHeaders(session),
          body: JSON.stringify({ folderPath: "" }),
          cache: "no-store",
        }),
      ]);
      const tokData = (await tokRes.json()) as {
        ok?: boolean;
        tokens?: PublicPatRecord[];
        error?: string;
      };
      if (!tokData.ok) {
        setError(tokData.error || "Failed to load API tokens.");
      } else {
        setTokens(tokData.tokens ?? []);
      }

      const dbData = (await dbRes.json()) as {
        ok?: boolean;
        files?: DbFileEntry[];
      };
      if (dbData.ok && Array.isArray(dbData.files)) {
        setDatabases(dbData.files);
      }
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to load API tokens.");
    } finally {
      setLoading(false);
    }
  }, [session]);

  useEffect(() => {
    void loadData();
  }, [loadData]);

  const handleCopy = async (label: string, text: string) => {
    try {
      await navigator.clipboard.writeText(text);
      setCopiedField(label);
      setTimeout(() => setCopiedField((prev) => (prev === label ? null : prev)), 2000);
    } catch {
      // Clipboard API may be unavailable in insecure contexts.
    }
  };

  const handleCreate = async (e: React.FormEvent) => {
    e.preventDefault();
    const trimmed = name.trim();
    if (!trimmed) {
      setError("Please enter a name for the token.");
      return;
    }
    setCreating(true);
    setError(null);
    try {
      const parsedDays = expiryDays === "never" ? null : Number(expiryDays);
      const parsedTables =
        role === "admin"
          ? []
          : allowedTablesInput
              .split(",")
              .map((s) => s.trim())
              .filter(Boolean);
      const res = await fetch("/api/tokens", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({
          name: trimmed,
          dbScope,
          role,
          allowedTables: parsedTables,
          expiresInDays: parsedDays,
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        token?: PublicPatRecord;
        rawToken?: string;
        error?: string;
      };
      if (!data.ok || !data.token || !data.rawToken) {
        setError(data.error || "Failed to create token.");
        return;
      }
      setCreatedToken({ rawToken: data.rawToken, record: data.token });
      setName("");
      setAllowedTablesInput("");
      await loadData();
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to create token.");
    } finally {
      setCreating(false);
    }
  };

  const handleRevoke = async (id: string) => {
    setRevokingId(id);
    setError(null);
    try {
      const res = await fetch(`/api/tokens/${encodeURIComponent(id)}`, {
        method: "DELETE",
      });
      const data = (await res.json()) as { ok?: boolean; error?: string };
      if (!data.ok) {
        setError(data.error || "Failed to revoke token.");
        return;
      }
      await loadData();
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to revoke token.");
    } finally {
      setRevokingId(null);
    }
  };

  const activeTokens = tokens.filter((t) => !t.revoked);
  const sampleDb = createdToken?.record.dbScope && createdToken.record.dbScope !== "*"
    ? createdToken.record.dbScope
    : databases[0]?.name || "app.db";

  const cliSnippet = createdToken
    ? `tdb login --url ${origin} --token ${createdToken.rawToken}`
    : "";
  const pythonSnippet = createdToken
    ? `import tdb_client\n\nwith tdb_client.connect("${origin}", db="${sampleDb}", token="${createdToken.rawToken}") as conn:\n    cur = conn.cursor()\n    cur.execute("SELECT 1")\n    print(cur.fetchall())`
    : "";

  return (
    <div className="space-y-4">
      {error && (
        <div
          className="rounded-[6px] px-3 py-2 text-[12px]"
          style={{
            backgroundColor: "rgba(239, 68, 68, 0.1)",
            border: "1px solid rgba(239, 68, 68, 0.35)",
            color: "#f87171",
          }}
        >
          {error}
        </div>
      )}

      {createdToken && (
        <div
          className="tdb-panel space-y-3 p-4"
          style={{ borderColor: "var(--accent)" }}
        >
          <div className="flex items-start gap-2">
            <ShieldAlert className="mt-0.5 h-4 w-4 shrink-0" style={{ color: "var(--accent)" }} />
            <div className="min-w-0 flex-1">
              <div className="text-[13px] font-semibold">
                Token created: {createdToken.record.name}
              </div>
              <p className="mt-0.5 mb-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                Copy this token now. For security, only its SHA-256 hash is stored and the full
                value will not be shown again.
              </p>
            </div>
            <button
              type="button"
              className="tdb-btn h-[24px] px-2 text-[11px]"
              onClick={() => setCreatedToken(null)}
            >
              Dismiss
            </button>
          </div>

          <div className="space-y-2">
            <div className="flex items-center gap-2">
              <code
                className="min-w-0 flex-1 truncate rounded-[5px] px-2.5 py-1.5 font-mono text-[12px]"
                style={{
                  backgroundColor: "var(--bg-frame)",
                  border: "1px solid var(--border)",
                }}
              >
                {createdToken.rawToken}
              </code>
              <button
                type="button"
                className="tdb-btn inline-flex h-[30px] shrink-0 items-center gap-1 px-2.5 text-[11.5px]"
                onClick={() => handleCopy("raw", createdToken.rawToken)}
              >
                {copiedField === "raw" ? <Check className="h-3.5 w-3.5" /> : <Copy className="h-3.5 w-3.5" />}
                <span>{copiedField === "raw" ? "Copied" : "Copy"}</span>
              </button>
            </div>

            <div className="space-y-1">
              <div className="flex items-center justify-between text-[11px]" style={{ color: "var(--text-muted)" }}>
                <span>CLI login</span>
                <button
                  type="button"
                  className="tdb-btn inline-flex h-[22px] items-center gap-1 px-2 text-[10.5px]"
                  onClick={() => handleCopy("cli", cliSnippet)}
                >
                  {copiedField === "cli" ? <Check className="h-3 w-3" /> : <Copy className="h-3 w-3" />}
                  <span>{copiedField === "cli" ? "Copied" : "Copy"}</span>
                </button>
              </div>
              <pre
                className="m-0 overflow-x-auto rounded-[5px] px-2.5 py-2 font-mono text-[11px]"
                style={{ backgroundColor: "var(--bg-frame)", border: "1px solid var(--border)" }}
              >
                {cliSnippet}
              </pre>
            </div>

            <div className="space-y-1">
              <div className="flex items-center justify-between text-[11px]" style={{ color: "var(--text-muted)" }}>
                <span>Python client</span>
                <button
                  type="button"
                  className="tdb-btn inline-flex h-[22px] items-center gap-1 px-2 text-[10.5px]"
                  onClick={() => handleCopy("py", pythonSnippet)}
                >
                  {copiedField === "py" ? <Check className="h-3 w-3" /> : <Copy className="h-3 w-3" />}
                  <span>{copiedField === "py" ? "Copied" : "Copy"}</span>
                </button>
              </div>
              <pre
                className="m-0 overflow-x-auto rounded-[5px] px-2.5 py-2 font-mono text-[11px]"
                style={{ backgroundColor: "var(--bg-frame)", border: "1px solid var(--border)" }}
              >
                {pythonSnippet}
              </pre>
            </div>
          </div>
        </div>
      )}

      {/* Create Token Form */}
      <form onSubmit={handleCreate} className="tdb-panel space-y-3 p-4">
        <div className="flex items-center gap-2 text-[13px] font-semibold">
          <Plus className="h-4 w-4" style={{ color: "var(--accent)" }} />
          <span>Create Personal Access Token</span>
        </div>

        <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
          <label className="space-y-1 text-[11.5px]">
            <span style={{ color: "var(--text-secondary)" }}>Token Name</span>
            <input
              type="text"
              value={name}
              onChange={(e) => setName(e.target.value)}
              placeholder="e.g. MacBook CLI, Python API"
              className="tdb-input h-[32px] w-full px-2.5 text-[12px]"
              maxLength={80}
              required
            />
          </label>

          <label className="space-y-1 text-[11.5px]">
            <span style={{ color: "var(--text-secondary)" }}>Database Scope</span>
            <select
              value={dbScope}
              onChange={(e) => setDbScope(e.target.value)}
              className="tdb-input h-[32px] w-full px-2 text-[12px]"
            >
              <option value="*">All databases (*)</option>
              {databases.map((db) => (
                <option key={db.name} value={db.name}>
                  {db.name}
                </option>
              ))}
            </select>
          </label>

          <label className="space-y-1 text-[11.5px]">
            <span style={{ color: "var(--text-secondary)" }}>Role</span>
            <select
              value={role}
              onChange={(e) => setRole(e.target.value as PatRole)}
              className="tdb-input h-[32px] w-full px-2 text-[12px]"
            >
              <option value="viewer">viewer (read-only queries)</option>
              <option value="editor">editor (read + DML, no DROP/ALTER)</option>
              <option value="admin">admin (full database access)</option>
            </select>
          </label>

          <label className="space-y-1 text-[11.5px]">
            <span style={{ color: "var(--text-secondary)" }}>Expiration</span>
            <select
              value={expiryDays}
              onChange={(e) => setExpiryDays(e.target.value)}
              className="tdb-input h-[32px] w-full px-2 text-[12px]"
            >
              <option value="7">7 days</option>
              <option value="30">30 days</option>
              <option value="90">90 days</option>
              <option value="never">Never</option>
            </select>
          </label>

          {role !== "admin" && (
            <label className="space-y-1 text-[11.5px] sm:col-span-2">
              <span style={{ color: "var(--text-secondary)" }}>
                Allowed Tables (comma-separated, blank = all)
              </span>
              <input
                type="text"
                value={allowedTablesInput}
                onChange={(e) => setAllowedTablesInput(e.target.value)}
                placeholder="e.g. users, orders"
                className="tdb-input h-[32px] w-full px-2.5 text-[12px]"
              />
            </label>
          )}
        </div>

        <div className="flex justify-end pt-1">
          <button
            type="submit"
            disabled={creating}
            className="tdb-btn tdb-btn-primary inline-flex h-[30px] items-center gap-1.5 px-3.5 text-[12px]"
          >
            <KeyRound className="h-3.5 w-3.5" />
            <span>{creating ? "Generating..." : "Generate Token"}</span>
          </button>
        </div>
      </form>

      {/* Active Tokens Table */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-3"
          style={{ borderBottom: "1px solid var(--border)" }}
        >
          <div className="text-[13px] font-semibold">
            Active Tokens ({activeTokens.length})
          </div>
          <button
            type="button"
            className="tdb-btn inline-flex h-[26px] items-center gap-1 px-2 text-[11px]"
            onClick={() => void loadData()}
            disabled={loading}
          >
            <RefreshCw className={`h-3 w-3 ${loading ? "animate-spin" : ""}`} />
            <span>Refresh</span>
          </button>
        </div>

        {loading ? (
          <div className="p-6 text-center font-mono text-[12px]" style={{ color: "var(--text-muted)" }}>
            Loading tokens...
          </div>
        ) : activeTokens.length === 0 ? (
          <div className="p-6 text-center text-[12px]" style={{ color: "var(--text-muted)" }}>
            No active API tokens yet. Create one above to connect from the CLI, Python, or a local proxy.
          </div>
        ) : (
          <div className="overflow-x-auto">
            <table className="w-full border-collapse text-left text-[12px]">
              <thead>
                <tr
                  className="font-mono text-[10.5px] uppercase"
                  style={{
                    color: "var(--text-muted)",
                    borderBottom: "1px solid var(--border)",
                  }}
                >
                  <th className="px-4 py-2 font-medium">Name</th>
                  <th className="px-3 py-2 font-medium">Prefix</th>
                  <th className="px-3 py-2 font-medium">Scope</th>
                  <th className="px-3 py-2 font-medium">Role</th>
                  <th className="px-3 py-2 font-medium">Tables</th>
                  <th className="px-3 py-2 font-medium">Created</th>
                  <th className="px-3 py-2 font-medium">Expires</th>
                  <th className="px-4 py-2 text-right font-medium">Action</th>
                </tr>
              </thead>
              <tbody>
                {activeTokens.map((tok) => (
                  <tr
                    key={tok.id}
                    style={{ borderBottom: "1px solid var(--border)" }}
                  >
                    <td className="px-4 py-2.5 font-medium">{tok.name}</td>
                    <td className="px-3 py-2.5 font-mono text-[11px]" style={{ color: "var(--text-secondary)" }}>
                      {tok.tokenPrefix}…
                    </td>
                    <td className="px-3 py-2.5 font-mono text-[11px]">
                      {tok.dbScope === "*" ? "All (*)" : tok.dbScope}
                    </td>
                    <td className="px-3 py-2.5 font-mono text-[11px]">{tok.role}</td>
                    <td className="px-3 py-2.5 font-mono text-[11px]" style={{ color: "var(--text-secondary)" }}>
                      {tok.allowedTables && tok.allowedTables.length > 0
                        ? tok.allowedTables.join(", ")
                        : "All"}
                    </td>
                    <td className="px-3 py-2.5 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                      {formatDateShort(tok.createdAt)}
                    </td>
                    <td className="px-3 py-2.5 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                      {formatDateShort(tok.expiresAt)}
                    </td>
                    <td className="px-4 py-2.5 text-right">
                      <button
                        type="button"
                        disabled={revokingId === tok.id}
                        onClick={() => void handleRevoke(tok.id)}
                        className="tdb-btn inline-flex h-[26px] items-center gap-1 px-2 text-[11px]"
                        style={{ color: "#f87171" }}
                      >
                        <Trash2 className="h-3 w-3" />
                        <span>{revokingId === tok.id ? "Revoking..." : "Revoke"}</span>
                      </button>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        )}
      </div>
    </div>
  );
}

export default function ApiTokensSettingsPage() {
  return (
    <SettingsShell
      title="API Tokens"
      description="Create scoped Personal Access Tokens to connect to your cloud databases from the TDB CLI, Python SDK, or a local PostgreSQL proxy."
    >
      {({ session }) => <ApiTokensContent session={session} />}
    </SettingsShell>
  );
}
