import { isMac } from "./os";

/** Every control on a DualSense, with its bit: chiaki's buttons first, then the sticks' directions. */
export const CONTROLS = {
  cross: { label: "Cross", bit: 1 << 0, key: "Enter" },
  circle: { label: "Circle", bit: 1 << 1, key: "Escape" },
  square: { label: "Square", bit: 1 << 2, key: "KeyF" },
  triangle: { label: "Triangle", bit: 1 << 3, key: "KeyT" },
  left: { label: "D-pad left", bit: 1 << 4, key: "ArrowLeft" },
  right: { label: "D-pad right", bit: 1 << 5, key: "ArrowRight" },
  up: { label: "D-pad up", bit: 1 << 6, key: "ArrowUp" },
  down: { label: "D-pad down", bit: 1 << 7, key: "ArrowDown" },
  l1: { label: "L1", bit: 1 << 8, key: "KeyQ" },
  r1: { label: "R1", bit: 1 << 9, key: "KeyE" },
  l3: { label: "L3", bit: 1 << 10, key: "KeyC" },
  r3: { label: "R3", bit: 1 << 11, key: "KeyV" },
  options: { label: "Options", bit: 1 << 12, key: "KeyO" },
  create: { label: "Create", bit: 1 << 13, key: "KeyP" },
  touchpad: { label: "Touchpad", bit: 1 << 14, key: "Space" },
  ps: { label: "PS button", bit: 1 << 15, key: "KeyH" },
  l2: { label: "L2", bit: 1 << 16, key: "Digit1" },
  r2: { label: "R2", bit: 1 << 17, key: "Digit3" },
  leftStickLeft: { label: "Left stick left", bit: 1 << 18, key: "KeyA" },
  leftStickRight: { label: "Left stick right", bit: 1 << 19, key: "KeyD" },
  leftStickUp: { label: "Left stick up", bit: 1 << 20, key: "KeyW" },
  leftStickDown: { label: "Left stick down", bit: 1 << 21, key: "KeyS" },
  rightStickLeft: { label: "Right stick left", bit: 1 << 22, key: "KeyJ" },
  rightStickRight: { label: "Right stick right", bit: 1 << 23, key: "KeyL" },
  rightStickUp: { label: "Right stick up", bit: 1 << 24, key: "KeyI" },
  rightStickDown: { label: "Right stick down", bit: 1 << 25, key: "KeyK" },
};

export type Control = keyof typeof CONTROLS;
export type KeyMap = Record<Control, string>;

export const PS_BUTTON = CONTROLS.ps.bit;

export const DEFAULT_KEYS = Object.fromEntries(Object.entries(CONTROLS).map(([control, { key }]) => [control, key])) as KeyMap;

/** The controls for the keys held right now, as one mask. */
export function heldControls(codes: ReadonlySet<string>, keys: KeyMap) {
  let mask = 0;
  for (const control of Object.keys(CONTROLS) as Control[]) {
    if (codes.has(keys[control])) mask |= CONTROLS[control].bit;
  }
  return mask;
}

/** Trades Create and the touchpad in a mask. */
export function swapView(mask: number) {
  const { create, touchpad } = CONTROLS;
  const kept = mask & ~(create.bit | touchpad.bit);
  return kept | (mask & create.bit ? touchpad.bit : 0) | (mask & touchpad.bit ? create.bit : 0);
}

/** Puts a control on a key. A control already on that key takes the old one, so none is left without. */
export function assignKey(keys: KeyMap, control: Control, code: string): KeyMap {
  const next = { ...keys, [control]: code };
  for (const other of Object.keys(CONTROLS) as Control[]) {
    if (other !== control && keys[other] === code) next[other] = keys[control];
  }
  return next;
}

/** The Command key, or Control off a Mac, runs the window's own shortcuts, so it cannot be a control. */
export function canAssign(code: string) {
  return code !== "" && !code.startsWith("Meta") && (isMac || !code.startsWith("Control"));
}

const KEY_NAMES: Record<string, string> = {
  ArrowLeft: "←",
  ArrowRight: "→",
  ArrowUp: "↑",
  ArrowDown: "↓",
  Enter: "Return",
  Escape: "Esc",
  Backspace: "Delete",
  ShiftLeft: "L Shift",
  ShiftRight: "R Shift",
  ControlLeft: "Control",
  ControlRight: "R Control",
  AltLeft: "L Option",
  AltRight: "R Option",
  Minus: "-",
  Equal: "=",
  BracketLeft: "[",
  BracketRight: "]",
  Semicolon: ";",
  Quote: "'",
  Backquote: "`",
  Backslash: "\\",
  Comma: ",",
  Period: ".",
  Slash: "/",
};

export function keyName(code: string) {
  return KEY_NAMES[code] ?? code.replace(/^(Key|Digit)/, "").replace(/^Numpad/, "Num ");
}
