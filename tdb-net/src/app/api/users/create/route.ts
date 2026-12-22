import { NextResponse } from "next/server";
import {
  isHostedBuiltInTarget,
  sanitizeDeviceId,
  upsertDeviceUser,
} from "@/lib/device-auth";
import { buildParentUserCreateFrame } from "@/lib/tinydb-wire";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json()) as {
      username?: string;
      password?: string;
      role?: string;
      deviceId?: string;
      authBackup?: string;
    };

    const username = (body.username ?? "").trim();
    const password = body.password ?? "";
    const role = (body.role ?? "editor").trim().toLowerCase();

    if (!username || !password) {
      return NextResponse.json(
        { ok: false, error: "Username and password are required." },
        { status: 400 }
      );
    }

    const target = resolveServerTarget(req);
    if (isHostedBuiltInTarget(target.host, target.port)) {
      const deviceId = sanitizeDeviceId(body.deviceId || req.headers.get("x-tinydb-device"));
      if (!deviceId) {
        return NextResponse.json(
          { ok: false, error: "Missing or invalid device identifier." },
          { status: 400 }
        );
      }
      const res = await upsertDeviceUser({
        deviceId,
        username,
        password,
        role,
        authBackup: body.authBackup,
      });
      const elapsedMs = Number((performance.now() - started).toFixed(2));
      if (!res.ok) {
        return NextResponse.json({ ok: false, error: res.error, elapsedMs }, { status: res.status });
      }
      return NextResponse.json({
        ok: true,
        username: res.username,
        role: res.role,
        authSnapshot: res.authSnapshot,
        message: `Created user '${res.username}' (${res.role}) in this device's auth store.`,
        elapsedMs,
      });
    }

    const { response, wireBytes } = await sendOnSession(
      req,
      buildParentUserCreateFrame(username, password, role)
    );
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "UPDATE_OK") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to PARENT_USER_CREATE", elapsedMs },
        { status: 502 }
      );
    }

    return NextResponse.json({
      ok: true,
      username,
      role,
      message: response.message || `Created user '${username}' (${role})`,
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to create user",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
