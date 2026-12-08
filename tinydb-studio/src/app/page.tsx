'use client';

import React, { useState, useEffect, useCallback } from 'react';
import { useRouter } from 'next/navigation';
import { TopBar } from '@/components/TopBar';
import { SessionPane, type WireSnapshot } from '@/components/SessionPane';
import { StressRunner } from '@/components/StressRunner';
import {
  DEFAULT_HOST,
  DEFAULT_PORT,
  SQL_PRESETS,
  loadSavedTarget,
  saveTarget,
  targetHeaders,
} from '@/lib/presets';
import type { HealthResult } from '@/lib/tinydb-wire';

export default function WorkbenchPage() {
  const router = useRouter();
  const [host, setHost] = useState(DEFAULT_HOST);
  const [port, setPort] = useState(DEFAULT_PORT);
  const [targetReady, setTargetReady] = useState(false);

  const [health, setHealth] = useState<HealthResult | null>(null);
  const [checkingInitial, setCheckingInitial] = useState(true);

  const [splitMode, setSplitMode] = useState(false);
  const [showStress, setShowStress] = useState(false);
  const [showWireInspector, setShowWireInspector] = useState(true);

  const [sqlA, setSqlA] = useState(SQL_PRESETS[0].sql);
  const [sqlB, setSqlB] = useState('BEGIN;\nSELECT * FROM books ORDER BY id ASC;');
  const [discoveredTables, setDiscoveredTables] = useState<string[]>([]);
  const [wireSnapshot, setWireSnapshot] = useState<WireSnapshot | null>(null);
  const [banner, setBanner] = useState<{ msg: string; ok: boolean } | null>(null);

  useEffect(() => {
    const saved = loadSavedTarget();
    setHost(saved.host);
    setPort(saved.port);
    setTargetReady(true);
  }, []);

  const refreshHealth = useCallback(
    async (targetHost = host, targetPort = port) => {
      const res = await fetch('/api/health', {
        method: 'GET',
        headers: targetHeaders(targetHost, targetPort),
        cache: 'no-store',
      });
      const data = (await res.json()) as HealthResult;
      setHealth(data);
      return data;
    },
    [host, port],
  );

  useEffect(() => {
    if (!targetReady) return;
    let cancelled = false;

    const probe = async () => {
      setCheckingInitial(true);
      try {
        const data = await refreshHealth(host, port);
        if (!cancelled && !data.connected) {
          router.replace('/install');
          return;
        }
      } catch {
        if (!cancelled) {
          router.replace('/install');
          return;
        }
      } finally {
        if (!cancelled) {
          setCheckingInitial(false);
        }
      }
    };

    void probe();
    return () => {
      cancelled = true;
    };
  }, [targetReady, host, port, refreshHealth, router]);

  const handleTargetChange = (nextHost: string, nextPort: number) => {
    saveTarget(nextHost, nextPort);
    setHost(nextHost);
    setPort(nextPort);
  };

  const handleTableDiscovered = useCallback((tableName: string) => {
    setDiscoveredTables((prev) => (prev.includes(tableName) ? prev : [...prev, tableName]));
  }, []);

  if (!targetReady || checkingInitial) {
    return (
      <div className="min-h-screen bg-[#0D0E10] text-[#E6E8EB] flex items-center justify-center font-mono text-xs">
        <div className="border border-[#262A30] bg-[#141619] px-5 py-4 flex items-center gap-3">
          <span className="w-2 h-2 bg-[#F59E0B]" />
          <span>
            PROBING TINYDB WIRE PROTOCOL AT {host}:{port}...
          </span>
        </div>
      </div>
    );
  }

  return (
    <div className="h-screen flex flex-col bg-[#0D0E10] text-[#E6E8EB] overflow-hidden">
      <TopBar
        host={host}
        port={port}
        health={health}
        onTargetChange={handleTargetChange}
        onRefreshHealth={async () => {
          await refreshHealth(host, port);
        }}
        activeRoute="workbench"
        onCheckpointResult={(msg, ok) => setBanner({ msg, ok })}
      />

      {banner && (
        <div
          className={`px-4 py-1.5 border-b border-[#262A30] font-mono text-xs flex items-center justify-between ${
            banner.ok
              ? 'bg-[#10B981]/10 text-[#10B981]'
              : 'bg-[#EF4444]/10 text-[#EF4444]'
          }`}
        >
          <span>{banner.msg}</span>
          <button
            type="button"
            onClick={() => setBanner(null)}
            className="text-[11px] text-[#8B929E] hover:text-[#E6E8EB] cursor-pointer"
          >
            DISMISS
          </button>
        </div>
      )}

      <div className="flex-1 min-h-0 flex overflow-hidden">
        {/* Left Sidebar (240px) */}
        <aside className="w-60 shrink-0 bg-[#141619] border-r border-[#262A30] flex flex-col min-h-0 overflow-y-auto">
          {/* SQL Presets */}
          <div className="p-3 border-b border-[#262A30]">
            <div className="font-mono text-[10px] uppercase tracking-wider text-[#8B929E] mb-2">
              SQL PRESET SNIPPETS
            </div>
            <div className="flex flex-col gap-1">
              {SQL_PRESETS.map((preset) => (
                <button
                  key={preset.id}
                  type="button"
                  onClick={() => setSqlA(preset.sql)}
                  className="w-full text-left px-2.5 py-1.5 bg-[#0D0E10] border border-[#262A30] hover:border-[#8B929E] flex items-center justify-between gap-2 cursor-pointer"
                >
                  <span className="text-xs text-[#E6E8EB] truncate">{preset.label}</span>
                  <span className="font-mono text-[9px] text-[#8B929E] shrink-0">
                    {preset.tag}
                  </span>
                </button>
              ))}
            </div>
          </div>

          {/* Discovered Tables */}
          <div className="p-3 border-b border-[#262A30]">
            <div className="font-mono text-[10px] uppercase tracking-wider text-[#8B929E] mb-2">
              DISCOVERED TABLES ({discoveredTables.length})
            </div>
            {discoveredTables.length === 0 ? (
              <div className="font-mono text-[11px] text-[#8B929E]/70">
                Run CREATE TABLE to register tables here.
              </div>
            ) : (
              <div className="flex flex-col gap-1">
                {discoveredTables.map((tbl) => (
                  <button
                    key={tbl}
                    type="button"
                    onClick={() => setSqlA(`SELECT * FROM ${tbl};`)}
                    className="w-full text-left px-2.5 py-1 bg-[#0D0E10] border border-[#262A30] hover:border-[#10B981] font-mono text-xs text-[#E6E8EB] flex items-center justify-between cursor-pointer"
                  >
                    <span>{tbl}</span>
                    <span className="text-[10px] text-[#8B929E]">SELECT</span>
                  </button>
                ))}
              </div>
            )}
          </div>

          {/* Wire Protocol Inspector */}
          <div className="p-3 flex-1 flex flex-col">
            <button
              type="button"
              onClick={() => setShowWireInspector((v) => !v)}
              className="w-full flex items-center justify-between font-mono text-[10px] uppercase tracking-wider text-[#8B929E] hover:text-[#E6E8EB] mb-2 cursor-pointer"
            >
              <span>WIRE PROTOCOL INSPECTOR</span>
              <span>{showWireInspector ? '[-]' : '[+]'}</span>
            </button>

            {showWireInspector && (
              <div className="bg-[#0D0E10] border border-[#262A30] p-2.5 font-mono text-[11px] space-y-2">
                {wireSnapshot ? (
                  <>
                    <div className="flex items-center justify-between">
                      <span className="text-[#8B929E]">SESSION</span>
                      <span className="text-[#E6E8EB]">{wireSnapshot.sessionId}</span>
                    </div>
                    <div className="flex items-center justify-between">
                      <span className="text-[#8B929E]">RESPONSE OP</span>
                      <span className={wireSnapshot.ok ? 'text-[#10B981]' : 'text-[#EF4444]'}>
                        {wireSnapshot.opName}
                      </span>
                    </div>
                    <div>
                      <div className="text-[10px] text-[#8B929E] mb-0.5">REQ HEADER (7B)</div>
                      <div className="text-[#E6E8EB] bg-[#141619] px-1.5 py-1 border border-[#262A30] break-all">
                        {wireSnapshot.requestHeaderHex || '—'}
                      </div>
                    </div>
                    <div>
                      <div className="text-[10px] text-[#8B929E] mb-0.5">RES HEADER (7B)</div>
                      <div className="text-[#E6E8EB] bg-[#141619] px-1.5 py-1 border border-[#262A30] break-all">
                        {wireSnapshot.responseHeaderHex || '—'}
                      </div>
                    </div>
                    <div className="flex items-center justify-between text-[10px] text-[#8B929E] pt-1 border-t border-[#262A30]">
                      <span>
                        TX {wireSnapshot.frameBytesOut}B / RX {wireSnapshot.frameBytesIn}B
                      </span>
                      <span>{wireSnapshot.elapsedMs.toFixed(2)} ms</span>
                    </div>
                  </>
                ) : (
                  <div className="text-[#8B929E]/70">
                    Execute a query to inspect 7-byte wire headers (0x54 0x01 ...).
                  </div>
                )}
              </div>
            )}
          </div>
        </aside>

        {/* Center Workbench */}
        <main className="flex-1 min-w-0 flex flex-col min-h-0">
          {/* Sub-toolbar */}
          <div className="h-9 px-3 bg-[#141619] border-b border-[#262A30] flex items-center justify-between shrink-0">
            <div className="flex items-center gap-1.5">
              <button
                type="button"
                onClick={() => setSplitMode(false)}
                className={`h-6 px-2.5 border font-mono text-[11px] cursor-pointer ${
                  !splitMode
                    ? 'bg-[#E6E8EB] text-[#0D0E10] border-[#E6E8EB] font-semibold'
                    : 'bg-[#1C1F24] text-[#8B929E] border-[#262A30] hover:text-[#E6E8EB]'
                }`}
              >
                SINGLE WORKBENCH
              </button>
              <button
                type="button"
                onClick={() => setSplitMode(true)}
                className={`h-6 px-2.5 border font-mono text-[11px] cursor-pointer ${
                  splitMode
                    ? 'bg-[#E6E8EB] text-[#0D0E10] border-[#E6E8EB] font-semibold'
                    : 'bg-[#1C1F24] text-[#8B929E] border-[#262A30] hover:text-[#E6E8EB]'
                }`}
              >
                SPLIT-PANE (SESSION A | B)
              </button>
            </div>

            <button
              type="button"
              onClick={() => setShowStress((v) => !v)}
              className={`h-6 px-2.5 border font-mono text-[11px] cursor-pointer ${
                showStress
                  ? 'border-[#F59E0B] bg-[#F59E0B]/10 text-[#F59E0B]'
                  : 'border-[#262A30] bg-[#1C1F24] text-[#8B929E] hover:text-[#E6E8EB]'
              }`}
            >
              {showStress ? 'HIDE STRESS RUNNER' : 'STRESS RUNNER'}
            </button>
          </div>

          {/* Session Panes */}
          <div
            className={`flex-1 min-h-0 p-2 gap-2 grid ${
              splitMode ? 'grid-cols-1 lg:grid-cols-2' : 'grid-cols-1'
            }`}
          >
            <SessionPane
              sessionId="session-a"
              label="SESSION A"
              host={host}
              port={port}
              sql={sqlA}
              onSqlChange={setSqlA}
              onWireInspect={setWireSnapshot}
              onTableDiscovered={handleTableDiscovered}
              disabled={!health?.connected}
            />
            {splitMode && (
              <SessionPane
                sessionId="session-b"
                label="SESSION B"
                host={host}
                port={port}
                sql={sqlB}
                onSqlChange={setSqlB}
                onWireInspect={setWireSnapshot}
                onTableDiscovered={handleTableDiscovered}
                disabled={!health?.connected}
              />
            )}
          </div>

          {/* Stress Runner Drawer */}
          {showStress && (
            <StressRunner host={host} port={port} disabled={!health?.connected} />
          )}
        </main>
      </div>
    </div>
  );
}
