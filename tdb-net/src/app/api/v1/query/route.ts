import { NextResponse } from "next/server";
import { scheduleDebouncedDbCloudSync } from "@/lib/cloud-storage";
import {
  isPatScopeAllowed,
  isSqlAllowedForRole,
  verifyPatFromRequest,
} from "@/lib/pat-auth";
import { checkpointSessionById } from "@/lib/session-pool";
import {
  buildCloseStmtFrame,
  buildExecPreparedFrame,
  buildPrepareStmtFrame,
  buildQueryFrame,
  buildQueryStreamFrame,
  type ExecParamValue,
} from "@/lib/tdb-wire";
import type { WireCell, WireDataType } from "@/lib/types";
import {
  closeCursorQuietly,
  fetchBatchOnV1Session,
  getOrOpenV1Session,
  sendOnV1Session,
  unauthorizedPatResponse,
} from "@/lib/v1-session";

export const runtime = "nodejs";

function inferColumnTypes(columns: string[], cells: WireCell[][]): WireDataType[] {
  return columns.map((_, colIdx) => {
    for (const row of cells) {
      const cell = row[colIdx];
      if (cell && cell.type !== "NULL") {
        return cell.type;
      }
    }
    return "NULL";
  });
}

function errorHttpStatus(errorCode: number): number {
  return errorCode === 12 ? 403 : 400; // 12 = TDB_ERR_PERMISSION_DENIED
}

function toPlainRows(cells: WireCell[][]): Array<Array<string | number | boolean | null>> {
  return cells.map((row) => row.map((cell) => cell.value));
}

export async function POST(req: Request) {
  const started = performance.now();
  const pat = await verifyPatFromRequest(req);
  if (!pat) {
    return unauthorizedPatResponse();
  }

  let body: {
    db?: string;
    sql?: string;
    params?: ExecParamValue[];
    sessionId?: string;
    batchSize?: number;
  };
  try {
    body = (await req.json()) as typeof body;
  } catch {
    return NextResponse.json({ ok: false, error: "Invalid JSON request body." }, { status: 400 });
  }

  const db = (body.db ?? "").trim();
  const sql = (body.sql ?? "").trim();
  const params = Array.isArray(body.params) ? body.params : [];
  const requestedSessionId =
    typeof body.sessionId === "string" && body.sessionId.trim()
      ? body.sessionId.trim()
      : null;
  const batchSize =
    typeof body.batchSize === "number" && Number.isInteger(body.batchSize) && body.batchSize > 0
      ? Math.min(body.batchSize, 10_000)
      : 0;

  if (!db) {
    return NextResponse.json({ ok: false, error: "Field 'db' is required." }, { status: 400 });
  }
  if (!sql) {
    return NextResponse.json({ ok: false, error: "Field 'sql' is required." }, { status: 400 });
  }
  if (!isPatScopeAllowed(pat, db)) {
    return NextResponse.json(
      { ok: false, error: `Token scope '${pat.dbScope}' does not permit access to '${db}'.` },
      { status: 403 }
    );
  }

  const rbac = isSqlAllowedForRole(pat.role, sql);
  if (!rbac.allowed) {
    return NextResponse.json({ ok: false, error: rbac.reason || "Forbidden." }, { status: 403 });
  }

  try {
    const { session } = await getOrOpenV1Session(req, pat, db, requestedSessionId);
    const wallMs = () => Number((performance.now() - started).toFixed(2));

    // Parameterized execution via PREPARE_STMT + EXEC_PREPARED + CLOSE_STMT
    if (params.length > 0) {
      const prepResp = await sendOnV1Session(session, buildPrepareStmtFrame(sql));
      if (prepResp.response.type === "ERROR") {
        return NextResponse.json(
          {
            ok: false,
            sessionId: session.id,
            kind: "error",
            errorCode: prepResp.response.errorCode,
            error: prepResp.response.message,
            message: prepResp.response.message,
            elapsedMs: wallMs(),
          },
          { status: errorHttpStatus(prepResp.response.errorCode) }
        );
      }
      if (prepResp.response.type !== "STMT_PREPARED") {
        return NextResponse.json(
          { ok: false, error: `Unexpected PREPARE_STMT response: ${prepResp.response.type}` },
          { status: 502 }
        );
      }
      const stmtId = prepResp.response.stmtId;
      try {
        const execResp = await sendOnV1Session(session, buildExecPreparedFrame(stmtId, params));
        const r = execResp.response;
        if (r.type === "RESULT_SET") {
          const columnTypes = inferColumnTypes(r.columns, r.rows);
          return NextResponse.json({
            ok: true,
            sessionId: session.id,
            kind: "result_set",
            columns: r.columns,
            columnTypes,
            rows: toPlainRows(r.rows),
            cells: r.rows,
            affectedRows: 0,
            usedIndex: r.usedIndex,
            elapsedMs: r.elapsedMs || wallMs(),
          });
        }
        if (r.type === "UPDATE_OK") {
          scheduleDebouncedDbCloudSync(pat.uid, session.activeDb, () =>
            checkpointSessionById(session.id)
          );
          return NextResponse.json({
            ok: true,
            sessionId: session.id,
            kind: "update_ok",
            columns: [],
            columnTypes: [],
            rows: [],
            cells: [],
            affectedRows: r.affectedRows,
            usedIndex: false,
            message: r.message,
            elapsedMs: r.elapsedMs || wallMs(),
          });
        }
        if (r.type === "ERROR") {
          return NextResponse.json(
            {
              ok: false,
              sessionId: session.id,
              kind: "error",
              errorCode: r.errorCode,
              error: r.message,
              message: r.message,
              elapsedMs: wallMs(),
            },
            { status: errorHttpStatus(r.errorCode) }
          );
        }
        return NextResponse.json(
          { ok: false, error: `Unexpected EXEC_PREPARED response: ${r.type}` },
          { status: 502 }
        );
      } finally {
        await sendOnV1Session(session, buildCloseStmtFrame(stmtId)).catch(() => {});
      }
    }

    // Streaming cursor path when batchSize is explicitly requested
    if (batchSize > 0) {
      const openStream = await sendOnV1Session(session, buildQueryStreamFrame(sql, batchSize));
      const sr = openStream.response;
      if (sr.type === "STREAM_OPENED") {
        const allCells: WireCell[][] = [...sr.rows];
        let hasMore = sr.hasMore;
        try {
          while (hasMore) {
            const batch = await fetchBatchOnV1Session(
              session,
              sr.cursorId,
              batchSize,
              sr.columns.length
            );
            if (batch.type === "ERROR") {
              return NextResponse.json(
                {
                  ok: false,
                  sessionId: session.id,
                  kind: "error",
                  errorCode: batch.errorCode,
                  error: batch.message,
                  message: batch.message,
                  elapsedMs: wallMs(),
                },
                { status: errorHttpStatus(batch.errorCode) }
              );
            }
            allCells.push(...batch.rows);
            hasMore = batch.hasMore;
          }
        } finally {
          await closeCursorQuietly(session, sr.cursorId);
        }
        return NextResponse.json({
          ok: true,
          sessionId: session.id,
          kind: "result_set",
          columns: sr.columns,
          columnTypes: inferColumnTypes(sr.columns, allCells),
          rows: toPlainRows(allCells),
          cells: allCells,
          affectedRows: 0,
          usedIndex: sr.usedIndex,
          elapsedMs: sr.elapsedMs || wallMs(),
        });
      }
      if (sr.type === "UPDATE_OK") {
        scheduleDebouncedDbCloudSync(pat.uid, session.activeDb, () =>
          checkpointSessionById(session.id)
        );
        return NextResponse.json({
          ok: true,
          sessionId: session.id,
          kind: "update_ok",
          columns: [],
          columnTypes: [],
          rows: [],
          cells: [],
          affectedRows: sr.affectedRows,
          usedIndex: false,
          message: sr.message,
          elapsedMs: sr.elapsedMs || wallMs(),
        });
      }
      if (sr.type === "ERROR") {
        return NextResponse.json(
          {
            ok: false,
            sessionId: session.id,
            kind: "error",
            errorCode: sr.errorCode,
            error: sr.message,
            message: sr.message,
            elapsedMs: wallMs(),
          },
          { status: errorHttpStatus(sr.errorCode) }
        );
      }
      return NextResponse.json(
        { ok: false, error: `Unexpected QUERY_STREAM response: ${sr.type}` },
        { status: 502 }
      );
    }

    // Standard QUERY path
    const { response } = await sendOnV1Session(session, buildQueryFrame(sql));
    if (response.type === "RESULT_SET") {
      return NextResponse.json({
        ok: true,
        sessionId: session.id,
        kind: "result_set",
        columns: response.columns,
        columnTypes: inferColumnTypes(response.columns, response.rows),
        rows: toPlainRows(response.rows),
        cells: response.rows,
        affectedRows: 0,
        usedIndex: response.usedIndex,
        elapsedMs: response.elapsedMs || wallMs(),
      });
    }
    if (response.type === "UPDATE_OK") {
      scheduleDebouncedDbCloudSync(pat.uid, session.activeDb, () =>
        checkpointSessionById(session.id)
      );
      return NextResponse.json({
        ok: true,
        sessionId: session.id,
        kind: "update_ok",
        columns: [],
        columnTypes: [],
        rows: [],
        cells: [],
        affectedRows: response.affectedRows,
        usedIndex: false,
        message: response.message,
        elapsedMs: response.elapsedMs || wallMs(),
      });
    }
    if (response.type === "ERROR") {
      return NextResponse.json(
        {
          ok: false,
          sessionId: session.id,
          kind: "error",
          errorCode: response.errorCode,
          error: response.message,
          message: response.message,
          elapsedMs: wallMs(),
        },
        { status: errorHttpStatus(response.errorCode) }
      );
    }
    return NextResponse.json(
      { ok: false, error: `Unexpected wire response: ${response.type}` },
      { status: 502 }
    );
  } catch (err) {
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Query execution failed.",
        elapsedMs: Number((performance.now() - started).toFixed(2)),
      },
      { status: 503 }
    );
  }
}
