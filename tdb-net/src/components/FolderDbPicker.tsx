"use client";

import React, { useCallback, useEffect, useRef, useState } from "react";
import { FolderOpen, FilePlus2, RefreshCw, Database, X } from "lucide-react";
import {
  buildApiHeaders,
  formatBytes,
  formatTimestamp,
  type ClientSessionState,
} from "@/lib/client-api";
import type { DbFileEntry } from "@/lib/types";

interface FolderDbPickerProps {
  session: ClientSessionState;
  isModal?: boolean;
  onClose?: () => void;
  onOpened: (activePath: string, isTemporary: boolean) => void;
  onWireEvent?: (op: string, status: "OK" | "ERROR", elapsedMs: number, detail: string) => void;
}

export function FolderDbPicker({
  session,
  isModal = false,
  onClose,
  onOpened,
  onWireEvent,
}: FolderDbPickerProps) {
  const [folderPath, setFolderPath] = useState("");
  const [resolvedFolder, setResolvedFolder] = useState("");
  const [files, setFiles] = useState<DbFileEntry[]>([]);
  const [loading, setLoading] = useState(false);
  const [opening, setOpening] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [selectedPath, setSelectedPath] = useState<string>("");
  const [directDbPath, setDirectDbPath] = useState<string>("");
  const [newDbName, setNewDbName] = useState<string>("");
  const [pickingNative, setPickingNative] = useState(false);
  const [localPickedNote, setLocalPickedNote] = useState<string | null>(null);
  const fileInputRef = useRef<HTMLInputElement>(null);
  const folderInputRef = useRef<HTMLInputElement>(null);

  const isLocalhostBrowser = () => {
    if (typeof window === "undefined") return false;
    const h = window.location.hostname.toLowerCase();
    return h === "localhost" || h === "127.0.0.1" || h === "::1";
  };

  const uploadLocalFiles = async (fileList: FileList | null, autoOpen: boolean) => {
    if (!fileList || fileList.length === 0) return;

    const matching = Array.from(fileList).filter((f) => {
      const lower = f.name.toLowerCase();
      return lower.endsWith(".db") || lower.endsWith(".db.wal");
    });

    if (matching.length === 0) {
      setError("No .db files found in the selected item(s).");
      return;
    }

    setOpening(true);
    setError(null);
    setLocalPickedNote(
      `Uploading ${matching.length} file${matching.length === 1 ? "" : "s"} to TinyDB...`
    );

    try {
      const formData = new FormData();
      formData.append("autoOpen", autoOpen ? "true" : "false");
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
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
        uploadedCount?: number;
        uploadDir?: string;
        elapsedMs?: number;
        error?: string;
      };

      if (!data.ok) {
        setError(data.error || "Failed to upload database file.");
        setLocalPickedNote(null);
        return;
      }

      if (autoOpen && data.activePath) {
        onWireEvent?.("OPEN_DB", "OK", data.elapsedMs ?? 0, `${data.activePath} (uploaded)`);
        onOpened(data.activePath, Boolean(data.isTemporary));
        return;
      }

      setLocalPickedNote(
        `Uploaded ${data.uploadedCount ?? matching.length} database file(s) to ${data.uploadDir || "/data/.tinydb"}.`
      );
      if (data.uploadDir) {
        setFolderPath(data.uploadDir);
        void loadFolder(data.uploadDir);
      } else {
        void loadFolder(folderPath);
      }
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to upload database file.");
      setLocalPickedNote(null);
    } finally {
      setOpening(false);
    }
  };

  const loadFolder = useCallback(
    async (pathToLoad: string) => {
      setLoading(true);
      setError(null);
      try {
        const res = await fetch("/api/folder/list", {
          method: "POST",
          headers: buildApiHeaders(session),
          body: JSON.stringify({ folderPath: pathToLoad }),
        });
        const data = (await res.json()) as {
          ok?: boolean;
          resolvedFolder?: string;
          files?: DbFileEntry[];
          elapsedMs?: number;
          error?: string;
        };
        if (!data.ok) {
          setError(data.error || "Failed to list folder");
          onWireEvent?.("LIST_FOLDER", "ERROR", data.elapsedMs ?? 0, data.error || "Error");
          return;
        }
        setResolvedFolder(data.resolvedFolder || pathToLoad);
        if (!pathToLoad && data.resolvedFolder) {
          setFolderPath(data.resolvedFolder);
        }
        setFiles(data.files || []);
        onWireEvent?.(
          "LIST_FOLDER",
          "OK",
          data.elapsedMs ?? 0,
          `${data.files?.length ?? 0} .db file(s) in ${data.resolvedFolder}`
        );
      } catch (err) {
        setError(err instanceof Error ? err.message : "Failed to list folder");
      } finally {
        setLoading(false);
      }
    },
    [session, onWireEvent]
  );

  useEffect(() => {
    void loadFolder("");
  }, [loadFolder]);

  const handleOpenDb = async (dbPath: string, createIfMissing: boolean) => {
    setOpening(true);
    setError(null);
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
        elapsedMs?: number;
        error?: string;
      };
      if (!data.ok || !data.activePath) {
        setError(data.error || "Failed to open database");
        onWireEvent?.("OPEN_DB", "ERROR", data.elapsedMs ?? 0, data.error || "Error");
        return;
      }
      onWireEvent?.(
        "OPEN_DB",
        "OK",
        data.elapsedMs ?? 0,
        `${data.activePath}${data.isTemporary ? " [TEMP]" : ""}`
      );
      onOpened(data.activePath, Boolean(data.isTemporary));
    } catch (err) {
      setError(err instanceof Error ? err.message : "Failed to open database");
    } finally {
      setOpening(false);
    }
  };

  const handleCreateNew = () => {
    const trimmed = newDbName.trim();
    if (!trimmed) {
      // Empty path + createIfMissing=true creates ~/.tinydb/tmp/untitled_<ts>.db
      void handleOpenDb("", true);
      return;
    }
    let fullTarget = trimmed;
    if (!trimmed.startsWith("/") && !trimmed.startsWith("~")) {
      const base = resolvedFolder || folderPath || "~/.tinydb";
      fullTarget = `${base.replace(/\/$/, "")}/${trimmed}`;
    }
    if (!fullTarget.toLowerCase().endsWith(".db")) {
      fullTarget += ".db";
    }
    void handleOpenDb(fullTarget, true);
  };

  const handlePickNativeFolder = async () => {
    setLocalPickedNote(null);
    setError(null);
    if (!isLocalhostBrowser()) {
      folderInputRef.current?.click();
      return;
    }

    setPickingNative(true);
    try {
      const res = await fetch("/api/local/pick", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ mode: "folder" }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        path?: string;
        cancelled?: boolean;
        unsupported?: boolean;
        error?: string;
      };
      if (data.ok && data.path) {
        setFolderPath(data.path);
        void loadFolder(data.path);
        return;
      }
      if (data.cancelled) return;
      if (data.unsupported) {
        folderInputRef.current?.click();
      }
    } catch {
      folderInputRef.current?.click();
    } finally {
      setPickingNative(false);
    }
  };

  const handlePickNativeDbFile = async () => {
    setLocalPickedNote(null);
    setError(null);
    if (!isLocalhostBrowser()) {
      fileInputRef.current?.click();
      return;
    }

    setPickingNative(true);
    try {
      const res = await fetch("/api/local/pick", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ mode: "file" }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        path?: string;
        cancelled?: boolean;
        unsupported?: boolean;
        error?: string;
      };
      if (data.ok && data.path) {
        setDirectDbPath(data.path);
        void handleOpenDb(data.path, false);
        return;
      }
      if (data.cancelled) return;
      if (data.unsupported) {
        fileInputRef.current?.click();
      }
    } catch {
      fileInputRef.current?.click();
    } finally {
      setPickingNative(false);
    }
  };

  const content = (
    <div className="tdb-panel flex w-full max-w-[680px] flex-col overflow-hidden shadow-sm">
      {/* Hidden browser file/folder pickers for remote deployments */}
      <input
        ref={fileInputRef}
        type="file"
        multiple
        className="hidden"
        onChange={(e) => {
          const files = e.target.files;
          void uploadLocalFiles(files, true);
          e.target.value = "";
        }}
      />
      <input
        ref={folderInputRef}
        type="file"
        multiple
        className="hidden"
        {...({ webkitdirectory: "", directory: "" } as React.InputHTMLAttributes<HTMLInputElement>)}
        onChange={(e) => {
          const files = e.target.files;
          void uploadLocalFiles(files, false);
          e.target.value = "";
        }}
      />

      {/* Header */}
      <div
        className="flex items-center justify-between px-3.5 py-2.5"
        style={{
          backgroundColor: "var(--bg-subtle)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        <div className="flex items-center gap-2">
          <FolderOpen className="h-4 w-4" style={{ color: "var(--accent)" }} />
          <span className="text-[12px] font-semibold">Open Folder or Create Database</span>
        </div>
        {isModal && onClose && (
          <button
            type="button"
            onClick={onClose}
            className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
            aria-label="Close"
          >
            <X className="h-3.5 w-3.5" />
          </button>
        )}
      </div>

      {/* Direct Open Database File Bar */}
      <div
        className="space-y-1.5 p-3"
        style={{ borderBottom: "1px solid var(--border)", backgroundColor: "var(--bg-surface)" }}
      >
        <div className="text-[11px] font-semibold" style={{ color: "var(--text-secondary)" }}>
          Open Database File (.db)
        </div>
        <div className="flex flex-wrap items-center gap-1.5">
          <input
            type="text"
            value={directDbPath}
            onChange={(e) => setDirectDbPath(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Enter" && directDbPath.trim()) {
                void handleOpenDb(directDbPath.trim(), false);
              }
            }}
            placeholder="/path/to/database.db"
            className="tdb-input min-w-[160px] flex-1 font-mono"
          />
          <button
            type="button"
            disabled={pickingNative || opening}
            onClick={() => void handlePickNativeDbFile()}
            className="tdb-btn h-[28px]"
            title="Select a .db file from your computer"
          >
            <Database className="h-3.5 w-3.5" />
            Choose .db File...
          </button>
          <button
            type="button"
            disabled={opening || !directDbPath.trim()}
            onClick={() => void handleOpenDb(directDbPath.trim(), false)}
            className="tdb-btn tdb-btn-primary h-[28px]"
          >
            Open Database
          </button>
        </div>
      </div>

      {/* Folder Path Bar */}
      <div
        className="space-y-2 p-3"
        style={{ borderBottom: "1px solid var(--border)", backgroundColor: "var(--bg-subtle)" }}
      >
        <div className="text-[11px] font-semibold" style={{ color: "var(--text-secondary)" }}>
          Browse Folder
        </div>
        <div className="flex flex-wrap items-center gap-1.5">
          <input
            type="text"
            value={folderPath}
            onChange={(e) => setFolderPath(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Enter") void loadFolder(folderPath);
            }}
            placeholder="~/.tinydb/ or /path/to/folder"
            className="tdb-input min-w-[160px] flex-1 font-mono"
          />
          <button
            type="button"
            onClick={() => void loadFolder(folderPath)}
            disabled={loading}
            className="tdb-btn h-[28px]"
          >
            <RefreshCw className={`h-3.5 w-3.5 ${loading ? "animate-spin" : ""}`} />
            Browse
          </button>
          <button
            type="button"
            disabled={pickingNative}
            onClick={() => void handlePickNativeFolder()}
            className="tdb-btn h-[28px]"
            title="Choose a folder from your computer"
          >
            Choose Folder...
          </button>
        </div>
        {localPickedNote && (
          <div className="text-[11px]" style={{ color: "var(--text-secondary)" }}>
            {localPickedNote}
          </div>
        )}
      </div>

      {/* File Table */}
      <div className="max-h-[260px] min-h-[160px] overflow-auto">
        <table className="w-full border-collapse text-left text-[12px]">
          <thead>
            <tr
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <th className="px-3 py-1.5 font-semibold">Database File</th>
              <th className="px-3 py-1.5 font-semibold">Size</th>
              <th className="hidden px-3 py-1.5 font-semibold sm:table-cell">Last Modified</th>
              <th className="w-20 px-3 py-1.5 text-right font-semibold">Action</th>
            </tr>
          </thead>
          <tbody>
            {files.length === 0 ? (
              <tr>
                <td
                  colSpan={4}
                  className="px-3 py-6 text-center text-[12px]"
                  style={{ color: "var(--text-muted)" }}
                >
                  {loading
                    ? "Listing .db files..."
                    : `No .db files found in ${resolvedFolder || folderPath || "~/.tinydb/"}`}
                </td>
              </tr>
            ) : (
              files.map((file) => {
                const isSelected = selectedPath === file.fullPath;
                return (
                  <tr
                    key={file.fullPath}
                    onClick={() => setSelectedPath(file.fullPath)}
                    onDoubleClick={() => void handleOpenDb(file.fullPath, false)}
                    className="cursor-pointer"
                    style={{
                      backgroundColor: isSelected ? "var(--bg-active)" : "transparent",
                      borderBottom: "1px solid var(--border)",
                    }}
                  >
                    <td className="px-3 py-1.5 font-mono">
                      <span className="inline-flex items-center gap-1.5">
                        <Database className="h-3.5 w-3.5 shrink-0" />
                        {file.name}
                      </span>
                    </td>
                    <td className="px-3 py-1.5 font-mono" style={{ color: "var(--text-secondary)" }}>
                      {formatBytes(file.sizeBytes)}
                    </td>
                    <td
                      className="hidden px-3 py-1.5 font-mono sm:table-cell"
                      style={{ color: "var(--text-secondary)" }}
                    >
                      {formatTimestamp(file.lastModifiedMs)}
                    </td>
                    <td className="px-3 py-1.5 text-right">
                      <button
                        type="button"
                        disabled={opening}
                        onClick={(e) => {
                          e.stopPropagation();
                          void handleOpenDb(file.fullPath, false);
                        }}
                        className="tdb-btn h-[22px] px-2"
                      >
                        Open
                      </button>
                    </td>
                  </tr>
                );
              })
            )}
          </tbody>
        </table>
      </div>

      {/* Create New / Temporary DB Section */}
      <div
        className="space-y-2 p-3"
        style={{
          borderTop: "1px solid var(--border)",
          backgroundColor: "var(--bg-subtle)",
        }}
      >
        <div className="flex flex-wrap items-center gap-1.5">
          <input
            type="text"
            value={newDbName}
            onChange={(e) => setNewDbName(e.target.value)}
            onKeyDown={(e) => {
              if (e.key === "Enter") handleCreateNew();
            }}
            placeholder="Optional new DB name (leave empty for Temporary DB)"
            className="tdb-input flex-1 font-mono"
          />
          <button
            type="button"
            disabled={opening}
            onClick={handleCreateNew}
            className="tdb-btn tdb-btn-primary h-[28px]"
          >
            <FilePlus2 className="h-3.5 w-3.5" />
            {newDbName.trim() ? "Create Named DB" : "Create New Temp DB"}
          </button>
          {selectedPath && (
            <button
              type="button"
              disabled={opening}
              onClick={() => void handleOpenDb(selectedPath, false)}
              className="tdb-btn h-[28px]"
            >
              Open Selected
            </button>
          )}
        </div>
        <div className="text-[11px]" style={{ color: "var(--text-muted)" }}>
          Temporary databases are created in <code>~/.tinydb/tmp/untitled_&lt;timestamp&gt;.db</code>{" "}
          and can be promoted to a permanent file anytime via <code>File -&gt; Save As...</code>.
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
      </div>
    </div>
  );

  if (isModal) {
    return (
      <div
        className="fixed inset-0 z-50 flex items-center justify-center overflow-y-auto p-3 sm:p-4"
        style={{ backgroundColor: "rgba(0, 0, 0, 0.45)" }}
      >
        {content}
      </div>
    );
  }

  return (
    <div
      className="tdb-safe-top tdb-safe-bottom flex h-full items-center justify-center overflow-y-auto p-3 sm:p-4"
      style={{ backgroundColor: "var(--bg-frame)" }}
    >
      {content}
    </div>
  );
}
