import { useState } from "react";
import { ControllerDialog } from "@/components/ControllerDialog";
import { Icon } from "@/components/Icon";
import { useController } from "@/hooks/useController";
import { controllerLabel, STATE_LABEL, type Console } from "@/lib/ps5";

interface Ps5ViewProps {
  console: Console;
  onPair: () => void;
  onPlay: () => void;
  onForget: () => void;
}

export function Ps5View({ console, onPair, onPlay, onForget }: Ps5ViewProps) {
  const { name, host, state, app, paired } = console;
  const [mapping, setMapping] = useState(false);
  const { controller } = useController(!mapping);
  const online = state !== "offline";
  const color = state === "ready" ? "var(--live)" : online ? "var(--warn)" : "var(--muted)";

  return (
    <div className="rise flex flex-col gap-8">
      <header className="flex flex-wrap items-center gap-4">
        <span className={online ? "gi logo gi--lg g-blue" : "gi logo gi--lg g-blue gi--off"}><Icon name="gamesOn" /></span>
        <div className="flex-[1_1_240px] min-w-0 flex flex-col gap-1">
          <h1 className="title truncate">{name}</h1>
          <div className="meta flex items-center gap-2 min-w-0">
            <span className="dot" style={{ background: color }} />
            <span style={{ color }}>{STATE_LABEL[state]}</span>
            <span className="mono truncate">PS5 · {host}</span>
          </div>
        </div>
        {paired ? (
          <button type="button" className="button button--primary" disabled={!online} onClick={onPlay}><Icon name="playOn" />{state === "standby" ? "Wake and play" : "Play"}</button>
        ) : (
          <button type="button" className="button button--primary" onClick={onPair}>Pair</button>
        )}
      </header>

      <div className="max-w-[480px] flex flex-col gap-6">
        <section className="flex flex-col gap-2">
          <div className="label">Console</div>
          <div className="list">
            {app && <div className="row"><span>Playing</span><span className="value truncate">{app}</span></div>}
            <div className="row"><span>Stream</span><span className="value">1080p, 60 fps, H.265</span></div>
          </div>
        </section>

        <section className="flex flex-col gap-2">
          <div className="label">Controller</div>
          <div className="list">
            <div className="row">
              <span className="flex items-center gap-2"><span className="dot" style={{ background: controller ? "var(--live)" : "var(--muted)" }} />{controllerLabel(controller)}</span>
            </div>
            <button type="button" className="row" onClick={() => setMapping(true)}><span>Buttons and keyboard keys</span><span className="value"><Icon name="chevron" /></span></button>
          </div>
        </section>

        {paired && (
          <button type="button" className="button button--secondary self-start" onClick={onForget}>Forget this PS5</button>
        )}
      </div>
      <ControllerDialog open={mapping} onClose={() => setMapping(false)} />
    </div>
  );
}
