import { NextResponse } from "next/server";
import {
  isDeviceAuthInitialized,
  isHostedBuiltInTarget,
  isLocalServerAuthInitialized,
  sanitizeDeviceId,
} from "@/lib/device-auth";
import { resolveServerTarget } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  try {
    const body = (await req.json().catch(() => ({}))) as {
      host?: string;
      port?: number | string;
      deviceId?: string;
      authBackup?: string;
    };

    const target = resolveServerTarget(req, { host: body.host, port: body.port });
    const hosted = isHostedBuiltInTarget(target.host, target.port);

    if (hosted) {
      const deviceId = sanitizeDeviceId(body.deviceId || req.headers.get("x-tinydb-device"));
      if (!deviceId) {
        return NextResponse.json({
          ok: true,
          hosted: true,
          mode: "device",
          initialized: false,
        });
      }
      const initialized = await isDeviceAuthInitialized(deviceId, body.authBackup);
      return NextResponse.json({
        ok: true,
        hosted: true,
        mode: "device",
        initialized,
      });
    }

    const isLocalHost =
      target.host.trim().toLowerCase() === "127.0.0.1" ||
      target.host.trim().toLowerCase() === "localhost";
    if (isLocalHost) {
      const initialized = await isLocalServerAuthInitialized();
      return NextResponse.json({
        ok: true,
        hosted: false,
        mode: "local",
        initialized,
      });
    }

    // Remote external server target: cannot inspect remote filesystem directly.
    return NextResponse.json({
      ok: true,
      hosted: false,
      mode: "remote",
      initialized: true,
    });
  } catch (err) {
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to check auth status",
      },
      { status: 400 }
    );
  }
}
