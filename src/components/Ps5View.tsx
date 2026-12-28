import { useState } from "react";
import { Battery } from "@/components/Battery";
import { ConsolePreview } from "@/components/ConsolePreview";
import { ControllerDialog } from "@/components/ControllerDialog";
import { DeviceTile } from "@/components/DeviceTile";
import { Icon } from "@/components/Icon";
import { useController } from "@/hooks/useController";
import { usePs5Preview } from "@/hooks/usePs5Preview";
import { controllerLabel, STATE_LABEL, type Console } from "@/lib/ps5";
import { isMac, isWindows } from "@/lib/os";

interface Ps5ViewProps {
  console: Console;
  /** Whether it can be reached over the internet. */
  away: boolean;
  onPair: () => void;
  onPlay: () => void;
  onForget: () => void;
  onAway: () => void;
}

export function Ps5View({ console, away, onPair, onPlay, onForget, onAway }: Ps5ViewProps) {
  const { id, name, host, state, app, paired } = console;
  const preview = usePs5Preview(id);
  const [mapping, setMapping] = useState(false);
  const { controller } = useController(!mapping);
  const online = state !== "offline";
  const reachable = online || (away && paired);
  const color = state === "ready" ? "var(--live)" : online ? "var(--warn)" : "var(--muted)";

  return (
    <div className="rise flex flex-col gap-8">
      <header className="flex flex-wrap items-center gap-4">
        <DeviceTile maker="playstation" size="lg" off={!reachable} />
        <div className="flex-[1_1_240px] min-w-0 flex flex-col gap-1">
          <h1 className="title truncate">{name}</h1>
          <div className="meta flex items-center gap-2 min-w-0">
            <span style={{ color }}>{!online && reachable ? "Not on this network" : STATE_LABEL[state]}</span>
            <span className="mono truncate">PS5 · {host}</span>
          </div>
        </div>
      </header>

      <div className="flex flex-wrap gap-8 items-start">
        <ConsolePreview image={paired ? preview : null} dimmed={!reachable} app={app} action={paired ? { label: state === "standby" ? "Wake and play" : "Play", run: onPlay, play: true } : { label: "Pair", run: onPair }} />

        <div className="flex-[1_1_280px] max-w-[360px] min-w-0 flex flex-col gap-6">
          <section className="flex flex-col gap-2">
            <div className="label">Console</div>
            <div className="list">
              <div className="row"><span>Stream</span><span className="value">1080p, 60 fps, {isMac || isWindows ? "H.265" : "H.264"}</span></div>
              {paired && (away
                ? <div className="row"><span>Play away from home</span><span className="value">On</span></div>
                : <button type="button" className="row" onClick={onAway}><span>Play away from home</span><span className="value">Sign in<Icon name="chevron" /></span></button>)}
            </div>
          </section>

          <section className="flex flex-col gap-2">
            <div className="label">Controller</div>
            <div className="list">
              <div className="row">
                <span>{controllerLabel(controller)}</span>
                {controller?.battery !== undefined && <span className="value"><Battery percent={controller.battery} charging={controller.charging ?? false} /></span>}
              </div>
              <button type="button" className="row" onClick={() => setMapping(true)}><span>Buttons and keyboard keys</span><span className="value"><Icon name="chevron" /></span></button>
            </div>
          </section>

          {paired && (
            <button type="button" className="button button--secondary self-start" onClick={onForget}>Forget this PS5</button>
          )}
        </div>
      </div>
      <ControllerDialog open={mapping} onClose={() => setMapping(false)} />
    </div>
  );
}
