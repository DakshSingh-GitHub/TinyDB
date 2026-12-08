'use client';

import React, { useState } from 'react';
import { splitSqlStatements, targetHeaders } from '@/lib/presets';
import type { QueryResult } from '@/lib/tinydb-wire';

export type TxStatus = 'IDLE' | 'TX ACTIVE' | 'COMMITTED' | 'ROLLBACK' | 'ERROR';

export interface WireSnapshot {
  sessionId: string;
  sql: string;
  opName: string;
  requestHeaderHex: string;
  responseHeaderHex: string;
  frameBytesOut: number;
  frameBytesIn: number;
  elapsedMs: number;
  ok: boolean;
}

interface SessionPaneProps {
  sessionId: string;
  label: string;
  host: string;
  port: number;
  sql: string;
  onSqlChange: (next: string) => void;
  onWireInspect: (snap: WireSnapshot) => void;
  onTableDiscovered?: (tableName: string) => void;
  disabled?: boolean;
}

function extractCreatedTables(sql: string): string[] {
  const matches: string[] = [];
  const regex = /CREATE\s+TABLE\s+(?:IF\s+NOT\s+EXISTS\s+)?([a-zA-Z_][a-zA-Z0-9_]*)/gi;
  let m: RegExpExecArray | null;
  while ((m = regex.exec(sql)) !== null) {
    matches.push(m[1]);
  }
  return matches;
}

export function SessionPane({
  sessionId,
  label,
  host,
  port,
  sql,
  onSqlChange,
  onWireInspect,
  onTableDiscovered,
  disabled = false,
}: SessionPaneProps) {
  const [txStatus, setTxStatus] = useState<TxStatus>('IDLE');
  const [running, setRunning] = useState(false);
  const [result, setResult] = useState<QueryResult | null>(null);
  const [execLog, setExecLog] = useState<string[]>([]);

  const executeStatement = async (stmt: string): Promise<QueryResult> => {
    const res = await fetch('/api/query', {
      method: 'POST',
      headers: {
        'Content-Type': 'application/json',
        ...targetHeaders(host, port),
      },
      body: JSON.stringify({ sql: stmt, sessionId }),
    });
    return (await res.json()) as QueryResult;
  };

  const updateTxFromSql = (stmt: string, ok: boolean) => {
    if (!ok) {
      return;
    }
    const upper = stmt.trim().toUpperCase();
    if (/^BEGIN(\s+TRANSACTION)?\s*;?$/.test(upper)) {
      setTxStatus('TX ACTIVE');
    } else if (/^COMMIT\s*;?$/.test(upper)) {
      setTxStatus('COMMITTED');
    } else if (/^ROLLBACK\s*;?$/.test(upper)) {
      setTxStatus('ROLLBACK');
    }
  };

  const handleRun = async (overrideSql?: string) => {
    const script = (overrideSql ?? sql).trim();
    if (!script || running || disabled) return;

    const statements = splitSqlStatements(script);
    if (statements.length === 0) return;

    setRunning(true);
    const logs: string[] = [];
    let lastResult: QueryResult | null = null;
    let lastResultSet: QueryResult | null = null;

    try {
      for (const stmt of statements) {
        const res = await executeStatement(stmt);
        lastResult = res;

        onWireInspect({
          sessionId,
          sql: stmt,
          opName: res.type,
          requestHeaderHex: res.requestHeaderHex,
          responseHeaderHex: res.responseHeaderHex,
          frameBytesOut: res.frameBytesOut,
          frameBytesIn: res.frameBytesIn,
          elapsedMs: res.elapsedMs,
          ok: res.ok,
        });

        updateTxFromSql(stmt, res.ok);

        if (res.ok) {
          for (const tbl of extractCreatedTables(stmt)) {
            onTableDiscovered?.(tbl);
          }
          if (res.type === 'RESULT_SET') {
            lastResultSet = res;
            logs.push(`OK [${res.rows.length} rows, ${res.elapsedMs.toFixed(2)} ms] ${stmt}`);
          } else {
            logs.push(`OK [${res.affectedRows} affected, ${res.elapsedMs.toFixed(2)} ms] ${res.message}`);
          }
        } else {
          setTxStatus((prev) => (prev === 'TX ACTIVE' ? 'TX ACTIVE' : 'ERROR'));
          logs.push(`ERR [${res.errorCode ?? 'TCP'}] ${res.message}`);
          break;
        }
      }

      setExecLog(logs);
      setResult(lastResultSet ?? lastResult);
    } catch (err) {
      const msg = err instanceof Error ? err.message : String(err);
      setTxStatus('ERROR');
      setExecLog([`TRANSPORT ERROR: ${msg}`]);
      setResult({
        ok: false,
        type: 'ERROR',
        columns: [],
        columnTypes: [],
        rows: [],
        affectedRows: 0,
        message: msg,
        usedIndex: false,
        elapsedMs: 0,
        frameBytesOut: 0,
        frameBytesIn: 0,
        requestHeaderHex: '',
        responseHeaderHex: '',
      });
    } finally {
      setRunning(false);
    }
  };

  const handleDisconnect = async () => {
    if (running || disabled) return;
    setRunning(true);
    try {
      const res = await fetch('/api/session/reset', {
        method: 'POST',
        headers: {
          'Content-Type': 'application/json',
          ...targetHeaders(host, port),
        },
        body: JSON.stringify({ sessionId }),
      });
      const data = (await res.json()) as { ok?: boolean; message?: string };
      setTxStatus('IDLE');
      setExecLog([data.message || `Session ${sessionId} reset.`]);
    } catch (err) {
      setExecLog([`RESET ERROR: ${err instanceof Error ? err.message : String(err)}`]);
    } finally {
      setRunning(false);
    }
  };

  const handleKeyDown = (e: React.KeyboardEvent<HTMLTextAreaElement>) => {
    if ((e.metaKey || e.ctrlKey) && e.key === 'Enter') {
      e.preventDefault();
      void handleRun();
    }
  };

  const txBadgeStyle = () => {
    switch (txStatus) {
      case 'TX ACTIVE':
        return 'border-[#F59E0B]/40 bg-[#F59E0B]/10 text-[#F59E0B]';
      case 'COMMITTED':
        return 'border-[#10B981]/40 bg-[#10B981]/10 text-[#10B981]';
      case 'ROLLBACK':
      case 'ERROR':
        return 'border-[#EF4444]/40 bg-[#EF4444]/10 text-[#EF4444]';
      default:
        return 'border-[#262A30] bg-[#1C1F24] text-[#8B929E]';
    }
  };

  return (
    <div className="flex flex-col h-full min-h-0 bg-[#141619] border border-[#262A30]">
      {/* Session Header */}
      <div className="h-10 px-3 border-b border-[#262A30] flex items-center justify-between gap-2 shrink-0 bg-[#141619]">
        <div className="flex items-center gap-2.5">
          <span className="font-mono text-xs font-semibold text-[#E6E8EB] tracking-wide">
            {label}
          </span>
          <span className={`px-2 py-0.5 border font-mono text-[10px] tracking-wider ${txBadgeStyle()}`}>
            {txStatus}
          </span>
        </div>

        <div className="flex items-center gap-1.5">
          <button
            type="button"
            disabled={running || disabled}
            onClick={() => void handleRun('BEGIN;')}
            className="h-6 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-[10px] text-[#E6E8EB] hover:border-[#F59E0B] disabled:opacity-40 cursor-pointer"
          >
            BEGIN
          </button>
          <button
            type="button"
            disabled={running || disabled}
            onClick={() => void handleRun('COMMIT;')}
            className="h-6 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-[10px] text-[#10B981] hover:border-[#10B981] disabled:opacity-40 cursor-pointer"
          >
            COMMIT
          </button>
          <button
            type="button"
            disabled={running || disabled}
            onClick={() => void handleRun('ROLLBACK;')}
            className="h-6 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-[10px] text-[#EF4444] hover:border-[#EF4444] disabled:opacity-40 cursor-pointer"
          >
            ROLLBACK
          </button>
          <button
            type="button"
            disabled={running || disabled}
            onClick={() => void handleDisconnect()}
            title="Close TCP socket and reconnect (triggers server-side rollback)"
            className="h-6 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-[10px] text-[#8B929E] hover:text-[#E6E8EB] hover:border-[#8B929E] disabled:opacity-40 cursor-pointer"
          >
            DISCONNECT
          </button>
        </div>
      </div>

      {/* SQL Editor */}
      <div className="flex flex-col border-b border-[#262A30] shrink-0">
        <textarea
          value={sql}
          onChange={(e) => onSqlChange(e.target.value)}
          onKeyDown={handleKeyDown}
          spellCheck={false}
          rows={7}
          placeholder="Enter SQL (e.g. SELECT * FROM books;) — Cmd/Ctrl + Enter to execute"
          className="w-full p-3 bg-[#0D0E10] text-[#E6E8EB] font-mono text-xs leading-relaxed resize-y focus:outline-none placeholder:text-[#8B929E]/50"
        />
        <div className="h-9 px-3 bg-[#141619] border-t border-[#262A30] flex items-center justify-between">
          <span className="font-mono text-[11px] text-[#8B929E]">
            CMD/CTRL + ENTER TO EXECUTE
          </span>
          <div className="flex items-center gap-2">
            <button
              type="button"
              onClick={() => onSqlChange('')}
              className="h-6 px-2.5 bg-[#1C1F24] border border-[#262A30] font-mono text-[11px] text-[#8B929E] hover:text-[#E6E8EB] cursor-pointer"
            >
              CLEAR
            </button>
            <button
              type="button"
              disabled={running || disabled}
              onClick={() => void handleRun()}
              className="h-6 px-3 bg-[#E6E8EB] text-[#0D0E10] font-mono text-[11px] font-semibold hover:bg-white disabled:opacity-40 cursor-pointer"
            >
              {running ? 'RUNNING...' : 'RUN SQL'}
            </button>
          </div>
        </div>
      </div>

      {/* Result Metadata Bar */}
      <div className="h-8 px-3 bg-[#141619] border-b border-[#262A30] flex items-center justify-between gap-3 shrink-0 font-mono text-[11px]">
        {result ? (
          <>
            <div className="flex items-center gap-2.5 min-w-0">
              {result.ok ? (
                <span className="text-[#10B981]">
                  {result.type === 'RESULT_SET'
                    ? `${result.rows.length} ROW(S)`
                    : `${result.affectedRows} AFFECTED`}
                </span>
              ) : (
                <span className="text-[#EF4444]">
                  ERROR {result.errorCode !== undefined ? `#${result.errorCode}` : ''}
                </span>
              )}

              {result.ok && result.type === 'RESULT_SET' && (
                <span
                  className={`px-1.5 py-0.2 border text-[10px] ${
                    result.usedIndex
                      ? 'border-[#10B981]/40 bg-[#10B981]/10 text-[#10B981]'
                      : 'border-[#F59E0B]/40 bg-[#F59E0B]/10 text-[#F59E0B]'
                  }`}
                >
                  {result.usedIndex ? 'INDEX SCAN' : 'SEQ SCAN'}
                </span>
              )}
            </div>

            <div className="flex items-center gap-3 text-[#8B929E] shrink-0">
              <span>{result.elapsedMs.toFixed(2)} ms</span>
              <span>
                TX {result.frameBytesOut}B / RX {result.frameBytesIn}B
              </span>
            </div>
          </>
        ) : (
          <span className="text-[#8B929E]">READY — NO RESULT YET</span>
        )}
      </div>

      {/* Result Grid or Message / Error */}
      <div className="flex-1 min-h-0 overflow-auto bg-[#0D0E10]">
        {result && !result.ok && (
          <div className="p-3 border-b border-[#EF4444]/30 bg-[#EF4444]/5 font-mono text-xs text-[#EF4444]">
            {result.message}
          </div>
        )}

        {result && result.ok && result.type === 'RESULT_SET' && (
          <table className="w-full border-collapse font-mono text-xs text-left">
            <thead className="sticky top-0 bg-[#141619] border-b border-[#262A30]">
              <tr>
                <th className="px-2.5 py-1.5 text-[10px] text-[#8B929E] border-r border-[#262A30] w-10 text-right">
                  #
                </th>
                {result.columns.map((col, idx) => (
                  <th
                    key={`${col}-${idx}`}
                    className="px-3 py-1.5 border-r border-[#262A30] font-medium text-[#E6E8EB] whitespace-nowrap"
                  >
                    <div className="flex items-center justify-between gap-2">
                      <span>{col}</span>
                      <span className="text-[9px] px-1 border border-[#262A30] bg-[#1C1F24] text-[#8B929E]">
                        {result.columnTypes[idx] ?? 'NULL'}
                      </span>
                    </div>
                  </th>
                ))}
              </tr>
            </thead>
            <tbody>
              {result.rows.length === 0 ? (
                <tr>
                  <td
                    colSpan={result.columns.length + 1}
                    className="px-3 py-4 text-center text-[#8B929E]"
                  >
                    0 rows returned
                  </td>
                </tr>
              ) : (
                result.rows.map((row, rIdx) => (
                  <tr
                    key={rIdx}
                    className="border-b border-[#262A30]/60 hover:bg-[#141619]"
                  >
                    <td className="px-2.5 py-1.5 text-[10px] text-[#8B929E] border-r border-[#262A30] text-right">
                      {rIdx + 1}
                    </td>
                    {row.map((cell, cIdx) => (
                      <td
                        key={cIdx}
                        className="px-3 py-1.5 border-r border-[#262A30]/60 whitespace-nowrap"
                      >
                        {cell.type === 'NULL' || cell.value === null ? (
                          <span className="text-[#8B929E]/60 italic">NULL</span>
                        ) : cell.type === 'BOOL' ? (
                          <span className={cell.value ? 'text-[#10B981]' : 'text-[#F59E0B]'}>
                            {String(cell.value)}
                          </span>
                        ) : (
                          <span className="text-[#E6E8EB]">{String(cell.value)}</span>
                        )}
                      </td>
                    ))}
                  </tr>
                ))
              )}
            </tbody>
          </table>
        )}

        {result && result.ok && result.type === 'UPDATE_OK' && (
          <div className="p-3 font-mono text-xs text-[#10B981] border-b border-[#262A30]">
            {result.message} ({result.affectedRows} row(s) affected)
          </div>
        )}

        {execLog.length > 0 && (
          <div className="p-2.5 border-t border-[#262A30] bg-[#141619]/50">
            <div className="font-mono text-[10px] uppercase tracking-wider text-[#8B929E] mb-1">
              EXECUTION LOG
            </div>
            <div className="space-y-0.5 font-mono text-[11px] text-[#8B929E]">
              {execLog.map((line, i) => (
                <div
                  key={i}
                  className={
                    line.startsWith('ERR') || line.startsWith('TRANSPORT')
                      ? 'text-[#EF4444]'
                      : 'text-[#8B929E]'
                  }
                >
                  {line}
                </div>
              ))}
            </div>
          </div>
        )}
      </div>
    </div>
  );
}
