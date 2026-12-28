import { useState, useRef, useCallback, useEffect } from "react";
import { invoke, Channel } from "@tauri-apps/api/core";
import { getCurrentWindow, LogicalSize } from "@tauri-apps/api/window";
import { getCurrentWebviewWindow } from "@tauri-apps/api/webviewWindow";
import type { Device, Settings, FrameEvent, Screen, MacroEvent, PerfStats, EncoderTuning, DevSettings, ShowToast } from "../types";
import { mirroredFingers, spreadFingers, type Fingers, type Point } from "@/lib/pinch";
import { computer, isMac } from "@/lib/os";

interface WebKitGestureEvent extends UIEvent {
  scale: number;
  clientX: number;
  clientY: number;
}

const FRAME_PAD = 8;
const TITLE_H = 36;
const RAIL_W = 32;
export const CHROME_W = FRAME_PAD * 3 + RAIL_W;
export const CHROME_H = FRAME_PAD * 3 + TITLE_H;
export const MIRROR_MIN = new LogicalSize(280 + CHROME_W, 240 + CHROME_H);
const MAX_VIEW = 860;
const PERF_INTERVAL_MS = 1000;
const VIDEO_KIND_CONFIG = 0;
const VIDEO_KIND_KEY = 1;
const VIDEO_HEADER_LEN = 25;
const MAX_TRACKED_DECODES = 300;
/** How long a hardware decoder may go without a picture before software decoding takes over. */
const SOFTWARE_FALLBACK_MS = 4000;
const NO_DECODER = "This computer's web view cannot decode video. Update the operating system and try again";
const NO_H264_DECODER = "This computer cannot decode H.264 video. On Linux, install GStreamer's libav plugin (gstreamer1.0-libav) and try again";
const KEYCODE_A = 29;
/** Android's META_CTRL_ON with META_CTRL_LEFT_ON. */
const META_CTRL = 0x3000;
const WHEEL_PINCH_STEP = 100;
const WHEEL_PINCH_END_MS = 150;
const MIN_PINCH_SCALE = 0.2;
const MAX_PINCH_SCALE = 4.5;
const GESTURE_EVENTS = ["gesturestart", "gesturechange", "gestureend"];
const RECORD_FPS = 30;
const RECORDING_FORMATS = [
  { mime: "video/webm;codecs=vp9", ext: "webm" },
  { mime: "video/webm", ext: "webm" },
  { mime: "video/mp4", ext: "mp4" },
];

interface PerfCounters {
  packets: number;
  bytes: number;
  decoded: number;
  rendered: number;
  dropped: number;
  decodeMsTotal: number;
  decodeSamples: number;
  pipelineMsTotal: number;
  pipelineSamples: number;
  lagMsTotal: number;
  lagMsMax: number;
  screenMsTotal: number;
  screenMsMax: number;
  screenSamples: number;
}

const emptyCounters = (): PerfCounters => ({
  packets: 0,
  bytes: 0,
  decoded: 0,
  rendered: 0,
  dropped: 0,
  decodeMsTotal: 0,
  decodeSamples: 0,
  pipelineMsTotal: 0,
  pipelineSamples: 0,
  lagMsTotal: 0,
  lagMsMax: 0,
  screenMsTotal: 0,
  screenMsMax: 0,
  screenSamples: 0,
});

const epochNow = () => performance.timeOrigin + performance.now();

const SAME_ASPECT_TOLERANCE = 0.02;

export function windowSizeFor(width: number, height: number) {
  const aspect = width / height;
  const viewW = aspect > 1 ? MAX_VIEW : Math.round(MAX_VIEW * aspect);
  const viewH = aspect > 1 ? Math.round(MAX_VIEW / aspect) : MAX_VIEW;
  return new LogicalSize(Math.max(viewW, 280) + CHROME_W, viewH + CHROME_H);
}

function evenSize(n: number) {
  return Math.max(2, Math.round(n / 2) * 2);
}

function drawFitted(target: HTMLCanvasElement, source: CanvasImageSource, sourceW: number, sourceH: number) {
  const ctx = target.getContext("2d");
  if (!ctx) return;
  ctx.fillRect(0, 0, target.width, target.height);
  if (!sourceW || !sourceH) return;
  const scale = Math.min(target.width / sourceW, target.height / sourceH);
  const width = sourceW * scale;
  const height = sourceH * scale;
  ctx.drawImage(source, (target.width - width) / 2, (target.height - height) / 2, width, height);
}

function b64ToBytes(b64: string): Uint8Array {
  const bin = atob(b64);
  const bytes = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) {
    bytes[i] = bin.charCodeAt(i);
  }
  return bytes;
}

interface UseConnectionOptions {
  settings: Settings;
  showToast: ShowToast;
  takeScreenshot: () => void;
  setShowSettings: (fn: (s: boolean) => boolean) => void;
  setThemePref: (fn: (p: "light" | "dark" | "auto") => "light" | "dark" | "auto") => void;
  onToggleAlwaysOnTop: () => void;
  onFrameReceived?: () => void;
  onPacketReceived?: (ptsUs: number) => void;
  onNativeStats?: (fps: number, lagMinMs: number) => void;
  onCodecFallback?: (codec: string) => void;
  onRecordEvent?: (event: MacroEvent) => void;
  /** The phone went away without the user stopping; the reason says why. */
  onDropped?: (reason: string) => void;
  /** The Disconnect menu item, which closes the mirror window. */
  onDisconnectRequested?: () => void;
  /** Window size for a phone screen of this size, when the first frame arrives. */
  initialSize?: (width: number, height: number) => LogicalSize;
  onRecordingSaved?: () => void;
  perfOverlay?: boolean;
  directAdb?: boolean;
  lowLatency?: boolean;
  encoderTuning?: EncoderTuning;
  anotherServer?: boolean;
  nativeVideo?: boolean;
  networkStream?: boolean;
  clipboardSync?: boolean;
}

export function useConnection(opts: UseConnectionOptions) {
  const { showToast } = opts;
  const [screen, setScreen] = useState<Screen>("welcome");
  const [connectedDevice, setConnectedDevice] = useState<Device | null>(null);
  const [connectingSerial, setConnectingSerial] = useState<string | null>(null);
  const [deviceSize, setDeviceSize] = useState({ width: 1080, height: 1920 });
  const [muted, setMutedState] = useState(false);
  const [recording, setRecording] = useState(false);
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const decoderRef = useRef<VideoDecoder | null>(null);
  const pendingFrame = useRef<VideoFrame | null>(null);
  const rafId = useRef<number>(0);
  const isMouseDownRef = useRef(false);
  const reconnectTimer = useRef<ReturnType<typeof setTimeout> | null>(null);
  const isReconnecting = useRef(false);
  const mutedRef = useRef(false);
  mutedRef.current = muted;
  const recorderRef = useRef<MediaRecorder | null>(null);
  /** Settles once the last recording has been written, so a closing window can wait for it. */
  const recordingSaved = useRef<Promise<void>>(Promise.resolve());
  const recordCanvas = useRef<HTMLCanvasElement | null>(null);
  const recordDecoder = useRef<VideoDecoder | null>(null);
  const recordAwaitingKey = useRef(true);
  const recordWarned = useRef(false);
  const onRecordingSavedRef = useRef(opts.onRecordingSaved);
  onRecordingSavedRef.current = opts.onRecordingSaved;
  const nativeSize = useRef({ width: 1080, height: 1920 });
  const displaySizeRef = useRef({ width: 1080, height: 1920 });
  const resizeSnapTimer = useRef<ReturnType<typeof setTimeout> | null>(null);
  const isProgrammaticResize = useRef(false);
  const connectionGen = useRef(0);
  const pendingPackets = useRef<EncodedVideoChunk[]>([]);
  const awaitingKeyFrame = useRef(true);
  const [streamReady, setStreamReady] = useState(false);
  const [streamConfigured, setStreamConfigured] = useState(false);
  const [latencyMs, setLatencyMs] = useState<number | null>(null);
  const [failure, setFailure] = useState<string | null>(null);
  const streamReadyRef = useRef(false);
  const perfCounters = useRef<PerfCounters>(emptyCounters());
  const decodeStarts = useRef(new Map<number, number>());
  const recvTimes = useRef(new Map<number, number>());
  const captureTimes = useRef(new Map<number, number>());
  const lagBaseline = useRef<{ offset: number; lastPts: number } | null>(null);
  const codecRef = useRef("");
  const [perfStats, setPerfStats] = useState<PerfStats | null>(null);
  const directAdbRef = useRef(!!opts.directAdb);
  directAdbRef.current = !!opts.directAdb;
  const lowLatencyRef = useRef(!!opts.lowLatency);
  lowLatencyRef.current = !!opts.lowLatency;
  const encoderTuningRef = useRef<EncoderTuning>(opts.encoderTuning ?? "default");
  encoderTuningRef.current = opts.encoderTuning ?? "default";
  const anotherServerRef = useRef(!!opts.anotherServer);
  anotherServerRef.current = !!opts.anotherServer;
  const nativeVideoRef = useRef(!!opts.nativeVideo);
  nativeVideoRef.current = !!opts.nativeVideo;
  const networkStreamRef = useRef(opts.networkStream !== false);
  networkStreamRef.current = opts.networkStream !== false;
  const clipboardSyncRef = useRef(opts.clipboardSync !== false);
  clipboardSyncRef.current = opts.clipboardSync !== false;
  const settingsRef = useRef(opts.settings);
  settingsRef.current = opts.settings;
  const nativeVideoFailed = useRef(false);
  const [nativeActive, setNativeActive] = useState(false);
  const nativeActiveRef = useRef(false);
  nativeActiveRef.current = nativeActive;
  const perfOverlayRef = useRef(!!opts.perfOverlay);
  perfOverlayRef.current = !!opts.perfOverlay;
  const videoSocketRef = useRef<WebSocket | null>(null);
  const videoSocketFailed = useRef(false);
  const frameDrawnRef = useRef<(() => void) | null>(null);
  const reconnectRef = useRef<((device: Device, s: Settings) => void) | null>(null);

  const closeVideoSocket = useCallback(() => {
    const ws = videoSocketRef.current;
    videoSocketRef.current = null;
    if (ws) {
      ws.onmessage = null;
      ws.onerror = null;
      ws.close();
    }
  }, []);

  const cleanupDecoder = useCallback(() => {
    if (rafId.current) {
      cancelAnimationFrame(rafId.current);
      rafId.current = 0;
    }
    if (pendingFrame.current) {
      pendingFrame.current.close();
      pendingFrame.current = null;
    }
    if (decoderRef.current && decoderRef.current.state !== "closed") {
      decoderRef.current.close();
    }
    decoderRef.current = null;
    pendingPackets.current = [];
    awaitingKeyFrame.current = true;
  }, []);

  const closeRecordDecoder = useCallback(() => {
    const decoder = recordDecoder.current;
    recordDecoder.current = null;
    if (decoder && decoder.state !== "closed") decoder.close();
  }, []);

  const stopRecording = useCallback(() => {
    const recorder = recorderRef.current;
    recorderRef.current = null;
    recordCanvas.current?.remove();
    recordCanvas.current = null;
    closeRecordDecoder();
    setRecording(false);
    if (recorder && recorder.state !== "inactive") recorder.stop();
    invoke("set_record_feed", { enabled: false }).catch(() => { });
  }, [closeRecordDecoder]);

  const handleRecordConfig = useCallback((codec: string, description: Uint8Array) => {
    closeRecordDecoder();
    if (!recordCanvas.current) return;
    const decoder: VideoDecoder = new VideoDecoder({
      output: (frame: VideoFrame) => {
        const target = recordCanvas.current;
        if (target) drawFitted(target, frame, frame.displayWidth, frame.displayHeight);
        frame.close();
      },
      error: (e: DOMException) => {
        console.error("Recording decoder error:", e);
        if (recordDecoder.current === decoder) recordDecoder.current = null;
        if (recordWarned.current) return;
        recordWarned.current = true;
        const hevc = codec.startsWith("hev1") || codec.startsWith("hvc1");
        showToast("The recording has no picture", "error", {
          detail: hevc ? `This ${computer} cannot decode H.265 for recording. Switch the codec to H.264 in Settings, then record again` : e.message,
        });
      },
    });
    decoder.configure({ codec, description, hardwareAcceleration: "prefer-hardware", optimizeForLatency: true });
    recordDecoder.current = decoder;
    recordAwaitingKey.current = true;
  }, [closeRecordDecoder, showToast]);

  const feedRecordPacket = useCallback((key: boolean, timestamp: number, data: Uint8Array) => {
    const decoder = recordDecoder.current;
    if (!decoder || decoder.state !== "configured") return;
    if (recordAwaitingKey.current) {
      if (!key) return;
      recordAwaitingKey.current = false;
    }
    try {
      decoder.decode(new EncodedVideoChunk({ type: key ? "key" : "delta", timestamp, data }));
    } catch (e) {
      console.error("Recording decode failed:", e);
      recordAwaitingKey.current = true;
    }
  }, []);

  const setMuted = useCallback(async (m: boolean) => {
    setMutedState(m);
    try { await invoke("set_muted", { muted: m }); } catch { }
  }, []);

  const feedChunk = useCallback((chunk: EncodedVideoChunk) => {
    const decoder = decoderRef.current;
    if (!decoder || decoder.state !== "configured") return;
    if (awaitingKeyFrame.current) {
      if (chunk.type !== "key") return;
      awaitingKeyFrame.current = false;
    }
    try {
      if (decodeStarts.current.size > MAX_TRACKED_DECODES) decodeStarts.current.clear();
      decodeStarts.current.set(chunk.timestamp, performance.now());
      decoder.decode(chunk);
    } catch (e) {
      console.error("Decode failed:", e);
      awaitingKeyFrame.current = true;
    }
  }, []);

  const connectToDevice = useCallback(async (device: Device, s: Settings, silent = false, dev?: DevSettings) => {
    if (dev) {
      directAdbRef.current = dev.directAdb;
      lowLatencyRef.current = dev.lowLatency;
      encoderTuningRef.current = dev.encoderTuning;
      anotherServerRef.current = dev.anotherServer;
      nativeVideoRef.current = dev.nativeVideo;
      networkStreamRef.current = dev.networkStream;
      perfOverlayRef.current = dev.perfOverlay;
    }
    if (!silent && reconnectTimer.current) clearTimeout(reconnectTimer.current);
    if (!silent) {
      stopRecording();
      setMutedState(false);
    }
    const gen = ++connectionGen.current;
    const keepLastFrame = silent && streamReadyRef.current;
    if (!keepLastFrame) {
      streamReadyRef.current = false;
      setStreamReady(false);
    }
    setConnectingSerial(device.serial);
    setFailure(null);
    if (!keepLastFrame) {
      setStreamConfigured(false);
      setLatencyMs(null);
    }
    cleanupDecoder();
    closeVideoSocket();
    const lowLatency = lowLatencyRef.current && !videoSocketFailed.current;
    const anotherServer = anotherServerRef.current;
    try {
      const resizeToFrame = (canvas: HTMLCanvasElement, width: number, height: number) => {
        if (canvas.width === width && canvas.height === height) return;
        canvas.width = width;
        canvas.height = height;
        if (nativeSize.current.width === width && nativeSize.current.height === height) return;
        const previous = nativeSize.current;
        nativeSize.current = { width, height };
        displaySizeRef.current = { width, height };
        invoke("update_screen_size", { width, height });
        setDeviceSize({ width, height });
        if (previous.width > 0 && Math.abs(previous.width / previous.height - width / height) < SAME_ASPECT_TOLERANCE) return;
        isProgrammaticResize.current = true;
        getCurrentWindow().setSize(windowSizeFor(width, height)).finally(() => {
          isProgrammaticResize.current = false;
        });
      };

      const markStreamReady = () => {
        if (!streamReadyRef.current) {
          streamReadyRef.current = true;
          setStreamReady(true);
        }
      };

      const handleConfig = (codec: string, descBytes: Uint8Array) => {
        cleanupDecoder();
        setStreamConfigured(true);
        codecRef.current = codec;
        if (typeof VideoDecoder === "undefined") {
          setFailure(NO_DECODER);
          return;
        }
        const hardware: VideoDecoderConfig = {
          codec,
          description: descBytes,
          hardwareAcceleration: "prefer-hardware",
          ...(lowLatency ? { optimizeForLatency: true } : {}),
        };
        const software: VideoDecoderConfig = { ...hardware, hardwareAcceleration: "prefer-software" };
        let config = hardware;
        let decodedAny = false;

        // Some hardware decoders accept a phone's stream but never output a picture, or keep
        // failing on it, leaving a black screen while taps still work. Software decoding plays it.
        const switchToSoftware = () => {
          if (config === software || gen !== connectionGen.current) return false;
          console.warn("Hardware decoding produced no picture, switching to software decoding");
          config = software;
          const previous = decoderRef.current;
          if (previous && previous.state !== "closed") previous.close();
          const decoder = createDecoder();
          decoder.configure(config);
          decoderRef.current = decoder;
          awaitingKeyFrame.current = true;
          if (anotherServer) invoke("request_key_frame").catch(() => { });
          return true;
        };

        const createDecoder = (): VideoDecoder => {
          const decoder: VideoDecoder = new VideoDecoder({
            output: (frame: VideoFrame) => {
              decodedAny = true;
              opts.onFrameReceived?.();
              const counters = perfCounters.current;
              counters.decoded++;
              const started = decodeStarts.current.get(frame.timestamp);
              if (started !== undefined) {
                decodeStarts.current.delete(frame.timestamp);
                counters.decodeMsTotal += performance.now() - started;
                counters.decodeSamples++;
              }
              if (pendingFrame.current) {
                counters.dropped++;
                pendingFrame.current.close();
              }
              pendingFrame.current = frame;
              if (!rafId.current) {
                const draw = () => {
                  rafId.current = 0;
                  const f = pendingFrame.current;
                  if (!f) return;
                  const canvas = canvasRef.current;
                  if (!canvas) {
                    rafId.current = requestAnimationFrame(draw);
                    return;
                  }
                  pendingFrame.current = null;
                  resizeToFrame(canvas, f.displayWidth, f.displayHeight);
                  const ctx = canvas.getContext("2d");
                  if (ctx) ctx.drawImage(f, 0, 0);
                  if (recordCanvas.current) drawFitted(recordCanvas.current, f, f.displayWidth, f.displayHeight);
                  frameDrawnRef.current?.();
                  const captureMs = captureTimes.current.get(f.timestamp);
                  if (captureMs !== undefined) {
                    captureTimes.current.delete(f.timestamp);
                    const screenMs = epochNow() - captureMs;
                    perfCounters.current.screenMsTotal += screenMs;
                    perfCounters.current.screenSamples++;
                    if (screenMs > perfCounters.current.screenMsMax) perfCounters.current.screenMsMax = screenMs;
                  }
                  const recvMs = recvTimes.current.get(f.timestamp);
                  if (recvMs !== undefined) {
                    recvTimes.current.delete(f.timestamp);
                    perfCounters.current.pipelineMsTotal += epochNow() - recvMs;
                    perfCounters.current.pipelineSamples++;
                  }
                  f.close();
                  perfCounters.current.rendered++;
                  markStreamReady();
                };
                draw();
              }
            },
            error: (e: DOMException) => {
              console.error("Decoder error:", e);
              if (gen !== connectionGen.current) return;
              if (!decodedAny && switchToSoftware()) return;
              decoderRef.current = null;
              awaitingKeyFrame.current = true;
              if (anotherServer) invoke("request_key_frame").catch(() => { });
              const fresh = createDecoder();
              fresh.configure(config);
              decoderRef.current = fresh;
            },
          });
          return decoder;
        };
        (async () => {
          if (!(await VideoDecoder.isConfigSupported(hardware)).supported) {
            if (!(await VideoDecoder.isConfigSupported(software)).supported) {
              if (gen !== connectionGen.current) return;
              // H.265 falls back to H.264; with no H.264 decoder either, a reconnect would loop.
              if (codec.startsWith("avc1")) setFailure(NO_H264_DECODER);
              else opts.onCodecFallback?.("h264");
              return;
            }
            config = software;
          }
          if (gen !== connectionGen.current) return;
          const decoder = createDecoder();
          decoder.configure(config);
          decoderRef.current = decoder;
          const queued = pendingPackets.current;
          pendingPackets.current = [];
          for (const chunk of queued) feedChunk(chunk);
          setTimeout(() => { if (!decodedAny && decoderRef.current) switchToSoftware(); }, SOFTWARE_FALLBACK_MS);
        })().catch((e) => console.error("Could not set up the video decoder:", e));
      };

      const handlePacket = (key: boolean, timestamp: number, recvMs: number, captureMs: number | null, data: Uint8Array) => {
        const chunk = new EncodedVideoChunk({
          type: key ? "key" : "delta",
          timestamp,
          data,
        });
        opts.onPacketReceived?.(timestamp);
        if (recvTimes.current.size > MAX_TRACKED_DECODES) recvTimes.current.clear();
        recvTimes.current.set(timestamp, recvMs);
        if (captureMs !== null && Number.isFinite(captureMs)) {
          if (captureTimes.current.size > MAX_TRACKED_DECODES) captureTimes.current.clear();
          captureTimes.current.set(timestamp, captureMs);
        }
        const offset = recvMs - timestamp / 1000;
        const base = lagBaseline.current;
        if (!base || timestamp < base.lastPts || offset < base.offset) {
          lagBaseline.current = { offset, lastPts: timestamp };
        } else {
          base.lastPts = timestamp;
        }
        const lag = offset - lagBaseline.current!.offset;
        perfCounters.current.lagMsTotal += lag;
        if (lag > perfCounters.current.lagMsMax) perfCounters.current.lagMsMax = lag;
        perfCounters.current.packets++;
        perfCounters.current.bytes += chunk.byteLength;
        if (!decoderRef.current) {
          if (chunk.type === "key") pendingPackets.current = [chunk];
          else if (pendingPackets.current.length > 0) pendingPackets.current.push(chunk);
          return;
        }
        feedChunk(chunk);
      };

      const channel = new Channel<FrameEvent>();
      channel.onmessage = (msg) => {
        if (gen !== connectionGen.current) return;
        if (msg.event === "config") {
          handleConfig(msg.data.codec, b64ToBytes(msg.data.description));
        } else if (msg.event === "packet") {
          handlePacket(msg.data.key, msg.data.timestamp, msg.data.recv_ms, msg.data.capture_ms, b64ToBytes(msg.data.data));
        } else if (msg.event === "record_config") {
          handleRecordConfig(msg.data.codec, b64ToBytes(msg.data.description));
        } else if (msg.event === "record_packet") {
          feedRecordPacket(msg.data.key, msg.data.timestamp, b64ToBytes(msg.data.data));
        } else if (msg.event === "native_failed") {
          nativeVideoFailed.current = true;
          isReconnecting.current = true;
          reconnectRef.current?.(device, settingsRef.current);
        } else if (msg.event === "native_size") {
          const canvas = canvasRef.current;
          if (canvas) resizeToFrame(canvas, msg.data.width, msg.data.height);
          markStreamReady();
        } else if (msg.event === "native_stats") {
          opts.onNativeStats?.(msg.data.fps, msg.data.lag_min_ms);
          if (msg.data.screen_ms > 0) setLatencyMs(msg.data.screen_ms);
          if (!perfOverlayRef.current) return;
          const canvas = canvasRef.current;
          invoke("log_perf", { stats: { renderer: "native", ...msg.data } }).catch(() => { });
          setPerfStats({
            renderFps: msg.data.fps,
            decodeFps: msg.data.fps,
            packetsPerSec: msg.data.fps,
            dropped: 0,
            bitrateKbps: msg.data.kbps,
            decodeMs: msg.data.decode_ms,
            pipelineMs: msg.data.decode_ms,
            deviceLagMs: msg.data.lag_ms,
            deviceLagMaxMs: msg.data.lag_max_ms,
            screenMs: msg.data.screen_ms,
            screenMaxMs: msg.data.screen_max_ms,
            decodeQueue: 0,
            width: canvas?.width ?? 0,
            height: canvas?.height ?? 0,
            codec: "native",
          });
        } else if (msg.event === "disconnected") {
          cleanupDecoder();
          closeVideoSocket();
          if (!isReconnecting.current) {
            stopRecording();
            setMutedState(false);
            setConnectedDevice(null);
            setScreen("welcome");
            setNativeActive(false);
            opts.onDropped?.(msg.data.reason);
          }
        }
      };

      const { adaptive: _, ...streamSettings } = s;
      const clipboardSync = clipboardSyncRef.current;
      const [width, height, videoUrl, native] = await invoke<[number, number, string | null, boolean]>("connect_device", {
        serial: device.serial,
        onFrame: channel,
        settings: {
          ...streamSettings,
          direct_adb: directAdbRef.current,
          low_latency: lowLatency,
          encoder_tuning: encoderTuningRef.current,
          another_server: anotherServer,
          native_video: nativeVideoRef.current && !nativeVideoFailed.current,
          network_stream: networkStreamRef.current,
          clipboard_sync: clipboardSync,
        },
      });
      if (gen !== connectionGen.current) return;
      setNativeActive(native);
      if (silent && mutedRef.current) invoke("set_muted", { muted: true }).catch(() => { });
      if (videoUrl) {
        const ws = new WebSocket(videoUrl);
        ws.binaryType = "arraybuffer";
        ws.onmessage = (e: MessageEvent<ArrayBuffer>) => {
          if (gen !== connectionGen.current) return;
          receivedVideo = true;
          const buf = e.data;
          const view = new DataView(buf);
          const kind = view.getUint8(0);
          if (kind === VIDEO_KIND_CONFIG) {
            const codecLen = view.getUint8(1);
            const codec = new TextDecoder().decode(new Uint8Array(buf, 2, codecLen));
            handleConfig(codec, new Uint8Array(buf, 2 + codecLen));
          } else {
            const timestamp = Number(view.getBigUint64(1));
            const recvMs = view.getFloat64(9);
            const captureMs = view.getFloat64(17);
            handlePacket(kind === VIDEO_KIND_KEY, timestamp, recvMs, captureMs, new Uint8Array(buf, VIDEO_HEADER_LEN));
          }
        };
        let receivedVideo = false;
        ws.onerror = () => {
          if (gen !== connectionGen.current || receivedVideo) return;
          console.warn("Video WebSocket failed, falling back to IPC");
          videoSocketFailed.current = true;
          isReconnecting.current = true;
          reconnectRef.current?.(device, s);
        };
        videoSocketRef.current = ws;
      }
      nativeSize.current = { width, height };
      displaySizeRef.current = { width, height };
      setDeviceSize({ width, height });
      setConnectedDevice(device);
      setScreen("another");

      if (!silent) {
        isProgrammaticResize.current = true;
        await getCurrentWindow().setSize((opts.initialSize ?? windowSizeFor)(width, height));
        isProgrammaticResize.current = false;
      }
      // The setting can change while the phone is still connecting.
      if (gen === connectionGen.current && clipboardSyncRef.current !== clipboardSync) {
        isReconnecting.current = true;
        reconnectRef.current?.(device, settingsRef.current);
      }
    } catch (e) {
      if (!silent) setFailure(`${e}`);
      else if (gen === connectionGen.current) {
        streamReadyRef.current = false;
        setStreamReady(false);
        showToast("Could not reconnect", "error", { detail: `${e}` });
      }
    } finally {
      if (gen === connectionGen.current) {
        setConnectingSerial(null);
        isReconnecting.current = false;
      }
    }
  }, [showToast, cleanupDecoder, feedChunk, closeVideoSocket, stopRecording, handleRecordConfig, feedRecordPacket]);
  reconnectRef.current = (device, s) => { connectToDevice(device, s, true); };

  const disconnect = useCallback(async () => {
    connectionGen.current++;
    isReconnecting.current = false;
    cleanupDecoder();
    closeVideoSocket();
    stopRecording();
    setMutedState(false);
    try { await invoke("disconnect_device"); } catch { }
    setConnectedDevice(null);
    setScreen("welcome");
    setNativeActive(false);
  }, [cleanupDecoder, closeVideoSocket, stopRecording]);

  const scheduleReconnect = useCallback((s: Settings) => {
    if (reconnectTimer.current) clearTimeout(reconnectTimer.current);
    reconnectTimer.current = setTimeout(() => {
      if (connectedDevice) {
        isReconnecting.current = true;
        connectToDevice(connectedDevice, s, true);
      }
    }, 800);
  }, [connectedDevice, connectToDevice]);

  const toggleRecording = useCallback(() => {
    if (recorderRef.current) {
      stopRecording();
      return;
    }
    const source = canvasRef.current;
    if (!source) return;
    const format = RECORDING_FORMATS.find((f) => MediaRecorder.isTypeSupported(f.mime));
    if (!format) {
      showToast("Could not record the screen", "error", { detail: `This ${computer} cannot encode video for recording` });
      return;
    }
    const target = document.createElement("canvas");
    target.width = evenSize(source.width);
    target.height = evenSize(source.height);
    target.setAttribute("aria-hidden", "true");
    target.style.cssText = "position:fixed;left:-100000px;top:0;pointer-events:none";
    document.body.appendChild(target);
    drawFitted(target, source, source.width, source.height);
    const chunks: Blob[] = [];
    const recorder = new MediaRecorder(target.captureStream(RECORD_FPS), { mimeType: format.mime });
    recorder.ondataavailable = (e) => {
      if (e.data.size > 0) chunks.push(e.data);
    };
    let markSaved = () => { };
    recordingSaved.current = new Promise<void>((resolve) => { markSaved = resolve; });
    recorder.onstop = async () => {
      try {
        await saveRecording();
      } finally {
        markSaved();
      }
    };
    const saveRecording = async () => {
      const blob = new Blob(chunks, { type: format.mime.split(";")[0] });
      const filename = `recording-${Date.now()}.${format.ext}`;
      const savePath = localStorage.getItem("save_path");
      if (savePath) {
        try {
          const bytes = new Uint8Array(await blob.arrayBuffer());
          const path = String.fromCharCode(...new TextEncoder().encode(`${savePath}/${filename}`));
          await invoke("save_bytes", bytes, { headers: { path: btoa(path) } });
          onRecordingSavedRef.current?.();
          showToast("Recording saved", "success");
          return;
        } catch { }
      }
      const url = URL.createObjectURL(blob);
      const link = document.createElement("a");
      link.href = url;
      link.download = filename;
      link.click();
      URL.revokeObjectURL(url);
      showToast("Recording saved", "success");
    };
    recordCanvas.current = target;
    recorderRef.current = recorder;
    recorder.start(100);
    setRecording(true);
    recordWarned.current = false;
    invoke("set_record_feed", { enabled: true }).catch(() => { });
    if (anotherServerRef.current) invoke("request_key_frame").catch(() => { });
  }, [showToast, stopRecording]);

  /** Stops a recording in progress and resolves once its file is saved. */
  const finishRecording = useCallback(async () => {
    if (recorderRef.current) stopRecording();
    await recordingSaved.current;
  }, [stopRecording]);

  const pressButton = useCallback(async (button: string) => {
    opts.onRecordEvent?.({ type: "button", button });
    try { await invoke("press_button", { button }); } catch { }
  }, []);

  const pinchDragRef = useRef(false);
  const wheelPinch = useRef<{ center: Point; scale: number; end: ReturnType<typeof setTimeout> | undefined } | null>(null);

  const sendPinch = useCallback((action: string, fingers: Fingers) => {
    opts.onRecordEvent?.({ type: "pinch", action, fingers });
    invoke("send_pinch", { action, fingers }).catch(() => { });
  }, [opts.onRecordEvent]);

  /** Chromium and WebKitGTK report a trackpad pinch as wheel events with Ctrl held, without a start or an end. */
  const pinchWithWheel = (center: Point, deltaY: number) => {
    let pinch = wheelPinch.current;
    if (!pinch) {
      pinch = { center, scale: 1, end: undefined };
      wheelPinch.current = pinch;
      sendPinch("down", spreadFingers(center, 1));
    }
    clearTimeout(pinch.end);
    pinch.scale = Math.min(Math.max(pinch.scale * Math.exp(-deltaY / WHEEL_PINCH_STEP), MIN_PINCH_SCALE), MAX_PINCH_SCALE);
    const { scale } = pinch;
    sendPinch("move", spreadFingers(pinch.center, scale));
    pinch.end = setTimeout(() => {
      wheelPinch.current = null;
      sendPinch("up", spreadFingers(pinch.center, scale));
    }, WHEEL_PINCH_END_MS);
  };

  // WebKit on macOS reports a trackpad pinch through its own gesture events, which React does not know.
  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas || screen !== "another") return;
    let center: Point | null = null;
    const onGesture = (event: Event) => {
      event.preventDefault();
      const e = event as WebKitGestureEvent;
      if (e.type === "gesturestart") {
        const rect = canvas.getBoundingClientRect();
        center = [(e.clientX - rect.left) / rect.width, (e.clientY - rect.top) / rect.height];
        sendPinch("down", spreadFingers(center, 1));
      } else if (center) {
        sendPinch(e.type === "gestureend" ? "up" : "move", spreadFingers(center, e.scale));
        if (e.type === "gestureend") center = null;
      }
    };
    for (const type of GESTURE_EVENTS) canvas.addEventListener(type, onGesture);
    return () => {
      for (const type of GESTURE_EVENTS) canvas.removeEventListener(type, onGesture);
    };
  }, [screen, failure, sendPinch]);

  const handleCanvasMouseEvent = async (e: React.MouseEvent<HTMLCanvasElement>, action: string) => {
    if (!connectedDevice) return;
    const canvas = canvasRef.current;
    if (!canvas) return;
    const rect = canvas.getBoundingClientRect();
    const x = (e.clientX - rect.left) / rect.width;
    const y = (e.clientY - rect.top) / rect.height;
    if (action === "down") pinchDragRef.current = isMac ? e.metaKey : e.ctrlKey;
    if (pinchDragRef.current) {
      sendPinch(action, mirroredFingers([x, y]));
      return;
    }
    opts.onRecordEvent?.({ type: "touch", action, x, y });
    try { await invoke("send_touch", { action, x, y }); } catch { }
  };

  const handleWheel = async (e: React.WheelEvent<HTMLCanvasElement>) => {
    if (!connectedDevice) return;
    const canvas = canvasRef.current;
    if (!canvas) return;
    const rect = canvas.getBoundingClientRect();
    const x = (e.clientX - rect.left) / rect.width;
    const y = (e.clientY - rect.top) / rect.height;
    if (e.ctrlKey) {
      pinchWithWheel([x, y], e.deltaY);
      return;
    }
    const dy = e.deltaY > 0 ? -1 : 1;
    opts.onRecordEvent?.({ type: "scroll", x, y, dx: 0, dy });
    try { await invoke("send_scroll", { x, y, dx: 0, dy }); } catch { }
  };

  const pasteToPhone = useCallback(async () => {
    try {
      const text = await invoke<string | null>("paste_clipboard");
      if (text) opts.onRecordEvent?.({ type: "text", text });
    } catch (e) {
      showToast("Could not paste on the phone", "error", { detail: `${e}` });
    }
  }, [opts.onRecordEvent, showToast]);

  const copyFromPhone = useCallback(async (cut = false) => {
    opts.onRecordEvent?.({ type: "copy", cut });
    try {
      await invoke("copy_selection", { cut });
    } catch (e) {
      showToast("Could not copy from the phone", "error", { detail: `${e}` });
    }
  }, [opts.onRecordEvent, showToast]);

  const pressKey = useCallback(async (keycode: number, meta = 0) => {
    opts.onRecordEvent?.({ type: "key", keycode, action: "down", meta });
    opts.onRecordEvent?.({ type: "key", keycode, action: "up", meta });
    try {
      await invoke("send_key", { keycode, action: "down", meta });
      await invoke("send_key", { keycode, action: "up", meta });
    } catch { }
  }, [opts.onRecordEvent]);

  const selectAll = useCallback(() => pressKey(KEYCODE_A, META_CTRL), [pressKey]);

  const composingRef = useRef(false);

  const handleCompositionStart = () => { composingRef.current = true; };
  const handleCompositionEnd = async (e: React.CompositionEvent) => {
    composingRef.current = false;
    if (!connectedDevice || !e.data) return;
    opts.onRecordEvent?.({ type: "text", text: e.data });
    try { await invoke("send_text", { text: e.data }); } catch { }
  };

  const handleKeyDown = async (e: React.KeyboardEvent) => {
    if (!connectedDevice) return;
    if (composingRef.current || e.key === "Dead") return;
    e.preventDefault();
    // AltGr, which types ą, ł or € on Windows, reports Ctrl as held, so it must not count as a shortcut.
    const shortcut = (e.ctrlKey || e.metaKey) && !e.getModifierState("AltGraph");
    if (e.key.length === 1 && !shortcut) {
      opts.onRecordEvent?.({ type: "text", text: e.key });
      try { await invoke("send_text", { text: e.key }); } catch { }
    } else {
      const keyMap: Record<string, number> = {
        Enter: 66, Backspace: 67, Delete: 112,
        ArrowUp: 19, ArrowDown: 20, ArrowLeft: 21, ArrowRight: 22,
        Escape: 111, Tab: 61,
      };
      const keycode = keyMap[e.key];
      if (keycode) await pressKey(keycode);
    }
  };

  useEffect(() => {
    if (screen !== "another") return;
    let cancelled = false;
    const win = getCurrentWindow();
    const resizeUnlisten = win.onResized(() => {
      if (isProgrammaticResize.current || cancelled) return;
      if (resizeSnapTimer.current) clearTimeout(resizeSnapTimer.current);
      resizeSnapTimer.current = setTimeout(() => {
        void (async () => {
          if (cancelled || isProgrammaticResize.current) return;
          try {
            const factor = await win.scaleFactor();
            const inner = await win.innerSize();
            const logical = inner.toLogical(factor);
            const cw = logical.width - CHROME_W;
            const ch = logical.height - CHROME_H;
            if (ch < 200 || cw < 240) return;
            const { width: dw, height: dh } = displaySizeRef.current;
            const targetAspect = dw / dh;
            const currentAspect = cw / ch;
            if (Math.abs(currentAspect - targetAspect) < 0.01) return;
            let newW: number;
            let newH: number;
            if (currentAspect > targetAspect) {
              newH = ch;
              newW = Math.floor(ch * targetAspect);
            } else {
              newW = cw;
              newH = Math.floor(cw / targetAspect);
            }
            newW = Math.min(Math.max(newW, 280), cw);
            newH = Math.min(Math.max(newH, 240), ch);
            isProgrammaticResize.current = true;
            await win.setSize(new LogicalSize(newW + CHROME_W, newH + CHROME_H));
            isProgrammaticResize.current = false;
          } catch {
            isProgrammaticResize.current = false;
          }
        })();
      }, 120);
    });
    return () => {
      cancelled = true;
      if (resizeSnapTimer.current) clearTimeout(resizeSnapTimer.current);
      void resizeUnlisten.then((fn) => fn());
    };
  }, [screen]);

  useEffect(() => {
    const unlisten = getCurrentWebviewWindow().listen<string>("menu-event", (event) => {
      const id = event.payload;
      if (id === "disconnect") {
        if (opts.onDisconnectRequested) opts.onDisconnectRequested();
        else disconnect();
      } else if (id === "toggle_theme") {
        opts.setThemePref((p) => p === "dark" ? "light" : p === "light" ? "dark" : "light");
      } else if (id === "settings") {
        opts.setShowSettings((s) => !s);
      } else if (id === "screenshot") {
        opts.takeScreenshot();
      } else if (id === "always_on_top") {
        opts.onToggleAlwaysOnTop();
      } else if (["home", "back", "recents", "volume_up", "volume_down", "power"].includes(id)) {
        pressButton(id);
      }
    });
    return () => { unlisten.then((fn) => fn()); };
  }, [opts.takeScreenshot, pressButton, disconnect, opts.setThemePref, opts.setShowSettings]);

  useEffect(() => {
    if (!opts.perfOverlay) setPerfStats(null);
    if (screen !== "another") return;
    perfCounters.current = emptyCounters();
    let last = performance.now();
    const timer = setInterval(() => {
      if (nativeActiveRef.current) return;
      const now = performance.now();
      const secs = (now - last) / 1000;
      last = now;
      const c = perfCounters.current;
      perfCounters.current = emptyCounters();
      const stats: PerfStats = {
        renderFps: Math.round(c.rendered / secs),
        decodeFps: Math.round(c.decoded / secs),
        packetsPerSec: Math.round(c.packets / secs),
        dropped: c.dropped,
        bitrateKbps: Math.round((c.bytes * 8) / secs / 1000),
        decodeMs: c.decodeSamples ? c.decodeMsTotal / c.decodeSamples : 0,
        pipelineMs: c.pipelineSamples ? c.pipelineMsTotal / c.pipelineSamples : 0,
        deviceLagMs: c.packets ? c.lagMsTotal / c.packets : 0,
        deviceLagMaxMs: c.lagMsMax,
        screenMs: c.screenSamples ? c.screenMsTotal / c.screenSamples : 0,
        screenMaxMs: c.screenMsMax,
        decodeQueue: decoderRef.current?.decodeQueueSize ?? 0,
        width: canvasRef.current?.width ?? 0,
        height: canvasRef.current?.height ?? 0,
        codec: codecRef.current,
      };
      if (stats.screenMs > 0) setLatencyMs(stats.screenMs);
      if (!perfOverlayRef.current) return;
      setPerfStats(stats);
      if (c.packets > 0) invoke("log_perf", { stats }).catch(() => { });
    }, PERF_INTERVAL_MS);
    return () => clearInterval(timer);
  }, [opts.perfOverlay, screen]);

  return {
    screen,
    connectedDevice,
    connectingSerial,
    deviceSize,
    streamReady,
    streamConfigured,
    latencyMs,
    failure,
    perfStats,
    nativeActive,
    canvasRef,
    frameDrawnRef,
    decoderRef,
    isMouseDownRef,
    muted,
    recording,
    setMuted,
    toggleRecording,
    finishRecording,
    connectToDevice,
    disconnect,
    scheduleReconnect,
    pressButton,
    pasteToPhone,
    copyFromPhone,
    selectAll,
    handleCanvasMouseEvent,
    handleWheel,
    handleKeyDown,
    handleCompositionStart,
    handleCompositionEnd,
  };
}
