import fs from "node:fs";
import net from "node:net";
import tls from "node:tls";
import crypto from "node:crypto";
import {
  buildCheckpointFrame,
  buildCloseFrame,
  buildDbUserSwitchFrame,
  buildOpenDbFrame,
  decodeResponseFrame,
  MAX_PAYLOAD_LENGTH,
  WIRE_HEADER_SIZE,
  WIRE_MAGIC,
  WIRE_VERSION,
  WireProtocolError,
  type WireResponse,
} from "./tinydb-wire";
import { verifyGoogleSessionFromRequest } from "./firebase-admin";

export class SessionAuthError extends Error {
  readonly status: number;
  constructor(status: number, message: string) {
    super(message);
    this.name = "SessionAuthError";
    this.status = status;
  }
}

export interface ServerTarget {
  host: string;
  port: number;
}

export interface PooledSession {
  id: string;
  socket: net.Socket;
  host: string;
  port: number;
  user: string;
  role: string;
  uid?: string;
  activeDb: string;
  isTemporary: boolean;
  lastUsedAt: number;
  pending: Promise<void>;
}

const IDLE_TTL_MS = 15 * 60 * 1000;
const CONNECT_TIMEOUT_MS = 6000;
const REQUEST_TIMEOUT_MS = 20000;
const MAX_POOL_SIZE = 512;

declare global {
  // eslint-disable-next-line no-var
  var __tdbNetSessionPool: Map<string, PooledSession> | undefined;
  // eslint-disable-next-line no-var
  var __tdbNetCleanupTimer: ReturnType<typeof setInterval> | undefined;
}

function getPool(): Map<string, PooledSession> {
  if (!globalThis.__tdbNetSessionPool) {
    globalThis.__tdbNetSessionPool = new Map();
  }
  if (!globalThis.__tdbNetCleanupTimer) {
    globalThis.__tdbNetCleanupTimer = setInterval(() => {
      const now = Date.now();
      for (const [id, entry] of globalThis.__tdbNetSessionPool!.entries()) {
        if (now - entry.lastUsedAt > IDLE_TTL_MS || entry.socket.destroyed) {
          destroySession(id);
        }
      }
    }, 60_000);
    globalThis.__tdbNetCleanupTimer.unref?.();
  }
  return globalThis.__tdbNetSessionPool;
}

export function resolveServerTarget(req: Request, bodyOverride?: { host?: string; port?: number | string }): ServerTarget {
  // In hosted mode, always lock to the built-in TinyDB server to prevent
  // host/port header spoofing, tenant-isolation bypass, and SSRF.
  if (process.env.TINYDB_HOSTED === "true") {
    const builtInHost = process.env.TINYDB_HOST || "127.0.0.1";
    const builtInPort = Number(process.env.TINYDB_PORT || 9090);
    return { host: builtInHost, port: builtInPort };
  }

  const headerHost = req.headers.get("x-tinydb-host")?.trim();
  const headerPort = req.headers.get("x-tinydb-port")?.trim();

  const rawHost = bodyOverride?.host?.trim() || headerHost || process.env.TINYDB_HOST || "127.0.0.1";
  const rawPort = bodyOverride?.port ?? headerPort ?? process.env.TINYDB_PORT ?? 9090;
  const parsedPort = Number(rawPort);

  if (!Number.isInteger(parsedPort) || parsedPort < 1 || parsedPort > 65535) {
    throw new Error(`Invalid TinyDB port: ${String(rawPort)}`);
  }
  return { host: rawHost, port: parsedPort };
}

export function openTcpSocket(target: ServerTarget, timeoutMs = CONNECT_TIMEOUT_MS): Promise<net.Socket> {
  return new Promise((resolve, reject) => {
    const useTls = process.env.TINYDB_TLS === "true";
    const caPath = process.env.TINYDB_TLS_CA?.trim();
    const rejectUnauthorized = process.env.TINYDB_TLS_REJECT_UNAUTHORIZED !== "false";

    const onConnect = () => {
      clearTimeout(timer);
      resolve(socket);
    };

    let socket: net.Socket;
    if (useTls) {
      let ca: Buffer | undefined;
      if (caPath) {
        try {
          ca = fs.readFileSync(caPath);
        } catch (err) {
          reject(new Error(`Failed to read TINYDB_TLS_CA file '${caPath}': ${(err as Error).message}`));
          return;
        }
      }
      socket = tls.connect({
        host: target.host,
        port: target.port,
        minVersion: "TLSv1.3",
        ca,
        rejectUnauthorized,
      });
      socket.once("secureConnect", onConnect);
    } else {
      socket = net.createConnection({ host: target.host, port: target.port });
      socket.once("connect", onConnect);
    }
    socket.setNoDelay(true);

    const timer = setTimeout(() => {
      socket.destroy();
      reject(new Error(`Connection timed out after ${timeoutMs}ms (${target.host}:${target.port})`));
    }, timeoutMs);

    socket.once("error", (err) => {
      clearTimeout(timer);
      socket.destroy();
      reject(new Error(`Unable to reach TinyDB server at ${target.host}:${target.port}: ${err.message}`));
    });
  });
}

export function sendFrameOnSocket(
  socket: net.Socket,
  frame: Buffer,
  timeoutMs = REQUEST_TIMEOUT_MS
): Promise<{ response: WireResponse; wireBytes: number }> {
  return new Promise((resolve, reject) => {
    if (socket.destroyed || !socket.writable) {
      reject(new Error("TCP socket is closed"));
      return;
    }

    let chunks: Buffer[] = [];
    let totalLen = 0;
    let expectedPayloadLen = -1;
    let respOpCode = 0;
    let settled = false;

    const cleanup = () => {
      clearTimeout(timer);
      socket.off("data", onData);
      socket.off("error", onError);
      socket.off("close", onClose);
    };

    const fail = (err: Error) => {
      if (settled) return;
      settled = true;
      cleanup();
      reject(err);
    };

    const timer = setTimeout(() => {
      // Destroy timed-out socket so late response bytes cannot desync subsequent frames.
      socket.destroy();
      fail(new Error(`TinyDB server response timed out after ${timeoutMs}ms`));
    }, timeoutMs);

    const onError = (err: Error) => fail(new Error(`Socket error: ${err.message}`));
    const onClose = () => fail(new Error("Connection closed by TinyDB server before response completed"));

    const onData = (chunk: Buffer) => {
      chunks.push(chunk);
      totalLen += chunk.length;

      if (expectedPayloadLen < 0 && totalLen >= WIRE_HEADER_SIZE) {
        const merged = Buffer.concat(chunks, totalLen);
        chunks = [merged];
        const magic = merged[0];
        const version = merged[1];
        respOpCode = merged[2];
        const payloadLen = merged.readInt32BE(3);

        if (magic !== WIRE_MAGIC) {
          socket.destroy();
          fail(new WireProtocolError(`Invalid protocol magic byte: 0x${magic.toString(16)}`));
          return;
        }
        if (version !== WIRE_VERSION) {
          socket.destroy();
          fail(new WireProtocolError(`Unsupported protocol version: ${version}`));
          return;
        }
        if (payloadLen < 0 || payloadLen > MAX_PAYLOAD_LENGTH) {
          socket.destroy();
          fail(new WireProtocolError(`Invalid payload length: ${payloadLen}`));
          return;
        }
        expectedPayloadLen = payloadLen;
      }

      if (expectedPayloadLen >= 0 && totalLen >= WIRE_HEADER_SIZE + expectedPayloadLen) {
        const merged = Buffer.concat(chunks, totalLen);
        const payload = merged.subarray(WIRE_HEADER_SIZE, WIRE_HEADER_SIZE + expectedPayloadLen);
        try {
          const response = decodeResponseFrame(respOpCode, payload);
          settled = true;
          cleanup();
          resolve({ response, wireBytes: WIRE_HEADER_SIZE + expectedPayloadLen });
        } catch (err) {
          fail(err instanceof Error ? err : new Error(String(err)));
        }
      }
    };

    socket.on("data", onData);
    socket.once("error", onError);
    socket.once("close", onClose);

    socket.write(frame, (err) => {
      if (err) {
        fail(new Error(`Failed to write frame: ${err.message}`));
      }
    });
  });
}

export async function runOneShot(
  target: ServerTarget,
  frame: Buffer
): Promise<{ response: WireResponse; wireBytes: number }> {
  const socket = await openTcpSocket(target);
  try {
    return await sendFrameOnSocket(socket, frame);
  } finally {
    try {
      socket.end(buildCloseFrame());
    } catch {
      socket.destroy();
    }
  }
}

function evictOldestIfFull(pool: Map<string, PooledSession>): void {
  if (pool.size < MAX_POOL_SIZE) return;
  let oldestId: string | null = null;
  let oldestAt = Infinity;
  for (const [id, entry] of pool.entries()) {
    if (entry.lastUsedAt < oldestAt) {
      oldestAt = entry.lastUsedAt;
      oldestId = id;
    }
  }
  if (oldestId) {
    destroySession(oldestId);
  }
}

export function registerSession(params: {
  socket: net.Socket;
  host: string;
  port: number;
  user: string;
  role: string;
  uid?: string;
  activeDb?: string;
  isTemporary?: boolean;
}): PooledSession {
  const pool = getPool();
  evictOldestIfFull(pool);
  const id = crypto.randomUUID();
  const entry: PooledSession = {
    id,
    socket: params.socket,
    host: params.host,
    port: params.port,
    user: params.user,
    role: params.role,
    uid: params.uid,
    activeDb: params.activeDb ?? "",
    isTemporary: params.isTemporary ?? false,
    lastUsedAt: Date.now(),
    pending: Promise.resolve(),
  };
  pool.set(id, entry);
  return entry;
}

export function getSession(sessionId: string | null | undefined): PooledSession | undefined {
  if (!sessionId) return undefined;
  const entry = getPool().get(sessionId);
  if (!entry) return undefined;
  if (entry.socket.destroyed) {
    getPool().delete(sessionId);
    return undefined;
  }
  entry.lastUsedAt = Date.now();
  return entry;
}

export function destroySession(sessionId: string | null | undefined): void {
  if (!sessionId) return;
  const pool = getPool();
  const entry = pool.get(sessionId);
  if (!entry) return;
  pool.delete(sessionId);
  try {
    if (!entry.socket.destroyed) {
      entry.socket.end(buildCloseFrame());
    }
  } catch {
    // Ignore close errors.
  }
  entry.socket.destroy();
}

/**
 * Sends a wire frame on a pooled session (preserving active transactions), transparently
 * reconnecting on the target host:port if the socket closed or a cold serverless instance
 * does not yet hold the session socket.
 */
export async function sendOnSession(
  req: Request,
  frame: Buffer
): Promise<{ response: WireResponse; wireBytes: number; session: PooledSession }> {
  const sessionId = req.headers.get("x-tinydb-session")?.trim();
  const target = resolveServerTarget(req);
  const isHosted = process.env.TINYDB_HOSTED === "true";

  let verifiedUid: string | undefined;
  if (isHosted) {
    const googleUser = await verifyGoogleSessionFromRequest(req);
    if (!googleUser) {
      throw new SessionAuthError(401, "Authentication required. Please sign in with Google.");
    }
    verifiedUid = googleUser.uid;
  }

  let entry = getSession(sessionId);
  if (entry && isHosted && entry.uid && entry.uid !== verifiedUid) {
    throw new SessionAuthError(403, "Session does not belong to the authenticated user.");
  }

  if (!entry || entry.host !== target.host || entry.port !== target.port) {
    const pool = getPool();
    evictOldestIfFull(pool);
    const socket = await openTcpSocket(target);
    const id = sessionId && !pool.has(sessionId) ? sessionId : crypto.randomUUID();
    entry = {
      id,
      socket,
      host: target.host,
      port: target.port,
      user: req.headers.get("x-tinydb-user")?.trim() || "tdb",
      role: "parent_superuser",
      uid: verifiedUid,
      activeDb: "",
      isTemporary: false,
      lastUsedAt: Date.now(),
      pending: Promise.resolve(),
    };
    pool.set(id, entry);
  } else if (verifiedUid && !entry.uid) {
    entry.uid = verifiedUid;
  }

  const current = entry;
  let result!: { response: WireResponse; wireBytes: number };
  const run = current.pending.then(async () => {
    current.lastUsedAt = Date.now();
    try {
      result = await sendFrameOnSocket(current.socket, frame);
    } catch (err) {
      // Retry once with a fresh socket if the previous TCP connection dropped due to idle timeout.
      if (current.socket.destroyed || !current.socket.writable) {
        const freshSocket = await openTcpSocket({ host: current.host, port: current.port });
        current.socket = freshSocket;
        if (current.activeDb) {
          await sendFrameOnSocket(current.socket, buildOpenDbFrame(current.activeDb, false));
        }
        if (current.role && current.role !== "parent_superuser") {
          await sendFrameOnSocket(
            current.socket,
            buildDbUserSwitchFrame(current.user, "", true, current.role)
          );
        }
        result = await sendFrameOnSocket(current.socket, frame);
      } else {
        throw err;
      }
    }
  });
  current.pending = run.catch(() => {});
  await run;
  return { ...result, session: current };
}

/**
 * Queues a CHECKPOINT frame on an existing pooled session if still alive.
 * Used by debounced Cloud Storage sync without retaining an HTTP Request object.
 */
export async function checkpointSessionById(sessionId: string): Promise<void> {
  const entry = getSession(sessionId);
  if (!entry) return;
  const run = entry.pending.then(async () => {
    if (entry.socket.destroyed || !entry.socket.writable) return;
    entry.lastUsedAt = Date.now();
    await sendFrameOnSocket(entry.socket, buildCheckpointFrame());
  });
  entry.pending = run.catch(() => {});
  await run;
}
