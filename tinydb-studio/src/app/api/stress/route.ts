import { NextRequest, NextResponse } from 'next/server';
import { resolveTarget, runStressTest } from '@/lib/tinydb-wire';

export const runtime = 'nodejs';
export const dynamic = 'force-dynamic';

export async function POST(request: NextRequest) {
  try {
    const body = (await request.json().catch(() => ({}))) as {
      concurrency?: unknown;
      mode?: unknown;
      sql?: unknown;
    };

    const concurrency = typeof body.concurrency === 'number' ? body.concurrency : 50;
    const mode = body.mode === 'select' ? 'select' : 'ping';
    const sql = typeof body.sql === 'string' && body.sql.trim().length > 0 ? body.sql.trim() : 'SELECT 1;';

    const { host, port } = resolveTarget(request.headers);
    const result = await runStressTest(host, port, concurrency, mode, sql);
    return NextResponse.json(result, { status: 200 });
  } catch (err) {
    const message = err instanceof Error ? err.message : String(err);
    return NextResponse.json(
      { ok: false, message },
      { status: 502 },
    );
  }
}
