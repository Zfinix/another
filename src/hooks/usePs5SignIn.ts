import { useCallback, useEffect, useRef, useState } from "react";
import { invoke } from "@tauri-apps/api/core";
import { openUrl } from "@tauri-apps/plugin-opener";
import { cleanError } from "@/lib/errors";

/** Signing in to PlayStation, in Another's window or in the browser. Starts over when `subject` changes. */
export function usePs5SignIn(subject: string | undefined, onSignedIn: () => void) {
  const [inBrowser, setInBrowser] = useState(false);
  const [link, setLink] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const working = useRef(false);
  const current = useRef(subject);
  const done = useRef(onSignedIn);
  useEffect(() => { done.current = onSignedIn; });

  useEffect(() => {
    current.current = subject;
    working.current = false;
    setInBrowser(false);
    setLink("");
    setBusy(false);
    setError(null);
  }, [subject]);

  const attempt = useCallback(async (work: () => Promise<void>) => {
    if (working.current) return;
    const started = current.current;
    working.current = true;
    setBusy(true);
    setError(null);
    try {
      await work();
    } catch (e) {
      if (current.current === started && `${e}` !== "Cancelled") setError(cleanError(e));
    } finally {
      if (current.current === started) {
        working.current = false;
        setBusy(false);
      }
    }
  }, []);

  const signIn = () => attempt(async () => {
    if (inBrowser) await invoke("ps5_finish_sign_in", { link });
    else await invoke("ps5_sign_in");
    setInBrowser(false);
    done.current();
  });

  const useBrowser = () => attempt(async () => {
    await openUrl(await invoke<string>("ps5_sign_in_url"));
    setInBrowser(true);
  });

  useEffect(() => {
    if (!inBrowser) return;
    const onFocus = () => attempt(async () => {
      if (!(await invoke<boolean>("ps5_take_sign_in"))) return;
      setInBrowser(false);
      done.current();
    });
    window.addEventListener("focus", onFocus);
    return () => window.removeEventListener("focus", onFocus);
  }, [inBrowser, attempt]);

  return { inBrowser, link, setLink, busy, error, attempt, signIn, useBrowser };
}
