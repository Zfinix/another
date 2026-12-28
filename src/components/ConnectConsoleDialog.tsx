import { useEffect, useRef, useState } from "react";
import { invoke } from "@tauri-apps/api/core";
import { AppDialog, DialogTitle } from "@/components/ui/dialog";
import { DeviceTile } from "@/components/DeviceTile";
import { Icon } from "@/components/Icon";
import { cleanError } from "@/lib/errors";
import { computer } from "@/lib/os";
import { STATE_LABEL, type Console } from "@/lib/ps5";

interface ConnectConsoleDialogProps {
  open: boolean;
  consoles: Console[];
  /** Whether paired consoles can be reached over the internet. */
  away: boolean;
  onClose: () => void;
  onSelect: (console: Console) => void;
}

/** Lists the consoles on this network. Picking one pairs it, or plays it when it is paired. */
export function ConnectConsoleDialog({ open, consoles, away, onClose, onSelect }: ConnectConsoleDialogProps) {
  const [address, setAddress] = useState("");
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const search = useRef(0);
  const searching = !consoles.some((c) => c.state !== "offline");

  useEffect(() => {
    search.current += 1;
    setBusy(false);
    setError(null);
  }, [open]);

  const find = async () => {
    if (busy || !address.trim()) return;
    const current = ++search.current;
    setBusy(true);
    setError(null);
    try {
      const console = await invoke<Console>("ps5_find", { host: address });
      if (current === search.current) onSelect(console);
    } catch (e) {
      if (current === search.current) setError(cleanError(e));
    } finally {
      if (current === search.current) setBusy(false);
    }
  };

  return (
    <AppDialog open={open} onOpenChange={(next) => !next && onClose()} className="dialog" label="Connect a console" top={120}>
      <header className="flex items-start gap-4">
        <DeviceTile maker="playstation" size="md" />
        <div className="flex-1 flex flex-col gap-1">
          <DialogTitle className="title">Connect a console</DialogTitle>
          <span className="meta">Choose your PS5</span>
        </div>
      </header>

      <div className="flex flex-col gap-2">
        <div className="label">On this network</div>
        <div className="list">
          {consoles.map((c) => {
            const offline = c.state === "offline";
            const reachable = !offline || (away && c.paired);
            return (
              <button key={c.id} type="button" className="row" disabled={!reachable} onClick={() => onSelect(c)}>
                <span className="inline-flex items-center gap-3" style={{ color: reachable ? undefined : "var(--muted)" }}>
                  <DeviceTile maker="playstation" off={!reachable} />
                  {c.name}
                </span>
                <span className="value">{offline && reachable ? "Away" : STATE_LABEL[c.state]}{reachable && <Icon name="chevron" />}</span>
              </button>
            );
          })}
          {searching && <div className="row"><span className="inline-flex items-center gap-3"><span className="spinner" />Looking for consoles</span></div>}
        </div>
        {searching && (
          <span className="meta" style={{ padding: "0 12px" }}>Turn on the PS5 and put it on the same network as this {computer}</span>
        )}
      </div>

      <div className="flex flex-col gap-2">
        <label className="label" htmlFor="console-address">IP address</label>
        <div className="field" style={{ paddingRight: 4 }}>
          <input id="console-address" value={address} placeholder="192.168.1.24" spellCheck={false} style={{ fontVariantNumeric: "tabular-nums" }} onChange={(e) => { setAddress(e.target.value); setError(null); }} onKeyDown={(e) => e.key === "Enter" && find()} />
          <button type="button" className="button button--primary" style={{ height: 28, minWidth: 76, padding: "0 12px", fontSize: 12 }} disabled={busy || !address.trim()} onClick={find}>
            {busy ? <span className="spinner" style={{ borderColor: "rgba(255,255,255,.3)", borderTopColor: "#fff" }} /> : "Connect"}
          </button>
        </div>
        <span className="meta" role={error ? "alert" : undefined} style={{ padding: "0 12px", color: error ? "var(--rec)" : undefined }}>
          {error ?? "On the PS5: Settings, Network, View Connection Status"}
        </span>
      </div>

      <footer className="flex justify-end gap-2">
        <button type="button" className="button button--secondary" onClick={onClose}>Cancel</button>
      </footer>
    </AppDialog>
  );
}
