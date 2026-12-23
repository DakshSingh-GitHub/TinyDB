import { NextResponse } from "next/server";
import { buildCheckpointFrame, buildSaveAsFrame } from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { resolveScopedUserDbPath, uploadUserDbToCloud } from "@/lib/cloud-storage";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json().catch(() => ({}))) as { targetDbPath?: string };
    let targetDbPath = (body.targetDbPath ?? "").trim();

    const target = resolveServerTarget(req);
    const hosted = isHostedBuiltInTarget(target.host, target.port);
    let hostedUid: string | null = null;

    if (hosted) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google to save databases.", elapsedMs },
          { status: 401 }
        );
      }
      hostedUid = googleUser.uid;
      if (targetDbPath.length > 0) {
        targetDbPath = resolveScopedUserDbPath(hostedUid, targetDbPath).localPath;
      }
    }

    if (targetDbPath.length > 0) {
      const { response, wireBytes, session } = await sendOnSession(
        req,
        buildSaveAsFrame(targetDbPath)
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
          { ok: false, error: "Unexpected response to SAVE_AS", elapsedMs },
          { status: 502 }
        );
      }
      session.activeDb = response.activePath;
      session.isTemporary = response.isTemporary;
      if (hostedUid) {
        await uploadUserDbToCloud(hostedUid, response.activePath);
      }
      return NextResponse.json({
        ok: true,
        mode: "save_as",
        activePath: response.activePath,
        isTemporary: response.isTemporary,
        message: hostedUid
          ? `Saved & synced database to cloud (${response.activePath})`
          : `Saved database to ${response.activePath}`,
        elapsedMs,
        wireBytes,
      });
    }

    const { response, wireBytes, session } = await sendOnSession(req, buildCheckpointFrame());
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "UPDATE_OK") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to CHECKPOINT", elapsedMs },
        { status: 502 }
      );
    }

    if (hostedUid && session.activeDb) {
      await uploadUserDbToCloud(hostedUid, session.activeDb);
    }

    return NextResponse.json({
      ok: true,
      mode: "checkpoint",
      message: hostedUid
        ? "Checkpoint completed & synced to cloud"
        : response.message || "Checkpoint completed",
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to save database",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
