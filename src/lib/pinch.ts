export type Point = [x: number, y: number];
export type Fingers = [Point, Point];

const START_REACH = 0.1;
const MIN_REACH = 0.02;
const MAX_REACH = 0.45;
const EDGE = 0.01;

const inside = (value: number) => Math.min(Math.max(value, EDGE), 1 - EDGE);

/** A finger at the pointer and one mirrored across the middle of the screen. */
export function mirroredFingers([x, y]: Point): Fingers {
  return [[inside(x), inside(y)], [inside(1 - x), inside(1 - y)]];
}

/** Two fingers above and below a point, moved apart as the scale grows. */
export function spreadFingers([x, y]: Point, scale: number): Fingers {
  const reach = Math.min(Math.max(START_REACH * scale, MIN_REACH), MAX_REACH);
  return [[inside(x), inside(y - reach)], [inside(x), inside(y + reach)]];
}
