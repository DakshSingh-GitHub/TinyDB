"use client";

import React, { useCallback, useEffect, useRef, useState } from "react";
import { useRouter } from "next/navigation";
import {
  Play,
  PlaySquare,
  Save,
  Trash2,
  GitCommitHorizontal,
  Undo2,
  PlayCircle,
  X,
} from "lucide-react";
import { ThemeToggleButton, useTheme } from "./ThemeProvider";
import { SchemaExplorer } from "./SchemaExplorer";
import { SqlEditor } from "./SqlEditor";
import { ResultsPane, type OutputTab } from "./ResultsPane";
import { FolderDbPicker } from "./FolderDbPicker";
import {
  basenameOfPath,
  buildApiHeaders,
  loadSavedMessages,
  loadSqlDraft,
  loadWorkbenchPrefs,
  saveMessages,
  saveSqlDraft,
  saveWorkbenchPrefs,
  type ClientSessionState,
} from "@/lib/client-api";
import type { QueryResultPayload, SchemaInfo, WireEventLog } from "@/lib/types";

interface WorkbenchProps {
  session: ClientSessionState;
  onSessionChange: (next: ClientSessionState) => void;
  onLogout: () => void;
}

type MenuKey = "file" | "user" | "view" | "help" | null;
type ModalKey = "openDb" | "folder" | "saveAs" | "users" | "sqlRef" | "about" | null;

const DEFAULT_SQL = `-- Tdb Net SQL Workbench
-- Press Cmd/Ctrl+Enter to execute (selection if highlighted, otherwise all statements).

SELECT 1 AS status;
`;

export function Workbench({ session, onSessionChange, onLogout }: WorkbenchProps) {
  const router = useRouter();
  const { theme, toggleTheme } = useTheme();

  // Menus & Modals
  const [openMenu, setOpenMenu] = useState<MenuKey>(null);
  const [activeModal, setActiveModal] = useState<ModalKey>(null);
  const menubarRef = useRef<HTMLDivElement>(null);

  // Layout splitters
  const [showExplorer, setShowExplorer] = useState(true);
  const [showWireInspector, setShowWireInspector] = useState(false);
  const [sidebarWidth, setSidebarWidth] = useState(256);
  const [editorPercent, setEditorPercent] = useState(50);
  const rightPaneRef = useRef<HTMLDivElement>(null);
  const [draggingV, setDraggingV] = useState(false);
  const [draggingH, setDraggingH] = useState(false);

  // Connection & Schema state
  const [connStatus, setConnStatus] = useState<"CONNECTED" | "ERROR" | "OFFLINE">("CONNECTED");
  const [schema, setSchema] = useState<SchemaInfo | null>(null);
  const [schemaLoading, setSchemaLoading] = useState(false);

  // Editor & Output state (hydrated from localStorage per active DB)
  const [sql, setSql] = useState<string>(() => loadSqlDraft(session.activeDb, DEFAULT_SQL));
  const [draftRestored, setDraftRestored] = useState<boolean>(false);
  const textareaRef = useRef<HTMLTextAreaElement | null>(null);
  const [executing, setExecuting] = useState(false);
  const [outputTab, setOutputTab] = useState<OutputTab>("results");
  const [lastResultSet, setLastResultSet] = useState<QueryResultPayload | null>(null);
  const [messages, setMessages] = useState<QueryResultPayload[]>(() =>
    loadSavedMessages<QueryResultPayload>(session.activeDb)
  );
  const [wireLogs, setWireLogs] = useState<WireEventLog[]>([]);
  const [statusNote, setStatusNote] = useState<string>("Ready");

  // Restore layout prefs once on mount
  useEffect(() => {
    const prefs = loadWorkbenchPrefs();
    if (typeof prefs.sidebarWidth === "number") setSidebarWidth(prefs.sidebarWidth);
    if (typeof prefs.editorPercent === "number") setEditorPercent(prefs.editorPercent);
    if (typeof prefs.showExplorer === "boolean") setShowExplorer(prefs.showExplorer);
    if (typeof prefs.showWireInspector === "boolean") {
      setShowWireInspector(prefs.showWireInspector);
    }
  }, []);

  // Persist layout prefs when changed
  useEffect(() => {
    saveWorkbenchPrefs({ sidebarWidth, editorPercent, showExplorer, showWireInspector });
  }, [sidebarWidth, editorPercent, showExplorer, showWireInspector]);

  // Reload per-DB SQL draft and execution messages when switching databases
  useEffect(() => {
    const saved = loadSqlDraft(session.activeDb, DEFAULT_SQL);
    setSql(saved);
    setDraftRestored(saved !== DEFAULT_SQL);
    setMessages(loadSavedMessages<QueryResultPayload>(session.activeDb));
  }, [session.activeDb]);

  // Persist unsaved SQL queries to localStorage on every change
  const updateSql = useCallback(
    (next: string | ((prev: string) => string)) => {
      setSql((prev) => {
        const resolved = typeof next === "function" ? next(prev) : next;
        saveSqlDraft(session.activeDb, resolved);
        return resolved;
      });
    },
    [session.activeDb]
  );

  // Persist execution messages to localStorage
  useEffect(() => {
    saveMessages(session.activeDb, messages);
  }, [session.activeDb, messages]);

  // Save As modal state
  const [saveAsPath, setSaveAsPath] = useState("");
  const [saveAsError, setSaveAsError] = useState<string | null>(null);
  const [saving, setSaving] = useState(false);

  // Open Database modal state
  const [openDbPath, setOpenDbPath] = useState("");
  const [openDbError, setOpenDbError] = useState<string | null>(null);
  const [openingDb, setOpeningDb] = useState(false);

  const pushWireLog = useCallback(
    (op: string, status: "OK" | "ERROR", elapsedMs: number, detail: string) => {
      const now = new Date();
      const ts = now.toTimeString().slice(0, 8);
      setWireLogs((prev) => [
        {
          id: `${now.getTime()}-${Math.random().toString(36).slice(2, 7)}`,
          timestamp: ts,
          op,
          target: `${session.host}:${session.port}`,
          status,
          elapsedMs,
          detail,
        },
        ...prev.slice(0, 149),
      ]);
    },
    [session.host, session.port]
  );

  const refreshSchema = useCallback(async () => {
    setSchemaLoading(true);
    try {
      const res = await fetch("/api/db/schema", {
        method: "GET",
        headers: buildApiHeaders(session),
        cache: "no-store",
      });
      const data = (await res.json()) as {
        ok?: boolean;
        schema?: SchemaInfo;
        elapsedMs?: number;
        error?: string;
      };
      if (!data.ok || !data.schema) {
        setConnStatus("ERROR");
        pushWireLog("SCHEMA_INFO", "ERROR", data.elapsedMs ?? 0, data.error || "Schema error");
        return;
      }
      setConnStatus("CONNECTED");
      setSchema(data.schema);
      pushWireLog(
        "SCHEMA_INFO",
        "OK",
        data.elapsedMs ?? 0,
        `${data.schema.tables.length} table(s), ${data.schema.indexes.length} index(es)`
      );
      if (
        data.schema.activePath &&
        (data.schema.activePath !== session.activeDb ||
          data.schema.isTemporary !== session.isTemporary)
      ) {
        onSessionChange({
          ...session,
          activeDb: data.schema.activePath,
          isTemporary: data.schema.isTemporary,
        });
      }
    } catch (err) {
      setConnStatus("OFFLINE");
      pushWireLog(
        "SCHEMA_INFO",
        "ERROR",
        0,
        err instanceof Error ? err.message : "Network error"
      );
    } finally {
      setSchemaLoading(false);
    }
  }, [session, onSessionChange, pushWireLog]);

  useEffect(() => {
    void refreshSchema();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [session.activeDb]);

  // Close dropdown menu on outside click or Escape
  useEffect(() => {
    const onDocClick = (e: MouseEvent) => {
      if (menubarRef.current && !menubarRef.current.contains(e.target as Node)) {
        setOpenMenu(null);
      }
    };
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        setOpenMenu(null);
        setActiveModal(null);
      }
    };
    document.addEventListener("mousedown", onDocClick);
    document.addEventListener("keydown", onKeyDown);
    return () => {
      document.removeEventListener("mousedown", onDocClick);
      document.removeEventListener("keydown", onKeyDown);
    };
  }, []);

  // Splitter dragging handlers
  useEffect(() => {
    if (!draggingV && !draggingH) return;
    const onMove = (e: MouseEvent) => {
      if (draggingV) {
        const clamped = Math.max(180, Math.min(480, e.clientX));
        setSidebarWidth(clamped);
      }
      if (draggingH && rightPaneRef.current) {
        const rect = rightPaneRef.current.getBoundingClientRect();
        if (rect.height > 0) {
          const pct = ((e.clientY - rect.top) / rect.height) * 100;
          setEditorPercent(Math.max(20, Math.min(80, pct)));
        }
      }
    };
    const onUp = () => {
      setDraggingV(false);
      setDraggingH(false);
    };
    window.addEventListener("mousemove", onMove);
    window.addEventListener("mouseup", onUp);
    return () => {
      window.removeEventListener("mousemove", onMove);
      window.removeEventListener("mouseup", onUp);
    };
  }, [draggingV, draggingH]);

  // Save / Checkpoint handler
  const handleSaveCheckpoint = useCallback(async () => {
    if (session.isTemporary) {
      setSaveAsPath(
        session.activeDb
          .replace(/\/tmp\/untitled_\d+\.db$/i, "/saved.db")
      );
      setSaveAsError(null);
      setActiveModal("saveAs");
      return;
    }
    setSaving(true);
    setStatusNote("Checkpointing database...");
    try {
      const res = await fetch("/api/db/save", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({}),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        message?: string;
        elapsedMs?: number;
        error?: string;
      };
      if (!data.ok) {
        setStatusNote(`Save failed: ${data.error || "Unknown error"}`);
        pushWireLog("CHECKPOINT", "ERROR", data.elapsedMs ?? 0, data.error || "Error");
        return;
      }
      setStatusNote(`${data.message || "Checkpoint completed"} (${data.elapsedMs ?? 0}ms)`);
      pushWireLog("CHECKPOINT", "OK", data.elapsedMs ?? 0, data.message || "Checkpoint completed");
      void refreshSchema();
    } catch (err) {
      setStatusNote(err instanceof Error ? err.message : "Checkpoint failed");
    } finally {
      setSaving(false);
    }
  }, [session, pushWireLog, refreshSchema]);

  // Cmd/Ctrl+S shortcut
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "s") {
        e.preventDefault();
        void handleSaveCheckpoint();
      }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [handleSaveCheckpoint]);

  const handleOpenDatabaseFile = async (targetPath: string) => {
    const trimmed = targetPath.trim();
    if (!trimmed) {
      setOpenDbError("Enter or choose a .db file path.");
      return;
    }
    setOpenDbError(null);
    setOpeningDb(true);
    try {
      const res = await fetch("/api/db/open", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath: trimmed, createIfMissing: false }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
        elapsedMs?: number;
        error?: string;
      };
      if (!data.ok || !data.activePath) {
        setOpenDbError(data.error || "Failed to open database");
        pushWireLog("OPEN_DB", "ERROR", data.elapsedMs ?? 0, data.error || "Error");
        return;
      }
      pushWireLog("OPEN_DB", "OK", data.elapsedMs ?? 0, data.activePath);
      onSessionChange({
        ...session,
        activeDb: data.activePath,
        isTemporary: Boolean(data.isTemporary),
      });
      setLastResultSet(null);
      setStatusNote(`Opened ${data.activePath}`);
      setActiveModal(null);
    } catch (err) {
      setOpenDbError(err instanceof Error ? err.message : "Failed to open database");
    } finally {
      setOpeningDb(false);
    }
  };

  const handleBrowseDbFileForModal = async () => {
    setOpenDbError(null);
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
        error?: string;
      };
      if (data.ok && data.path) {
        setOpenDbPath(data.path);
        void handleOpenDatabaseFile(data.path);
      } else if (!data.cancelled && data.error) {
        setOpenDbError(data.error);
      }
    } catch {
      setOpenDbError("Unable to open native file picker. Paste the full .db path instead.");
    }
  };

  const handleSaveAsSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setSaveAsError(null);
    const trimmed = saveAsPath.trim();
    if (!trimmed) {
      setSaveAsError("Enter a destination .db file path.");
      return;
    }
    setSaving(true);
    try {
      const res = await fetch("/api/db/save", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ targetDbPath: trimmed }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
        elapsedMs?: number;
        error?: string;
      };
      if (!data.ok || !data.activePath) {
        setSaveAsError(data.error || "Save As failed");
        pushWireLog("SAVE_AS", "ERROR", data.elapsedMs ?? 0, data.error || "Error");
        return;
      }
      pushWireLog("SAVE_AS", "OK", data.elapsedMs ?? 0, data.activePath);
      saveSqlDraft(data.activePath, sql);
      saveMessages(data.activePath, messages);
      onSessionChange({
        ...session,
        activeDb: data.activePath,
        isTemporary: Boolean(data.isTemporary),
      });
      setStatusNote(`Saved to ${data.activePath}`);
      setActiveModal(null);
      void refreshSchema();
    } catch (err) {
      setSaveAsError(err instanceof Error ? err.message : "Save As failed");
    } finally {
      setSaving(false);
    }
  };

  // Run single statement (used by Run Selected & Tx controls)
  const executeSingleSql = useCallback(
    async (statement: string) => {
      const trimmed = statement.trim();
      if (!trimmed) return;
      setExecuting(true);
      setStatusNote("Executing query...");
      try {
        const res = await fetch("/api/query", {
          method: "POST",
          headers: buildApiHeaders(session),
          body: JSON.stringify({ sql: trimmed }),
        });
        const data = (await res.json()) as {
          ok?: boolean;
          result?: QueryResultPayload;
          wallMs?: number;
          error?: string;
        };

        if (!data.result) {
          const errPayload: QueryResultPayload = {
            kind: "error",
            sql: trimmed,
            message: data.error || "Query failed",
            elapsedMs: data.wallMs ?? 0,
          };
          setMessages((prev) => [errPayload, ...prev]);
          setOutputTab("messages");
          setConnStatus("ERROR");
          setStatusNote(errPayload.message || "Error");
          pushWireLog("QUERY", "ERROR", data.wallMs ?? 0, errPayload.message || "Error");
          return;
        }

        const r = data.result;
        setConnStatus("CONNECTED");
        setMessages((prev) => [r, ...prev]);

        if (r.kind === "result_set") {
          setLastResultSet(r);
          setOutputTab("results");
          setStatusNote(
            `${r.rows?.length ?? 0} row(s) (${r.usedIndex ? "INDEX SCAN" : "SEQ SCAN"}) in ${r.elapsedMs.toFixed(2)} ms`
          );
          pushWireLog("QUERY", "OK", r.elapsedMs, `RESULT_SET (${r.rows?.length ?? 0} rows)`);
        } else if (r.kind === "update_ok") {
          setOutputTab("messages");
          setStatusNote(`${r.message || "OK"} (${r.elapsedMs.toFixed(2)} ms)`);
          pushWireLog("QUERY", "OK", r.elapsedMs, r.message || "UPDATE_OK");
          if (/\b(create|drop|alter)\b/i.test(trimmed)) {
            void refreshSchema();
          }
        } else {
          setOutputTab("messages");
          setStatusNote(`Error: ${r.message || "Query failed"}`);
          pushWireLog("QUERY", "ERROR", r.elapsedMs, r.message || "ERROR");
        }
      } catch (err) {
        setConnStatus("OFFLINE");
        const msg = err instanceof Error ? err.message : "Network error";
        setMessages((prev) => [
          { kind: "error", sql: trimmed, message: msg, elapsedMs: 0 },
          ...prev,
        ]);
        setOutputTab("messages");
        setStatusNote(msg);
      } finally {
        setExecuting(false);
      }
    },
    [session, pushWireLog, refreshSchema]
  );

  // Run All statements sequentially via /api/query/batch
  const handleRunAll = useCallback(async () => {
    if (!sql.trim()) return;
    setExecuting(true);
    setStatusNote("Executing script...");
    try {
      const res = await fetch("/api/query/batch", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ sql, stopOnError: true }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        results?: QueryResultPayload[];
        statementCount?: number;
        executedCount?: number;
        totalMs?: number;
        error?: string;
      };

      if (!data.results) {
        const msg = data.error || "Batch execution failed";
        setMessages((prev) => [{ kind: "error", message: msg, elapsedMs: data.totalMs ?? 0 }, ...prev]);
        setOutputTab("messages");
        setStatusNote(msg);
        pushWireLog("QUERY_BATCH", "ERROR", data.totalMs ?? 0, msg);
        return;
      }

      setConnStatus("CONNECTED");
      const batchResults = data.results;
      setMessages((prev) => [...[...batchResults].reverse(), ...prev]);

      let latestRs: QueryResultPayload | null = null;
      let hasError = false;
      let sawDdl = false;
      for (const r of batchResults) {
        if (r.kind === "result_set") latestRs = r;
        if (r.kind === "error") hasError = true;
        if (r.sql && /\b(create|drop|alter)\b/i.test(r.sql)) sawDdl = true;
      }

      if (latestRs) {
        setLastResultSet(latestRs);
      }
      setOutputTab(hasError ? "messages" : latestRs ? "results" : "messages");
      setStatusNote(
        `Executed ${data.executedCount ?? batchResults.length}/${data.statementCount ?? batchResults.length} statement(s) in ${(data.totalMs ?? 0).toFixed(2)} ms`
      );
      pushWireLog(
        "QUERY_BATCH",
        hasError ? "ERROR" : "OK",
        data.totalMs ?? 0,
        `${batchResults.length} statement(s)`
      );
      if (sawDdl) {
        void refreshSchema();
      }
    } catch (err) {
      setConnStatus("OFFLINE");
      setStatusNote(err instanceof Error ? err.message : "Batch failed");
    } finally {
      setExecuting(false);
    }
  }, [sql, session, pushWireLog, refreshSchema]);

  const handleRunSelectedButton = () => {
    const el = textareaRef.current;
    if (el && el.selectionStart !== el.selectionEnd) {
      const selected = sql.slice(el.selectionStart, el.selectionEnd).trim();
      if (selected) {
        void executeSingleSql(selected);
        return;
      }
    }
    // Fallback to entire editor text if no selection is highlighted
    void executeSingleSql(sql);
  };

  const handleNewTempDb = async () => {
    setOpenMenu(null);
    setStatusNote("Creating temporary database...");
    try {
      const res = await fetch("/api/db/open", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath: "", createIfMissing: true }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
        elapsedMs?: number;
        error?: string;
      };
      if (data.ok && data.activePath) {
        pushWireLog("OPEN_DB", "OK", data.elapsedMs ?? 0, `${data.activePath} [TEMP]`);
        onSessionChange({
          ...session,
          activeDb: data.activePath,
          isTemporary: Boolean(data.isTemporary),
        });
        setLastResultSet(null);
        setStatusNote(`Created temporary database ${basenameOfPath(data.activePath)}`);
      } else {
        setStatusNote(data.error || "Failed to create temporary database");
      }
    } catch (err) {
      setStatusNote(err instanceof Error ? err.message : "Failed to create database");
    }
  };

  const handleInsertTableQuery = (tableName: string) => {
    const query = `SELECT * FROM ${tableName} LIMIT 100;`;
    updateSql((prev) => (prev.trim() ? `${prev.trimEnd()}\n\n${query}\n` : `${query}\n`));
  };

  const menuItemClass =
    "flex w-full items-center justify-between px-3 py-1.5 text-left text-[12px] hover:bg-[var(--bg-active)]";

  return (
    <div
      className="flex h-full flex-col overflow-hidden"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {/* Top Menubar */}
      <header
        ref={menubarRef}
        className="flex h-8 shrink-0 items-center justify-between px-2 select-none"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        {/* Left: App title + Real Dropdown Menus */}
        <div className="flex h-full items-center gap-0.5">
          <span className="mr-2 px-1.5 text-[12px] font-bold tracking-tight">Tdb Net</span>

          {/* File Menu */}
          <div className="relative h-full">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "file" ? null : "file")}
              className="h-full px-2.5 text-[12px]"
              style={{
                backgroundColor: openMenu === "file" ? "var(--bg-active)" : "transparent",
              }}
            >
              File
            </button>
            {openMenu === "file" && (
              <div
                className="absolute left-0 top-full z-40 w-56 py-1"
                style={{
                  backgroundColor: "var(--bg-surface)",
                  border: "1px solid var(--border)",
                  borderRadius: "2px",
                }}
              >
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setOpenDbPath("");
                    setOpenDbError(null);
                    setActiveModal("openDb");
                  }}
                >
                  <span>Open Database...</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setActiveModal("folder");
                  }}
                >
                  <span>Open Folder...</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => void handleNewTempDb()}
                >
                  <span>New Database</span>
                  <span className="font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
                    TEMP
                  </span>
                </button>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    void handleSaveCheckpoint();
                  }}
                >
                  <span>Save / Checkpoint</span>
                  <span className="font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
                    Cmd+S
                  </span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setSaveAsPath(session.activeDb);
                    setSaveAsError(null);
                    setActiveModal("saveAs");
                  }}
                >
                  <span>Save As...</span>
                </button>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    onSessionChange({ ...session, activeDb: "", isTemporary: false });
                  }}
                >
                  <span>Close Database</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    onLogout();
                  }}
                >
                  <span>Logout</span>
                </button>
              </div>
            )}
          </div>

          {/* User Menu */}
          <div className="relative h-full">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "user" ? null : "user")}
              className="h-full px-2.5 text-[12px]"
              style={{
                backgroundColor: openMenu === "user" ? "var(--bg-active)" : "transparent",
              }}
            >
              User
            </button>
            {openMenu === "user" && (
              <div
                className="absolute left-0 top-full z-40 w-56 py-1"
                style={{
                  backgroundColor: "var(--bg-surface)",
                  border: "1px solid var(--border)",
                  borderRadius: "2px",
                }}
              >
                <div
                  className="px-3 py-1.5 font-mono text-[11px]"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Current User ({session.user}) — {session.role}
                </div>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setActiveModal("users");
                  }}
                >
                  <span>Manage Users</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    onLogout();
                  }}
                >
                  <span>Switch User</span>
                </button>
              </div>
            )}
          </div>

          {/* View Menu */}
          <div className="relative h-full">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "view" ? null : "view")}
              className="h-full px-2.5 text-[12px]"
              style={{
                backgroundColor: openMenu === "view" ? "var(--bg-active)" : "transparent",
              }}
            >
              View
            </button>
            {openMenu === "view" && (
              <div
                className="absolute left-0 top-full z-40 w-56 py-1"
                style={{
                  backgroundColor: "var(--bg-surface)",
                  border: "1px solid var(--border)",
                  borderRadius: "2px",
                }}
              >
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setShowExplorer((v) => !v);
                    setOpenMenu(null);
                  }}
                >
                  <span>Toggle Explorer</span>
                  <span className="font-mono text-[10px]">{showExplorer ? "ON" : "OFF"}</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    const next = !showWireInspector;
                    setShowWireInspector(next);
                    if (next) setOutputTab("wire");
                    else if (outputTab === "wire") setOutputTab("results");
                    setOpenMenu(null);
                  }}
                >
                  <span>Toggle Wire Inspector</span>
                  <span className="font-mono text-[10px]">{showWireInspector ? "ON" : "OFF"}</span>
                </button>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    toggleTheme();
                    setOpenMenu(null);
                  }}
                >
                  <span>Light / Dark Classic Theme</span>
                  <span className="font-mono text-[10px]">{theme.toUpperCase()}</span>
                </button>
              </div>
            )}
          </div>

          {/* Help Menu */}
          <div className="relative h-full">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "help" ? null : "help")}
              className="h-full px-2.5 text-[12px]"
              style={{
                backgroundColor: openMenu === "help" ? "var(--bg-active)" : "transparent",
              }}
            >
              Help
            </button>
            {openMenu === "help" && (
              <div
                className="absolute left-0 top-full z-40 w-64 py-1"
                style={{
                  backgroundColor: "var(--bg-surface)",
                  border: "1px solid var(--border)",
                  borderRadius: "2px",
                }}
              >
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setActiveModal("sqlRef");
                  }}
                >
                  <span>SQL Reference</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    router.push("/install");
                  }}
                >
                  <span>Vercel &amp; Port 9090 Tunnel Guide (/install)</span>
                </button>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setActiveModal("about");
                  }}
                >
                  <span>About Tdb Net</span>
                </button>
              </div>
            )}
          </div>
        </div>

        {/* Right: Connection Badge + Theme Toggle */}
        <div className="flex items-center gap-2">
          <span className="font-mono text-[11px]" style={{ color: "var(--text-secondary)" }}>
            {session.user}@{session.host}:{session.port}
          </span>
          <span
            className="px-1.5 py-0.5 font-mono text-[10px] font-semibold"
            style={{
              backgroundColor:
                connStatus === "CONNECTED" ? "var(--status-ok-bg)" : "var(--status-err-bg)",
              color:
                connStatus === "CONNECTED" ? "var(--status-ok-text)" : "var(--status-err-text)",
              border: `1px solid ${connStatus === "CONNECTED" ? "var(--status-ok)" : "var(--status-err)"}`,
              borderRadius: "2px",
            }}
          >
            {connStatus}
          </span>
          <ThemeToggleButton className="h-[22px] px-2 text-[11px]" />
        </div>
      </header>

      {/* Main Split Body */}
      <div className="flex min-h-0 flex-1 overflow-hidden">
        {/* Left Sidebar */}
        {showExplorer && (
          <>
            <div style={{ width: sidebarWidth }} className="h-full min-h-0 shrink-0">
              <SchemaExplorer
                schema={schema}
                loading={schemaLoading}
                onRefresh={() => void refreshSchema()}
                onInsertTableQuery={handleInsertTableQuery}
              />
            </div>
            <div
              onMouseDown={() => setDraggingV(true)}
              className={`tdb-splitter-v ${draggingV ? "dragging" : ""}`}
              title="Drag to resize Schema Explorer"
            />
          </>
        )}

        {/* Right Content: Vertically Split Editor + Results */}
        <div ref={rightPaneRef} className="flex min-h-0 min-w-0 flex-1 flex-col overflow-hidden">
          {/* Top Half: SQL Query Editor */}
          <div
            style={{ height: `${editorPercent}%` }}
            className="flex min-h-0 flex-col overflow-hidden"
          >
            {/* SQL Toolbar */}
            <div
              className="flex h-9 shrink-0 items-center justify-between gap-2 px-2"
              style={{
                backgroundColor: "var(--bg-menubar)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <div className="flex items-center gap-1.5">
                <button
                  type="button"
                  disabled={executing}
                  onClick={() => void handleRunAll()}
                  className="tdb-btn tdb-btn-primary"
                  title="Split and execute all statements sequentially"
                >
                  <Play className="h-3.5 w-3.5" />
                  Run All
                </button>
                <button
                  type="button"
                  disabled={executing}
                  onClick={handleRunSelectedButton}
                  className="tdb-btn"
                  title="Execute highlighted SQL selection (Cmd/Ctrl+Enter)"
                >
                  <PlaySquare className="h-3.5 w-3.5" />
                  Run Selected
                </button>

                <div className="mx-1 h-4 w-px" style={{ backgroundColor: "var(--border-strong)" }} />

                <button
                  type="button"
                  disabled={executing}
                  onClick={() => void executeSingleSql("BEGIN;")}
                  className="tdb-btn"
                >
                  <PlayCircle className="h-3.5 w-3.5" />
                  Begin Tx
                </button>
                <button
                  type="button"
                  disabled={executing}
                  onClick={() => void executeSingleSql("COMMIT;")}
                  className="tdb-btn"
                >
                  <GitCommitHorizontal className="h-3.5 w-3.5" />
                  Commit
                </button>
                <button
                  type="button"
                  disabled={executing}
                  onClick={() => void executeSingleSql("ROLLBACK;")}
                  className="tdb-btn"
                >
                  <Undo2 className="h-3.5 w-3.5" />
                  Rollback
                </button>

                <div className="mx-1 h-4 w-px" style={{ backgroundColor: "var(--border-strong)" }} />

                <button
                  type="button"
                  disabled={saving}
                  onClick={() => void handleSaveCheckpoint()}
                  className="tdb-btn"
                  title="Checkpoint database or Save As if TEMP (Cmd/Ctrl+S)"
                >
                  <Save className="h-3.5 w-3.5" />
                  {session.isTemporary ? "Save As..." : "Save"}
                </button>
                <button
                  type="button"
                  onClick={() => {
                    updateSql("");
                    setStatusNote("Editor cleared (saved to localStorage)");
                  }}
                  className="tdb-btn"
                  title="Clear SQL editor"
                >
                  <Trash2 className="h-3.5 w-3.5" />
                  Clear
                </button>
              </div>

              <span className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
                {draftRestored ? "Draft persisted • " : "Auto-saved • "}Cmd/Ctrl+Enter
              </span>
            </div>

            <SqlEditor
              value={sql}
              onChange={(next) => updateSql(next)}
              onRunAll={() => void handleRunAll()}
              onRunSelected={(sel) => void executeSingleSql(sel)}
              textareaRef={textareaRef}
              schema={schema}
            />
          </div>

          {/* Draggable Horizontal Splitter */}
          <div
            onMouseDown={() => setDraggingH(true)}
            className={`tdb-splitter-h ${draggingH ? "dragging" : ""}`}
            title="Drag to resize SQL Editor and Results Pane"
          />

          {/* Bottom Half: Preview / Output Pane */}
          <div className="min-h-0 flex-1 overflow-hidden">
            <ResultsPane
              activeTab={outputTab}
              onSelectTab={setOutputTab}
              showWireInspector={showWireInspector}
              lastResultSet={lastResultSet}
              messages={messages}
              schema={schema}
              wireLogs={wireLogs}
              session={session}
              onSessionChange={onSessionChange}
              onRefreshSchema={refreshSchema}
              onRunEditorSql={handleRunAll}
              onOpenSaveAs={() => {
                setSaveAsPath(session.activeDb);
                setSaveAsError(null);
                setActiveModal("saveAs");
              }}
            />
          </div>
        </div>
      </div>

      {/* Status Bar */}
      <footer
        className="flex h-6 shrink-0 items-center justify-between px-3 font-mono text-[11px]"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderTop: "1px solid var(--border)",
          color: "var(--text-secondary)",
        }}
      >
        <span className="truncate">{statusNote}</span>
        <span className="shrink-0">
          {basenameOfPath(session.activeDb)}
          {session.isTemporary ? " [TEMP]" : ""}
        </span>
      </footer>

      {/* Modal: Open Database */}
      {activeModal === "openDb" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div
            className="w-full max-w-[480px]"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              borderRadius: "2px",
            }}
          >
            <div
              className="flex items-center justify-between px-3 py-2"
              style={{
                backgroundColor: "var(--bg-menubar)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Open Database (.db)</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn h-[22px] px-1.5"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <form
              onSubmit={(e) => {
                e.preventDefault();
                void handleOpenDatabaseFile(openDbPath);
              }}
              className="space-y-3 p-4"
            >
              <div>
                <label
                  htmlFor="tdb-open-db-path"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Database File Path (.db)
                </label>
                <div className="flex gap-1.5">
                  <input
                    id="tdb-open-db-path"
                    type="text"
                    value={openDbPath}
                    onChange={(e) => setOpenDbPath(e.target.value)}
                    placeholder="/Users/you/path/to/database.db"
                    className="tdb-input flex-1 font-mono"
                  />
                  <button
                    type="button"
                    disabled={openingDb}
                    onClick={() => void handleBrowseDbFileForModal()}
                    className="tdb-btn h-[28px]"
                  >
                    Choose .db File...
                  </button>
                </div>
              </div>
              {openDbError && (
                <div
                  className="p-2 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err)",
                    color: "var(--status-err-text)",
                    borderRadius: "2px",
                  }}
                >
                  {openDbError}
                </div>
              )}
              <div className="flex justify-end gap-2">
                <button
                  type="button"
                  onClick={() => setActiveModal(null)}
                  className="tdb-btn"
                >
                  Cancel
                </button>
                <button
                  type="submit"
                  disabled={openingDb || !openDbPath.trim()}
                  className="tdb-btn tdb-btn-primary"
                >
                  {openingDb ? "Opening..." : "Open Database"}
                </button>
              </div>
            </form>
          </div>
        </div>
      )}

      {/* Modal: Open Folder / New DB */}
      {activeModal === "folder" && (
        <FolderDbPicker
          session={session}
          isModal
          onClose={() => setActiveModal(null)}
          onOpened={(activePath, isTemporary) => {
            onSessionChange({ ...session, activeDb: activePath, isTemporary });
            setActiveModal(null);
            setLastResultSet(null);
            setStatusNote(`Opened ${activePath}`);
          }}
          onWireEvent={pushWireLog}
        />
      )}

      {/* Modal: Save As */}
      {activeModal === "saveAs" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div
            className="w-full max-w-[460px]"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              borderRadius: "2px",
            }}
          >
            <div
              className="flex items-center justify-between px-3 py-2"
              style={{
                backgroundColor: "var(--bg-menubar)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Save Database As</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn h-[22px] px-1.5"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <form onSubmit={handleSaveAsSubmit} className="space-y-3 p-4">
              <div>
                <label
                  htmlFor="tdb-save-as-path"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Target Database Path (.db)
                </label>
                <input
                  id="tdb-save-as-path"
                  type="text"
                  value={saveAsPath}
                  onChange={(e) => setSaveAsPath(e.target.value)}
                  placeholder="~/.tinydb/my_project.db"
                  className="tdb-input w-full font-mono"
                />
                <p className="mt-1 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  Checkpoints the active engine, moves the database file to the target path, and
                  reopens it as a permanent file.
                </p>
              </div>
              {saveAsError && (
                <div
                  className="p-2 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err)",
                    color: "var(--status-err-text)",
                    borderRadius: "2px",
                  }}
                >
                  {saveAsError}
                </div>
              )}
              <div className="flex justify-end gap-2">
                <button
                  type="button"
                  onClick={() => setActiveModal(null)}
                  className="tdb-btn"
                >
                  Cancel
                </button>
                <button
                  type="submit"
                  disabled={saving}
                  className="tdb-btn tdb-btn-primary"
                >
                  {saving ? "Saving..." : "Save As"}
                </button>
              </div>
            </form>
          </div>
        </div>
      )}

      {/* Modal: Manage Users */}
      {activeModal === "users" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div
            className="w-full max-w-[460px]"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              borderRadius: "2px",
            }}
          >
            <div
              className="flex items-center justify-between px-3 py-2"
              style={{
                backgroundColor: "var(--bg-menubar)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">User Session &amp; Credentials</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn h-[22px] px-1.5"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-3 p-4 text-[12px]">
              <div className="grid grid-cols-2 gap-2 font-mono">
                <div style={{ color: "var(--text-secondary)" }}>Username:</div>
                <div>{session.user}</div>
                <div style={{ color: "var(--text-secondary)" }}>Role:</div>
                <div>{session.role}</div>
                <div style={{ color: "var(--text-secondary)" }}>Server Target:</div>
                <div>
                  {session.host}:{session.port}
                </div>
                <div style={{ color: "var(--text-secondary)" }}>Auth Store:</div>
                <div>~/.tinydb/master.auth (0600)</div>
              </div>
              <div className="flex justify-end gap-2 pt-2" style={{ borderTop: "1px solid var(--border)" }}>
                <button
                  type="button"
                  onClick={() => {
                    setActiveModal(null);
                    onLogout();
                  }}
                  className="tdb-btn"
                >
                  Switch User
                </button>
                <button
                  type="button"
                  onClick={() => setActiveModal(null)}
                  className="tdb-btn tdb-btn-primary"
                >
                  Close
                </button>
              </div>
            </div>
          </div>
        </div>
      )}

      {/* Modal: SQL Reference */}
      {activeModal === "sqlRef" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div
            className="w-full max-w-[540px]"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              borderRadius: "2px",
            }}
          >
            <div
              className="flex items-center justify-between px-3 py-2"
              style={{
                backgroundColor: "var(--bg-menubar)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">TinyDB SQL Reference</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn h-[22px] px-1.5"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-2 p-4 font-mono text-[11.5px]">
              <div>CREATE TABLE users (id INT PRIMARY KEY, name VARCHAR, score DOUBLE, active BOOL);</div>
              <div>CREATE INDEX idx_users_name ON users (name);</div>
              <div>INSERT INTO users VALUES (1, &apos;Alice&apos;, 98.5, TRUE);</div>
              <div>SELECT id, name, score FROM users WHERE id = 1 ORDER BY id ASC LIMIT 100;</div>
              <div>UPDATE users SET score = 99.0 WHERE id = 1;</div>
              <div>DELETE FROM users WHERE id = 1;</div>
              <div>BEGIN; ... COMMIT; / ROLLBACK;</div>
              <div>BEGIN ISOLATION LEVEL SERIALIZABLE;</div>
            </div>
          </div>
        </div>
      )}

      {/* Modal: About */}
      {activeModal === "about" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div
            className="w-full max-w-[400px]"
            style={{
              backgroundColor: "var(--bg-surface)",
              border: "1px solid var(--border)",
              borderRadius: "2px",
            }}
          >
            <div
              className="flex items-center justify-between px-3 py-2"
              style={{
                backgroundColor: "var(--bg-menubar)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">About Tdb Net</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn h-[22px] px-1.5"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-2 p-4 text-[12px]">
              <div className="font-semibold">Tdb Net v1.0</div>
              <div style={{ color: "var(--text-secondary)" }}>
                Classic desktop-style SQL workbench for TinyDB over the binary TCP wire protocol
                (port 9090), compatible with localhost and Vercel deployments.
              </div>
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
