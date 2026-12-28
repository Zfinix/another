import { expect, test } from "bun:test";
import { assignKey, canAssign, CONTROLS, DEFAULT_KEYS, heldControls, keyName, swapView } from "./ps5Buttons";

test("held keys combine into one mask", () => {
  expect(heldControls(new Set(["ArrowUp", "Enter"]), DEFAULT_KEYS)).toBe((1 << 6) | 1);
  expect(heldControls(new Set(["KeyW", "KeyD"]), DEFAULT_KEYS)).toBe((1 << 20) | (1 << 19));
});

test("keys without a control are ignored", () => {
  expect(heldControls(new Set(["KeyZ"]), DEFAULT_KEYS)).toBe(0);
});

test("every control has its own bit and its own default key", () => {
  const controls = Object.values(CONTROLS);
  expect(new Set(controls.map((c) => c.bit)).size).toBe(controls.length);
  expect(new Set(controls.map((c) => c.key)).size).toBe(controls.length);
  expect(controls.reduce((mask, c) => mask | c.bit, 0)).toBe((1 << 26) - 1);
});

test("a key that is taken swaps with the control that had it", () => {
  const keys = assignKey(DEFAULT_KEYS, "cross", "Escape");
  expect(keys.cross).toBe("Escape");
  expect(keys.circle).toBe("Enter");
  expect(new Set(Object.values(keys)).size).toBe(Object.keys(CONTROLS).length);
});

test("a free key leaves the other controls alone", () => {
  expect(assignKey(DEFAULT_KEYS, "l3", "ShiftLeft")).toEqual({ ...DEFAULT_KEYS, l3: "ShiftLeft" });
});

test("Command stays with the window's shortcuts", () => {
  expect(canAssign("MetaLeft")).toBe(false);
  expect(canAssign("ShiftLeft")).toBe(true);
});

test("keys read the way they look on the keyboard", () => {
  expect(["KeyW", "Digit1", "ArrowUp", "Escape", "Numpad4", "F5"].map(keyName)).toEqual(["W", "1", "↑", "Esc", "Num 4", "F5"]);
});

test("View and Share trade places and the rest stay", () => {
  expect(swapView(CONTROLS.touchpad.bit | CONTROLS.cross.bit)).toBe(CONTROLS.create.bit | CONTROLS.cross.bit);
  expect(swapView(CONTROLS.create.bit)).toBe(CONTROLS.touchpad.bit);
  expect(swapView(CONTROLS.l2.bit)).toBe(CONTROLS.l2.bit);
});
