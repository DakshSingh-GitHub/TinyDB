'use client';

import React, { useState, useEffect, useCallback } from 'react';
import { useRouter } from 'next/navigation';
import { TopBar } from '@/components/TopBar';
import {
  DEFAULT_HOST,
  DEFAULT_PORT,
  loadSavedTarget,
  parseTargetString,
  saveTarget,
  targetHeaders,
} from '@/lib/presets';
import type { HealthResult } from '@/lib/tinydb-wire';

interface CommandBlockProps {
  title: string;
  command: string;
}

function CommandBlock({ title, command }: CommandBlockProps) {
  const [copied, setCopied] = useState(false);

  const handleCopy = async () => {
    try {
      await navigator.clipboard.writeText(command);
      setCopied(true);
      setTimeout(() => setCopied(false), 1500);
    } catch {
      // ignore clipboard errors
    }
  };

  return (
    <div className="border border-[#262A30] bg-[#0D0E10]">
      <div className="h-8 px-3 bg-[#141619] border-b border-[#262A30] flex items-center justify-between">
        <span className="font-mono text-[11px] text-[#8B929E]">{title}</span>
        <button
          type="button"
          onClick={() => void handleCopy()}
          className="h-5 px-2 bg-[#1C1F24] border border-[#262A30] font-mono text-[10px] text-[#E6E8EB] hover:border-[#8B929E] cursor-pointer"
        >
          {copied ? 'COPIED' : 'COPY'}
        </button>
      </div>
      <pre className="p-3 font-mono text-xs text-[#E6E8EB] overflow-x-auto leading-relaxed whitespace-pre-wrap break-all">
        {command}
      </pre>
    </div>
  );
}

export default function InstallPage() {
  const router = useRouter();
  const [host, setHost] = useState(DEFAULT_HOST);
  const [port, setPort] = useState(DEFAULT_PORT);
  const [targetReady, setTargetReady] = useState(false);

  const [inlineTarget, setInlineTarget] = useState(`${DEFAULT_HOST}:${DEFAULT_PORT}`);
  const [inlineError, setInlineError] = useState<string | null>(null);

  const [health, setHealth] = useState<HealthResult | null>(null);
  const [checking, setChecking] = useState(false);
  const [activeTab, setActiveTab] = useState<'local' | 'tunnel'>('local');

  useEffect(() => {
    const saved = loadSavedTarget();
    setHost(saved.host);
    setPort(saved.port);
    setInlineTarget(`${saved.host}:${saved.port}`);
    setTargetReady(true);
  }, []);

  const checkConnection = useCallback(
    async (targetHost = host, targetPort = port, redirectOnSuccess = false) => {
      setChecking(true);
      try {
        const res = await fetch('/api/health', {
          method: 'GET',
          headers: targetHeaders(targetHost, targetPort),
          cache: 'no-store',
        });
        const data = (await res.json()) as HealthResult;
        setHealth(data);
        if (data.connected && redirectOnSuccess) {
          router.push('/');
        }
      } catch (err) {
        setHealth({
          connected: false,
          host: targetHost,
          port: targetPort,
          reason: err instanceof Error ? err.message : String(err),
        });
      } finally {
        setChecking(false);
      }
    },
    [host, port, router],
  );

  useEffect(() => {
    if (!targetReady) return;
    void checkConnection(host, port, false);
  }, [targetReady, host, port, checkConnection]);

  const handleTargetChange = (nextHost: string, nextPort: number) => {
    saveTarget(nextHost, nextPort);
    setHost(nextHost);
    setPort(nextPort);
    setInlineTarget(`${nextHost}:${nextPort}`);
  };

  const handleInlineRecheck = async (e: React.FormEvent) => {
    e.preventDefault();
    const parsed = parseTargetString(inlineTarget);
    if (!parsed) {
      setInlineError('Invalid host:port format (example: 127.0.0.1:9090)');
      return;
    }
    setInlineError(null);
    handleTargetChange(parsed.host, parsed.port);
    await checkConnection(parsed.host, parsed.port, true);
  };

  return (
    <div className="min-h-screen flex flex-col bg-[#0D0E10] text-[#E6E8EB]">
      <TopBar
        host={host}
        port={port}
        health={health}
        onTargetChange={handleTargetChange}
        onRefreshHealth={async () => {
          await checkConnection(host, port, true);
        }}
        activeRoute="install"
      />

      <main className="flex-1 max-w-4xl w-full mx-auto px-6 py-8 space-y-6">
        {/* Diagnostic Banner */}
        <section
          className={`border p-4 ${
            health?.connected
              ? 'border-[#10B981]/50 bg-[#10B981]/10'
              : 'border-[#EF4444]/50 bg-[#EF4444]/10'
          }`}
        >
          <div className="flex flex-wrap items-center justify-between gap-4">
            <div className="space-y-1">
              <div className="font-mono text-xs font-semibold tracking-wider">
                {health?.connected
                  ? `ONLINE // PONG RECEIVED FROM ${host}:${port} (${health.latencyMs?.toFixed(2)} ms)`
                  : `CONNECTION PROBE FAILED // ${host}:${port}`}
              </div>
              <div className="font-mono text-xs text-[#8B929E]">
                {health?.connected
                  ? 'TinyDBServer is reachable over the binary wire protocol. Launch the workbench.'
                  : health?.reason ||
                    `ECONNREFUSED ${host}:${port} — TinyDBServer is not running or not installed.`}
              </div>
            </div>

            {health?.connected && (
              <button
                type="button"
                onClick={() => router.push('/')}
                className="h-8 px-4 bg-[#10B981] text-[#0D0E10] font-mono text-xs font-semibold hover:opacity-90 cursor-pointer"
              >
                OPEN WORKBENCH
              </button>
            )}
          </div>

          {/* Inline Host:Port Override + Re-check */}
          <form
            onSubmit={handleInlineRecheck}
            className="mt-4 pt-4 border-t border-[#262A30] flex flex-wrap items-center gap-2"
          >
            <label htmlFor="install-target" className="font-mono text-[11px] text-[#8B929E]">
              TARGET HOST:PORT
            </label>
            <input
              id="install-target"
              type="text"
              value={inlineTarget}
              onChange={(e) => {
                setInlineTarget(e.target.value);
                setInlineError(null);
              }}
              spellCheck={false}
              className="h-8 w-56 px-2.5 bg-[#1C1F24] border border-[#262A30] font-mono text-xs text-[#E6E8EB] focus:outline-none focus:border-[#8B929E]"
            />
            <button
              type="submit"
              disabled={checking}
              className="h-8 px-3.5 bg-[#E6E8EB] text-[#0D0E10] font-mono text-xs font-semibold hover:bg-white disabled:opacity-50 cursor-pointer"
            >
              {checking ? 'PROBING...' : `RE-CHECK CONNECTION (:${port})`}
            </button>
            {inlineError && (
              <span className="font-mono text-xs text-[#EF4444]">{inlineError}</span>
            )}
          </form>
        </section>

        {/* Tabs */}
        <div className="border-b border-[#262A30] flex items-center gap-2">
          <button
            type="button"
            onClick={() => setActiveTab('local')}
            className={`px-4 py-2 font-mono text-xs border-b-2 cursor-pointer ${
              activeTab === 'local'
                ? 'border-[#E6E8EB] text-[#E6E8EB] font-semibold'
                : 'border-transparent text-[#8B929E] hover:text-[#E6E8EB]'
            }`}
          >
            macOS / Linux (Local Build)
          </button>
          <button
            type="button"
            onClick={() => setActiveTab('tunnel')}
            className={`px-4 py-2 font-mono text-xs border-b-2 cursor-pointer ${
              activeTab === 'tunnel'
                ? 'border-[#E6E8EB] text-[#E6E8EB] font-semibold'
                : 'border-transparent text-[#8B929E] hover:text-[#E6E8EB]'
            }`}
          >
            Deployed App Tunneling
          </button>
        </div>

        {activeTab === 'local' ? (
          <div className="space-y-5">
            {/* Step 1 */}
            <section className="border border-[#262A30] bg-[#141619] p-4 space-y-2.5">
              <div className="font-mono text-xs font-semibold text-[#E6E8EB]">
                STEP 1 // PREREQUISITES
              </div>
              <p className="text-xs text-[#8B929E] leading-relaxed">
                TinyDB compiles as a native C++23 shared library loaded via Java&apos;s Foreign
                Function &amp; Memory (FFM) API and served over Project Loom virtual threads.
              </p>
              <div className="grid grid-cols-2 sm:grid-cols-4 gap-2 pt-1 font-mono text-xs">
                <div className="p-2 bg-[#0D0E10] border border-[#262A30]">
                  <div className="text-[10px] text-[#8B929E]">CMAKE</div>
                  <div>&gt;= 3.24</div>
                </div>
                <div className="p-2 bg-[#0D0E10] border border-[#262A30]">
                  <div className="text-[10px] text-[#8B929E]">COMPILER</div>
                  <div>C++23 (clang/gcc)</div>
                </div>
                <div className="p-2 bg-[#0D0E10] border border-[#262A30]">
                  <div className="text-[10px] text-[#8B929E]">JAVA</div>
                  <div>JDK 25 / 26+</div>
                </div>
                <div className="p-2 bg-[#0D0E10] border border-[#262A30]">
                  <div className="text-[10px] text-[#8B929E]">BUILD</div>
                  <div>Maven 3.9+</div>
                </div>
              </div>
            </section>

            {/* Step 2 */}
            <section className="border border-[#262A30] bg-[#141619] p-4 space-y-3">
              <div className="font-mono text-xs font-semibold text-[#E6E8EB]">
                STEP 2 // CLONE &amp; BUILD NATIVE C++23 ENGINE (libtinydb.dylib / libtinydb.so)
              </div>
              <CommandBlock
                title="SHELL — BUILD NATIVE ENGINE"
                command={`git clone https://github.com/dakshdts/TinyDB.git && cd TinyDB
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j`}
              />
            </section>

            {/* Step 3 */}
            <section className="border border-[#262A30] bg-[#141619] p-4 space-y-3">
              <div className="font-mono text-xs font-semibold text-[#E6E8EB]">
                STEP 3 // BUILD TINYDB-NET (JAVA FFM + VIRTUAL-THREAD SERVER + JDBC)
              </div>
              <CommandBlock
                title="SHELL — COMPILE JAVA MODULES"
                command={`mvn -f tinydb-net/pom.xml test-compile package -DskipTests`}
              />
            </section>

            {/* Step 4 */}
            <section className="border border-[#262A30] bg-[#141619] p-4 space-y-3">
              <div className="font-mono text-xs font-semibold text-[#E6E8EB]">
                STEP 4 // START TINYDBSERVER ON PORT 9090
              </div>
              <p className="text-xs text-[#8B929E]">
                On Linux, replace <code className="font-mono text-[#E6E8EB]">libtinydb.dylib</code>{' '}
                with <code className="font-mono text-[#E6E8EB]">libtinydb.so</code>.
              </p>
              <CommandBlock
                title="SHELL — LAUNCH TCP WIRE SERVER"
                command={`java --enable-native-access=ALL-UNNAMED -Dtinydb.library.path=./build/libtinydb.dylib -cp "tinydb-net/tinydb-server/target/classes:tinydb-net/tinydb-native/target/classes:tinydb-net/tinydb-protocol/target/classes" io.tinydb.server.ServerMain --db ./studio.db --port 9090`}
              />
            </section>
          </div>
        ) : (
          <div className="space-y-5">
            {/* Step 5 */}
            <section className="border border-[#262A30] bg-[#141619] p-4 space-y-3">
              <div className="font-mono text-xs font-semibold text-[#E6E8EB]">
                STEP 5 // CONNECT FROM A DEPLOYED NEXT.JS APP (TCP TUNNEL)
              </div>
              <p className="text-xs text-[#8B929E] leading-relaxed">
                Browsers cannot open raw TCP sockets directly. Instead,{' '}
                <code className="font-mono text-[#E6E8EB]">tinydb-studio</code> runs a pure
                TypeScript binary wire client inside Next.js API routes using{' '}
                <code className="font-mono text-[#E6E8EB]">node:net</code>. When deployed (e.g.
                Vercel), expose your local <code className="font-mono text-[#E6E8EB]">:9090</code>{' '}
                TinyDBServer over a TCP tunnel and paste the forwarded{' '}
                <code className="font-mono text-[#E6E8EB]">host:port</code> into the Target bar
                above.
              </p>

              <CommandBlock
                title="OPTION A — NGROK TCP TUNNEL"
                command={`ngrok tcp 9090
# Copy forwarding endpoint (e.g. 0.tcp.in.ngrok.io:12345) into TARGET HOST:PORT`}
              />

              <CommandBlock
                title="OPTION B — BORE TCP TUNNEL"
                command={`bore local 9090 --to bore.pub
# Copy bore.pub:<assigned_port> into TARGET HOST:PORT`}
              />
            </section>
          </div>
        )}
      </main>
    </div>
  );
}
