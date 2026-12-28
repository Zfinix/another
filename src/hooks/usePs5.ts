import { useCallback, useEffect, useRef, useState } from "react";
import { invoke } from "@tauri-apps/api/core";
import type { Console, Consoles } from "@/lib/ps5";

const POLL_MS = 5000;
/** An unpaired console that misses a few answers stays listed, so pairing is not interrupted. */
const KEEP_MS = 30000;

export function usePs5() {
  const [consoles, setConsoles] = useState<Console[]>([]);
  const [signedIn, setSignedIn] = useState(false);
  const [away, setAway] = useState(false);
  const [available, setAvailable] = useState(true);
  const seen = useRef(new Map<string, { console: Console; at: number }>());

  const load = useCallback(async () => {
    const found = await invoke<Consoles>("ps5_consoles");
    const now = Date.now();
    for (const console of found.consoles) seen.current.set(console.id, { console, at: now });
    for (const [id, entry] of seen.current) {
      if (now - entry.at > KEEP_MS || (entry.console.paired && entry.at !== now)) seen.current.delete(id);
    }
    const next = [...seen.current.values()].map((entry) => entry.console);
    setConsoles((prev) => (JSON.stringify(prev) === JSON.stringify(next) ? prev : next));
    setSignedIn(found.signed_in);
    setAway(found.away);
    setAvailable(found.available);
    return found.available;
  }, []);

  useEffect(() => {
    let live = true;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const poll = async () => {
      const available = await load().catch(() => true);
      if (live && available) timer = setTimeout(poll, POLL_MS);
    };
    poll();
    return () => {
      live = false;
      clearTimeout(timer);
    };
  }, [load]);

  const refresh = useCallback(() => { load().catch(() => { }); }, [load]);
  return { consoles, signedIn, away, available, refresh };
}
