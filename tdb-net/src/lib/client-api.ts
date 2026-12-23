export interface GoogleAccountInfo {
  uid: string;
  email?: string;
  name?: string;
  picture?: string;
}

export interface ClientSessionState {
  sessionId: string;
  user: string;
  role: string;
  host: string;
  port: number;
  activeDb: string;
  isTemporary: boolean;
  dbUser?: string;
  dbRole?: string;
  hosted?: boolean;
  authProvider?: "google" | "password";
  googleUser?: GoogleAccountInfo;
}

const TARGET_STORAGE_KEY = "tdb-net-target";
const SESSION_STORAGE_KEY = "tdb-net-session";
const DEVICE_ID_STORAGE_KEY = "tdb-net-device-id";
const DEVICE_AUTH_BACKUP_KEY = "tdb-net-device-master-auth";
const DRAFT_PREFIX = "tdb-net-sql-draft:";
const MESSAGES_PREFIX = "tdb-net-sql-messages:";
const PREFS_STORAGE_KEY = "tdb-net-workbench-prefs";

export function getOrCreateDeviceId(): string {
  if (typeof window === "undefined") return "";
  try {
    const existing = window.localStorage.getItem(DEVICE_ID_STORAGE_KEY);
    if (existing && /^[A-Za-z0-9_-]{8,64}$/.test(existing)) {
      return existing;
    }
    const generated =
      typeof crypto !== "undefined" && typeof crypto.randomUUID === "function"
        ? crypto.randomUUID().replace(/-/g, "")
        : `dev_${Math.random().toString(36).slice(2)}${Date.now().toString(36)}`;
    window.localStorage.setItem(DEVICE_ID_STORAGE_KEY, generated);
    return generated;
  } catch {
    return "";
  }
}

export function loadDeviceAuthBackup(): string {
  if (typeof window === "undefined") return "";
  try {
    return window.localStorage.getItem(DEVICE_AUTH_BACKUP_KEY) || "";
  } catch {
    return "";
  }
}

export function saveDeviceAuthBackup(snapshot: string | null | undefined): void {
  if (typeof window === "undefined") return;
  try {
    if (!snapshot) {
      window.localStorage.removeItem(DEVICE_AUTH_BACKUP_KEY);
    } else {
      window.localStorage.setItem(DEVICE_AUTH_BACKUP_KEY, snapshot);
    }
  } catch {
    // Ignore storage errors.
  }
}

export interface WorkbenchPrefs {
  sidebarWidth: number;
  editorPercent: number;
  showExplorer: boolean;
  showWireInspector: boolean;
}

export function loadSqlDraft(dbPath: string, fallback: string): string {
  if (typeof window === "undefined") return fallback;
  try {
    const key = `${DRAFT_PREFIX}${dbPath || "default"}`;
    const saved = window.localStorage.getItem(key);
    return saved !== null ? saved : fallback;
  } catch {
    return fallback;
  }
}

export function saveSqlDraft(dbPath: string, sql: string): void {
  if (typeof window === "undefined") return;
  try {
    const key = `${DRAFT_PREFIX}${dbPath || "default"}`;
    window.localStorage.setItem(key, sql);
  } catch {
    // Ignore storage quota / access errors.
  }
}

export function loadSavedMessages<T>(dbPath: string): T[] {
  if (typeof window === "undefined") return [];
  try {
    const key = `${MESSAGES_PREFIX}${dbPath || "default"}`;
    const raw = window.localStorage.getItem(key);
    if (!raw) return [];
    const parsed = JSON.parse(raw);
    return Array.isArray(parsed) ? (parsed as T[]) : [];
  } catch {
    return [];
  }
}

export function saveMessages<T>(dbPath: string, messages: T[]): void {
  if (typeof window === "undefined") return;
  try {
    const key = `${MESSAGES_PREFIX}${dbPath || "default"}`;
    window.localStorage.setItem(key, JSON.stringify(messages.slice(0, 50)));
  } catch {
    // Ignore storage errors.
  }
}

export function loadWorkbenchPrefs(): Partial<WorkbenchPrefs> {
  if (typeof window === "undefined") return {};
  try {
    const raw = window.localStorage.getItem(PREFS_STORAGE_KEY);
    if (!raw) return {};
    return JSON.parse(raw) as Partial<WorkbenchPrefs>;
  } catch {
    return {};
  }
}

export function saveWorkbenchPrefs(prefs: WorkbenchPrefs): void {
  if (typeof window === "undefined") return;
  try {
    window.localStorage.setItem(PREFS_STORAGE_KEY, JSON.stringify(prefs));
  } catch {
    // Ignore storage errors.
  }
}

export function parseTargetString(raw: string): { host: string; port: number } | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  const lastColon = trimmed.lastIndexOf(":");
  if (lastColon <= 0 || lastColon === trimmed.length - 1) {
    return null;
  }
  const host = trimmed.slice(0, lastColon).trim();
  const port = Number(trimmed.slice(lastColon + 1).trim());
  if (!host || !Number.isInteger(port) || port < 1 || port > 65535) {
    return null;
  }
  return { host, port };
}

export function loadSavedTarget(): string {
  if (typeof window === "undefined") return "127.0.0.1:9090";
  try {
    return window.localStorage.getItem(TARGET_STORAGE_KEY) || "127.0.0.1:9090";
  } catch {
    return "127.0.0.1:9090";
  }
}

export function saveTarget(target: string): void {
  if (typeof window === "undefined") return;
  try {
    window.localStorage.setItem(TARGET_STORAGE_KEY, target.trim());
  } catch {
    // Ignore storage errors.
  }
}

export function loadSavedSession(): ClientSessionState | null {
  if (typeof window === "undefined") return null;
  try {
    const raw = window.localStorage.getItem(SESSION_STORAGE_KEY);
    if (!raw) return null;
    const parsed = JSON.parse(raw) as ClientSessionState;
    if (!parsed.sessionId || !parsed.host || !parsed.port) return null;
    return parsed;
  } catch {
    return null;
  }
}

export function saveSession(session: ClientSessionState | null): void {
  if (typeof window === "undefined") return;
  try {
    if (!session) {
      window.localStorage.removeItem(SESSION_STORAGE_KEY);
    } else {
      window.localStorage.setItem(SESSION_STORAGE_KEY, JSON.stringify(session));
    }
  } catch {
    // Ignore storage errors.
  }
}

export function buildApiHeaders(params: {
  host: string;
  port: number;
  sessionId?: string;
  user?: string;
}): Record<string, string> {
  const headers: Record<string, string> = {
    "Content-Type": "application/json",
    "x-tinydb-host": params.host,
    "x-tinydb-port": String(params.port),
  };
  if (params.sessionId) {
    headers["x-tinydb-session"] = params.sessionId;
  }
  if (params.user) {
    headers["x-tinydb-user"] = params.user;
  }
  const deviceId = getOrCreateDeviceId();
  if (deviceId) {
    headers["x-tinydb-device"] = deviceId;
  }
  return headers;
}

export function formatBytes(bytes: number): string {
  if (bytes < 1024) return `${bytes} B`;
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
  if (bytes < 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(2)} MB`;
  return `${(bytes / (1024 * 1024 * 1024)).toFixed(2)} GB`;
}

export function formatTimestamp(ms: number): string {
  if (!ms) return "-";
  const d = new Date(ms);
  return d.toLocaleString(undefined, {
    year: "numeric",
    month: "2-digit",
    day: "2-digit",
    hour: "2-digit",
    minute: "2-digit",
  });
}

export function basenameOfPath(fullPath: string): string {
  if (!fullPath) return "No database";
  const normalized = fullPath.replace(/\\/g, "/");
  const idx = normalized.lastIndexOf("/");
  return idx >= 0 ? normalized.slice(idx + 1) : normalized;
}

export function dbSlugFromPath(fullPath: string): string {
  const base = basenameOfPath(fullPath);
  return base.replace(/\.db$/i, "");
}

export function buildDbWorkbenchRoute(
  session: Pick<ClientSessionState, "user" | "googleUser">,
  activePath: string
): string {
  const userId = session.googleUser?.uid || session.user || "local";
  const dbSlug = dbSlugFromPath(activePath);
  return `/dashboard/${encodeURIComponent(userId)}/${encodeURIComponent(dbSlug)}`;
}
