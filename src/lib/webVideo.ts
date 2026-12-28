import { isWindows } from "./os";

export type WebCodec = "h264" | "h265";

export interface WebVideoStats {
  fps: number;
  decode_ms: number;
  kbps: number;
  lag_ms: number;
  lag_max_ms: number;
}

interface WebVideoOptions {
  url: string;
  canvas: () => HTMLCanvasElement | null;
  onSize: (size: { width: number; height: number }) => void;
  onStats: (stats: WebVideoStats) => void;
  /** Asks the sender for a whole new picture. */
  onRefresh: () => void;
  onFail: () => void;
}

export type VideoMessage =
  | { kind: "config"; codec: string; description: Uint8Array<ArrayBuffer> }
  | { kind: "packet"; key: boolean; timestamp: number; data: Uint8Array<ArrayBuffer> };

const KIND_CONFIG = 0;
const KIND_KEY = 1;
const HEADER_LEN = 25;
const STATS_MS = 1000;
const REFRESH_MS = 500;
/** How long a decoder may take packets without giving a picture before the next way is tried. */
const NO_PICTURE_MS = 4000;
/** About a tenth of a second at 60 fps. Any further behind and the game is no longer playable. */
const MAX_WAITING = 8;

export function readMessage(buffer: ArrayBuffer): VideoMessage {
  const view = new DataView(buffer);
  const kind = view.getUint8(0);
  if (kind === KIND_CONFIG) {
    const length = view.getUint8(1);
    return {
      kind: "config",
      codec: new TextDecoder().decode(new Uint8Array(buffer, 2, length)),
      description: new Uint8Array(buffer, 2 + length),
    };
  }
  return { kind: "packet", key: kind === KIND_KEY, timestamp: Number(view.getBigUint64(1)), data: new Uint8Array(buffer, HEADER_LEN) };
}

/** H.265 looks better at the same bitrate, but only a hardware decoder keeps up with it. Web views on Linux say they have one when they do not. */
export async function bestCodec(): Promise<WebCodec> {
  if (!isWindows || typeof VideoDecoder === "undefined") return "h264";
  const hevc = { codec: "hev1.1.6.L123.B0", codedWidth: 1920, codedHeight: 1080, hardwareAcceleration: "prefer-hardware" as const };
  const { supported } = await VideoDecoder.isConfigSupported(hevc).catch(() => ({ supported: false }));
  return supported ? "h265" : "h264";
}

/** Decodes a stream from the app and draws the newest picture on a canvas. Returns how to stop it. */
export function playWebVideo({ url, canvas, onSize, onStats, onRefresh, onFail }: WebVideoOptions) {
  let stopped = false;
  let decoder: VideoDecoder | null = null;
  let configs: VideoDecoderConfig[] = [];
  let needsKey = true;
  let refreshedAt = 0;
  let drawing = 0;
  let next: VideoFrame | null = null;
  let size = { width: 0, height: 0 };
  let noPicture: ReturnType<typeof setTimeout> | undefined;
  const started = new Map<number, number>();
  let count = { drawn: 0, bytes: 0, decoded: 0, decodeMs: 0, packets: 0, lagMs: 0, lagMaxMs: 0 };
  let earliest = Infinity;

  const refresh = () => {
    needsKey = true;
    const now = performance.now();
    if (now - refreshedAt < REFRESH_MS) return;
    refreshedAt = now;
    onRefresh();
  };

  const draw = () => {
    drawing = 0;
    const frame = next;
    const target = canvas();
    if (!frame || !target) return;
    next = null;
    const { displayWidth: width, displayHeight: height } = frame;
    if (width !== size.width || height !== size.height) {
      size = { width, height };
      target.width = width;
      target.height = height;
      onSize(size);
    }
    target.getContext("2d", { alpha: false, desynchronized: true })?.drawImage(frame, 0, 0);
    frame.close();
    count.drawn++;
  };

  const show = (frame: VideoFrame) => {
    clearTimeout(noPicture);
    noPicture = undefined;
    const at = started.get(frame.timestamp);
    started.delete(frame.timestamp);
    if (at !== undefined) {
      count.decoded++;
      count.decodeMs += performance.now() - at;
    }
    next?.close();
    next = frame;
    drawing ||= requestAnimationFrame(draw);
  };

  const closeDecoder = () => {
    clearTimeout(noPicture);
    noPicture = undefined;
    if (decoder && decoder.state !== "closed") decoder.close();
    decoder = null;
    started.clear();
  };

  const openDecoder = () => {
    closeDecoder();
    const config = configs[0];
    if (!config) {
      stop();
      onFail();
      return;
    }
    let shown = false;
    const giveUp = () => {
      configs.shift();
      openDecoder();
      refresh();
    };
    const current: VideoDecoder = new VideoDecoder({
      output: (frame) => {
        if (decoder !== current) {
          frame.close();
          return;
        }
        shown = true;
        show(frame);
      },
      error: () => {
        if (decoder !== current) return;
        if (!shown) giveUp();
        else {
          openDecoder();
          refresh();
        }
      },
    });
    decoder = current;
    needsKey = true;
    current.configure(config);
  };

  const configure = async (codec: string, description: Uint8Array<ArrayBuffer>) => {
    if (typeof VideoDecoder === "undefined") {
      stop();
      onFail();
      return;
    }
    const ways = (["prefer-hardware", "prefer-software"] as const).map((hardwareAcceleration) => ({ codec, description, hardwareAcceleration, optimizeForLatency: true }));
    const checked = await Promise.all(ways.map((way) => VideoDecoder.isConfigSupported(way).then(({ supported }) => supported, () => false)));
    if (stopped) return;
    configs = ways.filter((_, i) => checked[i]);
    openDecoder();
  };

  const decode = ({ key, timestamp, data }: Extract<VideoMessage, { kind: "packet" }>) => {
    const now = performance.now();
    count.packets++;
    count.bytes += data.byteLength;
    const offset = now - timestamp / 1000;
    earliest = Math.min(earliest, offset);
    count.lagMs += offset - earliest;
    count.lagMaxMs = Math.max(count.lagMaxMs, offset - earliest);
    if (!decoder || decoder.state !== "configured") return;
    if (decoder.decodeQueueSize > MAX_WAITING && !key) {
      openDecoder();
      refresh();
      return;
    }
    if (needsKey && !key) {
      refresh();
      return;
    }
    needsKey = false;
    started.set(timestamp, now);
    const waiting = decoder;
    noPicture ??= setTimeout(() => {
      noPicture = undefined;
      if (decoder !== waiting || started.size < 2) return;
      configs.shift();
      openDecoder();
      refresh();
    }, NO_PICTURE_MS);
    decoder.decode(new EncodedVideoChunk({ type: key ? "key" : "delta", timestamp, data }));
  };

  // Setting up a decoder takes a moment, and packets have to wait for it in order.
  let ready = Promise.resolve();
  let settingUp = 0;
  const socket = new WebSocket(url);
  socket.binaryType = "arraybuffer";
  socket.onmessage = ({ data }: MessageEvent<ArrayBuffer>) => {
    const message = readMessage(data);
    if (message.kind === "config") {
      settingUp++;
      ready = ready.then(() => configure(message.codec, message.description)).finally(() => { settingUp--; });
    } else if (settingUp) ready = ready.then(() => { if (!stopped) decode(message); });
    else decode(message);
  };

  const timer = setInterval(() => {
    const { drawn, bytes, decoded, decodeMs, packets, lagMs, lagMaxMs } = count;
    count = { drawn: 0, bytes: 0, decoded: 0, decodeMs: 0, packets: 0, lagMs: 0, lagMaxMs: 0 };
    onStats({
      fps: Math.round(drawn / (STATS_MS / 1000)),
      decode_ms: decoded ? decodeMs / decoded : 0,
      kbps: Math.round((bytes * 8) / STATS_MS),
      lag_ms: packets ? lagMs / packets : 0,
      lag_max_ms: lagMaxMs,
    });
  }, STATS_MS);

  function stop() {
    if (stopped) return;
    stopped = true;
    clearInterval(timer);
    cancelAnimationFrame(drawing);
    socket.onmessage = null;
    socket.close();
    closeDecoder();
    next?.close();
    next = null;
  }

  return stop;
}
