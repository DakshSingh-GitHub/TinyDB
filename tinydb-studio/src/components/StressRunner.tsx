'use client';

import React, { useState } from 'react';
import { targetHeaders } from '@/lib/presets';
import type { StressResult } from '@/lib/tinydb-wire';

interface StressRunnerProps {
  host: string;
  port: number;
  disabled?: boolean;
}

export function StressRunner({ host, port, disabled = false }: StressRunnerProps) {
  const [concurrency, setConcurrency] = useState(50);
  const [mode, setMode] = useState<'ping' | 'select'>('ping');
  const [sql, setSql] = useState('SELECT 1;');
  const [running, setRunning] = useState(false);
  const [result, setResult] = useState<StressResult | null>(null);
  const [error, setError] = useState<string | null>(null);

  const handleRun = async () => {
    if (running || disabled) return;
    setRunning(true);
    setError(null);
    try {
      const res = await fetch('/api/stress', {
        method: 'POST',
        headers: {
          'Content-Type': 'application/json',
          ...targetHeaders(host, port),
        },
        body: JSON.stringify({ concurrency, mode, sql }),
      });
      const data = (await res.json()) as StressResult & { message?: string };
      if (!res.ok) {
        setError(data.message || 'Stress test failed');
      } else {
        setResult(data);
      }
    } catch (err) {
      setError(err instanceof Error ? err.message : String(err));
    } finally {
      setRunning(false);
    }
  };

  const maxLatency = result && result.latenciesMs.length > 0 ? Math.max(...result.latenciesMs, 1) : 1;

  return (
    <div className="bg-[#141619] border-t border-[#262A30] p-3 flex flex-col gap-3">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex items-center gap-3">
          <span className="font-mono text-xs font-semibold text-[#E6E8EB]">
            CONCURRENCY STRESS RUNNER
          </span>
          <span className="font-mono text-[11px] text-[#8B929E]">
            PROJECT LOOM VIRTUAL THREADS ({host}:{port})
          </span>
        </div>

        <div className="flex items-center gap-2">
          <label className="font-mono text-[11px] text-[#8B929E] flex items-center gap-1.5">
            SESSIONS
            <select
              value={concurrency}
              onChange={(e) => setConcurrency(Number(e.target.value))}
              className="h-7 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-xs text-[#E6E8EB] focus:outline-none"
            >
              <option value={25}>25</option>
              <option value={50}>50</option>
              <option value={100}>100</option>
            </select>
          </label>

          <label className="font-mono text-[11px] text-[#8B929E] flex items-center gap-1.5">
            OP
            <select
              value={mode}
              onChange={(e) => setMode(e.target.value as 'ping' | 'select')}
              className="h-7 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-xs text-[#E6E8EB] focus:outline-none"
            >
              <option value="ping">PING (0x01)</option>
              <option value="select">QUERY (0x02)</option>
            </select>
          </label>

          {mode === 'select' && (
            <input
              type="text"
              value={sql}
              onChange={(e) => setSql(e.target.value)}
              spellCheck={false}
              className="h-7 w-52 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-xs text-[#E6E8EB] focus:outline-none"
            />
          )}

          <button
            type="button"
            disabled={running || disabled}
            onClick={() => void handleRun()}
            className="h-7 px-3 bg-[#E6E8EB] text-[#0D0E10] font-mono text-[11px] font-semibold hover:bg-white disabled:opacity-40 cursor-pointer"
          >
            {running ? 'RUNNING...' : `RUN ${concurrency}x`}
          </button>
        </div>
      </div>

      {error && (
        <div className="p-2 border border-[#EF4444]/40 bg-[#EF4444]/10 font-mono text-xs text-[#EF4444]">
          {error}
        </div>
      )}

      {result && (
        <div className="grid grid-cols-1 lg:grid-cols-12 gap-3 items-center">
          {/* Metrics */}
          <div className="lg:col-span-5 grid grid-cols-3 sm:grid-cols-6 gap-px bg-[#262A30] border border-[#262A30]">
            <div className="bg-[#0D0E10] p-2">
              <div className="font-mono text-[10px] text-[#8B929E]">QPS</div>
              <div className="font-mono text-xs font-semibold text-[#10B981]">{result.qps}</div>
            </div>
            <div className="bg-[#0D0E10] p-2">
              <div className="font-mono text-[10px] text-[#8B929E]">TOTAL</div>
              <div className="font-mono text-xs text-[#E6E8EB]">{result.totalMs} ms</div>
            </div>
            <div className="bg-[#0D0E10] p-2">
              <div className="font-mono text-[10px] text-[#8B929E]">MIN</div>
              <div className="font-mono text-xs text-[#E6E8EB]">{result.minMs} ms</div>
            </div>
            <div className="bg-[#0D0E10] p-2">
              <div className="font-mono text-[10px] text-[#8B929E]">AVG</div>
              <div className="font-mono text-xs text-[#E6E8EB]">{result.avgMs} ms</div>
            </div>
            <div className="bg-[#0D0E10] p-2">
              <div className="font-mono text-[10px] text-[#8B929E]">P95</div>
              <div className="font-mono text-xs text-[#F59E0B]">{result.p95Ms} ms</div>
            </div>
            <div className="bg-[#0D0E10] p-2">
              <div className="font-mono text-[10px] text-[#8B929E]">OK / ERR</div>
              <div className="font-mono text-xs text-[#E6E8EB]">
                <span className="text-[#10B981]">{result.succeeded}</span>
                {' / '}
                <span className={result.failed > 0 ? 'text-[#EF4444]' : 'text-[#8B929E]'}>
                  {result.failed}
                </span>
              </div>
            </div>
          </div>

          {/* Crisp CSS/SVG Latency Bar Distribution */}
          <div className="lg:col-span-7 bg-[#0D0E10] border border-[#262A30] p-2">
            <div className="flex items-center justify-between font-mono text-[10px] text-[#8B929E] mb-1">
              <span>PER-CONNECTION LATENCY DISTRIBUTION (N={result.latenciesMs.length})</span>
              <span>MAX {result.maxMs} ms</span>
            </div>
            <div className="h-10 flex items-end gap-[2px]">
              {result.latenciesMs.map((lat, idx) => {
                const heightPct = Math.max(8, Math.round((lat / maxLatency) * 100));
                const isHigh = lat >= result.p95Ms && result.p95Ms > 0;
                return (
                  <div
                    key={idx}
                    title={`Conn #${idx + 1}: ${lat} ms`}
                    style={{ height: `${heightPct}%` }}
                    className={`flex-1 min-w-[2px] ${
                      isHigh ? 'bg-[#F59E0B]' : 'bg-[#10B981]'
                    }`}
                  />
                );
              })}
            </div>
          </div>
        </div>
      )}

      {result && result.sampleErrors.length > 0 && (
        <div className="font-mono text-[11px] text-[#EF4444]">
          Sample errors: {result.sampleErrors.join(' | ')}
        </div>
      )}
    </div>
  );
}
