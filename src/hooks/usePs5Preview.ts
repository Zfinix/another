import { useEffect, useState } from "react";
import { invoke } from "@tauri-apps/api/core";
import { listen } from "@tauri-apps/api/event";

/** The last picture saved from a PS5, which changes while it is being played. */
export function usePs5Preview(id: string): string | null {
  const [found, setFound] = useState<{ id: string; image: string | null } | null>(null);

  useEffect(() => {
    let live = true;
    const load = () => {
      invoke<string | null>("ps5_preview", { id }).then((image) => { if (live) setFound({ id, image }); }).catch(() => { });
    };
    load();
    const unlisten = listen<string>("ps5-preview", ({ payload }) => { if (payload === id) load(); });
    return () => {
      live = false;
      unlisten.then((stop) => stop()).catch(() => { });
    };
  }, [id]);

  return found?.id === id ? found.image : null;
}
