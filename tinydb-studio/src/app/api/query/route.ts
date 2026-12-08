import { NextRequest, NextResponse } from 'next/server';
import { executeQuery, resolveTarget } from '@/lib/tinydb-wire';

export const runtime = 'nodejs';
export const dynamic = 'force-dynamic';

export async function POST(request: NextRequest) {
  try {
    const body = (await request.json()) as { sql?: unknown; sessionId?: unknown };
    const sql = typeof body.sql === 'string' ? body.sql.trim() : '';
    const sessionId =
      typeof body.sessionId === 'string' && body.sessionId.trim().length > 0
        ? body.sessionId.trim()
        : 'session-a';

    if (!sql) {
      return NextResponse.json(
        { ok: false, type: 'ERROR', message: 'SQL query must not be empty.' },
        { status: 400 },
      );
    }

    const { host, port } = resolveTarget(request.headers);
    const result = await executeQuery(host, port, sessionId, sql);
    return NextResponse.json(result, { status: 200 });
  } catch (err) {
    const message = err instanceof Error ? err.message : String(err);
    return NextResponse.json(
      {
        ok: false,
        type: 'ERROR',
        columns: [],
        columnTypes: [],
        rows: [],
        affectedRows: 0,
        message,
        usedIndex: false,
        elapsedMs: 0,
        frameBytesOut: 0,
        frameBytesIn: 0,
        requestHeaderHex: '',
        responseHeaderHex: '',
      },
      { status: 502 },
    );
  }
}
