import { NextResponse } from "next/server";
import { buildCheckpointFrame, buildOpenDbFrame } from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import {
  ensureUserDbLocal,
  resolveScopedUserDbPath,
  uploadUserDbToCloud,
} from "@/lib/cloud-storage";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json().catch(() => ({}))) as {
      dbPath?: string;
      createIfMissing?: boolean;
    };
    let dbPath = (body.dbPath ?? "").trim();
    const createIfMissing = Boolean(body.createIfMissing);

    const target = resolveServerTarget(req);
    const hosted = isHostedBuiltInTarget(target.host, target.port);
    let hostedUid: string | null = null;

    if (hosted) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google to open databases.", elapsedMs },
          { status: 401 }
        );
      }
      hostedUid = googleUser.uid;
      const scoped = resolveScopedUserDbPath(hostedUid, dbPath);
      dbPath = await ensureUserDbLocal(hostedUid, scoped.fileName);
    }

    const { response, wireBytes, session } = await sendOnSession(
      req,
      buildOpenDbFrame(dbPath, createIfMissing)
    );
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "DB_OPENED") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to OPEN_DB", elapsedMs },
        { status: 502 }
      );
    }

    session.activeDb = response.activePath;
    session.isTemporary = response.isTemporary;
    if (hostedUid) {
      session.uid = hostedUid;
      if (createIfMissing) {
        // Persist newly created database to Cloud Storage immediately.
        await sendOnSession(req, buildCheckpointFrame()).catch(() => {});
        await uploadUserDbToCloud(hostedUid, response.activePath);
      }
    }

    return NextResponse.json({
      ok: true,
      activePath: response.activePath,
      isTemporary: response.isTemporary,
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to open database",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
