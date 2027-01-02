import crypto from "node:crypto";
import { NextResponse } from "next/server";
import { ensureUserDbLocal, resolveScopedUserDbPath } from "@/lib/cloud-storage";
import type { PatRecord } from "@/lib/pat-auth";
import {
  destroySession,
  getSession,
  openTcpSocket,
  registerSession,
  resolveServerTarget,
  sendFrameOnSocket,
  sendRawFrameOnSocket,
  type PooledSession,
} from "@/lib/session-pool";
import {
  buildCloseCursorFrame,
  buildFetchBatchFrame,
  buildOpenDbFrame,
  buildPingFrame,
  buildSessionSetScopeFrame,
  decodeBatchDataFrame,
  decodeResponseFrame,
  OpCode,
  type WireResponse,
} from "@/lib/tdb-wire";
import type { WireCell } from "@/lib/types";

export function resolveV1Target(req: Request) {
  return resolveServerTarget(req);
}

export async function allocateV1Session(
  req: Request,
  pat: PatRecord,
  rawDb: string
): Promise<{ session: PooledSession; localPath: string; fileName: string }> {
  const target = resolveV1Target(req);
  const { fileName } = resolveScopedUserDbPath(pat.uid, rawDb);
  const resolvedLocalPath = await ensureUserDbLocal(pat.uid, fileName);

  const socket = await openTcpSocket(target);
  try {
    const ping = await sendFrameOnSocket(socket, buildPingFrame());
    if (ping.response.type !== "PONG") {
      throw new Error("TDB server failed health ping.");
    }
    const openResp = await sendFrameOnSocket(socket, buildOpenDbFrame(resolvedLocalPath, false));
    if (openResp.response.type === "ERROR") {
      throw new Error(openResp.response.message);
    }
    if (openResp.response.type !== "DB_OPENED") {
      throw new Error(`Unexpected OPEN_DB response: ${openResp.response.type}`);
    }
    const allowedTablesCsv = (pat.allowedTables ?? []).join(",");
    const scopeResp = await sendFrameOnSocket(
      socket,
      buildSessionSetScopeFrame(`pat:${pat.id}`, pat.role, allowedTablesCsv)
    );
    if (scopeResp.response.type === "ERROR") {
      throw new Error(scopeResp.response.message);
    }
    if (scopeResp.response.type !== "SCOPE_SET") {
      throw new Error(`Unexpected SESSION_SET_SCOPE response: ${scopeResp.response.type}`);
    }
    const session = registerSession({
      socket,
      host: target.host,
      port: target.port,
      user: `pat:${pat.id}`,
      role: pat.role,
      uid: pat.uid,
      activeDb: openResp.response.activePath,
      isTemporary: openResp.response.isTemporary,
    });
    return { session, localPath: openResp.response.activePath, fileName };
  } catch (err) {
    socket.destroy();
    throw err;
  }
}

export async function getOrOpenV1Session(
  req: Request,
  pat: PatRecord,
  rawDb: string,
  requestedSessionId?: string | null
): Promise<{ session: PooledSession; fileName: string; reused: boolean }> {
  const target = resolveV1Target(req);
  const { fileName, localPath } = resolveScopedUserDbPath(pat.uid, rawDb);

  if (requestedSessionId) {
    const existing = getSession(requestedSessionId);
    if (
      existing &&
      existing.host === target.host &&
      existing.port === target.port &&
      existing.uid === pat.uid &&
      existing.user === `pat:${pat.id}` &&
      existing.activeDb === localPath
    ) {
      return { session: existing, fileName, reused: true };
    }
  }

  const { session } = await allocateV1Session(req, pat, fileName);
  return { session, fileName, reused: false };
}

export async function sendOnV1Session(
  session: PooledSession,
  frame: Buffer
): Promise<{ response: WireResponse; wireBytes: number }> {
  let result!: { response: WireResponse; wireBytes: number };
  const run = session.pending.then(async () => {
    session.lastUsedAt = Date.now();
    result = await sendFrameOnSocket(session.socket, frame);
  });
  session.pending = run.catch(() => {});
  await run;
  return result;
}

export async function fetchBatchOnV1Session(
  session: PooledSession,
  cursorId: number,
  batchSize: number,
  numCols: number
): Promise<
  | { type: "BATCH_DATA"; hasMore: boolean; rows: WireCell[][]; wireBytes: number }
  | { type: "ERROR"; errorCode: number; message: string; wireBytes: number }
> {
  let result!:
    | { type: "BATCH_DATA"; hasMore: boolean; rows: WireCell[][]; wireBytes: number }
    | { type: "ERROR"; errorCode: number; message: string; wireBytes: number };
  const run = session.pending.then(async () => {
    session.lastUsedAt = Date.now();
    const raw = await sendRawFrameOnSocket(
      session.socket,
      buildFetchBatchFrame(cursorId, batchSize)
    );
    if (raw.opCode === OpCode.BATCH_DATA) {
      const batch = decodeBatchDataFrame(raw.payload, numCols);
      result = { ...batch, wireBytes: raw.wireBytes };
    } else {
      const decoded = decodeResponseFrame(raw.opCode, raw.payload);
      if (decoded.type === "ERROR") {
        result = {
          type: "ERROR",
          errorCode: decoded.errorCode,
          message: decoded.message,
          wireBytes: raw.wireBytes,
        };
      } else {
        throw new Error(`Unexpected response to FETCH_BATCH: ${decoded.type}`);
      }
    }
  });
  session.pending = run.catch(() => {});
  await run;
  return result;
}

export function closeV1Session(sessionId: string): void {
  destroySession(sessionId);
}

export async function closeCursorQuietly(
  session: PooledSession,
  cursorId: number
): Promise<void> {
  try {
    await sendOnV1Session(session, buildCloseCursorFrame(cursorId));
  } catch {
    // Ignore close errors.
  }
}

export function createSessionNonce(): string {
  return crypto.randomUUID();
}

export function unauthorizedPatResponse() {
  return NextResponse.json(
    { ok: false, error: "Invalid, expired, or missing Personal Access Token." },
    { status: 401 }
  );
}
