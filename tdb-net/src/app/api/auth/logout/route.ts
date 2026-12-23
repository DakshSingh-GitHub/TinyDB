import { NextResponse } from "next/server";
import { destroySession } from "@/lib/session-pool";
import { buildClearSessionCookieHeader } from "@/lib/firebase-admin";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const sessionId = req.headers.get("x-tinydb-session")?.trim();
  destroySession(sessionId);
  const res = NextResponse.json({ ok: true });
  res.headers.set("Set-Cookie", buildClearSessionCookieHeader());
  return res;
}
