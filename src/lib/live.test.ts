import { expect, test } from "bun:test";
import { endMessage, liveClock } from "./live";

test("the clock shows hours only once there are some", () => {
  expect(liveClock(0)).toBe("00:00");
  expect(liveClock(724)).toBe("12:04");
  expect(liveClock(3725)).toBe("1:02:05");
});

test("a refused key names the site it was for", () => {
  expect(endMessage("key", "youtube").title).toBe("YouTube did not accept that key");
  expect(endMessage("key", "twitch").title).toBe("Twitch did not accept that key");
  expect(endMessage("key", "custom").title).toBe("Your server did not accept that key");
  expect(endMessage("unreachable", "custom").title).toBe("Could not reach your server");
});
