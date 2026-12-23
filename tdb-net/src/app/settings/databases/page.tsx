"use client";

import React, { useCallback, useEffect, useRef, useState } from "react";
import { useRouter } from "next/navigation";
import {
  Database,
  Download,
  ExternalLink,
  FilePlus2,
  RefreshCw,
  Trash2,
  Upload,
} from "lucide-react";
import { SettingsShell } from "@/components/SettingsShell";
import {
  basenameOfPath,
  buildApiHeaders,
  buildDbWorkbenchRoute,
  formatBytes,
  formatTimestamp,
  type ClientSessionState,
} from "@/lib/client-api";
import type { DbFileEntry } from "@/lib/types";

function ManageDatabasesContent({
  session,
  onSessionChange,
}: {
  session: ClientSessionState;
  onSessionChange: (next: ClientSessionState) => void;
}) {
  const router = useRouter();
  const [files, setFiles] = useState<DbFileEntry[]>([]);
  const [resolvedFolder, setResolvedFolder] = useState("");
  const [loading, setLoading] = useState(true);
  const [busyPath, setBusyPath] = useState<string | null>(null);
  const [confirmDelete, setConfirmDelete] = useState<string | null>(null);
  const [newDbName, setNewDbName] = useState("");
  const [creating, setCreating] = useState(false);
  const [uploading, setUploading] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [notice, setNotice] = useState<string | null>(null);
  const fileInputRef = useRef<HTMLInputElement>(null);

  const loadDatabases = useCallback(async () => {
    setLoading(true);
    setError(null);
    try {
      const res = await fetch("/api/folder/list", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ folderPath: "" }),
        cache: "no-store",
      });
      const data = (await res.json()) as {
        ok?: boolean;
        resolvedFolder?: string;
        files?: DbFileEntry[];
        error?: string;
      };
      if (!data.ok) {
        setError(data.error || "Failed to list databases.");
        return;
      }
      setResolvedFolder(data.resolvedFolder || "");
      setFiles(data.files || []);
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to list databases.");
    } finally {
      setLoading(false);
    }
  }, [session]);

  useEffect(() => {
    void loadDatabases();
  }, [loadDatabases]);

  const handleOpenInWorkbench = async (dbPath: string, createIfMissing = false) => {
    setBusyPath(dbPath);
    setError(null);
    setNotice(null);
    try {
      const res = await fetch("/api/db/open", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath, createIfMissing }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
        error?: string;
      };
      if (!data.ok || !data.activePath) {
        setError(data.error || "Failed to open database.");
        return;
      }
      const next: ClientSessionState = {
        ...session,
        activeDb: data.activePath,
        isTemporary: Boolean(data.isTemporary),
      };
      onSessionChange(next);
      router.push(buildDbWorkbenchRoute(next, data.activePath));
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to open database.");
    } finally {
      setBusyPath(null);
    }
  };

  const handleCreateDatabase = async (e: React.FormEvent) => {
    e.preventDefault();
    const trimmed = newDbName.trim();
    if (!trimmed) return;
    setCreating(true);
    setError(null);
    setNotice(null);
    try {
      const targetName = trimmed.toLowerCase().endsWith(".db") ? trimmed : `${trimmed}.db`;
      const fullPath =
        resolvedFolder && !targetName.startsWith("/")
          ? `${resolvedFolder.replace(/\/$/, "")}/${targetName}`
          : targetName;

      const res = await fetch("/api/db/open", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath: fullPath, createIfMissing: true }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
        error?: string;
      };
      if (!data.ok || !data.activePath) {
        setError(data.error || "Failed to create database.");
        return;
      }
      setNewDbName("");
      setNotice(`Created database '${basenameOfPath(data.activePath)}'.`);
      await loadDatabases();
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to create database.");
    } finally {
      setCreating(false);
    }
  };

  const handleUploadFiles = async (fileList: FileList | null) => {
    if (!fileList || fileList.length === 0) return;
    const matching = Array.from(fileList).filter((f) => {
      const lower = f.name.toLowerCase();
      return lower.endsWith(".db") || lower.endsWith(".db.wal");
    });
    if (matching.length === 0) {
      setError("Please select at least one .db file.");
      return;
    }

    setUploading(true);
    setError(null);
    setNotice(null);
    try {
      const formData = new FormData();
      formData.append("autoOpen", "false");
      for (const f of matching) {
        formData.append("files", f, f.name);
      }
      const headers = buildApiHeaders(session);
      delete headers["Content-Type"];

      const res = await fetch("/api/db/upload", {
        method: "POST",
        headers,
        body: formData,
      });
      const data = (await res.json()) as { ok?: boolean; uploadedCount?: number; error?: string };
      if (!data.ok) {
        setError(data.error || "Failed to upload database.");
        return;
      }
      setNotice(`Uploaded ${data.uploadedCount ?? matching.length} database file(s) and synced to cloud.`);
      await loadDatabases();
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to upload database.");
    } finally {
      setUploading(false);
    }
  };

  const handleDownloadDb = async (file: DbFileEntry) => {
    setBusyPath(file.fullPath);
    setError(null);
    try {
      // Open first so the download endpoint checkpoints and streams the requested file.
      const openRes = await fetch("/api/db/open", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath: file.fullPath, createIfMissing: false }),
      });
      const openData = (await openRes.json()) as { ok?: boolean; error?: string };
      if (!openData.ok) {
        setError(openData.error || "Unable to prepare database for download.");
        return;
      }

      const headers = buildApiHeaders(session);
      delete headers["Content-Type"];
      const res = await fetch("/api/db/download", { method: "GET", headers });
      if (!res.ok) {
        setError("Failed to download database.");
        return;
      }
      const blob = await res.blob();
      const url = URL.createObjectURL(blob);
      const a = document.createElement("a");
      a.href = url;
      a.download = file.name;
      document.body.appendChild(a);
      a.click();
      a.remove();
      URL.revokeObjectURL(url);
    } catch (err) {
      setError(err instanceof Error ? err.message : "Download failed.");
    } finally {
      setBusyPath(null);
    }
  };

  const handleDeleteDb = async (file: DbFileEntry) => {
    setBusyPath(file.fullPath);
    setError(null);
    setNotice(null);
    try {
      const res = await fetch("/api/db/delete", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath: file.fullPath }),
      });
      const data = (await res.json()) as { ok?: boolean; message?: string; error?: string };
      if (!data.ok) {
        setError(data.error || "Failed to delete database.");
        return;
      }
      if (session.activeDb === file.fullPath) {
        onSessionChange({ ...session, activeDb: "", isTemporary: false });
      }
      setConfirmDelete(null);
      setNotice(data.message || `Deleted '${file.name}'.`);
      await loadDatabases();
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to delete database.");
    } finally {
      setBusyPath(null);
    }
  };

  return (
    <div className="space-y-4">
      <input
        ref={fileInputRef}
        type="file"
        multiple
        className="hidden"
        onChange={(e) => {
          void handleUploadFiles(e.target.files);
          e.target.value = "";
        }}
      />

      {/* Actions Bar */}
      <div className="tdb-panel space-y-3 p-4">
        <form onSubmit={handleCreateDatabase} className="flex flex-wrap items-center gap-2">
          <input
            type="text"
            value={newDbName}
            onChange={(e) => setNewDbName(e.target.value)}
            placeholder="New database name (e.g. analytics.db)"
            className="tdb-input min-w-[200px] flex-1 font-mono"
          />
          <button
            type="submit"
            disabled={creating || !newDbName.trim()}
            className="tdb-btn tdb-btn-primary h-[28px] px-3"
          >
            <FilePlus2 className="h-3.5 w-3.5" />
            {creating ? "Creating..." : "Create Database"}
          </button>
          <button
            type="button"
            disabled={uploading}
            onClick={() => fileInputRef.current?.click()}
            className="tdb-btn h-[28px] px-3"
          >
            <Upload className="h-3.5 w-3.5" />
            {uploading ? "Uploading..." : "Upload .db"}
          </button>
          <button
            type="button"
            disabled={loading}
            onClick={() => void loadDatabases()}
            className="tdb-btn h-[28px] px-2.5"
          >
            <RefreshCw className={`h-3.5 w-3.5 ${loading ? "animate-spin" : ""}`} />
            Refresh
          </button>
        </form>

        {resolvedFolder && (
          <div className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
            Workspace path: {resolvedFolder}
          </div>
        )}
      </div>

      {notice && (
        <div
          className="rounded-[6px] px-3 py-2 text-[12px]"
          style={{
            backgroundColor: "var(--status-ok-bg)",
            border: "1px solid var(--status-ok-border)",
            color: "var(--status-ok-text)",
          }}
        >
          {notice}
        </div>
      )}

      {error && (
        <div
          className="rounded-[6px] px-3 py-2 text-[12px]"
          style={{
            backgroundColor: "var(--status-err-bg)",
            border: "1px solid var(--status-err-border)",
            color: "var(--status-err-text)",
          }}
        >
          {error}
        </div>
      )}

      {/* Database List */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <span className="inline-flex items-center gap-2">
            <Database className="h-4 w-4" style={{ color: "var(--accent)" }} />
            Available Databases ({files.length})
          </span>
        </div>

        <div className="overflow-x-auto">
          <table className="w-full border-collapse text-left text-[12px]">
            <thead>
              <tr
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  borderBottom: "1px solid var(--border)",
                }}
              >
                <th className="px-4 py-2 font-semibold">Database</th>
                <th className="px-3 py-2 font-semibold">Size</th>
                <th className="hidden px-3 py-2 font-semibold sm:table-cell">Last Modified</th>
                <th className="px-4 py-2 text-right font-semibold">Actions</th>
              </tr>
            </thead>
            <tbody>
              {files.length === 0 ? (
                <tr>
                  <td
                    colSpan={4}
                    className="px-4 py-8 text-center text-[12px]"
                    style={{ color: "var(--text-muted)" }}
                  >
                    {loading
                      ? "Loading databases..."
                      : "No databases yet. Create a new database or upload a .db file above."}
                  </td>
                </tr>
              ) : (
                files.map((file) => {
                  const isActive =
                    Boolean(session.activeDb) &&
                    basenameOfPath(session.activeDb) === file.name;
                  const isBusy = busyPath === file.fullPath;
                  const isConfirming = confirmDelete === file.fullPath;
                  return (
                    <tr
                      key={file.fullPath}
                      style={{ borderBottom: "1px solid var(--border)" }}
                    >
                      <td className="px-4 py-2.5 font-mono">
                        <div className="flex items-center gap-2">
                          <Database className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--accent)" }} />
                          <span className="font-semibold">{file.name}</span>
                          {isActive && (
                            <span
                              className="rounded-[4px] px-1.5 py-0.5 text-[10px]"
                              style={{
                                backgroundColor: "var(--status-ok-bg)",
                                color: "var(--status-ok-text)",
                                border: "1px solid var(--status-ok-border)",
                              }}
                            >
                              OPEN
                            </span>
                          )}
                        </div>
                      </td>
                      <td className="px-3 py-2.5 font-mono" style={{ color: "var(--text-secondary)" }}>
                        {formatBytes(file.sizeBytes)}
                      </td>
                      <td
                        className="hidden px-3 py-2.5 font-mono sm:table-cell"
                        style={{ color: "var(--text-secondary)" }}
                      >
                        {formatTimestamp(file.lastModifiedMs)}
                      </td>
                      <td className="px-4 py-2.5 text-right">
                        <div className="inline-flex items-center gap-1.5">
                          <button
                            type="button"
                            disabled={isBusy}
                            onClick={() => void handleOpenInWorkbench(file.fullPath, false)}
                            className="tdb-btn tdb-btn-primary h-[24px] px-2 text-[11px]"
                          >
                            <ExternalLink className="h-3 w-3" />
                            Open
                          </button>
                          <button
                            type="button"
                            disabled={isBusy}
                            onClick={() => void handleDownloadDb(file)}
                            className="tdb-btn h-[24px] px-2 text-[11px]"
                            title="Download .db file"
                          >
                            <Download className="h-3 w-3" />
                          </button>
                          {isConfirming ? (
                            <button
                              type="button"
                              disabled={isBusy}
                              onClick={() => void handleDeleteDb(file)}
                              className="tdb-btn h-[24px] px-2 text-[11px]"
                              style={{
                                backgroundColor: "var(--status-err-bg)",
                                borderColor: "var(--status-err-border)",
                                color: "var(--status-err-text)",
                              }}
                            >
                              Confirm Delete
                            </button>
                          ) : (
                            <button
                              type="button"
                              disabled={isBusy}
                              onClick={() => setConfirmDelete(file.fullPath)}
                              className="tdb-btn h-[24px] px-2 text-[11px]"
                              title="Delete database"
                            >
                              <Trash2 className="h-3 w-3" style={{ color: "var(--status-err-text)" }} />
                            </button>
                          )}
                        </div>
                      </td>
                    </tr>
                  );
                })
              )}
            </tbody>
          </table>
        </div>
      </div>
    </div>
  );
}

export default function ManageDatabasesPage() {
  return (
    <SettingsShell
      title="Manage Databases"
      description="Create, upload, open, download, or delete TinyDB databases synced to your workspace."
    >
      {({ session, onSessionChange }) => (
        <ManageDatabasesContent session={session} onSessionChange={onSessionChange} />
      )}
    </SettingsShell>
  );
}
