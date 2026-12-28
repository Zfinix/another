import { useEffect, useRef, useState } from "react";
import { invoke } from "@tauri-apps/api/core";
import { openUrl } from "@tauri-apps/plugin-opener";
import { AppDialog, DialogTitle } from "@/components/ui/dialog";
import { CellSelect } from "@/components/ui/select";
import { Switch } from "@/components/ui/switch";
import { Icon } from "@/components/Icon";
import { cleanError } from "@/lib/errors";
import { LIVE_QUALITIES, SITES, type LiveOptions, type LiveSite } from "@/lib/live";
import facebook from "@/assets/facebook.svg";
import kick from "@/assets/kick.svg";
import tiktok from "@/assets/tiktok.svg";
import twitch from "@/assets/twitch.svg";
import youtube from "@/assets/youtube.svg";

const LOGOS: Partial<Record<LiveSite, string>> = { youtube, twitch, kick, facebook, tiktok };

export function SiteLogo({ site }: { site: LiveSite }) {
  if (!LOGOS[site]) return <span className="shrink-0 flex items-center justify-center" style={{ width: 28, height: 26 }}><Icon name="globe" /></span>;
  return <img src={LOGOS[site]} alt="" className="shrink-0" style={{ width: 28, height: 26, objectFit: "contain" }} />;
}

interface GoLiveDialogProps {
  open: boolean;
  options: LiveOptions;
  connecting: boolean;
  badKey: boolean;
  problem: { title: string; detail: string } | null;
  onChange: (options: LiveOptions) => void;
  onStart: (key: string | null) => void;
  onClose: () => void;
}

/** Asks where to stream to, for the key the first time, and what goes into the stream. */
export function GoLiveDialog({ open, options, connecting, badKey, problem, onChange, onStart, onClose }: GoLiveDialogProps) {
  const { site } = options;
  const [saved, setSaved] = useState<Partial<Record<LiveSite, boolean>>>({});
  const [changing, setChanging] = useState(false);
  const [key, setKey] = useState("");
  const [blocked, setBlocked] = useState(false);
  const [opened, setOpened] = useState(false);
  const [signingIn, setSigningIn] = useState(false);
  const [failure, setFailure] = useState("");

  useEffect(() => {
    if (!open) return;
    setKey("");
    setBlocked(false);
    setOpened(false);
    setFailure("");
    setChanging(badKey);
    let current = true;
    invoke<Record<LiveSite, boolean>>("ps5_live_saved").then((found) => { if (current) setSaved({ ...found, [site]: found[site] && !SITES[site].fresh }); }).catch(() => { });
    return () => {
      current = false;
      invoke("ps5_live_cancel_sign_in").catch(() => { });
    };
  }, [open, site, badKey]);

  useEffect(() => {
    if (!open || !opened) return;
    const take = async () => {
      const copied = await invoke<{ key: boolean; server: string | null }>("ps5_live_copied", { site });
      if (copied.server) onServer.current(copied.server);
      if (!copied.key) return;
      setSaved((found) => ({ ...found, [site]: true }));
      setChanging(false);
    };
    const onFocus = () => { take().catch(() => { }); };
    window.addEventListener("focus", onFocus);
    return () => window.removeEventListener("focus", onFocus);
  }, [open, opened, site]);

  const { name, server: wantsServer, key: keyPage, hint, steps, signIn: clientId } = SITES[site];
  const server = options.servers?.[site] ?? "";
  const setServer = (value: string) => onChange({ ...options, servers: { ...options.servers, [site]: value } });
  const onServer = useRef(setServer);
  useEffect(() => { onServer.current = setServer; });

  const hasKey = !!saved[site] && !changing;
  const ready = (hasKey || !!key.trim()) && (!wantsServer || !!server.trim());
  const openSite = () => {
    if (keyPage) openUrl(keyPage).then(() => { setOpened(true); setBlocked(false); }).catch(() => setBlocked(true));
  };

  const signIn = async () => {
    setFailure("");
    setSigningIn(true);
    try {
      if (!await invoke<boolean>("ps5_live_sign_in", { clientId })) return;
      setSaved((found) => ({ ...found, [site]: true }));
      setChanging(false);
    } catch (e) {
      setFailure(cleanError(e));
    } finally {
      setSigningIn(false);
    }
  };

  return (
    <AppDialog open={open} onOpenChange={(next) => !next && onClose()} label="Go live" className="dialog scroll" style={{ background: "var(--surface)" }}>
      <form className="flex flex-col gap-5" onSubmit={(e) => { e.preventDefault(); if (ready && !connecting) onStart(hasKey ? null : key); }}>
        <DialogTitle className="title">Go live</DialogTitle>
        <div className="grid grid-cols-3 gap-2">
          {(Object.keys(SITES) as LiveSite[]).map((id) => (
            <button key={id} type="button" className="row" aria-pressed={id === site} disabled={connecting} style={{ minHeight: 56, justifyContent: "flex-start", ...(id === site && { background: "color-mix(in srgb, var(--accent) 14%, var(--field))", boxShadow: "inset 0 0 0 2px var(--accent)" }) }} onClick={() => onChange({ ...options, site: id })}>
              <SiteLogo site={id} />{SITES[id].name}
            </button>
          ))}
        </div>
        <div className="list">
          {wantsServer && (
            <div className="field">
              <input aria-label="Server address" placeholder="Server address, like rtmp://…" autoComplete="off" spellCheck={false} value={server} onChange={(e) => setServer(e.target.value)} />
            </div>
          )}
          {clientId && !hasKey && (
            <button type="button" className="row" disabled={signingIn} onClick={signIn}><span>{signingIn ? `Approve it on the ${name} page` : `Sign in with ${name}`}</span><span className="value">{signingIn ? <span className="spinner" /> : <Icon name="chevron" size="sm" />}</span></button>
          )}
          {hasKey ? (
            <div className="row">
              <span>Stream key</span>
              <span className="value">Saved<button type="button" className="button button--secondary" style={{ height: 28, padding: "0 12px", marginRight: -8 }} onClick={() => setChanging(true)}>Change</button></span>
            </div>
          ) : (
            <div className="field">
              <input type="password" autoFocus aria-label="Stream key" placeholder="Paste your stream key" autoComplete="off" spellCheck={false} value={key} onChange={(e) => setKey(e.target.value)} />
              {keyPage && <button type="button" className="button button--secondary" style={{ height: 28, padding: "0 12px", marginRight: -4, color: "var(--accent)" }} onClick={openSite}>Open {name}</button>}
            </div>
          )}
          <CellSelect label="Quality" value={options.quality} options={LIVE_QUALITIES} disabled={connecting} onChange={(quality) => onChange({ ...options, quality })} />
          <div className="row"><span>My microphone</span><Switch label="My microphone" checked={options.mic} disabled={connecting} onCheckedChange={(mic) => onChange({ ...options, mic })} /></div>
          <div className="row"><span>Save a recording too</span><Switch label="Save a recording too" checked={options.record} disabled={connecting} onCheckedChange={(record) => onChange({ ...options, record })} /></div>
        </div>
        {problem
          ? <span className="meta" role="alert" style={{ color: "var(--rec)" }}>{problem.title}. {problem.detail}.</span>
          : <span className="meta">{hasKey ? hint : clientId ? "Sign in and Another gets your key by itself, or paste it yourself." : keyPage ? `Click Open ${name}. ${steps} Another fills in the key when you come back.` : steps}</span>}
        {failure && !hasKey && <span className="meta" role="alert" style={{ color: "var(--rec)" }}>{failure}</span>}
        {blocked && !hasKey && <span className="meta" role="alert" style={{ color: "var(--rec)", userSelect: "text" }}>Could not open your browser. Go to {keyPage}</span>}
        <footer className="flex justify-end gap-2">
          <button type="button" className="button button--secondary" onClick={onClose}>Cancel</button>
          <button type="submit" className="button button--primary" disabled={!ready || connecting}>{connecting ? "Connecting" : "Go live"}</button>
        </footer>
      </form>
    </AppDialog>
  );
}
