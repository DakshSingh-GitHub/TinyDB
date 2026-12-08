import { NextRequest, NextResponse } from 'next/server';
import { resetSession, resolveTarget } from '@/lib/tinydb-wire';

export const runtime = 'nodejs';
export const dynamic = 'force-dynamic';

export async function POST(request: NextRequest) {
  try {
    const body = (await request.json().catch(() => ({}))) as { sessionId?: unknown };
    const sessionId =
      typeof body.sessionId === 'string' && body.sessionId.trim().length > 0
        ? body.sessionId.trim()
        : 'session-a';

    const { host, port } = resolveTarget(request.headers);
    const result = await resetSession(host, port, sessionId);
    return NextResponse.json(result, { status: 200 });
  } catch (err) {
    const message = err instanceof Error ? err.message : String(err);
    return NextResponse.json(
      { ok: false, message },
      { status: 502 },
    );
  }
}
