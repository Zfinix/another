import { useEffect, useState } from "react";
import { invoke } from "@tauri-apps/api/core";
import { openUrl } from "@tauri-apps/plugin-opener";
import { AppDialog, DialogTitle } from "@/components/ui/dialog";
import { InputOTP } from "@/components/ui/input-otp";
import { Icon } from "@/components/Icon";
import { cleanError } from "@/lib/errors";
import type { Console } from "@/lib/ps5";

const CODE_LENGTH = 8;
const FIRST_HALF = [0, 1, 2, 3];
const SECOND_HALF = [4, 5, 6, 7];

interface Ps5DialogProps {
  console: Console | null;
  signedIn: boolean;
  onClose: () => void;
  onSignedIn: () => void;
  onPaired: (console: Console) => void;
}

const BUSY = <span className="spinner" style={{ borderColor: "rgba(255,255,255,.3)", borderTopColor: "#fff" }} />;

/** Pairs a PS5: sign in once, then type the code it shows. */
export function Ps5Dialog({ console, signedIn, onClose, onSignedIn, onPaired }: Ps5DialogProps) {
  const [justSignedIn, setJustSignedIn] = useState(false);
  const [inBrowser, setInBrowser] = useState(false);
  const [link, setLink] = useState("");
  const [code, setCode] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const ready = signedIn || justSignedIn;

  useEffect(() => {
    setInBrowser(false);
    setLink("");
    setCode("");
    setBusy(false);
    setError(null);
  }, [console?.id]);

  const attempt = async (work: () => Promise<void>) => {
    if (busy) return;
    setBusy(true);
    setError(null);
    try {
      await work();
    } catch (e) {
      if (`${e}` !== "Cancelled") setError(cleanError(e));
    } finally {
      setBusy(false);
    }
  };

  const signIn = () => attempt(async () => {
    if (inBrowser) await invoke("ps5_finish_sign_in", { link });
    else await invoke("ps5_sign_in");
    setJustSignedIn(true);
    onSignedIn();
  });

  const useBrowser = () => attempt(async () => {
    await openUrl(await invoke<string>("ps5_sign_in_url"));
    setInBrowser(true);
  });

  const pair = (pin = code) => attempt(async () => {
    if (!console) return;
    try {
      await invoke("ps5_pair", { id: console.id, host: console.host, pin });
    } catch (e) {
      setCode("");
      throw e;
    }
    onPaired({ ...console, paired: true });
  });

  return (
    <AppDialog open={!!console} onOpenChange={(open) => !open && onClose()} className="dialog" label="Pair a PS5" top={120}>
      <header className="flex items-start gap-4">
        <span className="gi gi--md logo g-blue"><Icon name="gamesOn" /></span>
        <div className="flex-1 flex flex-col gap-1">
          <DialogTitle className="title">Pair {console?.name ?? "PS5"}</DialogTitle>
          <span className="meta">{ready ? "Type the code from your PS5" : "Sign in with the account you use on this PS5"}</span>
        </div>
      </header>

      {!ready && !inBrowser && (
        <span className="meta">You sign in on PlayStation's own page. Another only keeps your account ID. You do this once.</span>
      )}

      {!ready && inBrowser && (
        <div className="flex flex-col gap-2">
          <label className="label" htmlFor="ps5-link">Address of the last page</label>
          <div className="field">
            <input id="ps5-link" value={link} placeholder="https://remoteplay.dl.playstation.net/…" autoFocus spellCheck={false} onChange={(e) => setLink(e.target.value)} onKeyDown={(e) => e.key === "Enter" && link.trim() && signIn()} />
          </div>
          <span className="meta" style={{ padding: "0 12px" }}>Sign in in your browser. When the page says "redirect", copy its address and paste it here.</span>
        </div>
      )}

      {ready && (
        <>
          <div className="list">
            <div className="row"><span>Open Settings, then System</span><span className="value">1</span></div>
            <div className="row"><span>Open Remote Play and turn it on</span><span className="value">2</span></div>
            <div className="row"><span>Choose Link Device</span><span className="value">3</span></div>
          </div>
          <div className="flex flex-col gap-2">
            <label className="label" htmlFor="ps5-code">Code on the PS5</label>
            <InputOTP id="ps5-code" maxLength={CODE_LENGTH} value={code} onChange={setCode} onComplete={(value: string) => pair(value)} disabled={busy} autoFocus aria-label="Code on the PS5">
              <InputOTP.Group>{FIRST_HALF.map((i) => <InputOTP.Slot key={i} index={i} />)}</InputOTP.Group>
              <InputOTP.Separator />
              <InputOTP.Group>{SECOND_HALF.map((i) => <InputOTP.Slot key={i} index={i} />)}</InputOTP.Group>
            </InputOTP>
          </div>
        </>
      )}

      {error && <span className="meta" role="alert" style={{ color: "var(--rec)" }}>{error}</span>}

      <footer className="flex justify-end gap-2">
        {!ready && !inBrowser && <button type="button" className="button button--secondary" style={{ marginRight: "auto" }} disabled={busy} onClick={useBrowser}>Use my browser</button>}
        <button type="button" className="button button--secondary" onClick={onClose}>Cancel</button>
        {ready ? (
          <button type="button" className="button button--primary" disabled={busy || code.length !== CODE_LENGTH} onClick={() => pair()}>{busy ? BUSY : "Pair and play"}</button>
        ) : (
          <button type="button" className="button button--primary" disabled={busy || (inBrowser && !link.trim())} onClick={signIn}>{busy ? BUSY : inBrowser ? "Continue" : "Sign in"}</button>
        )}
      </footer>
    </AppDialog>
  );
}
