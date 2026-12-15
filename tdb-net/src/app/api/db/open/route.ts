import { NextResponse } from "next/server";
import { buildOpenDbFrame } from "@/lib/tinydb-wire";
import { sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json().catch(() => ({}))) as {
      dbPath?: string;
      createIfMissing?: boolean;
    };
    const dbPath = (body.dbPath ?? "").trim();
    const createIfMissing = Boolean(body.createIfMissing);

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
