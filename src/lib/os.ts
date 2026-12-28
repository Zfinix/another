import { downloadDir, homeDir } from "@tauri-apps/api/path";

export const isMac = navigator.userAgent.includes("Mac");
export const isWindows = navigator.userAgent.includes("Windows");

export const computer = isMac ? "Mac" : "computer";
export const fileManager = isMac ? "Finder" : isWindows ? "Explorer" : "Files";

/** A shortcut the way this system writes it. */
export function shortcut(key: string, shift = false) {
  if (isMac) return `${shift ? "⇧" : ""}⌘${key}`;
  return `Ctrl+${shift ? "Shift+" : ""}${key}`;
}

/** Where recordings and screenshots go: the folder chosen in Settings, or Downloads when there is one. */
export async function saveFolder() {
  const chosen = localStorage.getItem("save_path");
  return chosen || (await downloadDir().catch(homeDir)).replace(/[\\/]$/, "");
}
