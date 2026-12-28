import type { ShowToast } from "../types";
import { useState, useCallback, useRef } from "react";
import { check, type Update } from "@tauri-apps/plugin-updater";

export function useUpdater(showToast: ShowToast) {
  const [checking, setChecking] = useState(false);
  const [updating, setUpdating] = useState(false);

  const running = useRef(false);

  const checkForUpdates = useCallback(
    async (silent = false) => {
      // Installing over a development build would replace the whole build folder.
      if (import.meta.env.DEV || running.current) return;
      running.current = true;
      setChecking(true);
      try {
        let update: Update | null = null;
        try {
          update = await check();
        } catch {
          if (!silent) showToast("No updates available right now", "info");
          return;
        }
        if (update) {
          showToast(`Downloading Another ${update.version}`, "info");
          setUpdating(true);
          await update.downloadAndInstall((event) => {
            if (event.event === "Finished") {
              showToast("Update installed", "success", { detail: "Restart Another to use it" });
            }
          });
        } else if (!silent) {
          showToast("You're on the latest version", "info");
        }
      } catch (e) {
        if (!silent) showToast("Could not check for updates", "error", { detail: `${e}` });
      } finally {
        running.current = false;
        setChecking(false);
        setUpdating(false);
      }
    },
    [showToast],
  );

  return { checking, updating, checkForUpdates };
}
