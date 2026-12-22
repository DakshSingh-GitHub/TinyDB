import { NextResponse } from "next/server";
import {
  isHostedBuiltInTarget,
  listDeviceUsers,
  listLocalServerUsers,
  sanitizeDeviceId,
} from "@/lib/device-auth";
import { resolveServerTarget } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  try {
    const body = (await req.json().catch(() => ({}))) as {
      deviceId?: string;
      authBackup?: string;
    };

    const target = resolveServerTarget(req);
    if (isHostedBuiltInTarget(target.host, target.port)) {
      const deviceId = sanitizeDeviceId(body.deviceId || req.headers.get("x-tinydb-device"));
      if (!deviceId) {
        return NextResponse.json({ ok: true, users: [] });
      }
      const users = await listDeviceUsers(deviceId, body.authBackup);
      return NextResponse.json({ ok: true, hosted: true, users });
    }

    const isLocalHost =
      target.host.trim().toLowerCase() === "127.0.0.1" ||
      target.host.trim().toLowerCase() === "localhost";
    if (isLocalHost) {
      const users = await listLocalServerUsers();
      return NextResponse.json({ ok: true, hosted: false, users });
    }

    return NextResponse.json({ ok: true, hosted: false, users: [] });
  } catch (err) {
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to list parent users",
      },
      { status: 500 }
    );
  }
}
