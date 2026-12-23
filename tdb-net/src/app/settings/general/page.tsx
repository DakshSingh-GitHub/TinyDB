"use client";

import React, { useEffect, useState } from "react";
import Link from "next/link";
import { useRouter } from "next/navigation";
import {
  Database,
  ExternalLink,
  Moon,
  RotateCcw,
  Sliders,
  Sun,
} from "lucide-react";
import { SettingsShell } from "@/components/SettingsShell";
import { useTheme } from "@/components/ThemeProvider";
import {
  buildApiHeaders,
  buildDbWorkbenchRoute,
  formatBytes,
  type ClientSessionState,
} from "@/lib/client-api";
import {
  DEFAULT_USER_SETTINGS,
  loadUserSettings,
  resetUserSettings,
  updateUserSettings,
  type UserSettings,
} from "@/lib/user-settings";
import type { DbFileEntry } from "@/lib/types";

function ToggleRow({
  label,
  description,
  checked,
  onChange,
}: {
  label: string;
  description: string;
  checked: boolean;
  onChange: (next: boolean) => void;
}) {
  return (
    <div
      className="flex items-center justify-between gap-4 py-3 first:pt-0 last:pb-0"
      style={{ borderColor: "var(--border)" }}
    >
      <div className="min-w-0">
        <div className="text-[12.5px] font-medium">{label}</div>
        <div className="mt-0.5 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
          {description}
        </div>
      </div>
      <button
        type="button"
        role="switch"
        aria-checked={checked}
        onClick={() => onChange(!checked)}
        className="relative inline-flex h-[22px] w-[40px] shrink-0 cursor-pointer items-center rounded-full transition-colors"
        style={{
          backgroundColor: checked ? "var(--accent)" : "var(--bg-subtle)",
          border: "1px solid var(--border)",
        }}
      >
        <span
          className="inline-block h-[16px] w-[16px] rounded-full bg-white shadow-sm transition-transform"
          style={{
            transform: checked ? "translateX(20px)" : "translateX(2px)",
          }}
        />
      </button>
    </div>
  );
}

function GeneralSettingsContent({
  session,
  onSessionChange,
}: {
  session: ClientSessionState;
  onSessionChange: (next: ClientSessionState) => void;
}) {
  const router = useRouter();
  const { theme, setTheme } = useTheme();
  const [settings, setSettings] = useState<UserSettings>(DEFAULT_USER_SETTINGS);
  const [databases, setDatabases] = useState<DbFileEntry[]>([]);
  const [loadingDbs, setLoadingDbs] = useState(true);
  const [savedNote, setSavedNote] = useState<string | null>(null);

  useEffect(() => {
    setSettings(loadUserSettings());
  }, []);

  useEffect(() => {
    let cancelled = false;
    const fetchDbs = async () => {
      setLoadingDbs(true);
      try {
        const res = await fetch("/api/folder/list", {
          method: "POST",
          headers: buildApiHeaders(session),
          body: JSON.stringify({ folderPath: "" }),
          cache: "no-store",
        });
        const data = (await res.json()) as { ok?: boolean; files?: DbFileEntry[] };
        if (!cancelled && data.ok && Array.isArray(data.files)) {
          setDatabases(data.files);
        }
      } catch {
        // Ignore transient listing errors.
      } finally {
        if (!cancelled) setLoadingDbs(false);
      }
    };
    void fetchDbs();
    return () => {
      cancelled = true;
    };
  }, [session]);

  const applyPatch = (patch: Partial<UserSettings>) => {
    const next = updateUserSettings(patch);
    setSettings(next);
    setSavedNote("Settings saved.");
    window.setTimeout(() => setSavedNote(null), 1500);
  };

  const handleReset = () => {
    const defaults = resetUserSettings();
    setSettings(defaults);
    setSavedNote("Restored default settings.");
    window.setTimeout(() => setSavedNote(null), 1800);
  };

  const handleQuickOpen = async (file: DbFileEntry) => {
    try {
      const res = await fetch("/api/db/open", {
        method: "POST",
        headers: buildApiHeaders(session),
        body: JSON.stringify({ dbPath: file.fullPath, createIfMissing: false }),
      });
      const data = (await res.json()) as {
        ok?: boolean;
        activePath?: string;
        isTemporary?: boolean;
      };
      if (data.ok && data.activePath) {
        const next: ClientSessionState = {
          ...session,
          activeDb: data.activePath,
          isTemporary: Boolean(data.isTemporary),
        };
        onSessionChange(next);
        router.push(buildDbWorkbenchRoute(next, data.activePath));
      }
    } catch {
      // Ignore errors.
    }
  };

  return (
    <div className="space-y-4">
      {savedNote && (
        <div
          className="rounded-[6px] px-3 py-2 text-[12px]"
          style={{
            backgroundColor: "var(--status-ok-bg)",
            border: "1px solid var(--status-ok-border)",
            color: "var(--status-ok-text)",
          }}
        >
          {savedNote}
        </div>
      )}

      {/* Appearance */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          Appearance
        </div>
        <div className="flex flex-wrap items-center justify-between gap-3 p-4">
          <div>
            <div className="text-[12.5px] font-medium">Interface Theme</div>
            <div className="mt-0.5 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
              Switch between Light and Dark mode across the workbench and settings.
            </div>
          </div>
          <div className="flex gap-2">
            <button
              type="button"
              onClick={() => setTheme("light")}
              className={`tdb-btn h-[30px] px-3 ${theme === "light" ? "tdb-btn-primary" : ""}`}
            >
              <Sun className="h-3.5 w-3.5" />
              Light
            </button>
            <button
              type="button"
              onClick={() => setTheme("dark")}
              className={`tdb-btn h-[30px] px-3 ${theme === "dark" ? "tdb-btn-primary" : ""}`}
            >
              <Moon className="h-3.5 w-3.5" />
              Dark
            </button>
          </div>
        </div>
      </div>

      {/* SQL Editor Settings */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <span className="inline-flex items-center gap-2">
            <Sliders className="h-4 w-4" style={{ color: "var(--accent)" }} />
            SQL Editor &amp; Execution
          </span>
          <button
            type="button"
            onClick={handleReset}
            className="tdb-btn h-[24px] px-2 text-[11px]"
          >
            <RotateCcw className="h-3 w-3" />
            Reset Defaults
          </button>
        </div>
        <div className="divide-y p-4" style={{ borderColor: "var(--border)" }}>
          <ToggleRow
            label="SQL Autocomplete"
            description="Show schema-aware table, column, index, and keyword suggestions while typing (and via Ctrl+Space)."
            checked={settings.autocompleteEnabled}
            onChange={(v) => applyPatch({ autocompleteEnabled: v })}
          />

          <ToggleRow
            label="Show Line Numbers"
            description="Display the line number gutter on the left side of the SQL editor."
            checked={settings.showLineNumbers}
            onChange={(v) => applyPatch({ showLineNumbers: v })}
          />

          <div className="flex flex-wrap items-center justify-between gap-4 py-3">
            <div>
              <div className="text-[12.5px] font-medium">Editor Font Size</div>
              <div className="mt-0.5 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                Adjust the monospace font size in the SQL query editor.
              </div>
            </div>
            <select
              value={settings.editorFontSize}
              onChange={(e) =>
                applyPatch({
                  editorFontSize: Number(e.target.value) as UserSettings["editorFontSize"],
                })
              }
              className="tdb-input w-[110px] font-mono"
            >
              <option value={12}>12 px</option>
              <option value={12.5}>12.5 px (Default)</option>
              <option value={13.5}>13.5 px</option>
              <option value={15}>15 px</option>
            </select>
          </div>

          <div className="flex flex-wrap items-center justify-between gap-4 py-3">
            <div>
              <div className="text-[12.5px] font-medium">Tab Indentation Size</div>
              <div className="mt-0.5 text-[11.5px]" style={{ color: "var(--text-secondary)" }}>
                Number of spaces inserted when pressing Tab in the SQL editor.
              </div>
            </div>
            <select
              value={settings.tabSize}
              onChange={(e) =>
                applyPatch({ tabSize: Number(e.target.value) as 2 | 4 })
              }
              className="tdb-input w-[110px] font-mono"
            >
              <option value={2}>2 spaces</option>
              <option value={4}>4 spaces</option>
            </select>
          </div>

          <ToggleRow
            label="Stop Batch Execution on First Error"
            description="Halt multi-statement SQL scripts immediately when a statement fails."
            checked={settings.stopOnError}
            onChange={(v) => applyPatch({ stopOnError: v })}
          />

          <ToggleRow
            label="Confirm Destructive SQL Statements"
            description="Ask for confirmation before running DROP TABLE or DELETE without a WHERE clause."
            checked={settings.confirmDestructiveSql}
            onChange={(v) => applyPatch({ confirmDestructiveSql: v })}
          />

          <ToggleRow
            label="Show Query Execution Timing"
            description="Display millisecond latency badges in the workbench status bar and results."
            checked={settings.showQueryTiming}
            onChange={(v) => applyPatch({ showQueryTiming: v })}
          />
        </div>
      </div>

      {/* Available Databases Overview */}
      <div className="tdb-panel overflow-hidden">
        <div
          className="flex items-center justify-between px-4 py-2.5 text-[12px] font-semibold"
          style={{
            backgroundColor: "var(--bg-subtle)",
            borderBottom: "1px solid var(--border)",
          }}
        >
          <span className="inline-flex items-center gap-2">
            <Database className="h-4 w-4" style={{ color: "var(--accent)" }} />
            Available Databases ({databases.length})
          </span>
          <Link
            href="/settings/databases"
            className="text-[11.5px] font-medium no-underline hover:underline"
            style={{ color: "var(--accent)" }}
          >
            Manage all →
          </Link>
        </div>
        <div className="p-4">
          {loadingDbs ? (
            <div className="text-[12px]" style={{ color: "var(--text-muted)" }}>
              Loading available databases...
            </div>
          ) : databases.length === 0 ? (
            <div className="text-[12px]" style={{ color: "var(--text-muted)" }}>
              No databases found in your workspace yet.{" "}
              <Link href="/settings/databases" className="underline" style={{ color: "var(--accent)" }}>
                Create or upload one
              </Link>
              .
            </div>
          ) : (
            <div className="divide-y" style={{ borderColor: "var(--border)" }}>
              {databases.map((db) => (
                <div
                  key={db.fullPath}
                  className="flex items-center justify-between gap-2 py-2 first:pt-0 last:pb-0"
                >
                  <div className="flex min-w-0 items-center gap-2 font-mono text-[12px]">
                    <Database className="h-3.5 w-3.5 shrink-0" style={{ color: "var(--accent)" }} />
                    <span className="truncate font-medium">{db.name}</span>
                    <span className="text-[11px]" style={{ color: "var(--text-muted)" }}>
                      ({formatBytes(db.sizeBytes)})
                    </span>
                  </div>
                  <button
                    type="button"
                    onClick={() => void handleQuickOpen(db)}
                    className="tdb-btn h-[24px] px-2 text-[11px]"
                  >
                    <ExternalLink className="h-3 w-3" />
                    Open
                  </button>
                </div>
              ))}
            </div>
          )}
        </div>
      </div>
    </div>
  );
}

export default function GeneralSettingsPage() {
  return (
    <SettingsShell
      title="General Settings"
      description="Customize theme, SQL editor behavior, query execution safety, and view all available databases."
    >
      {({ session, onSessionChange }) => (
        <GeneralSettingsContent session={session} onSessionChange={onSessionChange} />
      )}
    </SettingsShell>
  );
}
