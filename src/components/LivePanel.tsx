import { useEffect, useState } from "react";
import { openUrl } from "@tauri-apps/plugin-opener";
import { Icon } from "@/components/Icon";
import { SiteLogo } from "@/components/GoLiveDialog";
import { Switch } from "@/components/ui/switch";
import type { IconName } from "@/lib/icons";
import { LIVE_QUALITIES, liveClock, SITES, type LiveOptions } from "@/lib/live";

/** How long the stream or recording has been on. */
export function Clock({ since }: { since: number }) {
  const [now, setNow] = useState(Date.now);
  useEffect(() => {
    const timer = setInterval(() => setNow(Date.now()), 1000);
    return () => clearInterval(timer);
  }, []);
  return <span style={{ fontVariantNumeric: "tabular-nums" }}>{liveClock(Math.max(0, Math.floor((now - since) / 1000)))}</span>;
}

function Label({ icon, children }: { icon: IconName; children: string }) {
  return <span className="flex items-center gap-3"><Icon name={icon} />{children}</span>;
}

interface LivePanelProps {
  options: LiveOptions;
  connection: string;
  mic: boolean;
  hidden: boolean;
  onMic: (on: boolean) => void;
  onHide: (hidden: boolean) => void;
  onEnd: () => void;
}

/** What can be changed while people are watching. */
export function LivePanel({ options, connection, mic, hidden, onMic, onHide, onEnd }: LivePanelProps) {
  const site = SITES[options.site];
  const { dashboard } = site;
  const quality = LIVE_QUALITIES.find(({ value }) => value === options.quality)?.label;
  return (
    <div className="glass t-dark rise absolute flex flex-col gap-3" role="dialog" aria-label="Your stream" style={{ top: 8, right: 8, width: 320, maxWidth: "calc(100% - 16px)", padding: 16, borderRadius: 24, color: "var(--foreground)" }}>
      <div className="flex items-center gap-3">
        <SiteLogo site={options.site} />
        <div className="flex-1 min-w-0 flex flex-col">
          <h2 className="h2">{options.site === "custom" ? "You are live" : `Live on ${site.name}`}</h2>
          <span className="meta">{quality}, {connection}</span>
        </div>
      </div>
      <div className="list">
        <div className="row"><Label icon={mic ? "mic" : "micOff"}>My microphone</Label><Switch label="My microphone" checked={mic} onCheckedChange={onMic} /></div>
        <div className="row"><Label icon="desktopOn">Hide my screen</Label><Switch label="Hide my screen" checked={hidden} onCheckedChange={onHide} /></div>
        {dashboard && <button type="button" className="row" onClick={() => { openUrl(dashboard).catch(() => { }); }}><Label icon="globe">{`Open ${site.dashboardName}`}</Label><Icon name="chevron" size="sm" /></button>}
      </div>
      <button type="button" className="button button--primary btn-red" onClick={onEnd}>End stream</button>
    </div>
  );
}
