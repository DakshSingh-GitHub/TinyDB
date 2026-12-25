import { NextResponse } from "next/server";
import { execFile } from "node:child_process";
import { promisify } from "node:util";

export const runtime = "nodejs";

const execFileAsync = promisify(execFile);

function isLocalRequest(req: Request): boolean {
  if (process.env.TINYDB_HOSTED === "true") {
    return false;
  }
  const host = (req.headers.get("host") || "").toLowerCase();
  const isLocalHost =
    host.startsWith("localhost:") ||
    host === "localhost" ||
    host.startsWith("127.0.0.1:") ||
    host === "127.0.0.1" ||
    host.startsWith("[::1]:");
  if (!isLocalHost) {
    return false;
  }
  // Enforce same-origin CSRF check when Origin header is present.
  const origin = req.headers.get("origin");
  if (origin) {
    try {
      const originHost = new URL(origin).host.toLowerCase();
      if (originHost !== host) {
        return false;
      }
    } catch {
      return false;
    }
  }
  return true;
}

export async function POST(req: Request) {
  if (!isLocalRequest(req)) {
    return NextResponse.json(
      { ok: false, unsupported: true, error: "Native OS file picker is only available on localhost." },
      { status: 400 }
    );
  }

  const body = (await req.json().catch(() => ({}))) as { mode?: "file" | "folder" };
  const mode = body.mode === "folder" ? "folder" : "file";

  try {
    if (process.platform === "darwin") {
      const script =
        mode === "folder"
          ? 'POSIX path of (choose folder with prompt "Select a folder containing TinyDB (.db) files")'
          : 'POSIX path of (choose file with prompt "Select a TinyDB (.db) database file")';
      const { stdout } = await execFileAsync("osascript", ["-e", script], {
        timeout: 120_000,
      });
      const selectedPath = stdout.trim().replace(/\/+$/, "");
      if (!selectedPath) {
        return NextResponse.json({ ok: false, cancelled: true });
      }
      return NextResponse.json({ ok: true, path: selectedPath });
    }

    if (process.platform === "linux") {
      const args =
        mode === "folder"
          ? ["--file-selection", "--directory", "--title=Select TinyDB Folder"]
          : ["--file-selection", "--title=Select TinyDB (.db) File", "--file-filter=*.db"];
      const { stdout } = await execFileAsync("zenity", args, { timeout: 120_000 });
      const selectedPath = stdout.trim();
      if (!selectedPath) {
        return NextResponse.json({ ok: false, cancelled: true });
      }
      return NextResponse.json({ ok: true, path: selectedPath });
    }

    return NextResponse.json(
      {
        ok: false,
        unsupported: true,
        error: `Native picker not configured for platform ${process.platform}. Paste the full path directly.`,
      },
      { status: 400 }
    );
  } catch (err) {
    const msg = err instanceof Error ? err.message : String(err);
    if (msg.includes("User canceled") || msg.includes("-128")) {
      return NextResponse.json({ ok: false, cancelled: true });
    }
    return NextResponse.json(
      { ok: false, unsupported: true, error: `Could not open native picker: ${msg}` },
      { status: 500 }
    );
  }
}
