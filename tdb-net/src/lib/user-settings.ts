export interface UserSettings {
  autocompleteEnabled: boolean;
  editorFontSize: 12 | 12.5 | 13.5 | 15;
  tabSize: 2 | 4;
  showLineNumbers: boolean;
  stopOnError: boolean;
  confirmDestructiveSql: boolean;
  showQueryTiming: boolean;
}

export const DEFAULT_USER_SETTINGS: UserSettings = {
  autocompleteEnabled: true,
  editorFontSize: 12.5,
  tabSize: 2,
  showLineNumbers: true,
  stopOnError: true,
  confirmDestructiveSql: false,
  showQueryTiming: true,
};

const SETTINGS_STORAGE_KEY = "tdb-net-user-settings";
export const SETTINGS_CHANGED_EVENT = "tdb-net-settings-changed";

export function loadUserSettings(): UserSettings {
  if (typeof window === "undefined") return { ...DEFAULT_USER_SETTINGS };
  try {
    const raw = window.localStorage.getItem(SETTINGS_STORAGE_KEY);
    if (!raw) return { ...DEFAULT_USER_SETTINGS };
    const parsed = JSON.parse(raw) as Partial<UserSettings>;
    return {
      autocompleteEnabled:
        typeof parsed.autocompleteEnabled === "boolean"
          ? parsed.autocompleteEnabled
          : DEFAULT_USER_SETTINGS.autocompleteEnabled,
      editorFontSize:
        parsed.editorFontSize === 12 ||
        parsed.editorFontSize === 12.5 ||
        parsed.editorFontSize === 13.5 ||
        parsed.editorFontSize === 15
          ? parsed.editorFontSize
          : DEFAULT_USER_SETTINGS.editorFontSize,
      tabSize:
        parsed.tabSize === 2 || parsed.tabSize === 4
          ? parsed.tabSize
          : DEFAULT_USER_SETTINGS.tabSize,
      showLineNumbers:
        typeof parsed.showLineNumbers === "boolean"
          ? parsed.showLineNumbers
          : DEFAULT_USER_SETTINGS.showLineNumbers,
      stopOnError:
        typeof parsed.stopOnError === "boolean"
          ? parsed.stopOnError
          : DEFAULT_USER_SETTINGS.stopOnError,
      confirmDestructiveSql:
        typeof parsed.confirmDestructiveSql === "boolean"
          ? parsed.confirmDestructiveSql
          : DEFAULT_USER_SETTINGS.confirmDestructiveSql,
      showQueryTiming:
        typeof parsed.showQueryTiming === "boolean"
          ? parsed.showQueryTiming
          : DEFAULT_USER_SETTINGS.showQueryTiming,
    };
  } catch {
    return { ...DEFAULT_USER_SETTINGS };
  }
}

export function saveUserSettings(next: UserSettings): void {
  if (typeof window === "undefined") return;
  try {
    window.localStorage.setItem(SETTINGS_STORAGE_KEY, JSON.stringify(next));
    window.dispatchEvent(new Event(SETTINGS_CHANGED_EVENT));
  } catch {
    // Ignore storage errors.
  }
}

export function updateUserSettings(patch: Partial<UserSettings>): UserSettings {
  const merged: UserSettings = { ...loadUserSettings(), ...patch };
  saveUserSettings(merged);
  return merged;
}

export function resetUserSettings(): UserSettings {
  const defaults = { ...DEFAULT_USER_SETTINGS };
  saveUserSettings(defaults);
  return defaults;
}
