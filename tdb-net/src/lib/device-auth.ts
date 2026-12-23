import crypto from "node:crypto";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import {
  downloadUserMasterAuthFromCloud,
  uploadUserMasterAuthToCloud,
} from "./cloud-storage";

const MASTER_USERNAME = "tdb";
const GOOGLE_OWNER_HASH_SENTINEL = "google_oauth_owner";
const PBKDF2_ITERATIONS = 100_000;
const SALT_BYTES = 16;
const DK_BYTES = 32;
const VALID_ROLES = new Set(["admin", "editor", "viewer", "parent_superuser"]);
const CREATABLE_ROLES = new Set(["admin", "editor", "viewer"]);

export function isHostedBuiltInTarget(host: string, port: number): boolean {
  if (process.env.TINYDB_HOSTED !== "true") {
    return false;
  }
  const normalizedHost = host.trim().toLowerCase();
  const builtInPort = Number(process.env.TINYDB_PORT || 9090);
  return (
    (normalizedHost === "127.0.0.1" || normalizedHost === "localhost") &&
    port === builtInPort
  );
}

export function resolveAuthBaseDir(): string {
  const envDir = process.env.TINYDB_AUTH_DIR?.trim();
  if (envDir) {
    return path.resolve(envDir);
  }
  return path.join(os.homedir(), ".tinydb");
}

export function sanitizeDeviceId(raw: string | null | undefined): string | null {
  if (!raw) return null;
  const cleaned = raw.trim();
  if (!/^[A-Za-z0-9_-]{8,64}$/.test(cleaned)) {
    return null;
  }
  return cleaned;
}

export function resolveDeviceAuthFile(deviceId: string): string {
  return path.join(resolveAuthBaseDir(), "devices", deviceId, "master.auth");
}

export function resolveServerMasterAuthFile(): string {
  return path.join(resolveAuthBaseDir(), "master.auth");
}

export function hashPassword(password: string): string {
  const salt = crypto.randomBytes(SALT_BYTES);
  const dk = crypto.pbkdf2Sync(password, salt, PBKDF2_ITERATIONS, DK_BYTES, "sha256");
  return `pbkdf2_sha256$${PBKDF2_ITERATIONS}$${salt.toString("hex")}$${dk.toString("hex")}`;
}

export function verifyPassword(password: string, storedHash: string): boolean {
  if (!password || !storedHash) return false;
  const parts = storedHash.split("$");
  if (parts.length !== 4 || parts[0] !== "pbkdf2_sha256") return false;
  const iterations = Number(parts[1]);
  if (!Number.isInteger(iterations) || iterations <= 0 || iterations > 2_000_000) return false;

  let salt: Buffer;
  let expectedDk: Buffer;
  try {
    salt = Buffer.from(parts[2], "hex");
    expectedDk = Buffer.from(parts[3], "hex");
  } catch {
    return false;
  }
  if (salt.length === 0 || expectedDk.length === 0) return false;

  const computed = crypto.pbkdf2Sync(password, salt, iterations, expectedDk.length, "sha256");
  if (computed.length !== expectedDk.length) return false;
  return crypto.timingSafeEqual(computed, expectedDk);
}

interface ParsedAuthEntry {
  username: string;
  hash: string;
  role: string;
  rawLine: string;
}

function parseAuthLines(content: string): ParsedAuthEntry[] {
  const entries: ParsedAuthEntry[] = [];
  for (const raw of content.split(/\r?\n/)) {
    const line = raw.trim();
    if (!line) continue;

    let username = MASTER_USERNAME;
    let hash = line;
    let role = "parent_superuser";

    const c1 = line.indexOf(":");
    if (c1 >= 0) {
      username = line.substring(0, c1);
      const rest = line.substring(c1 + 1);
      const c2 = rest.indexOf(":");
      if (c2 < 0) {
        hash = rest;
        if (username !== MASTER_USERNAME) continue;
      } else {
        hash = rest.substring(0, c2);
        const parsedRole = rest.substring(c2 + 1).trim().toLowerCase();
        if (!VALID_ROLES.has(parsedRole)) continue;
        role = parsedRole;
      }
    }

    const isGoogleOwnerLine =
      username === MASTER_USERNAME && hash === GOOGLE_OWNER_HASH_SENTINEL;
    if (!hash.startsWith("pbkdf2_sha256$") && !isGoogleOwnerLine) continue;
    entries.push({ username, hash, role, rawLine: line });
  }
  return entries;
}

async function readFileIfExists(filePath: string): Promise<string | null> {
  try {
    const data = await fs.readFile(filePath, "utf8");
    return data.trim().length > 0 ? data : null;
  } catch {
    return null;
  }
}

async function writeAuthFile(filePath: string, content: string): Promise<void> {
  const dir = path.dirname(filePath);
  await fs.mkdir(dir, { recursive: true, mode: 0o700 });
  await fs.writeFile(filePath, content, { encoding: "utf8", mode: 0o600 });
}

async function loadOrRestoreDeviceAuth(
  deviceId: string,
  authBackup?: string | null
): Promise<string | null> {
  const filePath = resolveDeviceAuthFile(deviceId);
  const existing = await readFileIfExists(filePath);
  if (existing && parseAuthLines(existing).length > 0) {
    return existing;
  }
  if (authBackup && authBackup.trim().length > 0) {
    const parsed = parseAuthLines(authBackup);
    if (parsed.length > 0) {
      const normalized = parsed.map((e) => e.rawLine).join("\n") + "\n";
      await writeAuthFile(filePath, normalized);
      return normalized;
    }
  }
  return null;
}

export async function isDeviceAuthInitialized(
  deviceId: string,
  authBackup?: string | null
): Promise<boolean> {
  const content = await loadOrRestoreDeviceAuth(deviceId, authBackup);
  return content !== null && parseAuthLines(content).length > 0;
}

export async function isLocalServerAuthInitialized(): Promise<boolean> {
  const content = await readFileIfExists(resolveServerMasterAuthFile());
  return content !== null && parseAuthLines(content).length > 0;
}

export async function authenticateOrInitDevice(params: {
  deviceId: string;
  username: string;
  password: string;
  mode?: "login" | "setup";
  authBackup?: string | null;
}): Promise<
  | { ok: true; user: string; role: string; authSnapshot: string }
  | { ok: false; error: string; status: number }
> {
  const username = params.username.trim();
  const password = params.password;
  if (!username) {
    return { ok: false, error: "Username cannot be empty.", status: 400 };
  }
  if (!password) {
    return { ok: false, error: "Password cannot be empty.", status: 400 };
  }

  const filePath = resolveDeviceAuthFile(params.deviceId);
  const existing = await loadOrRestoreDeviceAuth(params.deviceId, params.authBackup);

  if (!existing) {
    if (username !== MASTER_USERNAME) {
      return {
        ok: false,
        error: "Master user 'tdb' must be initialized first on this device.",
        status: 400,
      };
    }
    const hash = hashPassword(password);
    const snapshot = `${MASTER_USERNAME}:${hash}\n`;
    await writeAuthFile(filePath, snapshot);
    return { ok: true, user: MASTER_USERNAME, role: "parent_superuser", authSnapshot: snapshot };
  }

  if (params.mode === "setup") {
    return {
      ok: false,
      error: "A master password is already configured for this device. Please sign in.",
      status: 409,
    };
  }

  const entries = parseAuthLines(existing);
  const match = entries.find((e) => e.username === username);
  if (!match || !verifyPassword(password, match.hash)) {
    return { ok: false, error: "Invalid username or password.", status: 401 };
  }

  return { ok: true, user: match.username, role: match.role, authSnapshot: existing };
}

export async function upsertDeviceUser(params: {
  deviceId: string;
  username: string;
  password: string;
  role: string;
  authBackup?: string | null;
}): Promise<
  | { ok: true; username: string; role: string; authSnapshot: string }
  | { ok: false; error: string; status: number }
> {
  const username = params.username.trim();
  const password = params.password;
  const role = params.role.trim().toLowerCase();

  if (!username) {
    return { ok: false, error: "Username cannot be empty.", status: 400 };
  }
  if (/[\s:]/.test(username)) {
    return { ok: false, error: "Username cannot contain whitespace or ':'.", status: 400 };
  }
  if (username === MASTER_USERNAME) {
    return { ok: false, error: "Cannot overwrite master user 'tdb' here.", status: 400 };
  }
  if (!password) {
    return { ok: false, error: "Password cannot be empty.", status: 400 };
  }
  if (!CREATABLE_ROLES.has(role)) {
    return { ok: false, error: "Role must be admin, editor, or viewer.", status: 400 };
  }

  const existing = await loadOrRestoreDeviceAuth(params.deviceId, params.authBackup);
  if (!existing) {
    return {
      ok: false,
      error: "Master user 'tdb' is not initialized for this device.",
      status: 400,
    };
  }

  const entries = parseAuthLines(existing);
  const hash = hashPassword(password);
  const newLine = `${username}:${hash}:${role}`;

  let replaced = false;
  const lines = entries.map((e) => {
    if (e.username === username) {
      replaced = true;
      return newLine;
    }
    return e.rawLine;
  });
  if (!replaced) {
    lines.push(newLine);
  }

  const snapshot = lines.join("\n") + "\n";
  await writeAuthFile(resolveDeviceAuthFile(params.deviceId), snapshot);
  return { ok: true, username, role, authSnapshot: snapshot };
}

export async function listDeviceUsers(
  deviceId: string,
  authBackup?: string | null
): Promise<Array<{ username: string; role: string }>> {
  const existing = await loadOrRestoreDeviceAuth(deviceId, authBackup);
  if (!existing) return [];
  return parseAuthLines(existing).map((e) => ({
    username: e.username,
    role: e.role,
  }));
}

export async function listLocalServerUsers(): Promise<Array<{ username: string; role: string }>> {
  const existing = await readFileIfExists(resolveServerMasterAuthFile());
  if (!existing) return [];
  return parseAuthLines(existing).map((e) => ({
    username: e.username,
    role: e.role,
  }));
}

export async function ensureCloudAccountMasterAuth(uid: string): Promise<string> {
  const existing = await downloadUserMasterAuthFromCloud(uid);
  if (existing && parseAuthLines(existing).length > 0) {
    return existing;
  }
  const initial = `${MASTER_USERNAME}:${GOOGLE_OWNER_HASH_SENTINEL}:parent_superuser\n`;
  await uploadUserMasterAuthToCloud(uid, initial);
  return initial;
}

export async function listCloudAccountUsers(
  uid: string
): Promise<Array<{ username: string; role: string }>> {
  const content = await ensureCloudAccountMasterAuth(uid);
  return parseAuthLines(content).map((e) => ({
    username: e.username,
    role: e.role,
  }));
}

export async function authenticateCloudAccountUser(params: {
  uid: string;
  username: string;
  password: string;
}): Promise<
  | { ok: true; user: string; role: string }
  | { ok: false; error: string; status: number }
> {
  const username = params.username.trim();
  const password = params.password;
  if (!username) {
    return { ok: false, error: "Username cannot be empty.", status: 400 };
  }
  if (!password) {
    return { ok: false, error: "Password cannot be empty.", status: 400 };
  }

  const content = await ensureCloudAccountMasterAuth(params.uid);
  const entries = parseAuthLines(content);
  const match = entries.find((e) => e.username === username);
  if (!match) {
    return { ok: false, error: "Invalid username or password.", status: 401 };
  }
  if (match.hash === GOOGLE_OWNER_HASH_SENTINEL) {
    return {
      ok: false,
      error: "User 'tdb' is linked to your Google account. Switch to 'tdb' directly without a password.",
      status: 400,
    };
  }
  if (!verifyPassword(password, match.hash)) {
    return { ok: false, error: "Invalid username or password.", status: 401 };
  }
  return { ok: true, user: match.username, role: match.role };
}

export async function upsertCloudAccountUser(params: {
  uid: string;
  username: string;
  password: string;
  role: string;
}): Promise<
  | { ok: true; username: string; role: string }
  | { ok: false; error: string; status: number }
> {
  const username = params.username.trim();
  const password = params.password;
  const role = params.role.trim().toLowerCase();

  if (!username) {
    return { ok: false, error: "Username cannot be empty.", status: 400 };
  }
  if (/[\s:]/.test(username)) {
    return { ok: false, error: "Username cannot contain whitespace or ':'.", status: 400 };
  }
  if (username === MASTER_USERNAME) {
    return { ok: false, error: "Cannot overwrite master user 'tdb' here.", status: 400 };
  }
  if (!password) {
    return { ok: false, error: "Password cannot be empty.", status: 400 };
  }
  if (!CREATABLE_ROLES.has(role)) {
    return { ok: false, error: "Role must be admin, editor, or viewer.", status: 400 };
  }

  const existing = await ensureCloudAccountMasterAuth(params.uid);
  const entries = parseAuthLines(existing);
  const hash = hashPassword(password);
  const newLine = `${username}:${hash}:${role}`;

  let replaced = false;
  const lines = entries.map((e) => {
    if (e.username === username) {
      replaced = true;
      return newLine;
    }
    return e.rawLine;
  });
  if (!replaced) {
    lines.push(newLine);
  }

  const snapshot = lines.join("\n") + "\n";
  await uploadUserMasterAuthToCloud(params.uid, snapshot);
  return { ok: true, username, role };
}
