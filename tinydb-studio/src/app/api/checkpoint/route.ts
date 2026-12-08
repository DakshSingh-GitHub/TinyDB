import { NextRequest, NextResponse } from 'next/server';
import { resolveTarget, sendCheckpoint } from '@/lib/tinydb-wire';

export const runtime = 'nodejs';
export const dynamic = 'force-dynamic';

export async function POST(request: NextRequest) {
  try {
    const { host, port } = resolveTarget(request.headers);
    const result = await sendCheckpoint(host, port);
    return NextResponse.json(result, { status: 200 });
  } catch (err) {
    const message = err instanceof Error ? err.message : String(err);
    return NextResponse.json(
      { ok: false, type: 'ERROR', message },
      { status: 502 },
    );
  }
}
