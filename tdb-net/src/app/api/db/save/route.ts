import { NextResponse } from "next/server";
import { buildCheckpointFrame, buildSaveAsFrame } from "@/lib/tinydb-wire";
import { sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json().catch(() => ({}))) as { targetDbPath?: string };
    const targetDbPath = (body.targetDbPath ?? "").trim();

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
      return NextResponse.json({
        ok: true,
        mode: "save_as",
        activePath: response.activePath,
        isTemporary: response.isTemporary,
        message: `Saved database to ${response.activePath}`,
        elapsedMs,
        wireBytes,
      });
    }

    const { response, wireBytes } = await sendOnSession(req, buildCheckpointFrame());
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

    return NextResponse.json({
      ok: true,
      mode: "checkpoint",
      message: response.message || "Checkpoint completed",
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
