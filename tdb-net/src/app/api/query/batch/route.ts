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
import { splitSqlStatements } from "@/lib/sql-splitter";
import type { QueryResultPayload } from "@/lib/types";

export const runtime = "nodejs";

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json()) as { sql?: string; stopOnError?: boolean };
    const rawSql = body.sql ?? "";
    const stopOnError = body.stopOnError ?? true;

    const statements = splitSqlStatements(rawSql);
    if (statements.length === 0) {
      return NextResponse.json(
        { ok: false, error: "No executable SQL statements found." },
        { status: 400 }
      );
    }

    const results: QueryResultPayload[] = [];
    let failed = false;
    let hadMutation = false;
    let lastSessionId = "";
    let lastActiveDb = "";
    let lastUid = "";

    for (const stmt of statements) {
      const stmtStart = performance.now();
      const { response, wireBytes, session } = await sendOnSession(req, buildQueryFrame(stmt));
      lastSessionId = session.id;
      lastActiveDb = session.activeDb;
      if (session.uid) lastUid = session.uid;
      const stmtWallMs = Number((performance.now() - stmtStart).toFixed(2));

      if (response.type === "RESULT_SET") {
        results.push({
          kind: "result_set",
          sql: stmt,
          columns: response.columns,
          rows: response.rows,
          usedIndex: response.usedIndex,
          elapsedMs: response.elapsedMs || stmtWallMs,
          wireBytes,
        });
      } else if (response.type === "UPDATE_OK") {
        hadMutation = true;
        results.push({
          kind: "update_ok",
          sql: stmt,
          affectedRows: response.affectedRows,
          message: response.message,
          elapsedMs: response.elapsedMs || stmtWallMs,
          wireBytes,
        });
      } else if (response.type === "ERROR") {
        results.push({
          kind: "error",
          sql: stmt,
          errorCode: response.errorCode,
          message: response.message,
          elapsedMs: stmtWallMs,
          wireBytes,
        });
        failed = true;
        if (stopOnError) {
          break;
        }
      }
    }

    if (hadMutation && lastActiveDb) {
      const target = resolveServerTarget(req);
      if (isHostedBuiltInTarget(target.host, target.port)) {
        const uid = lastUid || (await verifyGoogleSessionFromRequest(req))?.uid;
        if (uid) {
          scheduleDebouncedDbCloudSync(uid, lastActiveDb, () =>
            checkpointSessionById(lastSessionId)
          );
        }
      }
    }

    const totalMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json({
      ok: !failed,
      statementCount: statements.length,
      executedCount: results.length,
      results,
      totalMs,
    });
  } catch (err) {
    const totalMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Batch execution failed",
        totalMs,
      },
      { status: 503 }
    );
  }
}
