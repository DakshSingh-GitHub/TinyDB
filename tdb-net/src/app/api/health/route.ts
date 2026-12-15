import { NextResponse } from "next/server";
import { buildPingFrame } from "@/lib/tinydb-wire";
import { resolveServerTarget, runOneShot } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function GET(req: Request) {
  const started = performance.now();
  try {
    const target = resolveServerTarget(req);
    const { response, wireBytes } = await runOneShot(target, buildPingFrame());
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "PONG") {
      return NextResponse.json({
        ok: true,
        status: "CONNECTED",
        host: target.host,
        port: target.port,
        elapsedMs,
        wireBytes,
      });
    }
    return NextResponse.json(
      {
        ok: false,
        status: "ERROR",
        host: target.host,
        port: target.port,
        elapsedMs,
        error: response.type === "ERROR" ? response.message : "Unexpected response to PING",
      },
      { status: 502 }
    );
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        status: "OFFLINE",
        elapsedMs,
        error: err instanceof Error ? err.message : "Unable to connect to TinyDB server",
      },
      { status: 503 }
    );
  }
}
