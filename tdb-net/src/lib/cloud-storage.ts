import fs from "node:fs/promises";
import path from "node:path";
import { resolveAuthBaseDir } from "./device-auth";
import { getAdminBucket } from "./firebase-admin";
import type { DbFileEntry } from "./types";

const CLOUD_PREFIX = "tinydb/users";

export function sanitizeUid(uid: string): string {
  const cleaned = uid.trim();
  if (!/^[A-Za-z0-9_-]{6,128}$/.test(cleaned)) {
    throw new Error("Invalid user identifier.");
  }
  return cleaned;
}

export function sanitizeDbFileName(rawName: string): string | null {
  const base = path.basename(rawName.replace(/\\/g, "/")).trim();
  if (!base || base === "." || base === "..") return null;
  const cleaned = base.replace(/[^A-Za-z0-9._-]/g, "_");
  const lower = cleaned.toLowerCase();
  if (!lower.endsWith(".db")) return null;
  return cleaned;
}

export function getUserLocalRoot(uid: string): string {
  return path.join(resolveAuthBaseDir(), "users", sanitizeUid(uid));
}

export function getUserLocalDbDir(uid: string): string {
  return path.join(getUserLocalRoot(uid), "dbs");
}

export function getUserLocalMasterAuthPath(uid: string): string {
  return path.join(getUserLocalRoot(uid), "master.auth");
}

function getUserCloudMasterAuthKey(uid: string): string {
  return `${CLOUD_PREFIX}/${sanitizeUid(uid)}/master.auth`;
}

function getUserCloudDbPrefix(uid: string): string {
  return `${CLOUD_PREFIX}/${sanitizeUid(uid)}/dbs/`;
}

function getUserCloudDbKey(uid: string, fileName: string): string {
  return `${getUserCloudDbPrefix(uid)}${fileName}`;
}

/**
 * Resolves a requested database path strictly inside the user's isolated local `dbs/` directory.
 * Prevents path traversal and maps bare names (e.g. `mydb.db` or `mydb`) into the user's folder.
 */
export function resolveScopedUserDbPath(uid: string, rawPath: string): {
  fileName: string;
  localPath: string;
  dbDir: string;
} {
  const dbDir = path.resolve(getUserLocalDbDir(uid));
  const trimmed = rawPath.trim();
  let candidateName = path.basename(trimmed.replace(/\\/g, "/"));
  if (!candidateName || candidateName === "." || candidateName === "..") {
    candidateName = `untitled_${Date.now()}.db`;
  }
  if (!candidateName.toLowerCase().endsWith(".db")) {
    candidateName = `${candidateName}.db`;
  }
  const fileName = sanitizeDbFileName(candidateName);
  if (!fileName) {
    throw new Error("Invalid database filename.");
  }
  const localPath = path.resolve(dbDir, fileName);
  if (!localPath.startsWith(dbDir + path.sep)) {
    throw new Error("Database path escapes user workspace.");
  }
  return { fileName, localPath, dbDir };
}

export function isPathInsideUserDbDir(uid: string, targetPath: string): boolean {
  const dbDir = path.resolve(getUserLocalDbDir(uid));
  const resolved = path.resolve(targetPath);
  return resolved.startsWith(dbDir + path.sep) && resolved.toLowerCase().endsWith(".db");
}

export async function downloadUserMasterAuthFromCloud(uid: string): Promise<string | null> {
  const localPath = getUserLocalMasterAuthPath(uid);
  try {
    const bucket = getAdminBucket();
    const file = bucket.file(getUserCloudMasterAuthKey(uid));
    const [exists] = await file.exists();
    if (!exists) return null;
    const [buf] = await file.download();
    const content = buf.toString("utf8");
    if (!content.trim()) return null;
    await fs.mkdir(path.dirname(localPath), { recursive: true, mode: 0o700 });
    await fs.writeFile(localPath, content, { encoding: "utf8", mode: 0o600 });
    return content;
  } catch (err) {
    console.warn("[cloud-storage] downloadUserMasterAuthFromCloud failed:", err);
    try {
      const fallback = await fs.readFile(localPath, "utf8");
      return fallback.trim() ? fallback : null;
    } catch {
      return null;
    }
  }
}

export async function uploadUserMasterAuthToCloud(uid: string, content: string): Promise<void> {
  const localPath = getUserLocalMasterAuthPath(uid);
  await fs.mkdir(path.dirname(localPath), { recursive: true, mode: 0o700 });
  await fs.writeFile(localPath, content, { encoding: "utf8", mode: 0o600 });

  try {
    const bucket = getAdminBucket();
    const file = bucket.file(getUserCloudMasterAuthKey(uid));
    await file.save(Buffer.from(content, "utf8"), {
      resumable: false,
      contentType: "text/plain; charset=utf-8",
      metadata: { cacheControl: "no-store" },
    });
  } catch (err) {
    console.warn("[cloud-storage] uploadUserMasterAuthToCloud failed:", err);
  }
}

export async function listUserCloudAndLocalDbs(uid: string): Promise<{
  resolvedFolder: string;
  files: DbFileEntry[];
}> {
  const dbDir = path.resolve(getUserLocalDbDir(uid));
  await fs.mkdir(dbDir, { recursive: true, mode: 0o700 });

  const merged = new Map<string, DbFileEntry>();

  // 1. Read local cached .db files
  try {
    const entries = await fs.readdir(dbDir, { withFileTypes: true });
    for (const ent of entries) {
      if (!ent.isFile() || !ent.name.toLowerCase().endsWith(".db")) continue;
      const fullPath = path.join(dbDir, ent.name);
      try {
        const st = await fs.stat(fullPath);
        merged.set(ent.name, {
          name: ent.name,
          fullPath,
          sizeBytes: st.size,
          lastModifiedMs: Math.round(st.mtimeMs),
        });
      } catch {
        // Ignore transient stat error.
      }
    }
  } catch {
    // Ignore local readdir error.
  }

  // 2. Merge with Cloud Storage blobs
  try {
    const bucket = getAdminBucket();
    const prefix = getUserCloudDbPrefix(uid);
    const [cloudFiles] = await bucket.getFiles({ prefix });
    for (const cf of cloudFiles) {
      const rel = cf.name.slice(prefix.length);
      if (!rel || rel.includes("/") || !rel.toLowerCase().endsWith(".db")) continue;
      const meta = cf.metadata;
      const sizeBytes = Number(meta.size || 0);
      const updatedMs = meta.updated ? Date.parse(meta.updated) : 0;
      const fullPath = path.join(dbDir, rel);
      const existing = merged.get(rel);
      if (!existing || updatedMs > existing.lastModifiedMs) {
        merged.set(rel, {
          name: rel,
          fullPath,
          sizeBytes: Number.isFinite(sizeBytes) ? sizeBytes : existing?.sizeBytes ?? 0,
          lastModifiedMs: Number.isFinite(updatedMs) ? updatedMs : existing?.lastModifiedMs ?? 0,
        });
      }
    }
  } catch (err) {
    console.warn("[cloud-storage] listUserCloudAndLocalDbs failed:", err);
  }

  const files = Array.from(merged.values()).sort((a, b) => a.name.localeCompare(b.name));
  return { resolvedFolder: dbDir, files };
}

/**
 * Ensures the user's requested `.db` file is present locally by pulling from Cloud Storage
 * when missing locally or when the cloud copy is newer.
 */
export async function ensureUserDbLocal(uid: string, fileName: string): Promise<string> {
  const { localPath, dbDir } = resolveScopedUserDbPath(uid, fileName);
  await fs.mkdir(dbDir, { recursive: true, mode: 0o700 });

  let localMtimeMs = 0;
  let localExists = false;
  try {
    const st = await fs.stat(localPath);
    localExists = st.isFile();
    localMtimeMs = st.mtimeMs;
  } catch {
    localExists = false;
  }

  try {
    const bucket = getAdminBucket();
    const cf = bucket.file(getUserCloudDbKey(uid, path.basename(localPath)));
    const [exists] = await cf.exists();
    if (!exists) {
      return localPath;
    }

    let shouldDownload = !localExists;
    if (!shouldDownload) {
      const [meta] = await cf.getMetadata();
      const cloudUpdatedMs = meta.updated ? Date.parse(meta.updated) : 0;
      if (cloudUpdatedMs > localMtimeMs + 1500) {
        shouldDownload = true;
      }
    }

    if (shouldDownload) {
      const [buf] = await cf.download();
      const tmpPath = `${localPath}.tmp.${process.pid}.${Date.now()}`;
      await fs.writeFile(tmpPath, buf);
      await fs.rename(tmpPath, localPath);
      // Clean any stale local WAL when pulling a fresh self-contained .db from cloud.
      await fs.unlink(`${localPath}.wal`).catch(() => {});
    }
  } catch (err) {
    console.warn("[cloud-storage] ensureUserDbLocal failed:", err);
  }

  return localPath;
}

export async function uploadUserDbToCloud(uid: string, localDbPath: string): Promise<void> {
  if (!isPathInsideUserDbDir(uid, localDbPath)) {
    return;
  }
  const fileName = path.basename(localDbPath);
  try {
    const buf = await fs.readFile(localDbPath);
    const bucket = getAdminBucket();
    const cf = bucket.file(getUserCloudDbKey(uid, fileName));
    await cf.save(buf, {
      resumable: false,
      contentType: "application/octet-stream",
      metadata: { cacheControl: "no-store" },
    });
  } catch (err) {
    console.warn(`[cloud-storage] uploadUserDbToCloud(${fileName}) failed:`, err);
  }
}

export async function deleteUserDbFromCloudAndLocal(
  uid: string,
  rawDbPath: string
): Promise<{ fileName: string; localPath: string }> {
  const { fileName, localPath } = resolveScopedUserDbPath(uid, rawDbPath);
  // Cancel any pending debounced cloud sync timer so a recent mutation cannot
  // race with deletion and re-upload the deleted database.
  const timerKey = `${uid}:${path.resolve(localPath)}`;
  const timers = getSyncTimers();
  const pendingTimer = timers.get(timerKey);
  if (pendingTimer) {
    clearTimeout(pendingTimer);
    timers.delete(timerKey);
  }
  await fs.unlink(localPath).catch(() => {});
  await fs.unlink(`${localPath}.wal`).catch(() => {});
  try {
    const bucket = getAdminBucket();
    const cf = bucket.file(getUserCloudDbKey(uid, fileName));
    await cf.delete({ ignoreNotFound: true });
  } catch (err) {
    console.warn(`[cloud-storage] deleteUserDbFromCloudAndLocal(${fileName}) failed:`, err);
  }
  return { fileName, localPath };
}

declare global {
  // eslint-disable-next-line no-var
  var __tdbNetCloudSyncTimers: Map<string, ReturnType<typeof setTimeout>> | undefined;
}

function getSyncTimers(): Map<string, ReturnType<typeof setTimeout>> {
  if (!globalThis.__tdbNetCloudSyncTimers) {
    globalThis.__tdbNetCloudSyncTimers = new Map();
  }
  return globalThis.__tdbNetCloudSyncTimers;
}

/**
 * Schedules a debounced checkpoint + upload to Cloud Storage after mutations so
 * rapid SQL writes don't saturate GCS while ensuring edits are durably saved within ~2.5s.
 */
export function scheduleDebouncedDbCloudSync(
  uid: string,
  localDbPath: string,
  checkpointFn: () => Promise<void>,
  delayMs = 2500
): void {
  if (!isPathInsideUserDbDir(uid, localDbPath)) return;
  const key = `${uid}:${path.resolve(localDbPath)}`;
  const timers = getSyncTimers();
  const prev = timers.get(key);
  if (prev) {
    clearTimeout(prev);
  }
  const timer = setTimeout(() => {
    timers.delete(key);
    void (async () => {
      try {
        await checkpointFn();
      } catch {
        // Proceed with best-effort upload even if checkpoint threw.
      }
      await uploadUserDbToCloud(uid, localDbPath);
    })();
  }, delayMs);
  timer.unref?.();
  timers.set(key, timer);
}
