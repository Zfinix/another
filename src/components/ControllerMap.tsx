import { useState } from "react";
import { cn } from "@/lib/utils";
import { CONTROLS, keyName, type Control, type KeyMap } from "@/lib/ps5Buttons";

interface ControllerMapProps {
  keys: KeyMap;
  /** The control waiting for a key. */
  editing: Control | null;
  /** The controls held right now, as a mask. */
  pressed: number;
  onEdit: (control: Control) => void;
}

interface Group {
  label: string;
  controls: Control[];
  /** The label's height in the drawing, and the point its line leads to. */
  y: number;
  to: [number, number];
}

const WIDTH = 2708;
const HEIGHT = 1080;
const LEFT_EDGE = -150;
const MIDDLE = 1204;
const SIDE = 540;
const LINE_GAP = 28;
const CURVE = 130;

const LEFT: Group[] = [
  { label: "L2", controls: ["l2"], y: 50, to: [740, 105] },
  { label: "L1", controls: ["l1"], y: 168, to: [715, 145] },
  { label: "Create", controls: ["create"], y: 286, to: [852, 205] },
  { label: "D-pad", controls: ["up", "left", "down", "right"], y: 404, to: [636, 372] },
  { label: "Left stick", controls: ["leftStickUp", "leftStickLeft", "leftStickDown", "leftStickRight"], y: 580, to: [894, 570] },
  { label: "L3", controls: ["l3"], y: 698, to: [974, 625] },
];

const RIGHT: Group[] = [
  { label: "R2", controls: ["r2"], y: 50, to: [1668, 105] },
  { label: "R1", controls: ["r1"], y: 168, to: [1693, 145] },
  { label: "Options", controls: ["options"], y: 286, to: [1556, 197] },
  { label: "Triangle", controls: ["triangle"], y: 404, to: [1703, 263] },
  { label: "Circle", controls: ["circle"], y: 522, to: [1810, 371] },
  { label: "Square", controls: ["square"], y: 640, to: [1583, 418] },
  { label: "Cross", controls: ["cross"], y: 758, to: [1703, 478] },
  { label: "Right stick", controls: ["rightStickUp", "rightStickLeft", "rightStickDown", "rightStickRight"], y: 876, to: [1514, 570] },
  { label: "R3", controls: ["r3"], y: 994, to: [1434, 625] },
];

const DPAD: [Control, number][] = [["up", 0], ["right", 90], ["down", 180], ["left", 270]];
const HOLES = [[-54, 0], [-27, 0], [0, 0], [27, 0], [54, 0], [-40, 22], [-13, 22], [13, 22], [40, 22]];
const FACE: [Control, number, number, React.ReactNode][] = [
  ["triangle", 1655, 263, <path d="M0 -29 27 15H-27Z" />],
  ["circle", 1762, 371, <circle r="30" />],
  ["cross", 1655, 478, <path d="M-23 -23 23 23M23 -23-23 23" />],
  ["square", 1551, 371, <path d="M-23 -23H23V23H-23Z" />],
];
const STICKS: { x: number; press: Control; moves: Control[] }[] = [
  { x: 974, press: "l3", moves: ["leftStickLeft", "leftStickRight", "leftStickUp", "leftStickDown"] },
  { x: 1434, press: "r3", moves: ["rightStickLeft", "rightStickRight", "rightStickUp", "rightStickDown"] },
];
const STICK_TRAVEL = 22;

const percent = (value: number, of: number) => `${(value / of) * 100}%`;

/** A DualSense with every control labelled with its keyboard key. Pressed controls light up. */
export function ControllerMap({ keys, editing, pressed, onEdit }: ControllerMapProps) {
  const [hovered, setHovered] = useState<Control | null>(null);
  const held = (control: Control) => (pressed & CONTROLS[control].bit) !== 0;
  const active = (controls: Control[]) => controls.some((control) => control === hovered || control === editing);
  const hover = (control: Control) => ({
    onMouseEnter: () => setHovered(control),
    onMouseLeave: () => setHovered(null),
  });
  const part = (control: Control) => ({
    className: cn("pad-part", hovered === control && "hovered", held(control) && "held", editing === control && "editing"),
    onClick: () => onEdit(control),
    ...hover(control),
  });

  const key = (control: Control) => (
    <button
      key={control}
      type="button"
      className={cn("pad-key", hovered === control && "hovered", held(control) && "held", editing === control && "editing")}
      aria-label={`${CONTROLS[control].label}, ${keyName(keys[control])}`}
      title={CONTROLS[control].label}
      onClick={() => onEdit(control)}
      onFocus={() => setHovered(control)}
      onBlur={() => setHovered(null)}
      {...hover(control)}
    >
      {editing === control ? "…" : keyName(keys[control])}
    </button>
  );

  const labels = (groups: Group[], side: "left" | "right") => groups.map(({ label, controls, y }) => (
    <div key={label} className={cn("pad-label", `pad-label--${side}`, active(controls) && "active")} style={{ top: percent(y, HEIGHT), width: percent(SIDE, WIDTH) }}>
      <span className="meta">{label}</span>
      <span className="pad-keys">{controls.map(key)}</span>
    </div>
  ));

  const lines = (groups: Group[], side: "left" | "right") => groups.map(({ label, controls, y, to: [x, to] }) => {
    const inward = side === "left" ? 1 : -1;
    const edge = MIDDLE - inward * (WIDTH / 2 - SIDE - LINE_GAP);
    return (
      <g key={label} className={active(controls) ? "active" : undefined}>
        <path d={`M${edge} ${y}C${edge + inward * CURVE} ${y} ${edge + inward * CURVE / 2} ${to} ${edge + inward * CURVE * 1.5} ${to}H${x}`} />
        <circle cx={x} cy={to} r="9" />
      </g>
    );
  });

  const mirrored = (shape: React.ReactNode) => <>{shape}<g transform={`matrix(-1 0 0 1 ${2 * MIDDLE} 0)`}>{shape}</g></>;

  return (
    <div className="pad" style={{ aspectRatio: `${WIDTH} / ${HEIGHT}` }}>
      <svg viewBox={`${LEFT_EDGE} 0 ${WIDTH} ${HEIGHT}`} aria-hidden="true">
        <g className="pad-trigger">
          <path {...part("l2")} d="M654 137C700 100 780 88 810 90 835 92 850 98 850 103L654 141Z" />
          <path {...part("l1")} d="M654 139 850 101 854 130 650 164Z" />
          <path {...part("r2")} d="M1754 137C1708 100 1628 88 1598 90 1573 92 1558 98 1558 103L1754 141Z" />
          <path {...part("r1")} d="M1754 139 1558 101 1554 130 1758 164Z" />
        </g>
        <path className="pad-shell" d="M632 168 865 126C960 110 1080 103 1204 103S1448 110 1543 126L1776 168C1880 370 1932 580 1932 780 1932 950 1880 1042 1812 1044L1735 1058C1690 1055 1665 930 1640 870 1615 800 1600 765 1588 755 1545 710 1500 710 1435 726H973C908 710 863 710 820 755 808 765 793 800 768 870 743 930 718 1055 673 1058L596 1044C528 1042 476 950 476 780 476 580 528 370 632 168Z" />
        <path className="pad-grip" d="M943 370C943 410 905 450 885 470 770 600 680 820 625 1005 615 1035 604 1044 598 1044L673 1056C690 1010 760 820 820 755 863 710 908 710 973 726H1435C1500 710 1545 710 1588 755 1648 820 1718 1010 1735 1056L1810 1044C1804 1044 1793 1035 1783 1005 1728 820 1638 600 1523 470 1503 450 1465 410 1465 370Z" />
        {mirrored(<path className="pad-light" d="M908 160 946 355C950 375 956 388 965 396" />)}
        <path {...part("touchpad")} className={cn("pad-touch", part("touchpad").className)} d="M916 160C916 125 940 118 975 116 1120 104 1288 104 1433 116 1468 118 1492 125 1492 160L1460 350C1448 410 1410 421 1370 421H1038C998 421 960 410 948 350Z" />
        <rect {...part("create")} x="849" y="181" width="32" height="64" rx="16" transform="rotate(-11 865 213)" />
        <rect {...part("options")} x="1527" y="181" width="32" height="64" rx="16" transform="rotate(11 1543 213)" />
        <g transform="translate(751 372)">
          {DPAD.map(([control, turn]) => (
            <g key={control} transform={`rotate(${turn})`}>
              <path {...part(control)} d="M-26 -120H26Q40 -120 40 -106V-60L6 -24Q0 -18 -6 -24L-40 -60V-106Q-40 -120 -26 -120Z" />
              <path className="pad-mark" d="M0 -98 12 -86H-12Z" />
            </g>
          ))}
        </g>
        {FACE.map(([control, x, y, mark]) => (
          <g key={control} transform={`translate(${x} ${y})`}>
            <circle {...part(control)} r="48" />
            <g className="pad-symbol">{mark}</g>
          </g>
        ))}
        {STICKS.map(({ x, press, moves: [left, right, up, down] }) => (
          <g key={press} transform={`translate(${x} 570)`}>
            <circle className="pad-well" r="108" />
            <g className="pad-stick" style={{ transform: `translate(${(Number(held(right)) - Number(held(left))) * STICK_TRAVEL}px, ${(Number(held(down)) - Number(held(up))) * STICK_TRAVEL}px)` }}>
              <circle {...part(press)} className={cn("pad-cap", part(press).className, [left, right, up, down].some(held) && "held")} r="80" />
              <circle className="pad-dish" r="54" />
            </g>
          </g>
        ))}
        <g className="pad-holes" transform={`translate(${MIDDLE} 463)`}>{HOLES.map(([x, y]) => <circle key={`${x} ${y}`} cx={x} cy={y} r="7" />)}</g>
        <circle {...part("ps")} className={cn("pad-cap", part("ps").className)} cx={MIDDLE} cy="570" r="40" />
        <text className="pad-ps" x={MIDDLE} y="582">PS</text>
        <rect className="pad-mute" x={MIDDLE - 34} y="642" width="68" height="14" rx="7" />
        <g className="pad-line">
          {lines(LEFT, "left")}
          {lines(RIGHT, "right")}
          <g className={active(["ps"]) ? "active" : undefined}>
            <path d={`M${MIDDLE} 610V776`} />
            <circle cx={MIDDLE} cy="610" r="9" />
          </g>
        </g>
      </svg>
      {labels(LEFT, "left")}
      {labels(RIGHT, "right")}
      <div className={cn("pad-label pad-label--middle t-light", active(["touchpad"]) && "active")} style={{ top: percent(262, HEIGHT) }}>
        <span className="meta">Touchpad</span>
        <span className="pad-keys">{key("touchpad")}</span>
      </div>
      <div className={cn("pad-label pad-label--middle", active(["ps"]) && "active")} style={{ top: percent(850, HEIGHT) }}>
        <span className="meta">PS button</span>
        <span className="pad-keys">{key("ps")}</span>
      </div>
    </div>
  );
}
