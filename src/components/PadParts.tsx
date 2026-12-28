import { cn } from "@/lib/utils";
import type { Control } from "@/lib/ps5Buttons";

export interface Group {
  label: string;
  controls: Control[];
  /** The label's height in the drawing, and the point its line leads to. */
  y: number;
  to: [number, number];
  /** Where the line ends when it turns down to reach a control in the middle. */
  drop?: number;
}

export interface MiddleLabel {
  label: string;
  control: Control;
  y: number;
  line?: [number, number];
  light?: boolean;
}

/** What a drawing needs to make one of its shapes a control. */
export interface PadProps {
  part: (control: Control) => { className: string; onClick: () => void; onMouseEnter: () => void; onMouseLeave: () => void };
  held: (control: Control) => boolean;
}

export const MIDDLE = 1204;
export const DPAD: [Control, number][] = [["up", 0], ["right", 90], ["down", 180], ["left", 270]];
const MOVES: Record<"l3" | "r3", Control[]> = {
  l3: ["leftStickLeft", "leftStickRight", "leftStickUp", "leftStickDown"],
  r3: ["rightStickLeft", "rightStickRight", "rightStickUp", "rightStickDown"],
};
const STICK_TRAVEL = 22;

export function Stick({ x, y, press, part, held }: PadProps & { x: number; y: number; press: "l3" | "r3" }) {
  const [left, right, up, down] = MOVES[press];
  return (
    <g transform={`translate(${x} ${y})`}>
      <circle className="pad-well" r="108" />
      <g className="pad-stick" style={{ transform: `translate(${(Number(held(right)) - Number(held(left))) * STICK_TRAVEL}px, ${(Number(held(down)) - Number(held(up))) * STICK_TRAVEL}px)` }}>
        <circle {...part(press)} className={cn("pad-cap", part(press).className, MOVES[press].some(held) && "held")} r="80" />
        <circle className="pad-dish" r="54" />
      </g>
    </g>
  );
}

export function Mirrored({ children }: { children: React.ReactNode }) {
  return <>{children}<g transform={`matrix(-1 0 0 1 ${2 * MIDDLE} 0)`}>{children}</g></>;
}
