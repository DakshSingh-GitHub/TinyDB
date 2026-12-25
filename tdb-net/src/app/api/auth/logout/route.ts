import { NextResponse } from "next/server";
import { destroySession, getSession } from "@/lib/session-pool";
import {
  buildClearSessionCookieHeader,
  getAdminAuth,
  verifyGoogleSessionFromRequest,
} from "@/lib/firebase-admin";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const sessionId = req.headers.get("x-tinydb-session")?.trim();
  const isHosted = process.env.TINYDB_HOSTED === "true";

  if (isHosted) {
    const googleUser = await verifyGoogleSessionFromRequest(req);
    if (googleUser) {
      const entry = getSession(sessionId);
      if (entry && (!entry.uid || entry.uid === googleUser.uid)) {
        destroySession(sessionId);
      }
      // Revoke Firebase refresh tokens so stolen session cookies cannot be reused.
      await getAdminAuth().revokeRefreshTokens(googleUser.uid).catch(() => {});
    }
  } else {
    destroySession(sessionId);
  }

  const res = NextResponse.json({ ok: true });
  res.headers.set("Set-Cookie", buildClearSessionCookieHeader());
  return res;
}
