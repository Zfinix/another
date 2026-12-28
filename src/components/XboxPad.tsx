import { cn } from "@/lib/utils";
import { DPAD, MIDDLE, Mirrored, Stick, type Group, type MiddleLabel, type PadProps } from "@/components/PadParts";
import type { Control } from "@/lib/ps5Buttons";

/** The PS5 buttons that View and Share press. */
const middle = (swapped: boolean): [Control, Control] => (swapped ? ["create", "touchpad"] : ["touchpad", "create"]);
const NAMES: Partial<Record<Control, string>> = { touchpad: "Touchpad", create: "Create" };

export function xboxLabels(swapped: boolean): { left: Group[]; right: Group[]; middle: MiddleLabel[] } {
  const [view, share] = middle(swapped);
  return {
    left: [
      { label: "LT, L2", controls: ["l2"], y: 50, to: [735, 88] },
      { label: "LB, L1", controls: ["l1"], y: 168, to: [690, 168] },
      { label: `View, ${NAMES[view]}`, controls: [view], y: 286, to: [1100, 222], drop: 304 },
      { label: "Left stick", controls: ["leftStickUp", "leftStickLeft", "leftStickDown", "leftStickRight"], y: 404, to: [688, 380] },
      { label: "LS, L3", controls: ["l3"], y: 522, to: [768, 435] },
      { label: "D-pad", controls: ["up", "left", "down", "right"], y: 640, to: [898, 600] },
    ],
    right: [
      { label: "RT, R2", controls: ["r2"], y: 50, to: [1673, 88] },
      { label: "RB, R1", controls: ["r1"], y: 168, to: [1718, 168] },
      { label: "Menu, Options", controls: ["options"], y: 286, to: [1308, 222], drop: 304 },
      { label: "Y, Triangle", controls: ["triangle"], y: 404, to: [1688, 273] },
      { label: "B, Circle", controls: ["circle"], y: 522, to: [1795, 380] },
      { label: "X, Square", controls: ["square"], y: 640, to: [1564, 431] },
      { label: "A, Cross", controls: ["cross"], y: 758, to: [1688, 487] },
      { label: "Right stick", controls: ["rightStickUp", "rightStickLeft", "rightStickDown", "rightStickRight"], y: 876, to: [1503, 600] },
      { label: "RS, R3", controls: ["r3"], y: 994, to: [1423, 655] },
    ],
    middle: [
      { label: "Xbox button, PS button", control: "ps", y: 32, line: [96, 183] },
      { label: `Share, ${NAMES[share]}`, control: share, y: 512, line: [446, 407], light: true },
    ],
  };
}

const FACE: [Control, number, number, string, string][] = [
  ["triangle", 1640, 273, "Y", "#f2c230"],
  ["circle", 1747, 380, "B", "#ef4b4f"],
  ["cross", 1640, 487, "A", "#6cc04a"],
  ["square", 1533, 380, "X", "#4c9fe8"],
];
const LOGO = "M4.102 21.033C6.211 22.881 8.977 24 12 24c3.026 0 5.789-1.119 7.902-2.967 1.877-1.912-4.316-8.709-7.902-11.417-3.582 2.708-9.779 9.505-7.898 11.417zm11.16-14.406c2.5 2.961 7.484 10.313 6.076 12.912C23.002 17.48 24 14.861 24 12.004c0-3.34-1.365-6.362-3.57-8.536 0 0-.027-.022-.082-.042-.063-.022-.152-.045-.281-.045-.592 0-1.985.434-4.805 3.246zM3.654 3.426c-.057.02-.082.041-.086.042C1.365 5.642 0 8.664 0 12.004c0 2.854.998 5.473 2.661 7.533-1.401-2.605 3.579-9.951 6.08-12.91-2.82-2.813-4.216-3.245-4.806-3.245-.131 0-.223.021-.281.046v-.002zM12 3.551S9.055 1.828 6.755 1.746c-.903-.033-1.454.295-1.521.339C7.379.646 9.659 0 11.984 0H12c2.334 0 4.605.646 6.766 2.085-.068-.046-.615-.372-1.52-.339C14.946 1.828 12 3.545 12 3.545v.006z";

/** An Xbox controller. Each part is the PS5 control it presses. */
export function XboxPad({ swapped, ...pad }: PadProps & { swapped: boolean }) {
  const { part } = pad;
  const cap = (control: Control) => ({ ...part(control), className: cn("pad-cap", part(control).className) });
  const [view, share] = middle(swapped);
  return (
    <>
      <g className="pad-trigger">
        <path {...part("l2")} d="M664 170C672 100 706 58 772 52 828 48 866 78 876 140Z" />
        <path {...part("r2")} d="M1744 170C1736 100 1702 58 1636 52 1580 48 1542 78 1532 140Z" />
        <path {...part("l1")} d="M612 280C628 196 684 150 760 140L950 120C976 118 992 128 1000 146V200L700 240Z" />
        <path {...part("r1")} d="M1796 280C1780 196 1724 150 1648 140L1458 120C1432 118 1416 128 1408 146V200L1708 240Z" />
      </g>
      <path className="pad-shell" d="M1010 144H1398C1440 144 1464 150 1492 162L1650 184C1722 194 1772 226 1800 290 1872 450 1932 650 1932 826 1932 966 1888 1044 1812 1044 1746 1044 1708 990 1652 910 1604 842 1556 806 1486 806H922C852 806 804 842 756 910 700 990 662 1044 596 1044 520 1044 476 966 476 826 476 650 536 450 608 290 636 226 686 194 758 184L916 162C944 150 968 144 1010 144Z" />
      <Mirrored><path className="pad-seam" d="M640 246C590 340 536 520 520 690 510 800 530 930 596 1040M922 806C890 770 850 752 806 758 720 770 640 860 596 1040" /></Mirrored>
      <Stick x={768} y={380} press="l3" {...pad} />
      <Stick x={1423} y={600} press="r3" {...pad} />
      <g transform="translate(985 600)">
        <circle className="pad-well" r="116" />
        {DPAD.map(([control, turn]) => <path key={control} {...cap(control)} transform={`rotate(${turn})`} d="M-30 -92Q-30 -100 -22 -100H22Q30 -100 30 -92V-30L0 0 -30 -30Z" />)}
      </g>
      {FACE.map(([control, x, y, letter, color]) => (
        <g key={control} transform={`translate(${x} ${y})`}>
          <circle {...cap(control)} r="48" />
          <text className="pad-letter" y="19" style={{ fill: pad.held(control) ? "#fff" : color }}>{letter}</text>
        </g>
      ))}
      <circle {...cap("ps")} cx={MIDDLE} cy="235" r="52" />
      <path className="pad-logo" transform={`translate(${MIDDLE - 33} 202) scale(2.75)`} d={LOGO} />
      <circle {...cap(view)} cx="1100" cy="330" r="27" />
      <path className="pad-glyph" d="M1089 322H1103V334H1089ZM1097 338H1111V326" />
      <circle {...cap("options")} cx="1308" cy="330" r="27" />
      <path className="pad-glyph" d="M1296 321H1320M1296 330H1320M1296 339H1320" />
      <rect {...cap(share)} x={MIDDLE - 30} y="375" width="60" height="32" rx="16" />
    </>
  );
}
