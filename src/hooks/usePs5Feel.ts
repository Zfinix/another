import { useCallback, useEffect, useState } from "react";
import { onStored, parseJson, readStoredJson, store } from "@/lib/sync";
import { DEFAULT_FEEL, type Feel } from "@/lib/ps5";

const STORAGE_KEY = "ps5_feel";

/** How the controller shakes and pushes back, shared by every window. */
export function usePs5Feel() {
  const [feel, setFeel] = useState<Feel>(() => readStoredJson(STORAGE_KEY, DEFAULT_FEEL));

  useEffect(() => onStored(STORAGE_KEY, (value) => setFeel(parseJson(value, DEFAULT_FEEL))), []);

  const saveFeel = useCallback((next: Feel) => {
    setFeel(next);
    store(STORAGE_KEY, JSON.stringify(next));
  }, []);

  return { feel, saveFeel };
}
