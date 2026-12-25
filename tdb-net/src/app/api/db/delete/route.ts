import { NextResponse } from "next/server";
import fs from "node:fs/promises";
import path from "node:path";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { deleteUserDbFromCloudAndLocal } from "@/lib/cloud-storage";
import { getSession, resolveServerTarget } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json().catch(() => ({}))) as { dbPath?: string };
    const dbPath = (body.dbPath ?? "").trim();
    if (!dbPath) {
      return NextResponse.json(
        { ok: false, error: "Database path is required." },
        { status: 400 }
      );
    }

    const target = resolveServerTarget(req);
    const hosted = isHostedBuiltInTarget(target.host, target.port);

    if (hosted) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google first." },
          { status: 401 }
        );
      }
      const activeSession = getSession(req.headers.get("x-tinydb-session")?.trim());
      if (
        activeSession &&
        activeSession.role !== "parent_superuser" &&
        activeSession.role !== "admin"
      ) {
        return NextResponse.json(
          { ok: false, error: "Deleting databases requires admin or owner privileges." },
          { status: 403 }
        );
      }
      const deleted = await deleteUserDbFromCloudAndLocal(googleUser.uid, dbPath);
      const elapsedMs = Number((performance.now() - started).toFixed(2));
      return NextResponse.json({
        ok: true,
        fileName: deleted.fileName,
        message: `Deleted '${deleted.fileName}' from cloud and local workspace.`,
        elapsedMs,
      });
    }

    const resolved = path.resolve(dbPath);
    if (!resolved.toLowerCase().endsWith(".db")) {
      return NextResponse.json(
        { ok: false, error: "Only .db files can be deleted." },
        { status: 400 }
      );
    }
    await fs.unlink(resolved);
    await fs.unlink(`${resolved}.wal`).catch(() => {});

    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json({
      ok: true,
      fileName: path.basename(resolved),
      message: `Deleted '${path.basename(resolved)}'.`,
      elapsedMs,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to delete database.",
        elapsedMs,
      },
      { status: 500 }
    );
  }
}
