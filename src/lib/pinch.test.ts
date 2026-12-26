import { describe, expect, test } from "bun:test";
import { mirroredFingers, spreadFingers } from "./pinch";

describe("mirroredFingers", () => {
  test("mirrors across the middle", () => {
    const [near, far] = mirroredFingers([0.25, 0.4]);
    expect(near).toEqual([0.25, 0.4]);
    expect(far[0]).toBeCloseTo(0.75);
    expect(far[1]).toBeCloseTo(0.6);
  });

  test("keeps both fingers on the screen", () => {
    for (const value of mirroredFingers([-0.2, 1.3]).flat()) {
      expect(value).toBeGreaterThan(0);
      expect(value).toBeLessThan(1);
    }
  });
});

describe("spreadFingers", () => {
  const gap = (scale: number) => {
    const [above, below] = spreadFingers([0.5, 0.5], scale);
    return below[1] - above[1];
  };

  test("moves the fingers apart by the scale", () => {
    expect(gap(2)).toBeCloseTo(gap(1) * 2);
    expect(gap(0.5)).toBeCloseTo(gap(1) / 2);
  });

  test("limits very large and very small pinches", () => {
    expect(gap(100)).toBeLessThan(1);
    expect(gap(0)).toBeGreaterThan(0);
  });
});
