import { NextResponse } from "next/server";
import { buildListFolderFrame } from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { listUserCloudAndLocalDbs } from "@/lib/cloud-storage";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json().catch(() => ({}))) as { folderPath?: string };
    const folderPath = (body.folderPath ?? "").trim();

    const target = resolveServerTarget(req);
    if (isHostedBuiltInTarget(target.host, target.port)) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google to access your databases.", elapsedMs },
          { status: 401 }
        );
      }
      const { resolvedFolder, files } = await listUserCloudAndLocalDbs(googleUser.uid);
      const elapsedMs = Number((performance.now() - started).toFixed(2));
      return NextResponse.json({
        ok: true,
        resolvedFolder,
        files,
        elapsedMs,
        wireBytes: 0,
      });
    }

    const { response, wireBytes } = await sendOnSession(req, buildListFolderFrame(folderPath));
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "FOLDER_LIST") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to LIST_FOLDER", elapsedMs },
        { status: 502 }
      );
    }

    return NextResponse.json({
      ok: true,
      resolvedFolder: response.resolvedFolder,
      files: response.files,
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to list folder",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
