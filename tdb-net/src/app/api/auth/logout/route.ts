import { NextResponse } from "next/server";
import { destroySession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const sessionId = req.headers.get("x-tinydb-session")?.trim();
  destroySession(sessionId);
  return NextResponse.json({ ok: true });
}
