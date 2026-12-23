import { NextResponse } from "next/server";
import fs from "node:fs/promises";
import path from "node:path";
import { buildCheckpointFrame, buildSchemaInfoFrame } from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { isPathInsideUserDbDir } from "@/lib/cloud-storage";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function GET(req: Request) {
  try {
    const target = resolveServerTarget(req);
    const hosted = isHostedBuiltInTarget(target.host, target.port);
    let hostedUid: string | null = null;
    if (hosted) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google to download databases." },
          { status: 401 }
        );
      }
      hostedUid = googleUser.uid;
    }

    // Flush WAL into the .db file first so the downloaded file is self-contained and consistent.
    const checkpointRes = await sendOnSession(req, buildCheckpointFrame());
    if (checkpointRes.response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: checkpointRes.response.message || "Checkpoint failed before download" },
        { status: 400 }
      );
    }

    // Resolve the active database path from the server's live schema info.
    let activePath = checkpointRes.session.activeDb;
    const schemaRes = await sendOnSession(req, buildSchemaInfoFrame());
    if (schemaRes.response.type === "SCHEMA_INFO" && schemaRes.response.schema.activePath) {
      activePath = schemaRes.response.schema.activePath;
    }

    if (!activePath) {
      return NextResponse.json(
        { ok: false, error: "No active database is currently open." },
        { status: 400 }
      );
    }

    const resolved = path.resolve(activePath);
    if (!resolved.toLowerCase().endsWith(".db")) {
      return NextResponse.json(
        { ok: false, error: "Active database path is not a .db file." },
        { status: 400 }
      );
    }
    if (hostedUid && !isPathInsideUserDbDir(hostedUid, resolved)) {
      return NextResponse.json(
        { ok: false, error: "Access denied for this database path." },
        { status: 403 }
      );
    }

    const fileBuffer = await fs.readFile(resolved);
    const rawName = path.basename(resolved).replace(/[^A-Za-z0-9._-]/g, "_");
    const downloadName = rawName.toLowerCase().endsWith(".db") ? rawName : `${rawName}.db`;

    return new NextResponse(fileBuffer, {
      status: 200,
      headers: {
        "Content-Type": "application/octet-stream",
        "Content-Disposition": `attachment; filename="${downloadName}"`,
        "Content-Length": String(fileBuffer.length),
        "Cache-Control": "no-store",
      },
    });
  } catch (err) {
    return NextResponse.json(
      {
        ok: false,
        error:
          err instanceof Error
            ? err.message
            : "Unable to read active database file for download",
      },
      { status: 500 }
    );
  }
}
