import { NextResponse } from "next/server";
import fs from "node:fs/promises";
import { buildPingFrame } from "@/lib/tinydb-wire";
import { ensureCloudAccountMasterAuth } from "@/lib/device-auth";
import { getUserLocalDbDir } from "@/lib/cloud-storage";
import {
  buildSessionCookieHeader,
  createGoogleSessionCookie,
  verifyGoogleIdToken,
  verifyGoogleSessionFromRequest,
  type VerifiedGoogleUser,
} from "@/lib/firebase-admin";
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
    const body = (await req.json().catch(() => ({}))) as {
      idToken?: string;
      switchToOwner?: boolean;
      host?: string;
      port?: number | string;
    };

    const target = resolveServerTarget(req, { host: body.host, port: body.port });
    let googleUser: VerifiedGoogleUser | null = null;
    let setCookieHeader: string | null = null;

    if (body.idToken && body.idToken.trim()) {
      const idToken = body.idToken.trim();
      try {
        googleUser = await verifyGoogleIdToken(idToken);
      } catch (err) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          {
            ok: false,
            error:
              err instanceof Error
                ? `Google sign-in verification failed: ${err.message}`
                : "Invalid Google ID token.",
            elapsedMs,
          },
          { status: 401 }
        );
      }

      try {
        const { cookieValue, maxAgeSeconds } = await createGoogleSessionCookie(idToken);
        setCookieHeader = buildSessionCookieHeader(cookieValue, maxAgeSeconds);
      } catch (err) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          {
            ok: false,
            error:
              err instanceof Error
                ? `Failed to create session cookie: ${err.message}`
                : "Failed to create session cookie.",
            elapsedMs,
          },
          { status: 500 }
        );
      }
    } else if (body.switchToOwner) {
      googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        const elapsedMs = Number((performance.now() - started).toFixed(2));
        return NextResponse.json(
          { ok: false, error: "Google session expired. Please sign in again.", elapsedMs },
          { status: 401 }
        );
      }
    } else {
      const elapsedMs = Number((performance.now() - started).toFixed(2));
      return NextResponse.json(
        { ok: false, error: "Missing Google ID token.", elapsedMs },
        { status: 400 }
      );
    }

    // Ensure cloud master.auth and isolated local DB directory exist for this Google account.
    await ensureCloudAccountMasterAuth(googleUser.uid);
    await fs.mkdir(getUserLocalDbDir(googleUser.uid), { recursive: true, mode: 0o700 });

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
        user: "tdb",
        role: "parent_superuser",
        uid: googleUser.uid,
      });

      const elapsedMs = Number((performance.now() - started).toFixed(2));
      const res = NextResponse.json({
        ok: true,
        hosted: true,
        authProvider: "google",
        sessionId: session.id,
        user: session.user,
        role: session.role,
        host: session.host,
        port: session.port,
        googleUser,
        elapsedMs,
        wireBytes: ping.wireBytes,
      });

      if (setCookieHeader) {
        res.headers.set("Set-Cookie", setCookieHeader);
      }
      return res;
    } catch (innerErr) {
      socket.destroy();
      throw innerErr;
    }
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Google authentication failed",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
