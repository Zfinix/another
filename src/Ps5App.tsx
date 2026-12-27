import { useCallback, useEffect, useRef, useState } from "react";
import { Channel, invoke } from "@tauri-apps/api/core";
import { getCurrentWindow } from "@tauri-apps/api/window";
import { ControllerDialog } from "@/components/ControllerDialog";
import { Icon } from "@/components/Icon";
import { cleanError } from "@/lib/errors";
import { saveMirrorBounds, type MirrorIdentity } from "@/lib/mirror";
import type { Ps5Event } from "@/lib/ps5";
import { heldControls, PS_BUTTON } from "@/lib/ps5Buttons";
import { onStored, store } from "@/lib/sync";
import { useGlass } from "./hooks/useGlass";
import { usePs5Keys } from "./hooks/usePs5Keys";
import { useTheme } from "./hooks/useTheme";
import { useWindowDrag } from "./hooks/useWindowDrag";

type Phase = "connecting" | "waking" | "starting" | "live" | "failed";

interface Stats {
  fps: number;
  decode_ms: number;
  kbps: number;
  lag_ms: number;
  lag_max_ms: number;
}

interface Pace {
  shown_fps: number;
  arrive_jitter_ms: number;
  shown_jitter_ms: number;
  wait_ms: number;
  smooth: boolean;
}

type FrameMessage =
  | { event: "pace_stats"; data: Pace }
  | { event: "native_size"; data: { width: number; height: number } }
  | { event: "native_stats"; data: Stats }
  | { event: "native_failed" }
  | { event: "disconnected"; data: { reason: string } };

const PHASE_LABEL: Record<Exclude<Phase, "live" | "failed">, string> = {
  connecting: "Connecting",
  waking: "Waking the PS5",
  starting: "Starting the stream",
};
const BOUNDS_SAVE_MS = 400;
const TAP_MS = 120;
const NOTICE_MS = 4000;
/** Everyday speech peaks far below full volume. */
const SPEECH_PEAK = 0.25;
const SMOOTH_KEY = "ps5_smooth";

/** One PS5's window. The picture is a native layer behind the page; the helper plays the sound and reads the controller. */
export default function Ps5App({ identity, id }: { identity: MirrorIdentity; id: string }) {
  const [phase, setPhase] = useState<Phase>("connecting");
  const [reason, setReason] = useState("");
  const [size, setSize] = useState({ width: 1920, height: 1080 });
  const [stats, setStats] = useState<Stats | null>(null);
  const [pace, setPace] = useState<Pace | null>(null);
  const [canSmooth, setCanSmooth] = useState(false);
  const [smooth, setSmooth] = useState(() => localStorage.getItem(SMOOTH_KEY) === "true");
  const [mapping, setMapping] = useState(false);
  const { keys } = usePs5Keys();
  const [showStats, setShowStats] = useState(true);
  const [muted, setMuted] = useState(false);
  const [mic, setMic] = useState(false);
  const [micLevel, setMicLevel] = useState(0);
  const [notice, setNotice] = useState("");
  const [fullscreen, setFullscreen] = useState(false);
  const [controller, setController] = useState("");
  const [passcode, setPasscode] = useState<{ incorrect: boolean } | null>(null);
  const [pin, setPin] = useState("");
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const held = useRef(new Set<string>());
  const attempt = useRef(0);

  useWindowDrag();
  useTheme();
  useGlass();

  const connect = useCallback(() => {
    const current = ++attempt.current;
    const latest = (run: () => void) => { if (attempt.current === current) run(); };
    const fail = (why: string) => latest(() => {
      setPhase("failed");
      setReason((known) => known || why);
      setPasscode(null);
    });
    setPhase("connecting");
    setReason("");
    setStats(null);
    setPace(null);
    setMic(false);
    const onFrame = new Channel<FrameMessage>();
    onFrame.onmessage = (message) => latest(() => {
      if (message.event === "native_size") {
        setSize(message.data);
        setPhase("live");
      } else if (message.event === "native_stats") {
        setStats(message.data);
      } else if (message.event === "pace_stats") {
        setPace(message.data);
      } else if (message.event === "native_failed") {
        fail("This Mac could not show the PS5's video");
      }
    });
    const onEvent = new Channel<Ps5Event>();
    onEvent.onmessage = (message) => latest(() => {
      if (message.event === "waking") setPhase("waking");
      else if (message.event === "connected") {
        setPasscode(null);
        setPhase((now) => (now === "live" ? now : "starting"));
      } else if (message.event === "controller") setController(message.name);
      else if (message.event === "mic") {
        setMic(message.on);
        setMicLevel(0);
        setNotice(message.error ?? "");
      } else if (message.event === "mic_level") setMicLevel(message.level);
      else if (message.event === "login_pin") setPasscode({ incorrect: message.incorrect });
      else if (message.event === "quit") fail(message.reason || "The stream ended");
    });
    invoke("ps5_connect", { id, onFrame, onEvent }).catch((e) => fail(cleanError(e)));
  }, [id]);

  const started = useRef(false);
  useEffect(() => {
    if (started.current) return;
    started.current = true;
    connect();
  }, [connect]);

  useEffect(() => {
    const root = document.documentElement;
    root.classList.add("native-video");
    const report = () => {
      const rect = canvasRef.current?.getBoundingClientRect();
      if (rect) invoke("set_native_video_frame", { x: rect.left, y: rect.top, width: rect.width, height: rect.height }).catch(() => { });
    };
    report();
    const observer = new ResizeObserver(report);
    if (canvasRef.current) observer.observe(canvasRef.current);
    window.addEventListener("resize", report);
    return () => {
      observer.disconnect();
      window.removeEventListener("resize", report);
      root.classList.remove("native-video");
    };
  }, [size, fullscreen, phase]);

  const toggleFullscreen = useCallback(async () => {
    const win = getCurrentWindow();
    await win.setFullscreen(!(await win.isFullscreen()));
  }, []);

  const toggleMute = useCallback(() => {
    setMuted((now) => {
      invoke("ps5_mute", { muted: !now }).catch(() => { });
      return !now;
    });
  }, []);

  const toggleMic = useCallback(() => {
    if (phase === "live") invoke("ps5_mic", { on: !mic }).catch(() => { });
  }, [phase, mic]);

  useEffect(() => {
    if (!notice) return;
    const timer = setTimeout(() => setNotice(""), NOTICE_MS);
    return () => clearTimeout(timer);
  }, [notice]);

  useEffect(() => {
    invoke<boolean>("ps5_can_smooth").then(setCanSmooth).catch(() => { });
    return onStored(SMOOTH_KEY, (value) => setSmooth(value === "true"));
  }, []);

  useEffect(() => {
    if (phase === "live" && canSmooth) invoke("ps5_smooth", { on: smooth }).catch(() => { });
  }, [phase, canSmooth, smooth]);

  useEffect(() => {
    invoke("ps5_pause_input", { paused: mapping }).catch(() => { });
  }, [mapping]);

  const toggleSmooth = useCallback(() => {
    if (!canSmooth) return;
    store(SMOOTH_KEY, String(!smooth));
    setSmooth(!smooth);
  }, [canSmooth, smooth]);

  useEffect(() => {
    if (mapping) return;
    const controls = new Set(Object.values(keys));
    const sendHeld = () => { invoke("ps5_keys", { keys: heldControls(held.current, keys) }).catch(() => { }); };
    const release = () => {
      held.current.clear();
      sendHeld();
    };
    const shortcuts: Record<string, () => void> = {
      f: toggleFullscreen,
      m: toggleMute,
      t: toggleMic,
      j: toggleSmooth,
      k: () => setMapping(true),
      i: () => setShowStats((on) => !on),
      d: () => { getCurrentWindow().close(); },
    };
    const onKey = (e: KeyboardEvent) => {
      if (e.target instanceof HTMLInputElement) return;
      const down = e.type === "keydown";
      if (e.metaKey) {
        const run = down && !e.repeat ? shortcuts[e.key.toLowerCase()] : undefined;
        if (run) {
          e.preventDefault();
          run();
        }
        return;
      }
      if (!controls.has(e.code)) return;
      e.preventDefault();
      if (e.repeat) return;
      if (down) held.current.add(e.code);
      else held.current.delete(e.code);
      sendHeld();
    };
    window.addEventListener("keydown", onKey);
    window.addEventListener("keyup", onKey);
    window.addEventListener("blur", release);
    return () => {
      release();
      window.removeEventListener("keydown", onKey);
      window.removeEventListener("keyup", onKey);
      window.removeEventListener("blur", release);
    };
  }, [toggleFullscreen, toggleMute, toggleMic, toggleSmooth, mapping, keys]);

  useEffect(() => {
    const win = getCurrentWindow();
    let timer: ReturnType<typeof setTimeout> | undefined;
    const save = () => {
      win.isFullscreen().then(setFullscreen).catch(() => { });
      clearTimeout(timer);
      timer = setTimeout(async () => {
        try {
          if (await win.isFullscreen()) return;
          const scale = await win.scaleFactor();
          const position = (await win.outerPosition()).toLogical(scale);
          const inner = (await win.innerSize()).toLogical(scale);
          saveMirrorBounds(identity.serial, { x: position.x, y: position.y, width: inner.width, height: inner.height });
        } catch { }
      }, BOUNDS_SAVE_MS);
    };
    const moved = win.onMoved(save);
    const resized = win.onResized(save);
    return () => {
      clearTimeout(timer);
      moved.then((fn) => fn());
      resized.then((fn) => fn());
    };
  }, [identity.serial]);

  const tapPs = () => {
    invoke("ps5_keys", { keys: PS_BUTTON }).catch(() => { });
    setTimeout(() => { invoke("ps5_keys", { keys: 0 }).catch(() => { }); }, TAP_MS);
  };

  const sendPasscode = () => {
    invoke("ps5_login_pin", { pin }).then(() => { setPasscode(null); setPin(""); }).catch(() => { });
  };

  return (
    <div className="app-window flex-col native" style={fullscreen ? { padding: 0 } : undefined}>
      {!fullscreen && (
        <div className="drag relative z-10 flex items-center gap-1 shrink-0" style={{ height: 36 }} data-tauri-drag-region>
          <div className="flex-1 min-w-0 flex items-center gap-2" style={{ paddingLeft: 96 }} data-tauri-drag-region>
            <span className="truncate" style={{ fontWeight: 500 }} data-tauri-drag-region>{identity.title}</span>
            <span className="meta truncate" data-tauri-drag-region>{controller || "No controller, using the keyboard"}</span>
          </div>
          <button type="button" className="icon-button" aria-label="PS button" title="PS button (H)" onClick={tapPs}><Icon name="homeOn" /></button>
          <button type="button" className="icon-button" aria-label="Controller" title="Controller (⌘K)" onClick={() => setMapping(true)}><Icon name="gamesOn" /></button>
          {canSmooth && <button type="button" className={smooth ? "icon-button on" : "icon-button"} aria-label="Smooth motion" aria-pressed={smooth} title="Smooth motion (⌘J). Adds in-between frames and a little delay" onClick={toggleSmooth}><Icon name="sparkle" /></button>}
          <button type="button" className="icon-button" aria-label={muted ? "Unmute" : "Mute"} title={muted ? "Unmute (⌘M)" : "Mute (⌘M)"} onClick={toggleMute}><Icon name={muted ? "speakerMute" : "speaker"} /></button>
          <button type="button" className={mic ? "icon-button on" : "icon-button"} aria-label="Microphone" aria-pressed={mic} disabled={phase !== "live"} title={mic ? "Turn off microphone (⌘T)" : "Turn on microphone (⌘T)"} style={mic ? { boxShadow: `0 0 0 ${(Math.min(1, micLevel / SPEECH_PEAK) * 4).toFixed(1)}px color-mix(in srgb, var(--live) 60%, transparent)`, transition: "box-shadow 100ms linear" } : undefined} onClick={toggleMic}><Icon name={mic ? "mic" : "micOff"} /></button>
          <button type="button" className={showStats ? "icon-button on" : "icon-button"} aria-label="Stream stats" title="Stream stats (⌘I)" onClick={() => setShowStats((on) => !on)}><Icon name={showStats ? "statsOn" : "stats"} /></button>
          <button type="button" className="icon-button" aria-label="Full screen" title="Full screen (⌘F)" onClick={toggleFullscreen}><Icon name="desktopOn" /></button>
        </div>
      )}

      <div className="native-video-frame relative flex-1 min-h-0 min-w-0 flex items-center justify-center overflow-hidden" style={{ borderRadius: fullscreen ? 0 : 12 }}>
        <canvas ref={canvasRef} width={size.width} height={size.height} className="native-video-hole block max-w-full max-h-full object-contain" />

        {phase !== "live" && (
          <div className="t-dark absolute inset-0 flex items-center justify-center p-6" style={{ background: "radial-gradient(120% 70% at 20% 10%, #2b2e35 0%, #17181b 55%, #101012 100%)", color: "var(--foreground)" }}>
            <div className="rise w-full max-w-[400px] flex flex-col gap-4">
              <span className={phase === "failed" ? "gi logo gi--lg g-blue gi--off" : "gi logo gi--lg g-blue"}><Icon name="gamesOn" /></span>
              <div className="flex flex-col gap-1">
                <h2 className="h2">{phase === "failed" ? `${identity.title} disconnected` : identity.title}</h2>
                <span className="meta flex items-center gap-2">
                  {phase === "failed" ? reason : <><span className="spinner" />{PHASE_LABEL[phase]}</>}
                </span>
              </div>
              {passcode && (
                <form className="flex flex-col gap-2" onSubmit={(e) => { e.preventDefault(); sendPasscode(); }}>
                  <label className="label" htmlFor="ps5-passcode">{passcode.incorrect ? "That passcode was wrong. Try again" : "Your PS5 login passcode"}</label>
                  <div className="field"><input id="ps5-passcode" type="password" inputMode="numeric" autoFocus value={pin} onChange={(e) => setPin(e.target.value.replace(/\D/g, ""))} /></div>
                </form>
              )}
              {phase === "failed" && (
                <div className="flex gap-2">
                  <button type="button" className="button button--secondary" onClick={() => getCurrentWindow().close()}>Close</button>
                  <button type="button" className="button button--primary" onClick={connect}>Connect again</button>
                </div>
              )}
            </div>
          </div>
        )}

        {phase === "live" && showStats && stats && (
          <div className="glass mono t-dark absolute pointer-events-none" style={{ top: 8, left: 8, padding: "8px 12px", borderRadius: 16, color: "#fcfcfc", lineHeight: "20px", display: "grid", gridTemplateColumns: "auto auto", columnGap: 16 }}>
            <span style={{ color: "#9f9fa9" }}>fps</span><span className="text-right">{pace?.smooth ? `${stats.fps} → ${pace.shown_fps}` : stats.fps}</span>
            <span style={{ color: "#9f9fa9" }}>decode</span><span className="text-right">{stats.decode_ms.toFixed(1)} ms</span>
            <span style={{ color: "#9f9fa9" }}>bitrate</span><span className="text-right">{(stats.kbps / 1000).toFixed(1)} Mbps</span>
            <span style={{ color: "#9f9fa9" }}>size</span><span className="text-right">{size.width}×{size.height}</span>
            {pace && (
              <>
                <span style={{ color: "#9f9fa9" }}>jitter</span><span className="text-right">{pace.arrive_jitter_ms.toFixed(1)} → {pace.shown_jitter_ms.toFixed(1)} ms</span>
                <span style={{ color: "#9f9fa9" }}>wait</span><span className="text-right">{pace.wait_ms.toFixed(1)} ms</span>
              </>
            )}
          </div>
        )}
        {notice && phase === "live" && (
          <div className="absolute inset-x-0 flex justify-center pointer-events-none" style={{ bottom: 24 }}>
            <div className="glass toast t-dark rise" role="status" style={{ padding: "12px 16px", color: "#fcfcfc" }}>{notice}</div>
          </div>
        )}
      </div>
      <ControllerDialog open={mapping} onClose={() => setMapping(false)} />
    </div>
  );
}
