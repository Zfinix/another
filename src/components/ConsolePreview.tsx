import { Icon } from "@/components/Icon";
import playstation from "@/assets/playstation.svg";

interface ConsolePreviewProps {
  image: string | null;
  dimmed?: boolean;
  /** What is running on the console right now. */
  app: string;
  action: { label: string; run: () => void; play?: boolean };
}

export function ConsolePreview({ image, dimmed, app, action }: ConsolePreviewProps) {
  return (
    <div className="flex-[1_1_400px] max-w-[640px] min-w-0 flex flex-col items-center" style={{ opacity: dimmed ? 0.4 : 1, transition: "opacity .2s ease" }}>
      <div className="w-full" style={{ padding: 8, borderRadius: 24, background: "linear-gradient(145deg, #2c2c31 0%, #111114 60%, #1c1c20 100%)", boxShadow: "inset 0 0 0 1.5px #44444b, inset 0 0 0 3px #0b0b0d, 0 28px 48px -18px rgba(0,0,0,.5), 0 2px 6px rgba(0,0,0,.2)" }}>
        <div className="relative overflow-hidden" style={{ aspectRatio: "16 / 9", borderRadius: 16, background: "#101012" }}>
          {image ? (
            <img src={image} alt="Last picture from this PS5" draggable={false} className="absolute inset-0 size-full" style={{ objectFit: "cover" }} />
          ) : (
            <div className="absolute inset-0 flex items-center justify-center" style={{ background: "radial-gradient(120% 70% at 20% 10%, #2b2e35 0%, #17181b 55%, #101012 100%)" }}>
              <img src={playstation} alt="" draggable={false} style={{ width: "18%", filter: "brightness(0) invert(1)", opacity: 0.9 }} />
            </div>
          )}
          <div className="t-dark absolute inset-x-0 bottom-0 flex items-end justify-between gap-4" style={{ padding: "48px 16px 16px", background: image ? "linear-gradient(180deg, transparent, rgba(0,0,0,.6))" : undefined, color: "#fcfcfc" }}>
            <span className="min-w-0 truncate" style={{ lineHeight: "40px", fontSize: 13, fontWeight: 500 }}>{app}</span>
            <button type="button" className="button button--primary shrink-0" style={{ height: 40, minWidth: 120, borderRadius: 12 }} disabled={dimmed} onClick={action.run}>{action.play && <Icon name="playOn" />}{action.label}</button>
          </div>
        </div>
      </div>
    </div>
  );
}
