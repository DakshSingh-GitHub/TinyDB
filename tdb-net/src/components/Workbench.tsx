"use client";

import React, { useCallback, useEffect, useRef, useState } from "react";
import { useRouter } from "next/navigation";
import {
  Download,
  FileDown,
  PanelLeft,
  Play,
  PlaySquare,
  Save,
  Trash2,
  Plus,
  X,
} from "lucide-react";
import { useTheme } from "./ThemeProvider";
import { TinyDBLogo } from "./TinyDBLogo";
import { UserMenu } from "./UserMenu";
import {
  DEFAULT_USER_SETTINGS,
  loadUserSettings,
  SETTINGS_CHANGED_EVENT,
  type UserSettings,
} from "@/lib/user-settings";
import { SchemaExplorer } from "./SchemaExplorer";
import { SqlEditor } from "./SqlEditor";
import { ResultsPane, type OutputTab } from "./ResultsPane";
import { FolderDbPicker } from "./FolderDbPicker";
import {
  basenameOfPath,
  buildApiHeaders,
  formatBytes,
  getOrCreateDeviceId,
  loadDeviceAuthBackup,
  loadSavedMessages,
  loadSqlDraft,
  loadWorkbenchPrefs,
  saveDeviceAuthBackup,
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

interface QueryTab {
  id: string;
  title: string;
  sql: string;
}

type MenuKey = "file" | "database" | "user" | "view" | "help" | null;
type ModalKey =
  | "openDb"
  | "folder"
  | "saveAs"
  | "users"
  | "createUser"
  | "showDbUsers"
  | "createDbUser"
  | "switchDbUser"
  | "sqlRef"
  | "about"
  | "connInfo"
  | null;

interface DbUserSummary {
  username: string;
  role: string;
  allowedTables: string[];
}

const DEFAULT_SQL = `-- Tdb Net SQL Workbench
-- Press Cmd/Ctrl+Enter to execute all statements, or Cmd/Ctrl+Shift+Enter for selection.

SELECT 1 AS status;
`;

export function Workbench({ session, onSessionChange, onLogout }: WorkbenchProps) {
  const router = useRouter();
  const { theme, toggleTheme } = useTheme();
  const [userSettings, setUserSettings] = useState<UserSettings>(DEFAULT_USER_SETTINGS);

  useEffect(() => {
    setUserSettings(loadUserSettings());
    const syncSettings = () => setUserSettings(loadUserSettings());
    window.addEventListener(SETTINGS_CHANGED_EVENT, syncSettings);
    window.addEventListener("storage", syncSettings);
    return () => {
      window.removeEventListener(SETTINGS_CHANGED_EVENT, syncSettings);
      window.removeEventListener("storage", syncSettings);
    };
  }, []);

  const [showLeaveConfirm, setShowLeaveConfirm] = useState(false);

  // Menus & Modals
  const [openMenu, setOpenMenu] = useState<MenuKey>(null);
  const [activeModal, setActiveModal] = useState<ModalKey>(null);
  const menubarRef = useRef<HTMLDivElement>(null);

  // Layout splitters (sidebar clamped 240px-340px)
  const [showExplorer, setShowExplorer] = useState(true);
  const [mobileExplorerOpen, setMobileExplorerOpen] = useState(false);
  const [showWireInspector, setShowWireInspector] = useState(false);
  const [sidebarWidth, setSidebarWidth] = useState(264);
  const [editorPercent, setEditorPercent] = useState(48);
  const rightPaneRef = useRef<HTMLDivElement>(null);
  const [draggingV, setDraggingV] = useState(false);
  const [draggingH, setDraggingH] = useState(false);

  // Connection, Tx & Schema state
  const [connStatus, setConnStatus] = useState<"CONNECTED" | "ERROR" | "OFFLINE">("CONNECTED");
  const [lastLatencyMs, setLastLatencyMs] = useState<number | null>(null);
  const [txActive, setTxActive] = useState(false);
  const [schema, setSchema] = useState<SchemaInfo | null>(null);
  const [schemaLoading, setSchemaLoading] = useState(false);

  // Multi-tab Editor & Output state
  const [tabs, setTabs] = useState<QueryTab[]>(() => [
    {
      id: "tab-1",
      title: "Query 1",
      sql: loadSqlDraft(session.activeDb, DEFAULT_SQL),
    },
  ]);
  const [activeTabId, setActiveTabId] = useState<string>("tab-1");
  const nextTabNumRef = useRef<number>(2);

  const activeTab = tabs.find((t) => t.id === activeTabId) ?? tabs[0];
  const sql = activeTab?.sql ?? "";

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
    if (typeof prefs.sidebarWidth === "number") {
      setSidebarWidth(Math.max(240, Math.min(340, prefs.sidebarWidth)));
    }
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
    setTabs((prev) =>
      prev.map((t, idx) => (idx === 0 ? { ...t, sql: saved } : t))
    );
    setMessages(loadSavedMessages<QueryResultPayload>(session.activeDb));
    setTxActive(false);
  }, [session.activeDb]);

  // Update active tab SQL & persist first tab draft to localStorage
  const updateSql = useCallback(
    (next: string | ((prev: string) => string)) => {
      setTabs((prevTabs) =>
        prevTabs.map((t) => {
          if (t.id !== activeTabId) return t;
          const resolved = typeof next === "function" ? next(t.sql) : next;
          if (t.id === prevTabs[0]?.id) {
            saveSqlDraft(session.activeDb, resolved);
          }
          return { ...t, sql: resolved };
        })
      );
    },
    [activeTabId, session.activeDb]
  );

  const handleAddTab = () => {
    const num = nextTabNumRef.current++;
    const newTab: QueryTab = {
      id: `tab-${Date.now()}-${num}`,
      title: `Query ${num}`,
      sql: "",
    };
    setTabs((prev) => [...prev, newTab]);
    setActiveTabId(newTab.id);
    requestAnimationFrame(() => textareaRef.current?.focus());
  };

  const handleCloseTab = (id: string, e: React.MouseEvent) => {
    e.stopPropagation();
    setTabs((prev) => {
      if (prev.length <= 1) return prev;
      const idx = prev.findIndex((t) => t.id === id);
      const next = prev.filter((t) => t.id !== id);
      if (id === activeTabId) {
        const fallback = next[Math.max(0, idx - 1)] ?? next[0];
        if (fallback) setActiveTabId(fallback.id);
      }
      return next;
    });
  };

  // Persist execution messages to localStorage
  useEffect(() => {
    saveMessages(session.activeDb, messages);
  }, [session.activeDb, messages]);

  // Save As modal state
  const [saveAsPath, setSaveAsPath] = useState("");
  const [saveAsError, setSaveAsError] = useState<string | null>(null);
  const [saving, setSaving] = useState(false);
  const [downloadingDb, setDownloadingDb] = useState(false);

  // Create Parent User modal state
  const [newUserUsername, setNewUserUsername] = useState("");
  const [newUserPassword, setNewUserPassword] = useState("");
  const [newUserRole, setNewUserRole] = useState<"admin" | "editor" | "viewer">("editor");
  const [newUserError, setNewUserError] = useState<string | null>(null);
  const [newUserSuccess, setNewUserSuccess] = useState<string | null>(null);
  const [creatingUser, setCreatingUser] = useState(false);

  // Manage Parent Users modal state
  const [parentUsersList, setParentUsersList] = useState<Array<{ username: string; role: string }>>([]);
  const [loadingParentUsers, setLoadingParentUsers] = useState(false);
  const [switchParentUsername, setSwitchParentUsername] = useState("");
  const [switchParentPassword, setSwitchParentPassword] = useState("");
  const [switchParentError, setSwitchParentError] = useState<string | null>(null);
  const [switchingParentUser, setSwitchingParentUser] = useState(false);

  // Create Database User modal state
  const [newDbUserUsername, setNewDbUserUsername] = useState("");
  const [newDbUserPassword, setNewDbUserPassword] = useState("");
  const [newDbUserRole, setNewDbUserRole] = useState<"admin" | "editor" | "viewer">("editor");
  const [newDbUserTables, setNewDbUserTables] = useState("");
  const [newDbUserError, setNewDbUserError] = useState<string | null>(null);
  const [newDbUserSuccess, setNewDbUserSuccess] = useState<string | null>(null);
  const [creatingDbUser, setCreatingDbUser] = useState(false);

  // Switch Database User modal state
  const [dbUsersList, setDbUsersList] = useState<DbUserSummary[]>([]);
  const [loadingDbUsers, setLoadingDbUsers] = useState(false);
  const [switchDbUsername, setSwitchDbUsername] = useState("");
  const [switchDbPassword, setSwitchDbPassword] = useState("");
  const [switchDbError, setSwitchDbError] = useState<string | null>(null);
  const [switchingDbUser, setSwitchingDbUser] = useState(false);

  // Open Database modal state
  const [openDbPath, setOpenDbPath] = useState("");
  const [openDbError, setOpenDbError] = useState<string | null>(null);
  const [openingDb, setOpeningDb] = useState(false);
  const openDbFileInputRef = useRef<HTMLInputElement | null>(null);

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
      if (typeof data.elapsedMs === "number") setLastLatencyMs(data.elapsedMs);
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
        setMobileExplorerOpen(false);
      }
    };
    document.addEventListener("mousedown", onDocClick);
    document.addEventListener("keydown", onKeyDown);
    return () => {
      document.removeEventListener("mousedown", onDocClick);
      document.removeEventListener("keydown", onKeyDown);
    };
  }, []);

  // Splitter dragging handlers (sidebar 240px-340px; pointer events work for mouse & touch)
  useEffect(() => {
    if (!draggingV && !draggingH) return;
    const onMove = (e: PointerEvent) => {
      if (draggingV) {
        const clamped = Math.max(240, Math.min(340, e.clientX));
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
    window.addEventListener("pointermove", onMove);
    window.addEventListener("pointerup", onUp);
    window.addEventListener("pointercancel", onUp);
    return () => {
      window.removeEventListener("pointermove", onMove);
      window.removeEventListener("pointerup", onUp);
      window.removeEventListener("pointercancel", onUp);
    };
  }, [draggingV, draggingH]);

  // Save / Checkpoint handler
  const handleSaveCheckpoint = useCallback(async () => {
    if (session.isTemporary) {
      setSaveAsPath(
        session.activeDb.replace(/\/tmp\/untitled_\d+\.db$/i, "/saved.db")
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

  const saveBlobToLocalMachine = useCallback(
    async (
      blob: Blob,
      suggestedName: string,
      description: string,
      mimeType: string,
      extension: string
    ): Promise<boolean> => {
      type PickerWindow = Window & {
        showSaveFilePicker?: (options?: {
          suggestedName?: string;
          types?: Array<{ description: string; accept: Record<string, string[]> }>;
        }) => Promise<{
          createWritable: () => Promise<{
            write: (data: Blob) => Promise<void>;
            close: () => Promise<void>;
          }>;
        }>;
      };
      const w = window as PickerWindow;
      if (typeof w.showSaveFilePicker === "function") {
        try {
          const handle = await w.showSaveFilePicker({
            suggestedName,
            types: [{ description, accept: { [mimeType]: [extension] } }],
          });
          const writable = await handle.createWritable();
          await writable.write(blob);
          await writable.close();
          return true;
        } catch (err) {
          if (err instanceof DOMException && err.name === "AbortError") {
            return false;
          }
          // Fall back to standard browser download if picker is blocked/unsupported.
        }
      }

      const url = URL.createObjectURL(blob);
      try {
        const a = document.createElement("a");
        a.href = url;
        a.download = suggestedName;
        a.style.display = "none";
        document.body.appendChild(a);
        a.click();
        document.body.removeChild(a);
        return true;
      } finally {
        setTimeout(() => URL.revokeObjectURL(url), 1000);
      }
    },
    []
  );

  const handleDownloadDatabase = useCallback(async () => {
    if (!session.activeDb) {
      setStatusNote("No active database to download");
      return;
    }
    setDownloadingDb(true);
    setStatusNote("Checkpointing and preparing .db download...");
    try {
      const res = await fetch("/api/db/download", {
        method: "GET",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        cache: "no-store",
      });
      if (!res.ok) {
        const errData = (await res.json().catch(() => ({}))) as { error?: string };
        setStatusNote(`Download failed: ${errData.error || `HTTP ${res.status}`}`);
        return;
      }
      const blob = await res.blob();
      const rawBase = basenameOfPath(session.activeDb);
      const suggested = rawBase.toLowerCase().endsWith(".db") ? rawBase : `${rawBase}.db`;
      const saved = await saveBlobToLocalMachine(
        blob,
        suggested,
        "TinyDB Database File",
        "application/octet-stream",
        ".db"
      );
      setStatusNote(saved ? `Downloaded ${suggested} to your device` : "Database download cancelled");
    } catch (err) {
      setStatusNote(`Download error: ${err instanceof Error ? err.message : "Failed"}`);
    } finally {
      setDownloadingDb(false);
    }
  }, [session.activeDb, session.host, session.port, session.sessionId, session.user, saveBlobToLocalMachine]);

  const handleSaveQueryAsSql = useCallback(async () => {
    const rawTitle = (activeTab?.title || "query").trim();
    const cleaned = rawTitle.replace(/[^A-Za-z0-9._-]+/g, "_").replace(/^_+|_+$/g, "") || "query";
    const suggested = cleaned.toLowerCase().endsWith(".sql") ? cleaned : `${cleaned}.sql`;
    const blob = new Blob([sql], { type: "text/sql;charset=utf-8" });
    const saved = await saveBlobToLocalMachine(
      blob,
      suggested,
      "SQL Query File",
      "text/sql",
      ".sql"
    );
    setStatusNote(saved ? `Saved query as ${suggested}` : "SQL export cancelled");
  }, [activeTab?.title, sql, saveBlobToLocalMachine]);

  const loadDbUsers = useCallback(async () => {
    setLoadingDbUsers(true);
    try {
      const res = await fetch("/api/db/users", {
        method: "GET",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        cache: "no-store",
      });
      const data = (await res.json()) as { ok?: boolean; users?: DbUserSummary[]; error?: string };
      if (data.ok && Array.isArray(data.users)) {
        setDbUsersList(data.users);
      } else if (res.status !== 400) {
        setDbUsersList([]);
      }
    } catch {
      // Keep any cached list on transient error.
    } finally {
      setLoadingDbUsers(false);
    }
  }, [session.host, session.port, session.sessionId, session.user]);

  const loadParentUsers = useCallback(async () => {
    setLoadingParentUsers(true);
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
      const data = (await res.json()) as {
        ok?: boolean;
        users?: Array<{ username: string; role: string }>;
      };
      if (data.ok && Array.isArray(data.users)) {
        setParentUsersList(data.users);
      } else {
        setParentUsersList([{ username: session.user, role: session.role }]);
      }
    } catch {
      setParentUsersList([{ username: session.user, role: session.role }]);
    } finally {
      setLoadingParentUsers(false);
    }
  }, [session.host, session.port, session.sessionId, session.user, session.role]);

  const handleSwitchBackToGoogleOwner = async () => {
    setSwitchParentError(null);
    setSwitchingParentUser(true);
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
        setSwitchParentError(data.error || "Failed to switch back to Google owner.");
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
      setStatusNote("Switched back to workspace owner tdb (parent_superuser)");
      setSwitchParentUsername("");
      setSwitchParentPassword("");
      setActiveModal(null);
    } catch (err) {
      setSwitchParentError(err instanceof Error ? err.message : "Failed to switch user.");
    } finally {
      setSwitchingParentUser(false);
    }
  };

  const handleSwitchParentUserSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setSwitchParentError(null);
    if (!switchParentUsername.trim() || !switchParentPassword) {
      setSwitchParentError("Password is required.");
      return;
    }
    setSwitchingParentUser(true);
    try {
      const res = await fetch("/api/auth/login", {
        method: "POST",
        headers: buildApiHeaders({ host: session.host, port: session.port }),
        body: JSON.stringify({
          username: switchParentUsername.trim(),
          password: switchParentPassword,
          host: session.host,
          port: session.port,
          mode: "login",
          deviceId: getOrCreateDeviceId(),
          authBackup: loadDeviceAuthBackup(),
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        hosted?: boolean;
        sessionId?: string;
        user?: string;
        role?: string;
        authSnapshot?: string;
        error?: string;
      };
      if (!data.ok || !data.sessionId) {
        setSwitchParentError(data.error || "Invalid username or password.");
        return;
      }
      if (data.authSnapshot) {
        saveDeviceAuthBackup(data.authSnapshot);
      }
      onSessionChange({
        ...session,
        sessionId: data.sessionId,
        user: data.user || switchParentUsername.trim(),
        role: data.role || "parent_superuser",
        hosted: data.hosted ?? session.hosted,
        dbUser: undefined,
        dbRole: undefined,
      });
      setStatusNote(`Switched parent user to ${data.user || switchParentUsername.trim()} (${data.role})`);
      setSwitchParentUsername("");
      setSwitchParentPassword("");
      setActiveModal(null);
    } catch (err) {
      setSwitchParentError(err instanceof Error ? err.message : "Failed to switch user.");
    } finally {
      setSwitchingParentUser(false);
    }
  };

  const handleCreateParentUserSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setNewUserError(null);
    setNewUserSuccess(null);
    if (!newUserUsername.trim() || !newUserPassword) {
      setNewUserError("Username and password are required.");
      return;
    }
    setCreatingUser(true);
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
          username: newUserUsername.trim(),
          password: newUserPassword,
          role: newUserRole,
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
        setNewUserError(data.error || "Failed to create user.");
        return;
      }
      if (data.authSnapshot) {
        saveDeviceAuthBackup(data.authSnapshot);
      }
      setNewUserSuccess(data.message || `Created user '${newUserUsername.trim()}' (${newUserRole}).`);
      setStatusNote(data.message || `Created user '${newUserUsername.trim()}'`);
      setNewUserUsername("");
      setNewUserPassword("");
    } catch (err) {
      setNewUserError(err instanceof Error ? err.message : "Failed to create user.");
    } finally {
      setCreatingUser(false);
    }
  };

  const handleCreateDbUserSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setNewDbUserError(null);
    setNewDbUserSuccess(null);
    if (!newDbUserUsername.trim() || !newDbUserPassword) {
      setNewDbUserError("Username and password are required.");
      return;
    }
    setCreatingDbUser(true);
    try {
      const res = await fetch("/api/db/users", {
        method: "POST",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        body: JSON.stringify({
          username: newDbUserUsername.trim(),
          password: newDbUserPassword,
          role: newDbUserRole,
          allowedTables: newDbUserRole === "admin" ? "" : newDbUserTables.trim(),
        }),
      });
      const data = (await res.json()) as { ok?: boolean; message?: string; error?: string };
      if (!data.ok) {
        setNewDbUserError(data.error || "Failed to create database user.");
        return;
      }
      setNewDbUserSuccess(
        data.message || `Saved database user '${newDbUserUsername.trim()}' (${newDbUserRole}).`
      );
      setStatusNote(data.message || `Created database user '${newDbUserUsername.trim()}'`);
      setNewDbUserUsername("");
      setNewDbUserPassword("");
      setNewDbUserTables("");
    } catch (err) {
      setNewDbUserError(err instanceof Error ? err.message : "Failed to create database user.");
    } finally {
      setCreatingDbUser(false);
    }
  };

  const handleSwitchDbUserSubmit = async (e: React.FormEvent) => {
    e.preventDefault();
    setSwitchDbError(null);
    if (!switchDbUsername.trim() || !switchDbPassword) {
      setSwitchDbError("Database username and password are required.");
      return;
    }
    setSwitchingDbUser(true);
    try {
      const res = await fetch("/api/db/users", {
        method: "PUT",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        body: JSON.stringify({
          username: switchDbUsername.trim(),
          password: switchDbPassword,
          resetToParent: false,
        }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        username?: string;
        role?: string;
        error?: string;
      };
      if (!data.ok) {
        setSwitchDbError(data.error || "Authentication failed for database user.");
        return;
      }
      onSessionChange({
        ...session,
        dbUser: data.username || switchDbUsername.trim(),
        dbRole: data.role || "viewer",
      });
      setStatusNote(`Switched database user to ${data.username} (${data.role})`);
      setSwitchDbPassword("");
      setActiveModal(null);
    } catch (err) {
      setSwitchDbError(err instanceof Error ? err.message : "Failed to switch database user.");
    } finally {
      setSwitchingDbUser(false);
    }
  };

  const handleResetToParentUser = async () => {
    setSwitchDbError(null);
    setSwitchingDbUser(true);
    try {
      const res = await fetch("/api/db/users", {
        method: "PUT",
        headers: buildApiHeaders({
          host: session.host,
          port: session.port,
          sessionId: session.sessionId,
          user: session.user,
        }),
        body: JSON.stringify({
          username: session.user,
          resetToParent: true,
          parentRole: session.role,
        }),
      });
      const data = (await res.json()) as { ok?: boolean; error?: string };
      if (!data.ok) {
        setSwitchDbError(data.error || "Failed to switch back to parent user.");
        return;
      }
      onSessionChange({
        ...session,
        dbUser: undefined,
        dbRole: undefined,
      });
      setStatusNote(`Switched back to parent user ${session.user} (${session.role})`);
      setActiveModal(null);
    } catch (err) {
      setSwitchDbError(err instanceof Error ? err.message : "Failed to reset user.");
    } finally {
      setSwitchingDbUser(false);
    }
  };

  // Cmd/Ctrl+S for Save/Checkpoint, Cmd/Ctrl+Shift+S for Save Query as .sql
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "s") {
        e.preventDefault();
        if (e.shiftKey) {
          void handleSaveQueryAsSql();
        } else {
          void handleSaveCheckpoint();
        }
      }
    };
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, [handleSaveCheckpoint, handleSaveQueryAsSql]);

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

  const handleUploadDbFileForModal = async (e: React.ChangeEvent<HTMLInputElement>) => {
    const selected = Array.from(e.target.files ?? []);
    e.target.value = "";
    if (selected.length === 0) return;

    const validFiles = selected.filter((f) => {
      const lower = f.name.toLowerCase();
      return lower.endsWith(".db") || lower.endsWith(".db.wal");
    });
    const hasDb = validFiles.some((f) => f.name.toLowerCase().endsWith(".db"));
    if (!hasDb) {
      setOpenDbError("Please select a .db file (you may also include its .db.wal file).");
      return;
    }

    setOpenDbError(null);
    setOpeningDb(true);
    try {
      const formData = new FormData();
      formData.append("autoOpen", "true");
      for (const file of validFiles) {
        formData.append("files", file, file.name);
      }

      const headers = buildApiHeaders({
        host: session.host,
        port: session.port,
        sessionId: session.sessionId,
        user: session.user,
      });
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
        elapsedMs?: number;
        error?: string;
      };
      if (!data.ok || !data.activePath) {
        setOpenDbError(data.error || "Failed to upload and open database file.");
        return;
      }

      pushWireLog("OPEN_DB", "OK", data.elapsedMs ?? 0, data.activePath);
      onSessionChange({
        ...session,
        activeDb: data.activePath,
        isTemporary: Boolean(data.isTemporary),
        dbUser: undefined,
        dbRole: undefined,
      });
      setLastResultSet(null);
      setStatusNote(`Opened ${basenameOfPath(data.activePath)}`);
      setActiveModal(null);
    } catch (err) {
      setOpenDbError(err instanceof Error ? err.message : "Failed to upload database file.");
    } finally {
      setOpeningDb(false);
    }
  };

  const handleBrowseDbFileForModal = async () => {
    setOpenDbError(null);
    const isLocalhost =
      typeof window !== "undefined" &&
      (window.location.hostname === "localhost" ||
        window.location.hostname === "127.0.0.1" ||
        window.location.hostname === "::1");

    if (!isLocalhost) {
      openDbFileInputRef.current?.click();
      return;
    }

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
        setOpenDbPath(data.path);
        void handleOpenDatabaseFile(data.path);
      } else if (data.cancelled) {
        return;
      } else {
        openDbFileInputRef.current?.click();
      }
    } catch {
      openDbFileInputRef.current?.click();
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

  // Run single statement (used by Run Selected, Tx controls, and empty-state quick preview)
  const executeSingleSql = useCallback(
    async (statement: string) => {
      const trimmed = statement.trim();
      if (!trimmed) return;
      if (
        userSettings.confirmDestructiveSql &&
        (/\bDROP\s+TABLE\b/i.test(trimmed) ||
          (/\bDELETE\s+FROM\b/i.test(trimmed) && !/\bWHERE\b/i.test(trimmed)))
      ) {
        if (!window.confirm("This statement is destructive (DROP TABLE or DELETE without WHERE). Continue?")) {
          return;
        }
      }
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
        setLastLatencyMs(r.elapsedMs);
        setMessages((prev) => [r, ...prev]);

        if (r.kind === "result_set") {
          setLastResultSet(r);
          setOutputTab("results");
          setStatusNote(
            `${r.rows?.length ?? 0} row(s) (${r.usedIndex ? "INDEX SCAN" : "SEQ SCAN"}) in ${r.elapsedMs.toFixed(2)} ms`
          );
          pushWireLog("QUERY", "OK", r.elapsedMs, `RESULT_SET (${r.rows?.length ?? 0} rows)`);
        } else if (r.kind === "update_ok") {
          if (/^\s*begin\b/i.test(trimmed)) setTxActive(true);
          if (/^\s*(commit|rollback)\b/i.test(trimmed)) setTxActive(false);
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
    [session, pushWireLog, refreshSchema, userSettings.confirmDestructiveSql]
  );

  // Run All statements sequentially via /api/query/batch
  const handleRunAll = useCallback(async () => {
    if (!sql.trim()) return;
    if (userSettings.confirmDestructiveSql) {
      const stmts = sql.split(";").map((s) => s.trim()).filter(Boolean);
      const hasDestructive = stmts.some(
        (s) =>
          /\bDROP\s+TABLE\b/i.test(s) ||
          (/\bDELETE\s+FROM\b/i.test(s) && !/\bWHERE\b/i.test(s))
      );
      if (hasDestructive) {
        if (!window.confirm("This script contains a destructive SQL statement (DROP TABLE or DELETE without WHERE). Continue?")) {
          return;
        }
      }
    }
    setExecuting(true);
    setStatusNote("Executing script...");
    try {
      const res = await fetch("/api/query/batch", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ sql, stopOnError: userSettings.stopOnError }),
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
      if (typeof data.totalMs === "number") setLastLatencyMs(data.totalMs);
      const batchResults = data.results;
      setMessages((prev) => [...[...batchResults].reverse(), ...prev]);

      let latestRs: QueryResultPayload | null = null;
      let hasError = false;
      let sawDdl = false;
      for (const r of batchResults) {
        if (r.kind === "result_set") latestRs = r;
        if (r.kind === "error") hasError = true;
        if (r.kind === "update_ok" && r.sql) {
          if (/^\s*begin\b/i.test(r.sql)) setTxActive(true);
          if (/^\s*(commit|rollback)\b/i.test(r.sql)) setTxActive(false);
        }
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
  }, [sql, session, pushWireLog, refreshSchema, userSettings.confirmDestructiveSql, userSettings.stopOnError]);

  const handleRunSelectedButton = () => {
    const el = textareaRef.current;
    if (el && el.selectionStart !== el.selectionEnd) {
      const selected = sql.slice(el.selectionStart, el.selectionEnd).trim();
      if (selected) {
        void executeSingleSql(selected);
        return;
      }
    }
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
    setMobileExplorerOpen(false);
  };

  const handleQuickQueryTable = (tableName: string) => {
    const query = `SELECT * FROM ${tableName} LIMIT 50;`;
    updateSql(query);
    void executeSingleSql(query);
  };

  const menuItemClass =
    "flex w-full items-center justify-between rounded-[4px] px-2.5 py-1.5 text-left text-[12px] hover:bg-[var(--bg-hover)]";

  const dropdownStyle: React.CSSProperties = {
    backgroundColor: "var(--bg-surface)",
    border: "1px solid var(--border)",
    borderRadius: "6px",
  };

  return (
    <div
      className="flex h-full flex-col overflow-hidden"
      style={{ backgroundColor: "var(--bg-frame)", color: "var(--text-primary)" }}
    >
      {/* Top Menubar (36px desktop, touch-friendly on mobile) */}
      <header
        ref={menubarRef}
        className="tdb-safe-top flex min-h-9 shrink-0 items-center justify-between gap-1 px-2 py-1 select-none sm:px-2.5 sm:py-0"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderBottom: "1px solid var(--border)",
        }}
      >
        {/* Left: Mobile Explorer Toggle + Compact Mark + Dropdown Menus */}
        <div className="flex min-w-0 items-center gap-0.5 sm:gap-1">
          <button
            type="button"
            onClick={() => setMobileExplorerOpen((v) => !v)}
            className="inline-flex h-8 w-8 shrink-0 items-center justify-center rounded-[6px] transition-colors hover:bg-[var(--bg-hover)] lg:hidden"
            aria-label="Toggle Schema Explorer"
            title="Schema Explorer"
          >
            <PanelLeft className="h-4 w-4" style={{ color: "var(--text-primary)" }} />
          </button>
          <button
            type="button"
            onClick={() => {
              setOpenMenu(null);
              setShowLeaveConfirm(true);
            }}
            className="mr-1 flex shrink-0 cursor-pointer items-center gap-1.5 rounded-[6px] px-1.5 py-1 transition-colors hover:bg-[var(--bg-hover)] sm:mr-2"
            title="Return to Dashboard"
          >
            <TinyDBLogo size={18} />
            <span className="hidden text-[12.5px] font-semibold tracking-tight sm:inline">
              Tdb Net
            </span>
          </button>

          {/* File Menu */}
          <div className="relative">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "file" ? null : "file")}
              className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium transition-colors hover:bg-[var(--bg-hover)]"
              style={{
                backgroundColor: openMenu === "file" ? "var(--bg-hover)" : "transparent",
              }}
            >
              File
            </button>
            {openMenu === "file" && (
              <div className="absolute left-0 top-full z-40 mt-1 w-56 p-1 shadow-sm" style={dropdownStyle}>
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
                  <span>Save As (Server Path)...</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  disabled={downloadingDb}
                  onClick={() => {
                    setOpenMenu(null);
                    void handleDownloadDatabase();
                  }}
                >
                  <span>Download Database (.db)...</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    void handleSaveQueryAsSql();
                  }}
                >
                  <span>Save Query as .sql...</span>
                  <span className="font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
                    ⇧⌘S
                  </span>
                </button>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    onSessionChange({
                      ...session,
                      activeDb: "",
                      isTemporary: false,
                      dbUser: undefined,
                      dbRole: undefined,
                    });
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

          {/* Database Menu */}
          <div className="relative">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "database" ? null : "database")}
              className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium transition-colors hover:bg-[var(--bg-hover)]"
              style={{
                backgroundColor: openMenu === "database" ? "var(--bg-hover)" : "transparent",
              }}
            >
              Database
            </button>
            {openMenu === "database" && (
              <div className="absolute left-0 top-full z-40 mt-1 w-64 p-1 shadow-sm" style={dropdownStyle}>
                <div
                  className="px-2.5 py-1.5 font-mono text-[11px]"
                  style={{ color: "var(--text-secondary)" }}
                >
                  <div className="truncate font-semibold" style={{ color: "var(--text-primary)" }}>
                    {basenameOfPath(session.activeDb)}
                  </div>
                  <div className="truncate text-[10.5px]">
                    Active: {session.dbUser ? `${session.dbUser} (${session.dbRole})` : `${session.user} (parent)`}
                  </div>
                </div>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setSwitchDbError(null);
                    setSwitchDbUsername("");
                    setSwitchDbPassword("");
                    setActiveModal("showDbUsers");
                    void loadDbUsers();
                  }}
                >
                  <span>Show Users</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setNewDbUserError(null);
                    setNewDbUserSuccess(null);
                    setActiveModal("createDbUser");
                  }}
                >
                  <span>Create Database User...</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setSwitchDbError(null);
                    setSwitchDbUsername("");
                    setSwitchDbPassword("");
                    setActiveModal("switchDbUser");
                    void loadDbUsers();
                  }}
                >
                  <span>Switch Database User...</span>
                </button>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  disabled={downloadingDb}
                  onClick={() => {
                    setOpenMenu(null);
                    void handleDownloadDatabase();
                  }}
                >
                  <span>Download Database (.db)...</span>
                </button>
              </div>
            )}
          </div>

          {/* User Menu */}
          <div className="relative">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "user" ? null : "user")}
              className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium transition-colors hover:bg-[var(--bg-hover)]"
              style={{
                backgroundColor: openMenu === "user" ? "var(--bg-hover)" : "transparent",
              }}
            >
              User
            </button>
            {openMenu === "user" && (
              <div className="absolute left-0 top-full z-40 mt-1 w-56 p-1 shadow-sm" style={dropdownStyle}>
                <div
                  className="px-2.5 py-1.5 font-mono text-[11px]"
                  style={{ color: "var(--text-secondary)" }}
                >
                  {session.user} ({session.role})
                </div>
                <div className="my-1" style={{ borderTop: "1px solid var(--border)" }} />
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setNewUserError(null);
                    setNewUserSuccess(null);
                    setActiveModal("createUser");
                  }}
                >
                  <span>Create User...</span>
                </button>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setOpenMenu(null);
                    setSwitchParentUsername("");
                    setSwitchParentPassword("");
                    setSwitchParentError(null);
                    setActiveModal("users");
                    void loadParentUsers();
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
          <div className="relative">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "view" ? null : "view")}
              className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium transition-colors hover:bg-[var(--bg-hover)]"
              style={{
                backgroundColor: openMenu === "view" ? "var(--bg-hover)" : "transparent",
              }}
            >
              View
            </button>
            {openMenu === "view" && (
              <div className="absolute left-0 top-full z-40 mt-1 w-60 p-1 shadow-sm" style={dropdownStyle}>
                <button
                  type="button"
                  className={menuItemClass}
                  onClick={() => {
                    setShowExplorer((v) => !v);
                    setOpenMenu(null);
                  }}
                >
                  <span>Toggle Explorer</span>
                  <span className="font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
                    {showExplorer ? "ON" : "OFF"}
                  </span>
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
                  <span className="font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
                    {showWireInspector ? "ON" : "OFF"}
                  </span>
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
                  <span>Switch Theme</span>
                  <span className="font-mono text-[10px]" style={{ color: "var(--text-muted)" }}>
                    {theme.toUpperCase()}
                  </span>
                </button>
              </div>
            )}
          </div>

          {/* Help Menu */}
          <div className="relative">
            <button
              type="button"
              onClick={() => setOpenMenu(openMenu === "help" ? null : "help")}
              className="rounded-[6px] px-2.5 py-1 text-[12px] font-medium transition-colors hover:bg-[var(--bg-hover)]"
              style={{
                backgroundColor: openMenu === "help" ? "var(--bg-hover)" : "transparent",
              }}
            >
              Help
            </button>
            {openMenu === "help" && (
              <div className="absolute left-0 top-full z-40 mt-1 w-64 p-1 shadow-sm" style={dropdownStyle}>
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
                  <span>Server &amp; Port 9090 Guide (/install)</span>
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

        {/* Right: User Account Dropdown */}
        <div className="flex shrink-0 items-center gap-1.5 sm:gap-2">
          <UserMenu session={session} onLogout={onLogout} />
        </div>
      </header>

      {/* Main Split Body */}
      <div className="relative flex min-h-0 flex-1 overflow-hidden">
        {/* Desktop Left Sidebar */}
        {showExplorer && (
          <div className="hidden h-full min-h-0 shrink-0 lg:flex">
            <div style={{ width: sidebarWidth }} className="h-full min-h-0 shrink-0">
              <SchemaExplorer
                schema={schema}
                loading={schemaLoading}
                onRefresh={() => void refreshSchema()}
                onInsertTableQuery={handleInsertTableQuery}
              />
            </div>
            <div
              onPointerDown={() => setDraggingV(true)}
              className={`tdb-splitter-v ${draggingV ? "dragging" : ""}`}
              title="Drag to resize Schema Explorer"
            />
          </div>
        )}

        {/* Mobile/Tablet Slide-Over Schema Explorer Drawer */}
        {mobileExplorerOpen && (
          <div className="fixed inset-0 z-40 flex lg:hidden">
            <div
              className="fixed inset-0 bg-black/45"
              onClick={() => setMobileExplorerOpen(false)}
              aria-hidden="true"
            />
            <div
              className="tdb-safe-top tdb-safe-bottom relative z-10 flex h-full w-[min(300px,85vw)] flex-col shadow-xl"
              style={{
                backgroundColor: "var(--bg-frame)",
                borderRight: "1px solid var(--border)",
              }}
            >
              <div
                className="flex h-10 shrink-0 items-center justify-between px-3"
                style={{
                  backgroundColor: "var(--bg-menubar)",
                  borderBottom: "1px solid var(--border)",
                }}
              >
                <span className="text-[12px] font-semibold">Schema Explorer</span>
                <button
                  type="button"
                  onClick={() => setMobileExplorerOpen(false)}
                  className="inline-flex h-8 w-8 items-center justify-center rounded-[6px] hover:bg-[var(--bg-hover)]"
                  aria-label="Close Schema Explorer"
                >
                  <X className="h-4 w-4" />
                </button>
              </div>
              <div className="min-h-0 flex-1">
                <SchemaExplorer
                  schema={schema}
                  loading={schemaLoading}
                  onRefresh={() => void refreshSchema()}
                  onInsertTableQuery={handleInsertTableQuery}
                />
              </div>
            </div>
          </div>
        )}

        {/* Right Content: Padded shell gap with rounded 6px recessed panels */}
        <div
          ref={rightPaneRef}
          className="flex min-h-0 min-w-0 flex-1 flex-col overflow-hidden p-1.5 sm:p-2 lg:pl-1"
        >
          {/* Top Pane: Multi-Tab SQL Query Editor */}
          <div
            style={{ height: `${editorPercent}%` }}
            className="tdb-panel flex min-h-0 flex-col overflow-hidden"
          >
            {/* Query Tab Strip */}
            <div
              className="flex h-8 shrink-0 items-center overflow-x-auto px-1.5 select-none"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <div className="flex h-full items-center gap-1 pt-1">
                {tabs.map((tab) => {
                  const isActive = tab.id === activeTab?.id;
                  return (
                    <div
                      key={tab.id}
                      onClick={() => setActiveTabId(tab.id)}
                      className="group relative flex h-full cursor-pointer items-center gap-1.5 rounded-t-[6px] px-2.5 text-[11.5px] font-medium"
                      style={{
                        backgroundColor: isActive ? "var(--bg-surface)" : "transparent",
                        color: isActive ? "var(--text-primary)" : "var(--text-secondary)",
                        borderTop: isActive ? "1px solid var(--border)" : "1px solid transparent",
                        borderLeft: isActive ? "1px solid var(--border)" : "1px solid transparent",
                        borderRight: isActive ? "1px solid var(--border)" : "1px solid transparent",
                        marginBottom: isActive ? "-1px" : "0px",
                      }}
                    >
                      <span className="whitespace-nowrap">{tab.title}</span>
                      {tabs.length > 1 && (
                        <button
                          type="button"
                          onClick={(e) => handleCloseTab(tab.id, e)}
                          className="rounded-[4px] p-0.5 opacity-60 hover:bg-[var(--bg-hover)] hover:opacity-100"
                          aria-label={`Close ${tab.title}`}
                        >
                          <X className="h-3 w-3" />
                        </button>
                      )}
                    </div>
                  );
                })}
                <button
                  type="button"
                  onClick={handleAddTab}
                  className="mb-1 ml-0.5 flex h-6 w-6 items-center justify-center rounded-[5px] hover:bg-[var(--bg-hover)]"
                  style={{ color: "var(--text-secondary)" }}
                  title="New query tab"
                  aria-label="New query tab"
                >
                  <Plus className="h-3.5 w-3.5" />
                </button>
              </div>
            </div>

            {/* Streamlined SQL Toolbar */}
            <div
              className="flex min-h-10 shrink-0 flex-wrap items-center justify-between gap-1.5 px-2 py-1.5 sm:px-2.5"
              style={{
                backgroundColor: "var(--bg-surface)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <div className="flex items-center gap-1.5">
                <button
                  type="button"
                  disabled={executing}
                  onClick={() => void handleRunAll()}
                  className="tdb-btn tdb-btn-primary"
                  title="Execute all statements sequentially (Cmd/Ctrl+Enter)"
                >
                  <Play className="h-3 w-3 fill-current" />
                  <span className="sm:hidden">Run</span>
                  <span className="hidden sm:inline">Run All</span>
                </button>
                <button
                  type="button"
                  disabled={executing}
                  onClick={handleRunSelectedButton}
                  className="tdb-btn"
                  title="Execute selected SQL (Cmd/Ctrl+Shift+Enter)"
                >
                  <PlaySquare className="h-3.5 w-3.5" />
                  <span className="sm:hidden">Sel</span>
                  <span className="hidden sm:inline">Run Selected</span>
                </button>
              </div>

              {/* Middle: Segmented Transaction Pill */}
              <div className="flex items-center gap-2">
                {txActive && (
                  <span
                    className="rounded-[4px] px-1.5 py-0.5 font-mono text-[10px] font-semibold"
                    style={{
                      backgroundColor: "var(--status-warn-bg)",
                      color: "var(--status-warn-text)",
                      border: "1px solid var(--status-warn-border)",
                    }}
                  >
                    TX ACTIVE
                  </span>
                )}
                <div
                  role="group"
                  aria-label="Transaction control"
                  className="inline-flex h-[26px] items-center overflow-hidden rounded-[6px]"
                  style={{
                    backgroundColor: "var(--bg-subtle)",
                    border: `1px solid ${txActive ? "var(--status-warn)" : "var(--border)"}`,
                  }}
                >
                  <button
                    type="button"
                    disabled={executing}
                    onClick={() => void executeSingleSql("BEGIN;")}
                    className="h-full px-2.5 text-[11.5px] font-medium transition-colors hover:bg-[var(--bg-hover)] disabled:opacity-45"
                    style={{
                      color: txActive ? "var(--status-warn-text)" : "var(--text-primary)",
                      borderRight: "1px solid var(--border)",
                    }}
                  >
                    Begin
                  </button>
                  <button
                    type="button"
                    disabled={executing}
                    onClick={() => void executeSingleSql("COMMIT;")}
                    className="h-full px-2.5 text-[11.5px] font-medium transition-colors hover:bg-[var(--bg-hover)] disabled:opacity-45"
                    style={{
                      color: txActive ? "var(--status-ok-text)" : "var(--text-primary)",
                      borderRight: "1px solid var(--border)",
                    }}
                  >
                    Commit
                  </button>
                  <button
                    type="button"
                    disabled={executing}
                    onClick={() => void executeSingleSql("ROLLBACK;")}
                    className="h-full px-2.5 text-[11.5px] font-medium transition-colors hover:bg-[var(--bg-hover)] disabled:opacity-45"
                    style={{
                      color: txActive ? "var(--status-err-text)" : "var(--text-primary)",
                    }}
                  >
                    Rollback
                  </button>
                </div>
              </div>

              {/* Right: Save + Save .sql + Download .db + Clear */}
              <div className="flex items-center gap-1.5">
                <button
                  type="button"
                  disabled={saving}
                  onClick={() => void handleSaveCheckpoint()}
                  className="tdb-btn"
                  title="Checkpoint database or Save As if TEMP (Cmd/Ctrl+S)"
                >
                  <Save className="h-3.5 w-3.5" />
                  <span>{session.isTemporary ? "Save As..." : "Save"}</span>
                </button>
                <button
                  type="button"
                  onClick={() => void handleSaveQueryAsSql()}
                  className="tdb-btn"
                  title="Save current query tab as .sql file (Cmd/Ctrl+Shift+S)"
                >
                  <FileDown className="h-3.5 w-3.5" />
                  <span className="hidden sm:inline">Save .sql</span>
                </button>
                <button
                  type="button"
                  disabled={downloadingDb}
                  onClick={() => void handleDownloadDatabase()}
                  className="tdb-btn"
                  title="Download active .db file to your computer"
                >
                  <Download className="h-3.5 w-3.5" />
                  <span className="hidden md:inline">.db</span>
                </button>
                <button
                  type="button"
                  onClick={() => {
                    updateSql("");
                    setStatusNote("Editor cleared");
                  }}
                  className="tdb-btn tdb-btn-ghost"
                  title="Clear SQL editor"
                >
                  <Trash2 className="h-3.5 w-3.5" />
                  <span>Clear</span>
                </button>
              </div>
            </div>

            <SqlEditor
              value={sql}
              onChange={(next) => updateSql(next)}
              onRunAll={() => void handleRunAll()}
              onRunSelected={(sel) => void executeSingleSql(sel)}
              textareaRef={textareaRef}
              schema={schema}
              autocompleteEnabled={userSettings.autocompleteEnabled}
              fontSize={userSettings.editorFontSize}
              tabSize={userSettings.tabSize}
              showLineNumbers={userSettings.showLineNumbers}
            />
          </div>

          {/* Draggable Horizontal Splitter */}
          <div
            onPointerDown={() => setDraggingH(true)}
            className={`tdb-splitter-h ${draggingH ? "dragging" : ""}`}
            title="Drag to resize SQL Editor and Results Pane"
          />

          {/* Bottom Pane: Results & Inspection */}
          <div className="tdb-panel min-h-0 flex-1 overflow-hidden">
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
              onQuickQueryTable={handleQuickQueryTable}
              onOpenSaveAs={() => {
                setSaveAsPath(session.activeDb);
                setSaveAsError(null);
                setActiveModal("saveAs");
              }}
            />
          </div>
        </div>
      </div>

      {/* Bottom Status Bar (26px + mobile safe-area inset) */}
      <footer
        className="tdb-safe-bottom flex min-h-[26px] shrink-0 items-center justify-between gap-2 px-2.5 py-0.5 font-mono text-[11px] sm:px-3"
        style={{
          backgroundColor: "var(--bg-menubar)",
          borderTop: "1px solid var(--border)",
          color: "var(--text-secondary)",
        }}
      >
        <div className="flex min-w-0 items-center gap-2">
          <span
            className="shrink-0 font-semibold"
            style={{ color: txActive ? "var(--status-warn-text)" : "var(--text-primary)" }}
          >
            {txActive ? "TX: Active" : "TX: Auto-commit"}
          </span>
          <span className="hidden sm:inline" style={{ color: "var(--text-muted)" }}>
            ·
          </span>
          <span className="hidden sm:inline">TinyDB C++23 / FFM</span>
          {statusNote !== "Ready" && (
            <>
              <span style={{ color: "var(--text-muted)" }}>·</span>
              <span className="truncate" style={{ color: "var(--text-muted)" }}>
                {statusNote}
              </span>
            </>
          )}
        </div>
        <div className="flex shrink-0 items-center gap-2">
          <span className="max-w-[140px] truncate sm:max-w-none">
            {basenameOfPath(session.activeDb)}
            {schema ? ` (${formatBytes(schema.sizeBytes)})` : ""}
            {session.isTemporary ? " [TEMP]" : ""}
          </span>
          <span className="hidden sm:inline" style={{ color: "var(--text-muted)" }}>
            ·
          </span>
          <span className="hidden sm:inline">UTF-8</span>
        </div>
      </footer>

      {/* Modal: Connection Details */}
      {activeModal === "connInfo" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[400px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Connection Details</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-3 p-4 text-[12px]">
              <div className="grid grid-cols-2 gap-2 font-mono">
                <div style={{ color: "var(--text-secondary)" }}>Status:</div>
                <div
                  className="font-semibold"
                  style={{
                    color:
                      connStatus === "CONNECTED" ? "var(--status-ok-text)" : "var(--status-err-text)",
                  }}
                >
                  {connStatus}
                </div>
                <div style={{ color: "var(--text-secondary)" }}>Target:</div>
                <div>
                  {session.host}:{session.port}
                </div>
                <div style={{ color: "var(--text-secondary)" }}>User:</div>
                <div>{session.user}</div>
                <div style={{ color: "var(--text-secondary)" }}>Last Latency:</div>
                <div>{lastLatencyMs !== null ? `${lastLatencyMs.toFixed(2)} ms` : "-"}</div>
              </div>
              <div className="flex justify-end gap-2 pt-2" style={{ borderTop: "1px solid var(--border)" }}>
                <button
                  type="button"
                  onClick={() => {
                    void refreshSchema();
                    setActiveModal(null);
                  }}
                  className="tdb-btn"
                >
                  Refresh Schema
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

      {/* Modal: Open Database */}
      {showLeaveConfirm && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0, 0, 0, 0.5)" }}
          onClick={() => setShowLeaveConfirm(false)}
        >
          <div
            className="tdb-panel w-full max-w-[380px] overflow-hidden shadow-lg"
            onClick={(e) => e.stopPropagation()}
          >
            <div
              className="flex items-center justify-between px-4 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12.5px] font-semibold">Go back to Dashboard?</span>
              <button
                type="button"
                onClick={() => setShowLeaveConfirm(false)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
                aria-label="Close"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-4 p-4">
              <p className="m-0 text-[12.5px] leading-relaxed" style={{ color: "var(--text-secondary)" }}>
                Are you sure you want to leave{" "}
                <code className="font-mono font-semibold" style={{ color: "var(--text-primary)" }}>
                  {basenameOfPath(session.activeDb)}
                </code>{" "}
                and return to the dashboard?
              </p>
              <div className="flex items-center justify-end gap-2">
                <button
                  type="button"
                  onClick={() => setShowLeaveConfirm(false)}
                  className="tdb-btn h-[28px] px-3"
                >
                  Stay on DB
                </button>
                <button
                  type="button"
                  onClick={() => {
                    setShowLeaveConfirm(false);
                    onSessionChange({ ...session, activeDb: "", isTemporary: false });
                    router.push("/dashboard");
                  }}
                  className="tdb-btn tdb-btn-primary h-[28px] px-3.5"
                >
                  Yes, Go Back
                </button>
              </div>
            </div>
          </div>
        </div>
      )}

      {activeModal === "openDb" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[480px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Open Database (.db)</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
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
                  <input
                    ref={openDbFileInputRef}
                    type="file"
                    multiple
                    className="hidden"
                    onChange={(e) => void handleUploadDbFileForModal(e)}
                  />
                </div>
              </div>
              {openDbError && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err-border)",
                    color: "var(--status-err-text)",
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
            onSessionChange({
              ...session,
              activeDb: activePath,
              isTemporary,
              dbUser: undefined,
              dbRole: undefined,
            });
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
          <div className="tdb-panel w-full max-w-[460px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Save Database As</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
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
                <p className="mt-1.5 text-[11px]" style={{ color: "var(--text-muted)" }}>
                  Checkpoints the active engine, moves the database file to the target path, and
                  reopens it as a permanent file.
                </p>
              </div>
              {saveAsError && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err-border)",
                    color: "var(--status-err-text)",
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

      {/* Modal: Create Parent User */}
      {activeModal === "createUser" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[440px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Create User</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <form onSubmit={handleCreateParentUserSubmit} className="space-y-3 p-4">
              <p className="m-0 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                Adds a server/device-level user to{" "}
                <code>{session.hosted ? "this device's master.auth" : "~/.tinydb/master.auth"}</code>.
              </p>
              <div>
                <label
                  htmlFor="tdb-new-user-name"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Username
                </label>
                <input
                  id="tdb-new-user-name"
                  type="text"
                  value={newUserUsername}
                  onChange={(e) => setNewUserUsername(e.target.value)}
                  placeholder="e.g. analyst"
                  className="tdb-input w-full font-mono"
                  autoComplete="off"
                />
              </div>
              <div>
                <label
                  htmlFor="tdb-new-user-pass"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Password
                </label>
                <input
                  id="tdb-new-user-pass"
                  type="password"
                  value={newUserPassword}
                  onChange={(e) => setNewUserPassword(e.target.value)}
                  placeholder="Enter password"
                  className="tdb-input w-full font-mono"
                  autoComplete="new-password"
                />
              </div>
              <div>
                <label
                  htmlFor="tdb-new-user-role"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Role
                </label>
                <select
                  id="tdb-new-user-role"
                  value={newUserRole}
                  onChange={(e) => setNewUserRole(e.target.value as "admin" | "editor" | "viewer")}
                  className="tdb-input w-full font-mono"
                >
                  <option value="admin">admin (full access)</option>
                  <option value="editor">editor (read &amp; write)</option>
                  <option value="viewer">viewer (read-only)</option>
                </select>
              </div>
              {newUserError && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err-border)",
                    color: "var(--status-err-text)",
                  }}
                >
                  {newUserError}
                </div>
              )}
              {newUserSuccess && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-ok-bg)",
                    border: "1px solid var(--status-ok-border)",
                    color: "var(--status-ok-text)",
                  }}
                >
                  {newUserSuccess}
                </div>
              )}
              <div className="flex justify-end gap-2 pt-1">
                <button type="button" onClick={() => setActiveModal(null)} className="tdb-btn">
                  Close
                </button>
                <button type="submit" disabled={creatingUser} className="tdb-btn tdb-btn-primary">
                  {creatingUser ? "Creating..." : "Create User"}
                </button>
              </div>
            </form>
          </div>
        </div>
      )}

      {/* Modal: Show Database Users (Select & Enter) */}
      {activeModal === "showDbUsers" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[520px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">
                Database Users — {basenameOfPath(session.activeDb)}
              </span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-3 p-4">
              <div
                className="flex flex-wrap items-center justify-between gap-2 rounded-[6px] p-2.5 font-mono text-[11.5px]"
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  border: "1px solid var(--border)",
                }}
              >
                <span>
                  Active:{" "}
                  <strong>
                    {session.dbUser
                      ? `${session.dbUser} (${session.dbRole})`
                      : `${session.user} (${session.role} · parent)`}
                  </strong>
                </span>
                <span className="text-[10.5px]" style={{ color: "var(--text-muted)" }}>
                  Table: __tinydb_users
                </span>
              </div>

              {loadingDbUsers ? (
                <div className="py-4 text-center font-mono text-[12px]" style={{ color: "var(--text-muted)" }}>
                  Loading users from __tinydb_users...
                </div>
              ) : dbUsersList.length === 0 ? (
                <div
                  className="rounded-[6px] p-3 text-[12px]"
                  style={{
                    backgroundColor: "var(--bg-subtle)",
                    border: "1px solid var(--border)",
                    color: "var(--text-secondary)",
                  }}
                >
                  No database-specific users found in <code>{basenameOfPath(session.activeDb)}</code>{" "}
                  (or your current role does not have admin permission to list users).
                </div>
              ) : (
                <div className="space-y-1.5">
                  <div className="text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                    Select a user to sign in as:
                  </div>
                  <div className="max-h-52 space-y-1.5 overflow-y-auto pr-0.5">
                    {dbUsersList.map((u) => {
                      const isSelected = switchDbUsername === u.username;
                      const isActiveUser = session.dbUser === u.username;
                      return (
                        <button
                          key={u.username}
                          type="button"
                          onClick={() => {
                            setSwitchDbUsername(u.username);
                            setSwitchDbPassword("");
                            setSwitchDbError(null);
                          }}
                          className="flex w-full items-center justify-between gap-2 rounded-[6px] px-3 py-2 text-left transition-colors"
                          style={{
                            backgroundColor: isSelected ? "var(--bg-hover)" : "var(--bg-surface)",
                            border: `1px solid ${isSelected ? "var(--accent)" : "var(--border)"}`,
                          }}
                        >
                          <div className="min-w-0">
                            <div className="flex items-center gap-2 font-mono text-[12.5px] font-semibold">
                              <span className="truncate">{u.username}</span>
                              {isActiveUser && (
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
                            <div className="mt-0.5 truncate font-mono text-[10.5px]" style={{ color: "var(--text-muted)" }}>
                              Tables: {u.allowedTables.length > 0 ? u.allowedTables.join(", ") : "All tables"}
                            </div>
                          </div>
                          <span
                            className="shrink-0 rounded-[4px] px-2 py-0.5 font-mono text-[10.5px] uppercase"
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
                </div>
              )}

              {switchDbUsername && (
                <form
                  onSubmit={handleSwitchDbUserSubmit}
                  className="space-y-2.5 rounded-[6px] p-3"
                  style={{
                    backgroundColor: "var(--bg-subtle)",
                    border: "1px solid var(--border)",
                  }}
                >
                  <div className="text-[12px] font-medium">
                    Enter password for <code className="font-mono">{switchDbUsername}</code>
                  </div>
                  <div className="flex gap-2">
                    <input
                      type="password"
                      value={switchDbPassword}
                      onChange={(e) => setSwitchDbPassword(e.target.value)}
                      placeholder={`Password for ${switchDbUsername}`}
                      className="tdb-input flex-1 font-mono"
                      autoFocus
                      autoComplete="current-password"
                    />
                    <button
                      type="submit"
                      disabled={switchingDbUser || !switchDbPassword}
                      className="tdb-btn tdb-btn-primary h-[28px] px-3"
                    >
                      {switchingDbUser ? "Entering..." : "Enter"}
                    </button>
                  </div>
                  {switchDbError && (
                    <div
                      className="rounded-[6px] p-2 text-[11.5px]"
                      style={{
                        backgroundColor: "var(--status-err-bg)",
                        border: "1px solid var(--status-err-border)",
                        color: "var(--status-err-text)",
                      }}
                    >
                      {switchDbError}
                    </div>
                  )}
                </form>
              )}

              <div
                className="flex flex-wrap items-center justify-between gap-2 pt-2"
                style={{ borderTop: "1px solid var(--border)" }}
              >
                <div className="flex items-center gap-1.5">
                  {session.dbUser && (
                    <button
                      type="button"
                      disabled={switchingDbUser}
                      onClick={() => void handleResetToParentUser()}
                      className="tdb-btn"
                    >
                      Back to {session.user}
                    </button>
                  )}
                  <button
                    type="button"
                    onClick={() => {
                      setNewDbUserError(null);
                      setNewDbUserSuccess(null);
                      setActiveModal("createDbUser");
                    }}
                    className="tdb-btn"
                  >
                    + Create User
                  </button>
                </div>
                <div className="flex items-center gap-1.5">
                  <button
                    type="button"
                    disabled={loadingDbUsers}
                    onClick={() => void loadDbUsers()}
                    className="tdb-btn"
                  >
                    Refresh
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
        </div>
      )}

      {/* Modal: Create Database User */}
      {activeModal === "createDbUser" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[460px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">
                Create Database User — {basenameOfPath(session.activeDb)}
              </span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <form onSubmit={handleCreateDbUserSubmit} className="space-y-3 p-4">
              <p className="m-0 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                Stores a scoped user inside <code>__tinydb_users</code> for{" "}
                <code>{basenameOfPath(session.activeDb)}</code>.
              </p>
              <div>
                <label
                  htmlFor="tdb-dbuser-name"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Username
                </label>
                <input
                  id="tdb-dbuser-name"
                  type="text"
                  value={newDbUserUsername}
                  onChange={(e) => setNewDbUserUsername(e.target.value)}
                  placeholder="e.g. reader1"
                  className="tdb-input w-full font-mono"
                  autoComplete="off"
                />
              </div>
              <div>
                <label
                  htmlFor="tdb-dbuser-pass"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Password
                </label>
                <input
                  id="tdb-dbuser-pass"
                  type="password"
                  value={newDbUserPassword}
                  onChange={(e) => setNewDbUserPassword(e.target.value)}
                  placeholder="Enter password"
                  className="tdb-input w-full font-mono"
                  autoComplete="new-password"
                />
              </div>
              <div>
                <label
                  htmlFor="tdb-dbuser-role"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Database Role
                </label>
                <select
                  id="tdb-dbuser-role"
                  value={newDbUserRole}
                  onChange={(e) => setNewDbUserRole(e.target.value as "admin" | "editor" | "viewer")}
                  className="tdb-input w-full font-mono"
                >
                  <option value="admin">admin (full DB &amp; user management)</option>
                  <option value="editor">editor (read &amp; write tables)</option>
                  <option value="viewer">viewer (SELECT only)</option>
                </select>
              </div>
              {newDbUserRole !== "admin" && (
                <div>
                  <label
                    htmlFor="tdb-dbuser-tables"
                    className="mb-1 block text-[12px] font-medium"
                    style={{ color: "var(--text-secondary)" }}
                  >
                    Allowed Tables (optional, comma-separated)
                  </label>
                  <input
                    id="tdb-dbuser-tables"
                    type="text"
                    value={newDbUserTables}
                    onChange={(e) => setNewDbUserTables(e.target.value)}
                    placeholder="Leave empty for all tables, or e.g. users,orders"
                    className="tdb-input w-full font-mono"
                    autoComplete="off"
                  />
                </div>
              )}
              {newDbUserError && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err-border)",
                    color: "var(--status-err-text)",
                  }}
                >
                  {newDbUserError}
                </div>
              )}
              {newDbUserSuccess && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-ok-bg)",
                    border: "1px solid var(--status-ok-border)",
                    color: "var(--status-ok-text)",
                  }}
                >
                  {newDbUserSuccess}
                </div>
              )}
              <div className="flex justify-end gap-2 pt-1">
                <button type="button" onClick={() => setActiveModal(null)} className="tdb-btn">
                  Close
                </button>
                <button type="submit" disabled={creatingDbUser} className="tdb-btn tdb-btn-primary">
                  {creatingDbUser ? "Saving..." : "Create Database User"}
                </button>
              </div>
            </form>
          </div>
        </div>
      )}

      {/* Modal: Switch Database User */}
      {activeModal === "switchDbUser" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[460px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">
                Switch Database User — {basenameOfPath(session.activeDb)}
              </span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <form onSubmit={handleSwitchDbUserSubmit} className="space-y-3 p-4">
              <div
                className="rounded-[6px] p-2.5 font-mono text-[11.5px]"
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  border: "1px solid var(--border)",
                }}
              >
                Current principal:{" "}
                <strong>
                  {session.dbUser
                    ? `${session.dbUser} (${session.dbRole})`
                    : `${session.user} (${session.role} · parent)`}
                </strong>
              </div>

              {loadingDbUsers ? (
                <div className="text-[11.5px]" style={{ color: "var(--text-muted)" }}>
                  Loading database users...
                </div>
              ) : dbUsersList.length > 0 ? (
                <div>
                  <div className="mb-1 text-[11px] font-medium" style={{ color: "var(--text-secondary)" }}>
                    Users in this database (click to select):
                  </div>
                  <div className="flex flex-wrap gap-1.5">
                    {dbUsersList.map((u) => (
                      <button
                        key={u.username}
                        type="button"
                        onClick={() => setSwitchDbUsername(u.username)}
                        className="tdb-btn h-[24px] px-2 font-mono text-[11px]"
                      >
                        {u.username} ({u.role})
                      </button>
                    ))}
                  </div>
                </div>
              ) : (
                <div className="text-[11.5px]" style={{ color: "var(--text-muted)" }}>
                  No database-scoped users found yet (or current role cannot list users). Use{" "}
                  <strong>Database → Create Database User</strong> first.
                </div>
              )}

              <div>
                <label
                  htmlFor="tdb-switch-dbuser-name"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Database Username
                </label>
                <input
                  id="tdb-switch-dbuser-name"
                  type="text"
                  value={switchDbUsername}
                  onChange={(e) => setSwitchDbUsername(e.target.value)}
                  placeholder="Enter database username"
                  className="tdb-input w-full font-mono"
                  autoComplete="off"
                />
              </div>
              <div>
                <label
                  htmlFor="tdb-switch-dbuser-pass"
                  className="mb-1 block text-[12px] font-medium"
                  style={{ color: "var(--text-secondary)" }}
                >
                  Password
                </label>
                <input
                  id="tdb-switch-dbuser-pass"
                  type="password"
                  value={switchDbPassword}
                  onChange={(e) => setSwitchDbPassword(e.target.value)}
                  placeholder="Enter database user password"
                  className="tdb-input w-full font-mono"
                  autoComplete="current-password"
                />
              </div>

              {switchDbError && (
                <div
                  className="rounded-[6px] p-2.5 text-[12px]"
                  style={{
                    backgroundColor: "var(--status-err-bg)",
                    border: "1px solid var(--status-err-border)",
                    color: "var(--status-err-text)",
                  }}
                >
                  {switchDbError}
                </div>
              )}

              <div className="flex flex-wrap items-center justify-between gap-2 pt-1">
                {session.dbUser ? (
                  <button
                    type="button"
                    disabled={switchingDbUser}
                    onClick={() => void handleResetToParentUser()}
                    className="tdb-btn"
                  >
                    Back to {session.user} (parent)
                  </button>
                ) : (
                  <span />
                )}
                <div className="flex gap-2">
                  <button type="button" onClick={() => setActiveModal(null)} className="tdb-btn">
                    Cancel
                  </button>
                  <button type="submit" disabled={switchingDbUser} className="tdb-btn tdb-btn-primary">
                    {switchingDbUser ? "Switching..." : "Switch User"}
                  </button>
                </div>
              </div>
            </form>
          </div>
        </div>
      )}

      {/* Modal: Manage Users (List & Switch Parent Users) */}
      {activeModal === "users" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[500px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">Manage Users</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-3 p-4 text-[12px]">
              <div
                className="flex flex-wrap items-center justify-between gap-2 rounded-[6px] p-2.5 font-mono text-[11.5px]"
                style={{
                  backgroundColor: "var(--bg-subtle)",
                  border: "1px solid var(--border)",
                }}
              >
                <span>
                  Signed in: <strong>{session.user}</strong> ({session.role})
                </span>
                <span className="text-[10.5px]" style={{ color: "var(--text-muted)" }}>
                  {session.hosted ? "device master.auth" : "~/.tinydb/master.auth"}
                </span>
              </div>

              {loadingParentUsers ? (
                <div className="py-4 text-center font-mono text-[12px]" style={{ color: "var(--text-muted)" }}>
                  Loading users...
                </div>
              ) : parentUsersList.length === 0 ? (
                <div
                  className="rounded-[6px] p-3 text-[12px]"
                  style={{
                    backgroundColor: "var(--bg-subtle)",
                    border: "1px solid var(--border)",
                    color: "var(--text-secondary)",
                  }}
                >
                  No users found in master.auth.
                </div>
              ) : (
                <div className="space-y-1.5">
                  <div className="text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                    Available users (click another user to switch):
                  </div>
                  <div className="max-h-52 space-y-1.5 overflow-y-auto pr-0.5">
                    {parentUsersList.map((u) => {
                      const isCurrent = u.username === session.user && !session.dbUser;
                      const isSelected = switchParentUsername === u.username;
                      return (
                        <button
                          key={u.username}
                          type="button"
                          onClick={() => {
                            if (isCurrent) return;
                            if (session.authProvider === "google" && u.username === "tdb") {
                              void handleSwitchBackToGoogleOwner();
                              return;
                            }
                            setSwitchParentUsername(u.username);
                            setSwitchParentPassword("");
                            setSwitchParentError(null);
                          }}
                          className="flex w-full items-center justify-between gap-2 rounded-[6px] px-3 py-2 text-left transition-colors"
                          style={{
                            backgroundColor: isSelected ? "var(--bg-hover)" : "var(--bg-surface)",
                            border: `1px solid ${isSelected ? "var(--accent)" : "var(--border)"}`,
                            cursor: isCurrent ? "default" : "pointer",
                          }}
                        >
                          <div className="flex min-w-0 items-center gap-2 font-mono text-[12.5px] font-semibold">
                            <span className="truncate">{u.username}</span>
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
                            className="shrink-0 rounded-[4px] px-2 py-0.5 font-mono text-[10.5px] uppercase"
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
                </div>
              )}

              {switchParentUsername && (
                <form
                  onSubmit={handleSwitchParentUserSubmit}
                  className="space-y-2.5 rounded-[6px] p-3"
                  style={{
                    backgroundColor: "var(--bg-subtle)",
                    border: "1px solid var(--border)",
                  }}
                >
                  <div className="text-[12px] font-medium">
                    Enter password for <code className="font-mono">{switchParentUsername}</code>
                  </div>
                  <div className="flex gap-2">
                    <input
                      type="password"
                      value={switchParentPassword}
                      onChange={(e) => setSwitchParentPassword(e.target.value)}
                      placeholder={`Password for ${switchParentUsername}`}
                      className="tdb-input flex-1 font-mono"
                      autoFocus
                      autoComplete="current-password"
                    />
                    <button
                      type="submit"
                      disabled={switchingParentUser || !switchParentPassword}
                      className="tdb-btn tdb-btn-primary h-[28px] px-3"
                    >
                      {switchingParentUser ? "Switching..." : "Switch"}
                    </button>
                  </div>
                  {switchParentError && (
                    <div
                      className="rounded-[6px] p-2 text-[11.5px]"
                      style={{
                        backgroundColor: "var(--status-err-bg)",
                        border: "1px solid var(--status-err-border)",
                        color: "var(--status-err-text)",
                      }}
                    >
                      {switchParentError}
                    </div>
                  )}
                </form>
              )}

              <div
                className="flex flex-wrap items-center justify-between gap-2 pt-2"
                style={{ borderTop: "1px solid var(--border)" }}
              >
                <button
                  type="button"
                  onClick={() => {
                    setNewUserError(null);
                    setNewUserSuccess(null);
                    setActiveModal("createUser");
                  }}
                  className="tdb-btn"
                >
                  + Create User
                </button>
                <div className="flex items-center gap-1.5">
                  <button
                    type="button"
                    disabled={loadingParentUsers}
                    onClick={() => void loadParentUsers()}
                    className="tdb-btn"
                  >
                    Refresh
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
        </div>
      )}

      {/* Modal: SQL Reference */}
      {activeModal === "sqlRef" && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center p-4"
          style={{ backgroundColor: "rgba(0,0,0,0.45)" }}
        >
          <div className="tdb-panel w-full max-w-[540px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">TinyDB SQL Reference</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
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
          <div className="tdb-panel w-full max-w-[400px] overflow-hidden shadow-md">
            <div
              className="flex items-center justify-between px-3.5 py-2.5"
              style={{
                backgroundColor: "var(--bg-subtle)",
                borderBottom: "1px solid var(--border)",
              }}
            >
              <span className="text-[12px] font-semibold">About Tdb Net</span>
              <button
                type="button"
                onClick={() => setActiveModal(null)}
                className="tdb-btn tdb-btn-ghost h-[22px] w-[22px] p-0"
              >
                <X className="h-3.5 w-3.5" />
              </button>
            </div>
            <div className="space-y-3 p-4 text-[12px]">
              <div className="flex items-center gap-2.5">
                <TinyDBLogo size={32} className="rounded-[7px]" />
                <div>
                  <div className="font-semibold">Tdb Net v1.0</div>
                  <div className="font-mono text-[11px]" style={{ color: "var(--text-muted)" }}>
                    TinyDB C++23 Relational Engine
                  </div>
                </div>
              </div>
              <div style={{ color: "var(--text-secondary)" }}>
                Desktop SQL workbench for TinyDB over the binary TCP wire protocol (port 9090),
                compatible with localhost and Cloud Run deployments.
              </div>
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
