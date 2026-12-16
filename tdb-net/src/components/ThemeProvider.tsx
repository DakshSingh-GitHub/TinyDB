"use client";

import React, { createContext, useCallback, useContext, useEffect, useState } from "react";

export type ThemeMode = "light" | "dark";

const STORAGE_KEY = "tdb-net-theme";

interface ThemeContextValue {
  theme: ThemeMode;
  setTheme: (next: ThemeMode) => void;
  toggleTheme: () => void;
}

const ThemeContext = createContext<ThemeContextValue>({
  theme: "light",
  setTheme: () => {},
  toggleTheme: () => {},
});

export function ThemeProvider({ children }: { children: React.ReactNode }) {
  const [theme, setThemeState] = useState<ThemeMode>("light");

  useEffect(() => {
    try {
      const stored = window.localStorage.getItem(STORAGE_KEY);
      const initial: ThemeMode = stored === "dark" ? "dark" : "light";
      setThemeState(initial);
      document.documentElement.dataset.theme = initial;
      document.documentElement.style.colorScheme = initial;
    } catch {
      // Ignore storage access errors.
    }
  }, []);

  const setTheme = useCallback((next: ThemeMode) => {
    setThemeState(next);
    try {
      window.localStorage.setItem(STORAGE_KEY, next);
    } catch {
      // Ignore storage errors.
    }
    document.documentElement.dataset.theme = next;
    document.documentElement.style.colorScheme = next;
  }, []);

  const toggleTheme = useCallback(() => {
    setTheme(theme === "light" ? "dark" : "light");
  }, [theme, setTheme]);

  return (
    <ThemeContext.Provider value={{ theme, setTheme, toggleTheme }}>
      {children}
    </ThemeContext.Provider>
  );
}

export function useTheme() {
  return useContext(ThemeContext);
}

export function ThemeToggleButton({ className = "" }: { className?: string }) {
  const { theme, setTheme } = useTheme();

  return (
    <div
      role="group"
      aria-label="Color theme"
      className={`inline-flex h-[24px] items-center rounded-[6px] p-0.5 select-none ${className}`}
      style={{
        backgroundColor: "var(--bg-subtle)",
        border: "1px solid var(--border)",
      }}
    >
      <button
        type="button"
        onClick={() => setTheme("light")}
        aria-pressed={theme === "light"}
        className="h-full rounded-[4px] px-2 text-[11px] font-medium transition-colors"
        style={{
          backgroundColor: theme === "light" ? "var(--bg-surface)" : "transparent",
          color: theme === "light" ? "var(--text-primary)" : "var(--text-muted)",
          border: theme === "light" ? "1px solid var(--border)" : "1px solid transparent",
        }}
      >
        Light
      </button>
      <button
        type="button"
        onClick={() => setTheme("dark")}
        aria-pressed={theme === "dark"}
        className="h-full rounded-[4px] px-2 text-[11px] font-medium transition-colors"
        style={{
          backgroundColor: theme === "dark" ? "var(--bg-surface)" : "transparent",
          color: theme === "dark" ? "var(--text-primary)" : "var(--text-muted)",
          border: theme === "dark" ? "1px solid var(--border)" : "1px solid transparent",
        }}
      >
        Dark
      </button>
    </div>
  );
}
