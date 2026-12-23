"use client";

import React, { useCallback, useEffect, useMemo, useRef, useState } from "react";
import Link from "next/link";
import {
  Clock,
  Cloud,
  Database,
  FilePlus2,
  Folder,
  FolderOpen,
  HardDrive,
  LayoutGrid,
  List,
  Moon,
  Pin,
  PinOff,
  Plus,
  RefreshCw,
  Search,
  Sun,
  Upload,
  X,
} from "lucide-react";
import {
  basenameOfPath,
  buildApiHeaders,
  formatBytes,
  formatTimestamp,
  type ClientSessionState,
} from "@/lib/client-api";
import type { DbFileEntry } from "@/lib/types";
import { TinyDBLogo } from "./TinyDBLogo";
import { UserMenu } from "./UserMenu";
import { useTheme } from "./ThemeProvider";

interface FolderDbPickerProps {
  session: ClientSessionState;
  isModal?: boolean;
  onClose?: () => void;
  onLogout?: () => void | Promise<void>;
  onOpened: (activePath: string, isTemporary: boolean) => void;
  onWireEvent?: (op: string, status: "OK" | "ERROR", elapsedMs: number, detail: string) => void;
}

type SidebarFilter = "all" | "recent" | "temp" | "pinned";
type ViewMode = "list" | "grid";

interface RecentDbRecord {
  name: string;
  fullPath: string;
  openedAtMs: number;
}

const RECENT_DBS_KEY = "tdb-net-recent-dbs";
const PINNED_FOLDERS_KEY = "tdb-net-pinned-folders";

function loadRecentDbs(): RecentDbRecord[] {
  if (typeof window === "undefined") return [];
  try {
    const raw = window.localStorage.getItem(RECENT_DBS_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed) ? (parsed as RecentDbRecord[]) : [];
  } catch {
    return [];
  }
}

function recordRecentDb(fullPath: string): RecentDbRecord[] {
  if (typeof window === "undefined" || !fullPath) return [];
  const name = basenameOfPath(fullPath);
  const next: RecentDbRecord[] = [
    { name, fullPath, openedAtMs: Date.now() },
    ...loadRecentDbs().filter((r) => r.fullPath !== fullPath),
  ].slice(0, 12);
  try {
    window.localStorage.setItem(RECENT_DBS_KEY, JSON.stringify(next));
  } catch {
    // Ignore storage errors.
  }
  return next;
}

function loadPinnedFolders(): string[] {
  if (typeof window === "undefined") return [];
  try {
    const raw = window.localStorage.getItem(PINNED_FOLDERS_KEY);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed) ? (parsed as string[]).filter((p) => typeof p === "string") : [];
  } catch {
    return [];
  }
}

function savePinnedFolders(folders: string[]): void {
  if (typeof window === "undefined") return;
  try {
    window.localStorage.setItem(PINNED_FOLDERS_KEY, JSON.stringify(folders));
  } catch {
    // Ignore storage errors.
  }
}

export function FolderDbPicker({
  session,
  isModal = false,
  onClose,
  onLogout,
  onOpened,
  onWireEvent,
}: FolderDbPickerProps) {
  const { theme, toggleTheme } = useTheme();
  const [folderPath, setFolderPath] = useState("");
  const [resolvedFolder, setResolvedFolder] = useState("");
  const [defaultFolder, setDefaultFolder] = useState("");
  const [files, setFiles] = useState<DbFileEntry[]>([]);
  const [loading, setLoading] = useState(false);
  const [opening, setOpening] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [selectedPath, setSelectedPath] = useState<string>("");
  const [directDbPath, setDirectDbPath] = useState<string>("");
  const [newDbName, setNewDbName] = useState<string>("");
  const [pickingNative, setPickingNative] = useState(false);
  const [localPickedNote, setLocalPickedNote] = useState<string | null>(null);

  // Full-viewport workspace state
  const [globalSearch, setGlobalSearch] = useState("");
  const [folderFilter, setFolderFilter] = useState("");
  const [sidebarFilter, setSidebarFilter] = useState<SidebarFilter>("all");
  const [viewMode, setViewMode] = useState<ViewMode>("list");
  const [isDraggingFile, setIsDraggingFile] = useState(false);
  const [recentDbs, setRecentDbs] = useState<RecentDbRecord[]>([]);
  const [pinnedFolders, setPinnedFolders] = useState<string[]>([]);

  const fileInputRef = useRef<HTMLInputElement>(null);
  const folderInputRef = useRef<HTMLInputElement>(null);
  const searchInputRef = useRef<HTMLInputElement>(null);

  useEffect(() => {
    setRecentDbs(loadRecentDbs());
    setPinnedFolders(loadPinnedFolders());
  }, []);

  // Cmd/Ctrl + K focuses the global quick-search bar
  useEffect(() => {
    if (isModal) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "k") {
        e.preventDefault();
        searchInputRef.current?.focus();
        searchInputRef.current?.select();
      }
    };
    window.addEventListener("keydown", onKeyDown);
    return () => window.removeEventListener("keydown", onKeyDown);
  }, [isModal]);

  const isLocalhostBrowser = () => {
    if (typeof window === "undefined") return false;
    const h = window.location.hostname.toLowerCase();
    return h === "localhost" || h === "127.0.0.1" || h === "::1";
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
        const resolved = data.resolvedFolder || pathToLoad;
        setResolvedFolder(resolved);
        if (!pathToLoad && resolved) {
          setFolderPath(resolved);
          setDefaultFolder((prev) => prev || resolved);
        }
        setFiles(data.files || []);
        onWireEvent?.(
          "LIST_FOLDER",
          "OK",
          data.elapsedMs ?? 0,
          `${data.files?.length ?? 0} .db file(s) in ${resolved}`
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

  const uploadLocalFiles = async (fileList: FileList | File[] | null, autoOpen: boolean) => {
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
        setRecentDbs(recordRecentDb(data.activePath));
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
      setRecentDbs(recordRecentDb(data.activePath));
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

  const togglePinCurrentFolder = () => {
    const target = (resolvedFolder || folderPath).trim();
    if (!target) return;
    const next = pinnedFolders.includes(target)
      ? pinnedFolders.filter((p) => p !== target)
      : [target, ...pinnedFolders].slice(0, 8);
    setPinnedFolders(next);
    savePinnedFolders(next);
  };

  const isCurrentFolderPinned = Boolean(
    (resolvedFolder || folderPath) && pinnedFolders.includes((resolvedFolder || folderPath).trim())
  );

  const displayedFiles = useMemo(() => {
    let base: DbFileEntry[] = files;

    if (sidebarFilter === "temp") {
      base = files.filter(
        (f) =>
          f.name.toLowerCase().startsWith("untitled_") ||
          f.fullPath.toLowerCase().includes("/tmp/")
      );
    } else if (sidebarFilter === "recent") {
      const fileMap = new Map(files.map((f) => [f.fullPath, f]));
      base = recentDbs.map((r) => {
        const matched = fileMap.get(r.fullPath);
        if (matched) return matched;
        return {
          name: r.name,
          fullPath: r.fullPath,
          sizeBytes: 0,
          lastModifiedMs: r.openedAtMs,
        };
      });
    }

    const q = (folderFilter || globalSearch).trim().toLowerCase();
    if (!q) return base;
    return base.filter(
      (f) => f.name.toLowerCase().includes(q) || f.fullPath.toLowerCase().includes(q)
    );
  }, [files, sidebarFilter, recentDbs, folderFilter, globalSearch]);

  const tempCount = useMemo(
    () =>
      files.filter(
        (f) =>
          f.name.toLowerCase().startsWith("untitled_") ||
          f.fullPath.toLowerCase().includes("/tmp/")
      ).length,
    [files]
  );

  const handleGlobalSearchKeyDown = (e: React.KeyboardEvent<HTMLInputElement>) => {
    if (e.key !== "Enter") return;
    const raw = globalSearch.trim();
    if (!raw) return;
    if (raw.toLowerCase().endsWith(".db") || raw.includes("/")) {
      void handleOpenDb(raw, false);
      return;
    }
    if (displayedFiles.length === 1) {
      void handleOpenDb(displayedFiles[0].fullPath, false);
    }
  };

  const hiddenInputs = (
    <>
      <input
        ref={fileInputRef}
        type="file"
        multiple
        className="hidden"
        onChange={(e) => {
          void uploadLocalFiles(e.target.files, true);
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
          void uploadLocalFiles(e.target.files, false);
          e.target.value = "";
        }}
      />
    </>
  );

  // Compact modal mode (used inside Workbench -> File -> Open Database...)
  if (isModal) {
    return (
      <div
        className="fixed inset-0 z-50 flex items-center justify-center overflow-y-auto p-3 sm:p-4"
        style={{ backgroundColor: "rgba(0, 0, 0, 0.45)" }}
      >
        <div className="tdb-panel flex w-full max-w-[680px] flex-col overflow-hidden shadow-sm">
          {hiddenInputs}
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
            {onClose && (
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
                  files.map((file) => (
                    <tr
                      key={file.fullPath}
                      onClick={() => setSelectedPath(file.fullPath)}
                      onDoubleClick={() => void handleOpenDb(file.fullPath, false)}
                      className="cursor-pointer transition-colors hover:bg-[var(--bg-hover)]"
                      style={{
                        backgroundColor:
                          selectedPath === file.fullPath ? "var(--bg-active)" : undefined,
                        borderBottom: "1px solid var(--border)",
                      }}
                    >
                      <td className="px-3 py-1.5 font-mono">
                        <span className="inline-flex items-center gap-1.5">
                          <Database className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--accent)" }} />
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
                  ))
                )}
              </tbody>
            </table>
          </div>

          <div
            className="space-y-2 p-3"
            style={{ borderTop: "1px solid var(--border)", backgroundColor: "var(--bg-subtle)" }}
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
      </div>
    );
  }

  // Full-Viewport Developer Workspace Dashboard
  return (
    <div
      className="flex h-full w-full flex-col overflow-hidden"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {hiddenInputs}

      {/* 1. Enhanced Top Bar (Full Width, Fixed Height) */}
      <header
        className="tdb-safe-top flex h-12 shrink-0 items-center justify-between gap-3 px-3 sm:px-4"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        {/* Left: Clickable Logo/Title -> Home (/) */}
        <Link
          href="/"
          className="inline-flex shrink-0 items-center gap-2 rounded-[6px] px-2 py-1 no-underline transition-colors hover:bg-[var(--bg-hover)]"
          style={{ color: "var(--text-primary)" }}
          title="Return to Tdb Net home"
        >
          <TinyDBLogo size={20} />
          <span className="text-[13px] font-semibold tracking-tight">Tdb Net</span>
          <span
            className="hidden rounded-[4px] px-1.5 py-0.5 font-mono text-[10px] font-medium xl:inline-block"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              color: "var(--text-muted)",
            }}
          >
            Workbench
          </span>
        </Link>

        {/* Center: Quick-Search Bar (Cmd+K) */}
        <div className="relative hidden max-w-[480px] flex-1 md:block">
          <Search
            className="pointer-events-none absolute left-2.5 top-1/2 h-3.5 w-3.5 -translate-y-1/2"
            style={{ color: "var(--text-muted)" }}
          />
          <input
            ref={searchInputRef}
            type="text"
            value={globalSearch}
            onChange={(e) => setGlobalSearch(e.target.value)}
            onKeyDown={handleGlobalSearchKeyDown}
            placeholder="Search databases or paste path..."
            className="tdb-input h-[30px] w-full pl-8 pr-12 font-mono text-[12px]"
            aria-label="Search databases or paste path"
          />
          <kbd
            className="pointer-events-none absolute right-2 top-1/2 -translate-y-1/2 rounded-[4px] px-1.5 py-0.5 font-mono text-[10px]"
            style={{
              backgroundColor: "var(--bg-subtle)",
              border: "1px solid var(--border)",
              color: "var(--text-muted)",
            }}
          >
            ⌘K
          </kbd>
        </div>

        {/* Right: + New Temp DB, Theme Toggle (Sun/Moon), User Menu */}
        <div className="flex shrink-0 items-center gap-2">
          <button
            type="button"
            disabled={opening}
            onClick={() => void handleOpenDb("", true)}
            className="tdb-btn tdb-btn-primary h-[28px] px-2.5 text-[12px] font-medium"
            title="Create and open a new temporary TinyDB database"
          >
            <Plus className="h-3.5 w-3.5" />
            <span className="hidden sm:inline">New Temp DB</span>
            <span className="sm:hidden">New</span>
          </button>

          <button
            type="button"
            onClick={toggleTheme}
            aria-label={theme === "dark" ? "Switch to Light Mode" : "Switch to Dark Mode"}
            title={theme === "dark" ? "Switch to Light Mode" : "Switch to Dark Mode"}
            className="inline-flex h-[28px] w-[28px] cursor-pointer items-center justify-center rounded-[6px] transition-colors hover:bg-[var(--bg-hover)]"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              color: "var(--text-secondary)",
            }}
          >
            {theme === "dark" ? <Sun className="h-3.5 w-3.5" /> : <Moon className="h-3.5 w-3.5" />}
          </button>

          <UserMenu session={session} onLogout={onLogout} />
        </div>
      </header>

      {/* Body: Left Sidebar + Main Fluid Workspace */}
      <div className="flex min-h-0 flex-1 overflow-hidden">
        {/* 2. Left Sidebar (Fixed 252px on md+) */}
        <aside
          className="hidden w-[252px] shrink-0 flex-col justify-between overflow-y-auto md:flex"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderRight: "1px solid var(--border)",
          }}
        >
          <div className="space-y-5 p-3">
            {/* Navigation */}
            <div className="space-y-1">
              <div
                className="px-2 pb-1 font-mono text-[10px] font-semibold uppercase tracking-wider"
                style={{ color: "var(--text-muted)" }}
              >
                Navigation
              </div>
              {(
                [
                  { id: "all", label: "All Databases", icon: Database, count: files.length },
                  { id: "recent", label: "Recent", icon: Clock, count: recentDbs.length },
                  { id: "temp", label: "Temporary DBs", icon: FilePlus2, count: tempCount },
                  { id: "pinned", label: "Pinned Folders", icon: Pin, count: pinnedFolders.length },
                ] as const
              ).map((item) => {
                const Icon = item.icon;
                const active = sidebarFilter === item.id;
                return (
                  <button
                    key={item.id}
                    type="button"
                    onClick={() => setSidebarFilter(item.id)}
                    className="flex w-full cursor-pointer items-center justify-between rounded-[6px] px-2.5 py-1.5 text-left text-[12.5px] font-medium transition-colors"
                    style={{
                      backgroundColor: active ? "var(--bg-active)" : "transparent",
                      color: active ? "var(--text-primary)" : "var(--text-secondary)",
                    }}
                  >
                    <span className="inline-flex items-center gap-2">
                      <Icon
                        className="h-3.5 w-3.5 shrink-0"
                        style={{ color: active ? "var(--accent)" : "var(--text-muted)" }}
                      />
                      <span>{item.label}</span>
                    </span>
                    <span
                      className="rounded-[4px] px-1.5 py-0.5 font-mono text-[10px]"
                      style={{
                        backgroundColor: active ? "var(--bg-surface)" : "transparent",
                        color: "var(--text-muted)",
                      }}
                    >
                      {item.count}
                    </span>
                  </button>
                );
              })}
            </div>

            {/* Quick Directories */}
            <div className="space-y-1">
              <div
                className="px-2 pb-1 font-mono text-[10px] font-semibold uppercase tracking-wider"
                style={{ color: "var(--text-muted)" }}
              >
                Quick Directories
              </div>

              <button
                type="button"
                onClick={() => {
                  setSidebarFilter("all");
                  const target = defaultFolder || "";
                  setFolderPath(target);
                  void loadFolder(target);
                }}
                className="flex w-full cursor-pointer items-center gap-2 rounded-[6px] px-2.5 py-1.5 text-left text-[12px] transition-colors hover:bg-[var(--bg-hover)]"
                style={{ color: "var(--text-secondary)" }}
                title={defaultFolder || "Default workspace folder"}
              >
                <Folder className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--accent)" }} />
                <span className="truncate font-mono text-[11.5px]">
                  {defaultFolder ? `/${defaultFolder.split("/").slice(-2).join("/")}` : "User /dbs"}
                </span>
              </button>

              <button
                type="button"
                onClick={() => {
                  setSidebarFilter("temp");
                  if (!session.hosted) {
                    setFolderPath("~/.tinydb/tmp/");
                    void loadFolder("~/.tinydb/tmp/");
                  }
                }}
                className="flex w-full cursor-pointer items-center gap-2 rounded-[6px] px-2.5 py-1.5 text-left text-[12px] transition-colors hover:bg-[var(--bg-hover)]"
                style={{ color: "var(--text-secondary)" }}
              >
                <FolderOpen className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--text-muted)" }} />
                <span className="truncate font-mono text-[11.5px]">~/.tinydb/tmp/</span>
              </button>

              {pinnedFolders.map((pf) => (
                <div
                  key={pf}
                  className="group flex items-center justify-between gap-1 rounded-[6px] px-2.5 py-1.5 transition-colors hover:bg-[var(--bg-hover)]"
                >
                  <button
                    type="button"
                    onClick={() => {
                      setSidebarFilter("all");
                      setFolderPath(pf);
                      void loadFolder(pf);
                    }}
                    className="flex min-w-0 flex-1 cursor-pointer items-center gap-2 text-left"
                    style={{ color: "var(--text-secondary)" }}
                    title={pf}
                  >
                    <Pin className="h-3 w-3 shrink-0" style={{ color: "var(--accent)" }} />
                    <span className="truncate font-mono text-[11px]">{pf}</span>
                  </button>
                  <button
                    type="button"
                    onClick={() => {
                      const next = pinnedFolders.filter((x) => x !== pf);
                      setPinnedFolders(next);
                      savePinnedFolders(next);
                    }}
                    className="opacity-0 transition-opacity group-hover:opacity-100"
                    style={{ color: "var(--text-muted)" }}
                    title="Unpin folder"
                    aria-label="Unpin folder"
                  >
                    <X className="h-3 w-3" />
                  </button>
                </div>
              ))}
            </div>
          </div>

          {/* Sidebar Footer Info */}
          <div
            className="space-y-1.5 p-3 text-[11px]"
            style={{
              borderTop: "1px solid var(--border)",
              backgroundColor: "var(--bg-surface)",
            }}
          >
            <div className="flex items-center justify-between gap-2">
              <span className="inline-flex items-center gap-1.5 font-medium" style={{ color: "var(--text-primary)" }}>
                {session.hosted ? (
                  <Cloud className="h-3.5 w-3.5" style={{ color: "var(--accent)" }} />
                ) : (
                  <HardDrive className="h-3.5 w-3.5" style={{ color: "var(--accent)" }} />
                )}
                {session.hosted ? "Cloud Workspace" : "Local Server"}
              </span>
              <span
                className="inline-flex items-center gap-1 font-mono text-[10px]"
                style={{ color: "var(--status-ok-text)" }}
              >
                <span className="h-1.5 w-1.5 rounded-full" style={{ backgroundColor: "var(--status-ok)" }} />
                READY
              </span>
            </div>
            <div
              className="truncate font-mono text-[10.5px]"
              style={{ color: "var(--text-muted)" }}
              title={resolvedFolder || `${session.host}:${session.port}`}
            >
              {resolvedFolder || `${session.host}:${session.port}`}
            </div>
          </div>
        </aside>

        {/* 3. Main Workspace Area (Fluid Remaining Width, Edge-to-Edge) */}
        <main className="tdb-safe-bottom flex min-h-0 min-w-0 flex-1 flex-col gap-4 overflow-y-auto p-3 sm:p-5">
          {/* Mobile quick navigation pills */}
          <div className="flex gap-1.5 overflow-x-auto md:hidden">
            {(
              [
                { id: "all", label: `All (${files.length})` },
                { id: "recent", label: `Recent (${recentDbs.length})` },
                { id: "temp", label: `Temp (${tempCount})` },
                { id: "pinned", label: `Pinned (${pinnedFolders.length})` },
              ] as const
            ).map((tab) => (
              <button
                key={tab.id}
                type="button"
                onClick={() => setSidebarFilter(tab.id)}
                className={`tdb-btn h-[28px] shrink-0 px-2.5 text-[11.5px] ${
                  sidebarFilter === tab.id ? "tdb-btn-primary" : ""
                }`}
              >
                {tab.label}
              </button>
            ))}
          </div>

          {/* Top Row — Quick Actions Grid (2 Equal Columns Side-by-Side) */}
          <div className="grid shrink-0 grid-cols-1 gap-4 lg:grid-cols-2">
            {/* Card 1: Open Existing Database */}
            <section className="tdb-panel flex flex-col justify-between gap-3 p-4">
              <div className="space-y-2.5">
                <div className="flex items-center justify-between gap-2">
                  <div className="flex items-center gap-2">
                    <FolderOpen className="h-4 w-4" style={{ color: "var(--accent)" }} />
                    <h2 className="m-0 text-[13px] font-semibold">Open Existing Database</h2>
                  </div>
                  <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
                    .db / .db.wal
                  </span>
                </div>

                <div className="flex flex-wrap items-center gap-2">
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
                    className="tdb-input min-w-[180px] flex-1 font-mono"
                  />
                  <button
                    type="button"
                    disabled={pickingNative || opening}
                    onClick={() => void handlePickNativeDbFile()}
                    className="tdb-btn h-[28px]"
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

              {/* Minimal Drag-and-Drop Zone */}
              <div
                role="button"
                tabIndex={0}
                onClick={() => void handlePickNativeDbFile()}
                onKeyDown={(e) => {
                  if (e.key === "Enter" || e.key === " ") {
                    e.preventDefault();
                    void handlePickNativeDbFile();
                  }
                }}
                onDragOver={(e) => {
                  e.preventDefault();
                  setIsDraggingFile(true);
                }}
                onDragLeave={() => setIsDraggingFile(false)}
                onDrop={(e) => {
                  e.preventDefault();
                  setIsDraggingFile(false);
                  void uploadLocalFiles(e.dataTransfer.files, true);
                }}
                className="flex cursor-pointer items-center justify-center gap-2 rounded-[6px] px-3 py-2.5 text-[11.5px] transition-colors"
                style={{
                  backgroundColor: isDraggingFile ? "var(--accent-tint)" : "var(--bg-subtle)",
                  border: `1px dashed ${isDraggingFile ? "var(--accent)" : "var(--border-strong)"}`,
                  color: isDraggingFile ? "var(--accent)" : "var(--text-secondary)",
                }}
              >
                <Upload className="h-3.5 w-3.5 shrink-0" />
                <span>
                  {isDraggingFile
                    ? "Drop .db file to upload and open"
                    : "Drag & drop a .db file here, or click to select from your computer"}
                </span>
              </div>
            </section>

            {/* Card 2: Create New Database */}
            <section className="tdb-panel flex flex-col justify-between gap-3 p-4">
              <div className="space-y-2.5">
                <div className="flex items-center justify-between gap-2">
                  <div className="flex items-center gap-2">
                    <FilePlus2 className="h-4 w-4" style={{ color: "var(--accent)" }} />
                    <h2 className="m-0 text-[13px] font-semibold">Create New Database</h2>
                  </div>
                  <span className="font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
                    Instant Workspace
                  </span>
                </div>

                <div className="flex flex-wrap items-center gap-2">
                  <input
                    type="text"
                    value={newDbName}
                    onChange={(e) => setNewDbName(e.target.value)}
                    onKeyDown={(e) => {
                      if (e.key === "Enter") handleCreateNew();
                    }}
                    placeholder="Optional new DB name (leave empty for Temporary DB)"
                    className="tdb-input min-w-[180px] flex-1 font-mono"
                  />
                  <button
                    type="button"
                    disabled={opening}
                    onClick={handleCreateNew}
                    className="tdb-btn tdb-btn-primary h-[28px] px-3.5"
                  >
                    <FilePlus2 className="h-3.5 w-3.5" />
                    {newDbName.trim() ? "Create Named DB" : "Create New Temp DB"}
                  </button>
                </div>
              </div>

              <div
                className="rounded-[6px] px-3 py-2.5 text-[11.5px] leading-relaxed"
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  border: "1px solid var(--border)",
                  color: "var(--text-secondary)",
                }}
              >
                Temporary databases are created in{" "}
                <code className="font-mono text-[11px]" style={{ color: "var(--text-primary)" }}>
                  ~/.tinydb/tmp/untitled_&lt;timestamp&gt;.db
                </code>{" "}
                and can be promoted to a permanent file anytime via{" "}
                <code className="font-mono text-[11px]" style={{ color: "var(--text-primary)" }}>
                  File → Save As...
                </code>
                .
              </div>
            </section>
          </div>

          {error && (
            <div
              className="shrink-0 rounded-[6px] px-3 py-2 text-[12px]"
              style={{
                backgroundColor: "var(--status-err-bg)",
                border: "1px solid var(--status-err-border)",
                color: "var(--status-err-text)",
              }}
            >
              {error}
            </div>
          )}

          {localPickedNote && (
            <div
              className="shrink-0 rounded-[6px] px-3 py-2 text-[12px]"
              style={{
                backgroundColor: "var(--bg-surface)",
                border: "1px solid var(--border)",
                color: "var(--text-secondary)",
              }}
            >
              {localPickedNote}
            </div>
          )}

          {/* Bottom Section — Full-Width Database Explorer (Fills Remaining Viewport Height) */}
          <section className="tdb-panel flex min-h-[280px] flex-1 flex-col overflow-hidden">
            {/* Explorer Toolbar Header */}
            <div
              className="flex flex-wrap items-center justify-between gap-2 px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              {/* Folder Path + Browse + Choose Folder + Pin */}
              <div className="flex min-w-[240px] flex-1 flex-wrap items-center gap-1.5">
                <input
                  type="text"
                  value={folderPath}
                  onChange={(e) => setFolderPath(e.target.value)}
                  onKeyDown={(e) => {
                    if (e.key === "Enter") void loadFolder(folderPath);
                  }}
                  placeholder="~/.tinydb/ or /path/to/folder"
                  className="tdb-input min-w-[180px] flex-1 font-mono text-[12px]"
                  aria-label="Browse folder path"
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
                <button
                  type="button"
                  onClick={togglePinCurrentFolder}
                  className="tdb-btn h-[28px] px-2"
                  title={isCurrentFolderPinned ? "Unpin this folder" : "Pin this folder to sidebar"}
                  aria-label={isCurrentFolderPinned ? "Unpin folder" : "Pin folder"}
                >
                  {isCurrentFolderPinned ? (
                    <PinOff className="h-3.5 w-3.5" style={{ color: "var(--accent)" }} />
                  ) : (
                    <Pin className="h-3.5 w-3.5" />
                  )}
                </button>
              </div>

              {/* Inline File Filter + List/Grid View Toggle */}
              <div className="flex items-center gap-2">
                <div className="relative w-[170px] sm:w-[200px]">
                  <Search
                    className="pointer-events-none absolute left-2.5 top-1/2 h-3 w-3 -translate-y-1/2"
                    style={{ color: "var(--text-muted)" }}
                  />
                  <input
                    type="text"
                    value={folderFilter}
                    onChange={(e) => setFolderFilter(e.target.value)}
                    placeholder="Filter files..."
                    className="tdb-input h-[28px] w-full pl-7 text-[12px]"
                  />
                </div>

                <div
                  role="group"
                  aria-label="Database list view mode"
                  className="inline-flex h-[28px] items-center rounded-[6px] p-0.5"
                  style={{
                    backgroundColor: "var(--bg-surface)",
                    border: "1px solid var(--border)",
                  }}
                >
                  <button
                    type="button"
                    onClick={() => setViewMode("list")}
                    aria-pressed={viewMode === "list"}
                    className="inline-flex h-full cursor-pointer items-center justify-center rounded-[4px] px-2 transition-colors"
                    style={{
                      backgroundColor: viewMode === "list" ? "var(--bg-active)" : "transparent",
                      color: viewMode === "list" ? "var(--accent)" : "var(--text-muted)",
                    }}
                    title="List view"
                  >
                    <List className="h-3.5 w-3.5" />
                  </button>
                  <button
                    type="button"
                    onClick={() => setViewMode("grid")}
                    aria-pressed={viewMode === "grid"}
                    className="inline-flex h-full cursor-pointer items-center justify-center rounded-[4px] px-2 transition-colors"
                    style={{
                      backgroundColor: viewMode === "grid" ? "var(--bg-active)" : "transparent",
                      color: viewMode === "grid" ? "var(--accent)" : "var(--text-muted)",
                    }}
                    title="Grid view"
                  >
                    <LayoutGrid className="h-3.5 w-3.5" />
                  </button>
                </div>
              </div>
            </div>

            {/* Explorer Content Area */}
            <div className="min-h-0 flex-1 overflow-auto">
              {sidebarFilter === "pinned" ? (
                pinnedFolders.length === 0 ? (
                  <div className="flex h-full min-h-[220px] flex-col items-center justify-center gap-3 p-6 text-center">
                    <div
                      className="flex h-10 w-10 items-center justify-center rounded-[8px]"
                      style={{
                        backgroundColor: "var(--bg-subtle)",
                        border: "1px solid var(--border)",
                        color: "var(--text-muted)",
                      }}
                    >
                      <Pin className="h-5 w-5" />
                    </div>
                    <div className="space-y-1">
                      <div className="text-[13.5px] font-semibold">No pinned folders yet</div>
                      <p className="m-0 text-[12px]" style={{ color: "var(--text-secondary)" }}>
                        Click the pin icon next to the folder path above to bookmark frequently used directories.
                      </p>
                    </div>
                  </div>
                ) : (
                  <div className="divide-y" style={{ borderColor: "var(--border)" }}>
                    {pinnedFolders.map((pf) => (
                      <div
                        key={pf}
                        className="flex items-center justify-between gap-3 px-4 py-3 transition-colors hover:bg-[var(--bg-hover)]"
                      >
                        <div className="flex min-w-0 items-center gap-2.5 font-mono text-[12px]">
                          <Folder className="h-4 w-4 shrink-0" style={{ color: "var(--accent)" }} />
                          <span className="truncate">{pf}</span>
                        </div>
                        <div className="flex items-center gap-2">
                          <button
                            type="button"
                            onClick={() => {
                              setSidebarFilter("all");
                              setFolderPath(pf);
                              void loadFolder(pf);
                            }}
                            className="tdb-btn h-[26px] px-2.5 text-[11.5px]"
                          >
                            Browse
                          </button>
                          <button
                            type="button"
                            onClick={() => {
                              const next = pinnedFolders.filter((x) => x !== pf);
                              setPinnedFolders(next);
                              savePinnedFolders(next);
                            }}
                            className="tdb-btn h-[26px] px-2 text-[11.5px]"
                            title="Unpin folder"
                          >
                            <PinOff className="h-3.5 w-3.5" />
                          </button>
                        </div>
                      </div>
                    ))}
                  </div>
                )
              ) : displayedFiles.length === 0 ? (
                /* Upgraded Empty State */
                <div className="flex h-full min-h-[240px] flex-col items-center justify-center gap-3.5 p-6 text-center">
                  <div
                    className="flex h-11 w-11 items-center justify-center rounded-[10px]"
                    style={{
                      backgroundColor: "var(--bg-subtle)",
                      border: "1px solid var(--border)",
                      color: "var(--text-muted)",
                    }}
                  >
                    <Database className="h-5 w-5" />
                  </div>
                  <div className="space-y-1.5">
                    <h3 className="m-0 text-[14px] font-semibold">
                      {loading
                        ? "Scanning folder for databases..."
                        : "No databases found in this folder"}
                    </h3>
                    <div
                      className="inline-block max-w-full truncate rounded-[6px] px-2.5 py-1 font-mono text-[11px]"
                      style={{
                        backgroundColor: "var(--bg-subtle)",
                        border: "1px solid var(--border)",
                        color: "var(--text-secondary)",
                      }}
                    >
                      {resolvedFolder || folderPath || "~/.tinydb/"}
                    </div>
                  </div>
                  {!loading && (
                    <div className="flex flex-wrap items-center justify-center gap-2 pt-1">
                      <button
                        type="button"
                        disabled={opening}
                        onClick={() => void handleOpenDb("", true)}
                        className="tdb-btn tdb-btn-primary h-[30px] px-3.5 text-[12px]"
                      >
                        <FilePlus2 className="h-3.5 w-3.5" />
                        Create New Temp DB
                      </button>
                      <button
                        type="button"
                        disabled={pickingNative}
                        onClick={() => void handlePickNativeFolder()}
                        className="tdb-btn h-[30px] px-3.5 text-[12px]"
                      >
                        <FolderOpen className="h-3.5 w-3.5" />
                        Choose Another Folder
                      </button>
                    </div>
                  )}
                </div>
              ) : viewMode === "list" ? (
                /* Full-Width Table View */
                <table className="w-full border-collapse text-left text-[12.5px]">
                  <thead className="sticky top-0 z-10">
                    <tr
                      style={{
                        backgroundColor: "var(--bg-subtle)",
                        borderBottom: "1px solid var(--border)",
                      }}
                    >
                      <th className="px-4 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                        Database File
                      </th>
                      <th className="w-32 px-4 py-2 font-semibold" style={{ color: "var(--text-secondary)" }}>
                        Size
                      </th>
                      <th
                        className="hidden w-52 px-4 py-2 font-semibold sm:table-cell"
                        style={{ color: "var(--text-secondary)" }}
                      >
                        Last Modified
                      </th>
                      <th className="w-28 px-4 py-2 text-right font-semibold" style={{ color: "var(--text-secondary)" }}>
                        Action
                      </th>
                    </tr>
                  </thead>
                  <tbody>
                    {displayedFiles.map((file) => {
                      const isSelected = selectedPath === file.fullPath;
                      return (
                        <tr
                          key={file.fullPath}
                          onClick={() => setSelectedPath(file.fullPath)}
                          onDoubleClick={() => void handleOpenDb(file.fullPath, false)}
                          className="cursor-pointer transition-colors hover:bg-[var(--bg-hover)]"
                          style={{
                            backgroundColor: isSelected ? "var(--bg-active)" : undefined,
                            borderBottom: "1px solid var(--border)",
                          }}
                        >
                          <td className="px-4 py-2.5 font-mono">
                            <div className="flex min-w-0 items-center gap-2.5">
                              <Database
                                className="h-4 w-4 shrink-0"
                                style={{ color: "var(--accent)" }}
                              />
                              <div className="min-w-0">
                                <div className="truncate font-medium" style={{ color: "var(--text-primary)" }}>
                                  {file.name}
                                </div>
                                <div
                                  className="truncate text-[10.5px]"
                                  style={{ color: "var(--text-muted)" }}
                                >
                                  {file.fullPath}
                                </div>
                              </div>
                            </div>
                          </td>
                          <td className="px-4 py-2.5 font-mono text-[12px]" style={{ color: "var(--text-secondary)" }}>
                            {file.sizeBytes > 0 ? formatBytes(file.sizeBytes) : "—"}
                          </td>
                          <td
                            className="hidden px-4 py-2.5 font-mono text-[12px] sm:table-cell"
                            style={{ color: "var(--text-secondary)" }}
                          >
                            {formatTimestamp(file.lastModifiedMs)}
                          </td>
                          <td className="px-4 py-2.5 text-right">
                            <button
                              type="button"
                              disabled={opening}
                              onClick={(e) => {
                                e.stopPropagation();
                                void handleOpenDb(file.fullPath, false);
                              }}
                              className="tdb-btn h-[26px] px-3 text-[11.5px]"
                            >
                              Open
                            </button>
                          </td>
                        </tr>
                      );
                    })}
                  </tbody>
                </table>
              ) : (
                /* Responsive Grid View */
                <div className="grid grid-cols-1 gap-3 p-4 sm:grid-cols-2 xl:grid-cols-3 2xl:grid-cols-4">
                  {displayedFiles.map((file) => {
                    const isSelected = selectedPath === file.fullPath;
                    return (
                      <div
                        key={file.fullPath}
                        onClick={() => setSelectedPath(file.fullPath)}
                        onDoubleClick={() => void handleOpenDb(file.fullPath, false)}
                        className="flex cursor-pointer flex-col justify-between gap-3 rounded-[8px] p-3.5 transition-colors hover:bg-[var(--bg-hover)]"
                        style={{
                          backgroundColor: isSelected ? "var(--bg-active)" : "var(--bg-subtle)",
                          border: `1px solid ${isSelected ? "var(--accent)" : "var(--border)"}`,
                        }}
                      >
                        <div className="flex items-start gap-2.5">
                          <div
                            className="flex h-8 w-8 shrink-0 items-center justify-center rounded-[6px]"
                            style={{
                              backgroundColor: "var(--bg-surface)",
                              border: "1px solid var(--border)",
                            }}
                          >
                            <Database className="h-4 w-4" style={{ color: "var(--accent)" }} />
                          </div>
                          <div className="min-w-0 flex-1">
                            <div className="truncate font-mono text-[12.5px] font-semibold">
                              {file.name}
                            </div>
                            <div
                              className="mt-0.5 truncate font-mono text-[10.5px]"
                              style={{ color: "var(--text-muted)" }}
                            >
                              {file.sizeBytes > 0 ? formatBytes(file.sizeBytes) : "—"} ·{" "}
                              {formatTimestamp(file.lastModifiedMs)}
                            </div>
                          </div>
                        </div>
                        <div className="flex justify-end">
                          <button
                            type="button"
                            disabled={opening}
                            onClick={(e) => {
                              e.stopPropagation();
                              void handleOpenDb(file.fullPath, false);
                            }}
                            className="tdb-btn tdb-btn-primary h-[26px] px-3 text-[11.5px]"
                          >
                            Open
                          </button>
                        </div>
                      </div>
                    );
                  })}
                </div>
              )}
            </div>
          </section>
        </main>
      </div>
    </div>
  );
}
