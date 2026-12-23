import { NextResponse } from "next/server";
import {
  isHostedBuiltInTarget,
  listCloudAccountUsers,
  listLocalServerUsers,
} from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { resolveServerTarget } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  try {
    const target = resolveServerTarget(req);
    if (isHostedBuiltInTarget(target.host, target.port)) {
      const googleUser = await verifyGoogleSessionFromRequest(req);
      if (!googleUser) {
        return NextResponse.json(
          { ok: false, error: "Please sign in with Google first." },
          { status: 401 }
        );
      }
      const users = await listCloudAccountUsers(googleUser.uid);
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
