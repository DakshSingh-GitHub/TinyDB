import { NextResponse } from "next/server";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { buildOpenDbFrame } from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { getUserLocalDbDir, uploadUserDbToCloud } from "@/lib/cloud-storage";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

const MAX_FILE_BYTES = 64 * 1024 * 1024; // 64 MiB

function resolveUploadDir(): string {
  const envDir = process.env.TINYDB_AUTH_DIR?.trim();
  if (envDir) {
    return path.resolve(envDir);
  }
  return path.join(os.homedir(), ".tinydb");
}

function sanitizeFileName(rawName: string): string | null {
  const base = path.basename(rawName.replace(/\\/g, "/")).trim();
  if (!base || base === "." || base === "..") return null;
  const cleaned = base.replace(/[^A-Za-z0-9._-]/g, "_");
  const lower = cleaned.toLowerCase();
  if (!lower.endsWith(".db") && !lower.endsWith(".db.wal")) {
    return null;
  }
  return cleaned;
}

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const formData = await req.formData();
    const autoOpen = formData.get("autoOpen") === "true";

    const rawEntries = [
      ...formData.getAll("file"),
      ...formData.getAll("files"),
    ];

    const files = rawEntries.filter((entry): entry is File => entry instanceof File);
    if (files.length === 0) {
      return NextResponse.json(
        { ok: false, error: "No .db file provided." },
        { status: 400 }
      );
    }

    const target = resolveServerTarget(req);
    const hosted = isHostedBuiltInTarget(target.host, target.port);
    let hostedUid: string | null = null;
    let uploadDir = resolveUploadDir();

    if (hosted) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google to upload databases." },
          { status: 401 }
        );
      }
      hostedUid = googleUser.uid;
      uploadDir = getUserLocalDbDir(hostedUid);
    }

    await fs.mkdir(uploadDir, { recursive: true, mode: 0o700 });

    const savedDbPaths: string[] = [];
    const savedAllPaths: string[] = [];
    const uploadedWalNames = new Set<string>();

    for (const file of files) {
      const safeName = sanitizeFileName(file.name);
      if (!safeName) continue;
      if (safeName.toLowerCase().endsWith(".db.wal")) {
        uploadedWalNames.add(safeName.toLowerCase());
      }
    }

    for (const file of files) {
      const safeName = sanitizeFileName(file.name);
      if (!safeName) continue;

      if (file.size > MAX_FILE_BYTES) {
        return NextResponse.json(
          {
            ok: false,
            error: `File '${safeName}' exceeds the ${MAX_FILE_BYTES / (1024 * 1024)} MiB upload limit.`,
          },
          { status: 413 }
        );
      }

      const destPath = path.join(uploadDir, safeName);
      const buf = Buffer.from(await file.arrayBuffer());
      await fs.writeFile(destPath, buf);
      savedAllPaths.push(destPath);
      if (safeName.toLowerCase().endsWith(".db")) {
        savedDbPaths.push(destPath);
        if (!uploadedWalNames.has(`${safeName.toLowerCase()}.wal`)) {
          await fs.unlink(`${destPath}.wal`).catch(() => {});
        }
        if (hostedUid) {
          await uploadUserDbToCloud(hostedUid, destPath);
        }
      }
    }

    if (savedDbPaths.length === 0) {
      return NextResponse.json(
        { ok: false, error: "Please select at least one .db file." },
        { status: 400 }
      );
    }

    if (autoOpen) {
      const targetDbPath = savedDbPaths[0];
      const { response, wireBytes, session } = await sendOnSession(
        req,
        buildOpenDbFrame(targetDbPath, false)
      );
      const elapsedMs = Number((performance.now() - started).toFixed(2));

      if (response.type === "ERROR") {
        return NextResponse.json(
          {
            ok: false,
            error: response.message,
            errorCode: response.errorCode,
            elapsedMs,
          },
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
        uploadedCount: savedDbPaths.length,
        uploadedPaths: savedAllPaths,
        uploadDir,
        elapsedMs,
        wireBytes,
      });
    }

    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json({
      ok: true,
      uploadedCount: savedDbPaths.length,
      uploadedPaths: savedAllPaths,
      uploadDir,
      elapsedMs,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to upload database file",
        elapsedMs,
      },
      { status: 500 }
    );
  }
}
