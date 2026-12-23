import { NextResponse } from "next/server";
import { buildQueryFrame } from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { scheduleDebouncedDbCloudSync } from "@/lib/cloud-storage";
import {
  checkpointSessionById,
  resolveServerTarget,
  sendOnSession,
} from "@/lib/session-pool";
import type { QueryResultPayload } from "@/lib/types";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json()) as { sql?: string };
    const sql = (body.sql ?? "").trim();
    if (!sql) {
      return NextResponse.json({ ok: false, error: "SQL query is empty." }, { status: 400 });
    }

    const { response, wireBytes, session } = await sendOnSession(req, buildQueryFrame(sql));
    const wallMs = Number((performance.now() - started).toFixed(2));

    let result: QueryResultPayload;
    if (response.type === "RESULT_SET") {
      result = {
        kind: "result_set",
        sql,
        columns: response.columns,
        rows: response.rows,
        usedIndex: response.usedIndex,
        elapsedMs: response.elapsedMs || wallMs,
        wireBytes,
      };
    } else if (response.type === "UPDATE_OK") {
      result = {
        kind: "update_ok",
        sql,
        affectedRows: response.affectedRows,
        message: response.message,
        elapsedMs: response.elapsedMs || wallMs,
        wireBytes,
      };
    } else if (response.type === "ERROR") {
      result = {
        kind: "error",
        sql,
        errorCode: response.errorCode,
        message: response.message,
        elapsedMs: wallMs,
        wireBytes,
      };
    } else {
      return NextResponse.json(
        { ok: false, error: `Unexpected wire response: ${response.type}` },
        { status: 502 }
      );
    }

    if (result.kind === "update_ok") {
      const target = resolveServerTarget(req);
      if (isHostedBuiltInTarget(target.host, target.port) && session.activeDb) {
        const uid = session.uid || (await verifyGoogleSessionFromRequest(req))?.uid;
        if (uid) {
          session.uid = uid;
          scheduleDebouncedDbCloudSync(uid, session.activeDb, () =>
            checkpointSessionById(session.id)
          );
        }
      }
    }

    return NextResponse.json({ ok: result.kind !== "error", result, wallMs });
  } catch (err) {
    const wallMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Query execution failed",
        wallMs,
      },
      { status: 503 }
    );
  }
}
