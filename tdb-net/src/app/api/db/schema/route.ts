import { NextResponse } from "next/server";
import { buildSchemaInfoFrame } from "@/lib/tinydb-wire";
import { sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function GET(req: Request) {
  const started = performance.now();
  try {
    const { response, wireBytes, session } = await sendOnSession(req, buildSchemaInfoFrame());
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "SCHEMA_INFO") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to SCHEMA_INFO", elapsedMs },
        { status: 502 }
      );
    }

    session.activeDb = response.schema.activePath;
    session.isTemporary = response.schema.isTemporary;

    return NextResponse.json({
      ok: true,
      schema: response.schema,
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to fetch schema",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
