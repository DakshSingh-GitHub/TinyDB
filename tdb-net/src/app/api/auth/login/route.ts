import { NextResponse } from "next/server";
import { buildAuthFrame, buildPingFrame } from "@/lib/tinydb-wire";
import {
  authenticateOrInitDevice,
  isHostedBuiltInTarget,
  sanitizeDeviceId,
} from "@/lib/device-auth";
import {
  openTcpSocket,
  registerSession,
  resolveServerTarget,
  sendFrameOnSocket,
} from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json()) as {
      username?: string;
      password?: string;
      host?: string;
      port?: number | string;
      mode?: "login" | "setup";
      deviceId?: string;
      authBackup?: string;
    };

    const username = (body.username ?? "").trim();
    const password = body.password ?? "";
    if (!username || !password) {
      return NextResponse.json(
        { ok: false, error: "Username and password are required." },
        { status: 400 }
      );
    }

    const target = resolveServerTarget(req, { host: body.host, port: body.port });
    const hosted = isHostedBuiltInTarget(target.host, target.port);

    if (hosted) {
      const deviceId = sanitizeDeviceId(body.deviceId || req.headers.get("x-tinydb-device"));
      if (!deviceId) {
        return NextResponse.json(
          { ok: false, error: "Missing or invalid device identifier. Please refresh the page." },
          { status: 400 }
        );
      }

      const authRes = await authenticateOrInitDevice({
        deviceId,
        username,
        password,
        mode: body.mode,
        authBackup: body.authBackup,
      });

      if (!authRes.ok) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          { ok: false, error: authRes.error, elapsedMs },
          { status: authRes.status }
        );
      }

      const socket = await openTcpSocket(target);
      try {
        const ping = await sendFrameOnSocket(socket, buildPingFrame());
        if (ping.response.type !== "PONG") {
          socket.destroy();
          return NextResponse.json(
            { ok: false, error: "Server did not respond with PONG" },
            { status: 502 }
          );
        }

        const session = registerSession({
          socket,
          host: target.host,
          port: target.port,
          user: authRes.user,
          role: authRes.role,
        });

        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json({
          ok: true,
          hosted: true,
          sessionId: session.id,
          user: session.user,
          role: session.role,
          host: session.host,
          port: session.port,
          authSnapshot: authRes.authSnapshot,
          elapsedMs,
          wireBytes: ping.wireBytes,
        });
      } catch (innerErr) {
        socket.destroy();
        throw innerErr;
      }
    }

    const socket = await openTcpSocket(target);

    try {
      const ping = await sendFrameOnSocket(socket, buildPingFrame());
      if (ping.response.type !== "PONG") {
        socket.destroy();
        return NextResponse.json(
          { ok: false, error: "Server did not respond with PONG" },
          { status: 502 }
        );
      }

      const auth = await sendFrameOnSocket(socket, buildAuthFrame(username, password));
      const elapsedMs = Number((performance.now() - started).toFixed(2));

      if (auth.response.type === "ERROR") {
        socket.destroy();
        return NextResponse.json(
          {
            ok: false,
            error: auth.response.message || "Authentication failed",
            errorCode: auth.response.errorCode,
            elapsedMs,
          },
          { status: 401 }
        );
      }

      if (auth.response.type !== "AUTH_OK") {
        socket.destroy();
        return NextResponse.json(
          { ok: false, error: "Unexpected response to AUTH" },
          { status: 502 }
        );
      }

      const session = registerSession({
        socket,
        host: target.host,
        port: target.port,
        user: username,
        role: auth.response.role,
      });

      return NextResponse.json({
        ok: true,
        hosted: false,
        sessionId: session.id,
        user: session.user,
        role: session.role,
        host: session.host,
        port: session.port,
        elapsedMs,
        wireBytes: ping.wireBytes + auth.wireBytes,
      });
    } catch (innerErr) {
      socket.destroy();
      throw innerErr;
    }
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Login failed",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
