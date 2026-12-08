'use client';

import React, { useState, useEffect } from 'react';
import Link from 'next/link';
import { parseTargetString, targetHeaders } from '@/lib/presets';
import type { HealthResult } from '@/lib/tinydb-wire';

interface TopBarProps {
  host: string;
  port: number;
  health: HealthResult | null;
  onTargetChange: (host: string, port: number) => void;
  onRefreshHealth: () => Promise<void>;
  activeRoute: 'workbench' | 'install';
  onCheckpointResult?: (msg: string, ok: boolean) => void;
}

export function TopBar({
  host,
  port,
  health,
  onTargetChange,
  onRefreshHealth,
  activeRoute,
  onCheckpointResult,
}: TopBarProps) {
  const [targetInput, setTargetInput] = useState(`${host}:${port}`);
  const [inputError, setInputError] = useState(false);
  const [pinging, setPinging] = useState(false);
  const [checkpointing, setCheckpointing] = useState(false);

  useEffect(() => {
    setTargetInput(`${host}:${port}`);
  }, [host, port]);

  const handleApplyTarget = (e: React.FormEvent) => {
    e.preventDefault();
    const parsed = parseTargetString(targetInput);
    if (!parsed) {
      setInputError(true);
      return;
    }
    setInputError(false);
    onTargetChange(parsed.host, parsed.port);
  };

  const handlePing = async () => {
    setPinging(true);
    try {
      await onRefreshHealth();
    } finally {
      setPinging(false);
    }
  };

  const handleCheckpoint = async () => {
    setCheckpointing(true);
    try {
      const res = await fetch('/api/checkpoint', {
        method: 'POST',
        headers: targetHeaders(host, port),
      });
      const data = (await res.json()) as { ok?: boolean; message?: string; elapsedMs?: number };
      if (data.ok) {
        onCheckpointResult?.(
          `CHECKPOINT OK (${(data.elapsedMs ?? 0).toFixed(2)} ms): ${data.message || 'WAL flushed'}`,
          true,
        );
      } else {
        onCheckpointResult?.(`CHECKPOINT FAILED: ${data.message || 'Unknown error'}`, false);
      }
    } catch (err) {
      onCheckpointResult?.(
        `CHECKPOINT ERROR: ${err instanceof Error ? err.message : String(err)}`,
        false,
      );
    } finally {
      setCheckpointing(false);
    }
  };

  const isOnline = health?.connected === true;

  return (
    <header className="h-12 bg-[#141619] border-b border-[#262A30] px-4 flex items-center justify-between gap-4 select-none shrink-0">
      {/* Left: Brand & Target Input */}
      <div className="flex items-center gap-4 min-w-0">
        <Link
          href="/"
          className="font-mono text-xs font-semibold tracking-wider text-[#E6E8EB] whitespace-nowrap hover:text-white"
        >
          TINYDB <span className="text-[#8B929E]">//</span> STUDIO
        </Link>

        <div className="h-4 w-px bg-[#262A30]" />

        <form onSubmit={handleApplyTarget} className="flex items-center gap-1.5">
          <label htmlFor="target-host-port" className="text-[11px] uppercase tracking-wider text-[#8B929E] font-medium">
            TARGET
          </label>
          <input
            id="target-host-port"
            type="text"
            value={targetInput}
            onChange={(e) => {
              setTargetInput(e.target.value);
              setInputError(false);
            }}
            spellCheck={false}
            placeholder="127.0.0.1:9090"
            className={`h-7 w-48 px-2 bg-[#1C1F24] border text-xs font-mono text-[#E6E8EB] focus:outline-none ${
              inputError
                ? 'border-[#EF4444]'
                : 'border-[#262A30] focus:border-[#8B929E]'
            }`}
          />
          <button
            type="submit"
            className="h-7 px-2.5 bg-[#1C1F24] border border-[#262A30] text-[11px] font-mono text-[#E6E8EB] hover:border-[#8B929E] cursor-pointer"
          >
            APPLY
          </button>
        </form>
      </div>

      {/* Right: Status, Ping, Checkpoint, Route Toggle */}
      <div className="flex items-center gap-2.5 shrink-0">
        {/* Status Badge */}
        <div
          className={`h-7 px-2.5 border flex items-center gap-2 font-mono text-[11px] ${
            isOnline
              ? 'border-[#10B981]/40 bg-[#10B981]/10 text-[#10B981]'
              : 'border-[#EF4444]/40 bg-[#EF4444]/10 text-[#EF4444]'
          }`}
        >
          <span
            className={`w-1.5 h-1.5 ${isOnline ? 'bg-[#10B981]' : 'bg-[#EF4444]'}`}
          />
          <span>{isOnline ? `ONLINE :${port}` : 'OFFLINE'}</span>
          {isOnline && typeof health?.latencyMs === 'number' && (
            <span className="text-[#8B929E] border-l border-[#262A30] pl-2">
              {health.latencyMs.toFixed(2)} ms
            </span>
          )}
        </div>

        <button
          type="button"
          onClick={handlePing}
          disabled={pinging}
          className="h-7 px-2.5 bg-[#1C1F24] border border-[#262A30] text-[11px] font-mono text-[#E6E8EB] hover:border-[#8B929E] disabled:opacity-50 cursor-pointer"
        >
          {pinging ? 'PING...' : 'PING'}
        </button>

        {activeRoute === 'workbench' && (
          <button
            type="button"
            onClick={handleCheckpoint}
            disabled={checkpointing || !isOnline}
            className="h-7 px-2.5 bg-[#1C1F24] border border-[#262A30] text-[11px] font-mono text-[#E6E8EB] hover:border-[#8B929E] disabled:opacity-40 cursor-pointer"
            title="Send CHECKPOINT (0x03) frame to flush WAL"
          >
            {checkpointing ? 'FLUSHING...' : 'CHECKPOINT'}
          </button>
        )}

        <div className="h-4 w-px bg-[#262A30]" />

        {activeRoute === 'workbench' ? (
          <Link
            href="/install"
            className="h-7 px-2.5 bg-[#1C1F24] border border-[#262A30] text-[11px] font-mono text-[#8B929E] hover:text-[#E6E8EB] hover:border-[#8B929E] flex items-center"
          >
            /INSTALL
          </Link>
        ) : (
          <Link
            href="/"
            className="h-7 px-2.5 bg-[#1C1F24] border border-[#262A30] text-[11px] font-mono text-[#E6E8EB] hover:border-[#8B929E] flex items-center"
          >
            WORKBENCH
          </Link>
        )}
      </div>
    </header>
  );
}
