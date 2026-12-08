import { NextRequest, NextResponse } from 'next/server';
import { pingTarget, resolveTarget } from '@/lib/tinydb-wire';

export const runtime = 'nodejs';
export const dynamic = 'force-dynamic';

export async function GET(request: NextRequest) {
  const { host, port } = resolveTarget(request.headers);
  const result = await pingTarget(host, port, 1500);
  return NextResponse.json(result, { status: 200 });
}
