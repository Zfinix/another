import { useCallback, useEffect, useState } from "react";
import { onStored, parseJson, readStoredJson, store } from "@/lib/sync";
import { DEFAULT_KEYS, type KeyMap } from "@/lib/ps5Buttons";

const STORAGE_KEY = "ps5_keys";

/** The keyboard keys for the controller's buttons, shared by every window. */
export function usePs5Keys() {
  const [keys, setKeys] = useState<KeyMap>(() => readStoredJson(STORAGE_KEY, DEFAULT_KEYS));

  useEffect(() => onStored(STORAGE_KEY, (value) => setKeys(parseJson(value, DEFAULT_KEYS))), []);

  const saveKeys = useCallback((next: KeyMap) => {
    setKeys(next);
    store(STORAGE_KEY, JSON.stringify(next));
  }, []);

  return { keys, saveKeys };
}
