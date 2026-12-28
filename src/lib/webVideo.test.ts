import { expect, test } from "bun:test";
import { readMessage } from "./webVideo";

test("a config message gives the codec and its description", () => {
  const message = readMessage(new Uint8Array([0, 4, ...new TextEncoder().encode("avc1"), 7, 8]).buffer);
  expect(message).toEqual({ kind: "config", codec: "avc1", description: new Uint8Array([7, 8]) });
});

test("a packet message gives its time and whether it stands on its own", () => {
  const bytes = new Uint8Array(27);
  new DataView(bytes.buffer).setBigUint64(1, 16667n);
  bytes.set([5, 6], 25);
  bytes[0] = 1;
  expect(readMessage(bytes.buffer)).toEqual({ kind: "packet", key: true, timestamp: 16667, data: new Uint8Array([5, 6]) });
  bytes[0] = 2;
  expect(readMessage(bytes.buffer)).toMatchObject({ key: false });
});
