import { useCallback, useEffect, useRef, useState } from "react";
import { Channel, invoke } from "@tauri-apps/api/core";
import { getCurrentWindow, LogicalSize } from "@tauri-apps/api/window";
import { revealItemInDir } from "@tauri-apps/plugin-opener";
import { Check } from "@/components/Check";
import { ConfirmDialog } from "@/components/ConfirmDialog";
import { ControllerDialog } from "@/components/ControllerDialog";
import { DeviceTile } from "@/components/DeviceTile";
import { GoLiveDialog } from "@/components/GoLiveDialog";
import { Icon } from "@/components/Icon";
import { Clock, LivePanel } from "@/components/LivePanel";
import { Menu, MenuItem, MenuPopup, MenuSeparator } from "@/components/ui/menu";
import { cleanError } from "@/lib/errors";
import { endMessage, LIVE_DEFAULTS, LIVE_KEY, SITES, type LiveEnd, type LiveOptions, type LivePhase } from "@/lib/live";
import { saveMirrorBounds, type MirrorIdentity } from "@/lib/mirror";
import { isMac, saveFolder, shortcut } from "@/lib/os";
import { VIBRATION, type Ps5Event } from "@/lib/ps5";
import { heldControls, PS_BUTTON } from "@/lib/ps5Buttons";
import { announce, onStored, readStoredJson, store } from "@/lib/sync";
import { bestCodec, playWebVideo, type WebCodec } from "@/lib/webVideo";
import { useGlass } from "./hooks/useGlass";
import { usePs5Feel } from "./hooks/usePs5Feel";
import { usePs5Keys } from "./hooks/usePs5Keys";
import { useTheme } from "./hooks/useTheme";
import { useWindowDrag } from "./hooks/useWindowDrag";
import { usePointerIdle } from "./hooks/usePointerIdle";

type Phase = "connecting" | "away" | "waking" | "profile" | "starting" | "live" | "failed";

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
  away: "Reaching your PS5 over the internet",
  waking: "Waking the PS5",
  profile: "Choose your profile on the PS5",
  starting: "Starting the stream",
};
const BOUNDS_SAVE_MS = 400;
const TAP_MS = 120;
/** Bars thinner than this are trimmed off the window. Wider ones come from a shape the player chose. */
const MAX_TRIM = 80;
const NOTICE_MS = 4000;
/** Everyday speech peaks far below full volume. */
const SPEECH_PEAK = 0.25;
const SMOOTH_KEY = "ps5_smooth";
const MIC_SOURCE_KEY = "ps5_mic_source";
const ISOLATION_KEY = "ps5_voice_isolation";
const QUALITY_KEY = "ps5_recording_quality";
const STATS_KEY = "ps5_stats";
const CLIPS_KEY = "ps5_keep_clips";
const QUALITIES = [
  { id: "high", label: "High", size: "1080p, 11 GB an hour" },
  { id: "medium", label: "Medium", size: "1080p, 5.5 GB an hour" },
  { id: "small", label: "Small", size: "720p, 2.8 GB an hour" },
];

/** The space the picture leaves empty beside and above it, in points. */
function barsAround(canvas: HTMLCanvasElement | null): { x: number; y: number } {
  const frame = canvas?.parentElement;
  if (!canvas || !frame) return { x: 0, y: 0 };
  const picture = canvas.getBoundingClientRect(), room = frame.getBoundingClientRect();
  return { x: room.width - picture.width, y: room.height - picture.height };
}

/** One PS5's window. The picture is a native layer behind the page on a Mac and drawn on the canvas elsewhere; the helper plays the sound and reads the controller. */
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
  const { feel } = usePs5Feel();
  const [showStats, setShowStats] = useState(() => localStorage.getItem(STATS_KEY) !== "0");
  const [muted, setMuted] = useState(false);
  const [mic, setMic] = useState(false);
  const [micLevel, setMicLevel] = useState(0);
  const [micMenu, setMicMenu] = useState(false);
  const [micFromMac, setMicFromMac] = useState(() => localStorage.getItem(MIC_SOURCE_KEY) === "mac");
  const [isolation, setIsolation] = useState(() => localStorage.getItem(ISOLATION_KEY));
  const isolated = isolation ? isolation === "true" : micFromMac;
  const [qualityMenu, setQualityMenu] = useState(false);
  const [moreMenu, setMoreMenu] = useState(false);
  const [live, setLive] = useState<LivePhase>("off");
  const [liveSince, setLiveSince] = useState(0);
  const [liveOptions, setLiveOptions] = useState<LiveOptions>(() => readStoredJson(LIVE_KEY, LIVE_DEFAULTS));
  const [liveSetup, setLiveSetup] = useState(false);
  const [livePanel, setLivePanel] = useState(false);
  const [liveSlow, setLiveSlow] = useState(false);
  const [slowNotice, setSlowNotice] = useState(false);
  const [liveMic, setLiveMic] = useState(false);
  const [liveHidden, setLiveHidden] = useState(false);
  const [liveEnd, setLiveEnd] = useState<LiveEnd>("");
  const [leaving, setLeaving] = useState(false);
  const streaming = live === "on" || live === "reconnecting";
  const wasStreaming = useRef(false);
  const recordsLive = useRef(false);
  const [trackpad, setTrackpad] = useState(false);
  const [typing, setTyping] = useState<string | null>(null);
  const playing = trackpad && phase === "live" && !mapping && !micMenu && !qualityMenu && !liveSetup && !livePanel && !leaving && typing === null;
  const [recording, setRecording] = useState(false);
  const [recordingSince, setRecordingSince] = useState(0);
  const [saved, setSaved] = useState("");
  const [quality, setQuality] = useState(() => QUALITIES.find(({ id }) => id === localStorage.getItem(QUALITY_KEY))?.id ?? "high");
  const [keepsClips, setKeepsClips] = useState(() => localStorage.getItem(CLIPS_KEY) !== "0");
  const [notice, setNotice] = useState("");
  const [fullscreen, setFullscreen] = useState(false);
  const [mini, setMini] = useState(false);
  const isMini = useRef(false);
  const bare = fullscreen || mini;
  const [controller, setController] = useState("");
  const [passcode, setPasscode] = useState<{ incorrect: boolean } | null>(null);
  const [pin, setPin] = useState("");
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const held = useRef(new Set<string>());
  const attempt = useRef(0);
  const webCodec = useRef<WebCodec | null>(null);
  const stopWebVideo = useRef(() => { });

  useWindowDrag();
  useTheme();
  useGlass();

  const connect = useCallback(() => {
    const current = ++attempt.current;
    const latest = (run: () => void) => { if (attempt.current === current) run(); };
    const fail = (why: string) => latest(() => {
      setPhase("failed");
      setLive("off");
      setReason((known) => known || why);
      setPasscode(null);
    });
    stopWebVideo.current();
    setPhase("connecting");
    setReason("");
    setStats(null);
    setPace(null);
    setMic(false);
    setTyping(null);
    setRecording(false);
    setLive("off");
    setLivePanel(false);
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
      } else if (message.event === "disconnected") {
        fail(cleanError(message.data.reason));
      }
    });
    const onEvent = new Channel<Ps5Event>();
    onEvent.onmessage = (message) => latest(() => {
      if (message.event === "waking" || message.event === "away") setPhase(message.event);
      else if (message.event === "login_refused") setPhase("profile");
      else if (message.event === "connected") {
        setPasscode(null);
        setPhase((now) => (now === "live" ? now : "starting"));
      } else if (message.event === "controller") setController(message.name);
      else if (message.event === "mic") {
        setMic(message.on);
        setMicLevel(0);
        setNotice(message.error ?? "");
      } else if (message.event === "mic_level") setMicLevel(message.level);
      else if (message.event === "recording") {
        setRecording(message.on);
        if (message.on) setRecordingSince(Date.now());
        setSaved(message.path);
        if (message.path) announce("recordings");
        setNotice(message.error ?? (!message.path ? "" : recordsLive.current ? "Stream ended and recording saved" : "Recording saved"));
        if (!message.on) recordsLive.current = false;
      } else if (message.event === "clip") {
        setSaved(message.path);
        if (message.path) announce("recordings");
        setNotice(message.error ?? "Clip saved");
      } else if (message.event === "live_mic") {
        setLiveMic(message.on);
        if (message.error) setNotice(message.error);
      } else if (message.event === "live") {
        if (message.state === "slow" || message.state === "good") setLiveSlow(message.state === "slow");
        else setLive(message.state);
        if (message.state === "off") setLiveEnd(message.reason);
      } else if (message.event === "keyboard") setTyping(message.open ? message.text : null);
      else if (message.event === "login_pin") setPasscode({ incorrect: message.incorrect });
      else if (message.event === "quit") fail(message.reason || "The stream ended");
    });
    const start = async () => {
      if (!isMac) webCodec.current ??= await bestCodec();
      const url = await invoke<string | null>("ps5_connect", { id, codec: webCodec.current ?? "h265", onFrame, onEvent });
      if (!url || attempt.current !== current) return;
      stopWebVideo.current = playWebVideo({
        url,
        canvas: () => canvasRef.current,
        onSize: (size) => {
          setSize(size);
          setPhase("live");
        },
        onStats: setStats,
        onRefresh: () => { invoke("ps5_refresh").catch(() => { }); },
        onFail: () => {
          if (webCodec.current === "h265") {
            webCodec.current = "h264";
            connectAgain.current();
          } else fail("This computer could not show the PS5's video");
        },
      });
    };
    start().catch((e) => fail(cleanError(e)));
  }, [id]);
  const connectAgain = useRef(connect);
  useEffect(() => { connectAgain.current = connect; }, [connect]);
  useEffect(() => () => stopWebVideo.current(), []);

  const started = useRef(false);
  useEffect(() => {
    if (started.current) return;
    started.current = true;
    connect();
  }, [connect]);

  useEffect(() => {
    if (!isMac) return;
    const root = document.documentElement;
    root.classList.add("native-video");
    const report = () => {
      const rect = canvasRef.current?.getBoundingClientRect();
      const { x, y } = barsAround(canvasRef.current);
      if (rect) invoke("set_native_video_frame", { x: rect.left, y: rect.top, width: rect.width, height: rect.height, rounded: !bare && x < 1 && y < 1 }).catch(() => { });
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
  }, [size, bare, phase]);

  const connected = phase === "starting" || phase === "live";
  useEffect(() => {
    if (!connected) return;
    invoke("ps5_feel", { strength: VIBRATION[feel.vibration].strength, triggers: feel.triggers }).catch(() => { });
    invoke("ps5_swap_view", { on: feel.swapView }).catch(() => { });
  }, [connected, feel]);

  useEffect(() => {
    if (connected) invoke("ps5_keep_clips", { on: keepsClips }).catch(() => { });
  }, [connected, keepsClips]);

  const changeMini = useCallback(async (on: boolean) => {
    if (on === isMini.current) return;
    isMini.current = on;
    try {
      await invoke("ps5_mini", { on });
      setMini(on);
    } catch (e) {
      isMini.current = !on;
      setNotice(cleanError(e));
    }
  }, []);

  const toggleMini = useCallback(() => {
    if (mini || phase === "live") changeMini(!mini);
  }, [mini, phase, changeMini]);

  const needsRoom = mapping || liveSetup || livePanel || leaving || passcode !== null;
  const pointerIdle = usePointerIdle(phase === "live" && !needsRoom && !micMenu && !qualityMenu && !moreMenu && typing === null);
  useEffect(() => {
    if (mini && needsRoom) changeMini(false);
  }, [mini, needsRoom, changeMini]);

  const toggleFullscreen = useCallback(async () => {
    const win = getCurrentWindow();
    await changeMini(false);
    await win.setFullscreen(!(await win.isFullscreen()));
  }, [changeMini]);

  const toggleMute = useCallback(() => {
    setMuted((now) => {
      invoke("ps5_mute", { muted: !now }).catch(() => { });
      return !now;
    });
  }, []);

  const toggleStats = useCallback(() => {
    store(STATS_KEY, showStats ? "0" : "1");
    setShowStats(!showStats);
  }, [showStats]);

  const toggleMic = useCallback(() => {
    if (phase === "live") invoke("ps5_mic", { on: !mic }).catch(() => { });
  }, [phase, mic]);

  const toggleRecording = useCallback(async () => {
    if (phase !== "live") return;
    try {
      const dir = await saveFolder();
      await invoke("ps5_record", { path: recording ? null : `${dir}/recording-${Date.now()}.mp4`, quality });
    } catch (e) {
      setNotice(cleanError(e));
    }
  }, [phase, recording, quality]);

  const saveClip = useCallback(async () => {
    if (phase !== "live" || !keepsClips) return;
    try {
      const dir = await saveFolder();
      await invoke("ps5_clip", { path: `${dir}/clip-${Date.now()}.mp4` });
    } catch (e) {
      setNotice(cleanError(e));
    }
  }, [phase, keepsClips]);

  const changeLive = (options: LiveOptions) => {
    store(LIVE_KEY, JSON.stringify(options));
    setLiveOptions(options);
  };

  const startLive = (key: string | null) => {
    const { site, servers, quality, mic } = liveOptions;
    setLiveEnd("");
    setLive("connecting");
    invoke("ps5_live_start", { site, server: servers?.[site], key, quality, mic }).catch((e) => {
      setLive("off");
      setNotice(cleanError(e));
    });
  };

  const endLive = useCallback(() => {
    setLivePanel(false);
    invoke("ps5_live_stop").catch(() => { });
  }, []);

  useEffect(() => {
    setSlowNotice(liveSlow);
    if (!liveSlow) return;
    const timer = setTimeout(() => setSlowNotice(false), NOTICE_MS);
    return () => clearTimeout(timer);
  }, [liveSlow]);

  const closeLivePanel = useCallback(() => setLivePanel(false), []);

  const hideScreen = (hidden: boolean) => {
    setLiveHidden(hidden);
    invoke("ps5_live_hide", { hidden }).catch(() => { });
  };

  const openLive = useCallback(() => {
    if (phase !== "live") return;
    if (streaming) setLivePanel((open) => !open);
    else {
      setLiveEnd("");
      setLiveSetup(true);
    }
  }, [phase, streaming]);

  useEffect(() => {
    if (streaming === wasStreaming.current) return;
    wasStreaming.current = streaming;
    if (streaming) {
      setLiveSince(Date.now());
      setLiveSetup(false);
      setLivePanel(true);
      setLiveSlow(false);
      setLiveHidden(false);
      if (liveOptions.record && !recording) {
        recordsLive.current = true;
        toggleRecording();
      }
    } else {
      setLivePanel(false);
      if (recordsLive.current && recording) toggleRecording();
      else if (!liveEnd && phase === "live") setNotice("Stream ended");
    }
  }, [streaming, liveOptions.record, recording, toggleRecording, liveEnd, phase]);

  useEffect(() => {
    if (!streaming) return;
    const unlisten = getCurrentWindow().onCloseRequested((e) => {
      e.preventDefault();
      setLeaving(true);
    });
    return () => { unlisten.then((stop) => stop()); };
  }, [streaming]);

  const toggleTrackpad = useCallback(() => {
    if (phase !== "live" || !isMac) return;
    setTrackpad(!trackpad);
  }, [phase, trackpad]);

  useEffect(() => {
    if (!playing) return;
    const leave = () => setTrackpad(false);
    invoke("ps5_trackpad", { on: true }).catch((e) => {
      leave();
      setNotice(cleanError(e));
    });
    window.addEventListener("blur", leave);
    return () => {
      window.removeEventListener("blur", leave);
      invoke("ps5_trackpad", { on: false }).catch(() => { });
    };
  }, [playing]);

  const type = (text: string) => {
    setTyping(text);
    invoke("ps5_type", { text }).catch(() => { });
  };

  const finishTyping = (keep: boolean) => {
    setTyping(null);
    invoke("ps5_type_done", { keep }).catch(() => { });
  };

  const toggleClips = () => {
    store(CLIPS_KEY, keepsClips ? "0" : "1");
    setKeepsClips(!keepsClips);
  };

  const chooseQuality = (id: string) => {
    store(QUALITY_KEY, id);
    setQuality(id);
  };

  const chooseMic = (source: "controller" | "mac") => {
    store(MIC_SOURCE_KEY, source);
    setMicFromMac(source === "mac");
  };

  const toggleIsolation = () => {
    store(ISOLATION_KEY, String(!isolated));
    setIsolation(String(!isolated));
  };

  useEffect(() => {
    if (phase === "live") invoke("ps5_mic_input", { mac: micFromMac, isolated }).catch(() => { });
  }, [phase, micFromMac, isolated]);

  useEffect(() => {
    if (!notice) return;
    const timer = setTimeout(() => { setNotice(""); setSaved(""); }, NOTICE_MS);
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
    if (mapping || micMenu || qualityMenu || liveSetup || leaving || typing !== null) return;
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
      p: toggleTrackpad,
      l: openLive,
      s: saveClip,
      k: () => setMapping(true),
      i: toggleStats,
      d: () => { getCurrentWindow().close(); },
    };
    const shiftShortcuts: Record<string, () => void> = { r: toggleRecording, m: toggleMini };
    const onKey = (e: KeyboardEvent) => {
      if (e.target instanceof HTMLInputElement) return;
      const down = e.type === "keydown";
      if (isMac ? e.metaKey : e.ctrlKey) {
        const key = e.key.toLowerCase();
        const run = !down || e.repeat ? undefined : (e.shiftKey && shiftShortcuts[key]) || shortcuts[key];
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
  }, [toggleFullscreen, toggleMute, toggleStats, toggleMic, toggleSmooth, toggleTrackpad, toggleRecording, toggleMini, saveClip, openLive, mapping, micMenu, qualityMenu, liveSetup, leaving, typing, keys]);

  useEffect(() => {
    const win = getCurrentWindow();
    let timer: ReturnType<typeof setTimeout> | undefined;
    const save = () => {
      win.isFullscreen().then(setFullscreen).catch(() => { });
      clearTimeout(timer);
      timer = setTimeout(async () => {
        try {
          if (isMini.current || await win.isFullscreen()) return;
          const bars = barsAround(canvasRef.current);
          const trim = Math.max(bars.x, bars.y);
          if (trim >= 1 && trim <= MAX_TRIM) await win.setSize(new LogicalSize(window.innerWidth - Math.floor(bars.x), window.innerHeight - Math.floor(bars.y)));
          const scale = await win.scaleFactor();
          const position = (await win.outerPosition()).toLogical(scale);
          const inner = (await win.innerSize()).toLogical(scale);
          saveMirrorBounds(identity.serial, { x: position.x, y: position.y, width: inner.width, height: inner.height });
        } catch { }
      }, BOUNDS_SAVE_MS);
    };
    save();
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

  const site = SITES[liveOptions.site].called;
  const liveToast: { title: string; detail?: string; action?: string; primary?: boolean; run?: () => void } | null =
    phase !== "live" || liveSetup ? null
      : liveEnd ? { ...endMessage(liveEnd, liveOptions.site), run: () => { setLiveSetup(true); if (liveEnd !== "key") setLiveEnd(""); } }
      : live === "reconnecting" ? { title: `Reconnecting to ${site}`, detail: "Keep playing. Your game is not affected" }
      : streaming && liveHidden ? { title: "Viewers see Be right back", action: "Show game", primary: true, run: () => hideScreen(false) }
      : streaming && slowNotice ? { title: "Your internet slowed down", detail: "Your stream is less sharp for now. Your game is not affected" }
      : null;

  return (
    <div className={isMac ? "app-window flex-col native" : "app-window flex-col"} style={bare ? { padding: 0 } : undefined}>
      {!bare && (
        <div className="drag relative z-10 flex items-center gap-1.5 shrink-0" style={{ height: 36 }} data-tauri-drag-region>
          <div className="flex-1 min-w-0 flex items-center gap-2" style={{ paddingLeft: isMac ? 96 : 8 }} data-tauri-drag-region>
            <span className="truncate" style={{ fontWeight: 500 }} data-tauri-drag-region>{identity.title}</span>
            <span className="meta truncate" data-tauri-drag-region>{controller || "No controller, using the keyboard"}</span>
          </div>
          <button type="button" className="icon-button" aria-label={muted ? "Unmute the game" : "Mute the game"} title={muted ? `Unmute the game (${shortcut("M")})` : `Mute the game (${shortcut("M")})`} style={muted ? { color: "var(--muted)" } : undefined} onClick={toggleMute}><Icon name={muted ? "speakerMute" : "speaker"} /></button>
          <div className="split" style={mic ? { boxShadow: `0 0 0 ${(Math.min(1, micLevel / SPEECH_PEAK) * 3).toFixed(1)}px color-mix(in srgb, var(--live) 60%, transparent)`, transition: "box-shadow 100ms linear" } : undefined}>
            <button type="button" className="icon-button" aria-label="Microphone" aria-pressed={mic} disabled={phase !== "live"} title={mic ? `Turn off microphone (${shortcut("T")})` : `Turn on microphone (${shortcut("T")})`} style={{ color: mic ? "var(--live)" : "var(--muted)" }} onClick={toggleMic}><Icon name={mic ? "mic" : "micOff"} /></button>
            <Menu.Root open={micMenu} onOpenChange={setMicMenu}>
              <Menu.Trigger className="icon-button" aria-label="Microphone options" title="Microphone options"><Icon name="chevron" size="sm" style={{ transform: "rotate(90deg)" }} /></Menu.Trigger>
              <MenuPopup width={240} align="end">
                <MenuItem icon="gamesOn" label="Controller microphone" trailing={micFromMac ? undefined : <Check />} onClick={() => chooseMic("controller")} />
                <MenuItem icon="desktopOn" label={isMac ? "Mac microphone" : "Computer microphone"} trailing={micFromMac ? <Check /> : undefined} onClick={() => chooseMic("mac")} />
                {isMac && (
                  <>
                    <MenuSeparator />
                    <MenuItem icon="sparkle" label="Voice isolation" closeOnClick={false} trailing={isolated ? <Check /> : undefined} onClick={toggleIsolation} />
                  </>
                )}
              </MenuPopup>
            </Menu.Root>
          </div>
          <div className="split">
            <button type="button" className="icon-button" aria-label={recording ? "Stop recording" : "Start recording"} aria-pressed={recording} disabled={phase !== "live"} title={recording ? `Stop recording (${shortcut("R", true)})` : `Start recording (${shortcut("R", true)})`} style={recording ? { color: "var(--rec)", paddingRight: 12 } : undefined} onClick={toggleRecording}><Icon name={recording ? "recDot" : "record"} />{recording && <Clock since={recordingSince} />}</button>
            {!recording && (
              <Menu.Root open={qualityMenu} onOpenChange={setQualityMenu}>
                <Menu.Trigger className="icon-button" aria-label="Recording quality" title="Recording quality"><Icon name="chevron" size="sm" style={{ transform: "rotate(90deg)" }} /></Menu.Trigger>
                <MenuPopup width={280} align="end">
                  {QUALITIES.map(({ id, label, size }) => (
                    <MenuItem key={id} label={label} trailing={<><span className="meta">{size}</span><span className="fi flex items-center">{id === quality && <Check />}</span></>} onClick={() => chooseQuality(id)} />
                  ))}
                </MenuPopup>
              </Menu.Root>
            )}
          </div>
          {keepsClips && <button type="button" className="icon-button" aria-label="Save the last 30 seconds" disabled={phase !== "live"} title={`Save the last 30 seconds (${shortcut("S")})`} onClick={saveClip}><Icon name="history" /></button>}
          <Menu.Root open={moreMenu} onOpenChange={setMoreMenu}>
            <Menu.Trigger className={moreMenu ? "icon-button on" : "icon-button"} aria-label="More" title="More"><Icon name="more" /></Menu.Trigger>
            <MenuPopup width={280} align="end">
              <MenuItem icon="home" label="PS button" keys="H" disabled={phase !== "live"} onClick={tapPs} />
              <MenuItem icon="games" label="Controller buttons" keys={shortcut("K")} onClick={() => setMapping(true)} />
              <MenuSeparator />
              <MenuItem icon="pin" label="Mini window" keys={shortcut("M", true)} disabled={phase !== "live"} onClick={toggleMini} />
              {isMac && <MenuItem icon="touch" label="Play with the trackpad" keys={shortcut("P")} disabled={phase !== "live"} trailing={trackpad ? <Check /> : undefined} onClick={toggleTrackpad} />}
              <MenuItem icon="history" label="Keep the last 30 seconds" trailing={keepsClips ? <Check /> : undefined} onClick={toggleClips} />
              {canSmooth && <MenuItem icon="sparkle" label="Smooth motion" keys={shortcut("J")} trailing={smooth ? <Check /> : undefined} onClick={toggleSmooth} />}
              <MenuItem icon="stats" label="Stream stats" keys={shortcut("I")} trailing={showStats ? <Check /> : undefined} onClick={toggleStats} />
            </MenuPopup>
          </Menu.Root>
          <button type="button" className="icon-button" aria-label="Full screen" title={`Full screen (${shortcut("F")})`} onClick={toggleFullscreen}><Icon name="fullScreen" /></button>
          <button type="button" className={streaming ? "button button--primary btn-red" : "button button--primary"} style={{ height: 28, padding: "0 12px", margin: "0 4px" }} disabled={phase !== "live"} aria-expanded={streaming ? livePanel : undefined} data-live-toggle title={streaming ? `Your stream (${shortcut("L")})` : `Go live on YouTube or Twitch (${shortcut("L")})`} onClick={openLive}>{streaming ? <>Live <Clock since={liveSince} /></> : "Go live"}</button>
        </div>
      )}

      <div className={`${isMac ? "native-video-frame " : ""}relative flex-1 min-h-0 min-w-0 flex items-center justify-center overflow-hidden`} style={{ borderRadius: bare ? 0 : 12, containerType: "size", background: isMac ? undefined : "#000", cursor: pointerIdle ? "none" : undefined }}>
        <canvas ref={canvasRef} width={size.width} height={size.height} className={`${isMac ? "native-video-hole ps5 " : ""}block shrink-0`} style={{ width: `min(100cqw, calc(100cqh * ${size.width / size.height}))`, aspectRatio: `${size.width} / ${size.height}` }} />

        {mini && (
          <div className="mini-cover absolute inset-0" data-no-drag onMouseDown={(e) => {
            if (e.button !== 0 || e.target !== e.currentTarget) return;
            if (e.detail === 2) changeMini(false);
            else getCurrentWindow().startDragging().catch(() => { });
          }}>
            <div className="mini-bar glass t-dark absolute flex items-center" style={{ top: 8, right: 8, borderRadius: 999, color: "#fcfcfc" }}>
              <button type="button" className="icon-button" aria-label={muted ? "Unmute the game" : "Mute the game"} title={muted ? `Unmute the game (${shortcut("M")})` : `Mute the game (${shortcut("M")})`} onClick={toggleMute}><Icon name={muted ? "speakerMute" : "speaker"} /></button>
              <button type="button" className="icon-button" aria-label="Back to the full window" title={`Back to the full window (${shortcut("M", true)})`} onClick={() => changeMini(false)}><Icon name="fullScreen" /></button>
            </div>
          </div>
        )}

        {phase !== "live" && (
          <div className="t-dark absolute inset-0 flex items-center justify-center p-6" style={{ background: "radial-gradient(120% 70% at 20% 10%, #2b2e35 0%, #17181b 55%, #101012 100%)", color: "var(--foreground)" }}>
            <div className="rise w-full max-w-[400px] flex flex-col gap-4">
              {!mini && <DeviceTile maker="playstation" size="lg" off={phase === "failed"} />}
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
                  <button type="button" className="button button--primary" onClick={connect}>Connect again</button>
                  <button type="button" className="button button--secondary" onClick={() => getCurrentWindow().close()}>Close</button>
                </div>
              )}
            </div>
          </div>
        )}

        {phase === "live" && showStats && !mini && stats && (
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
        {streaming && livePanel && (
          <LivePanel options={liveOptions} connection={live === "reconnecting" ? "reconnecting" : liveSlow ? "connection is slow" : "connection is good"} mic={liveMic} hidden={liveHidden} onMic={(on) => { setLiveMic(on); invoke("ps5_live_mic", { on }).catch(() => { }); }} onHide={hideScreen} onClose={closeLivePanel} onEnd={endLive} />
        )}
        {liveToast && typing === null && (
          <div className="absolute inset-x-0 flex justify-center pointer-events-none px-6" style={{ bottom: 24 }}>
            <div className="glass toast t-dark rise pointer-events-auto" role="status" style={{ color: "#fcfcfc" }}>
              <div className="flex flex-col">{liveToast.title}{liveToast.detail && <span className="meta">{liveToast.detail}</span>}</div>
              {liveToast.action && <button type="button" className={liveToast.primary ? "button button--primary" : "button button--secondary"} onClick={liveToast.run}>{liveToast.action}</button>}
              {liveEnd && <button type="button" className="icon-button" aria-label="Dismiss" onClick={() => setLiveEnd("")}><Icon name="dismiss" /></button>}
            </div>
          </div>
        )}
        {typing !== null && phase === "live" && (
          <form className="absolute inset-x-0 flex justify-center" style={{ bottom: 24 }} onSubmit={(e) => { e.preventDefault(); finishTyping(true); }}>
            <div className="glass t-dark rise flex items-center gap-2" style={{ padding: 8, borderRadius: 16, width: "min(480px, calc(100% - 48px))" }}>
              <div className="field flex-1"><input aria-label="Type on the PS5" placeholder="Type on the PS5" autoFocus value={typing} onChange={(e) => type(e.target.value)} onKeyDown={(e) => { if (e.key === "Escape") finishTyping(false); }} /></div>
              <button type="submit" className="button button--primary">Done</button>
            </div>
          </form>
        )}
        {playing && !notice && !liveToast && (
          <div className="absolute inset-x-0 flex justify-center pointer-events-none" style={{ bottom: 24 }}>
            <div className="glass toast t-dark rise" role="status" style={{ padding: "12px 16px", color: "#fcfcfc" }}>{mini ? "⌘P for your pointer" : "Playing with the trackpad. Press ⌘P to get your pointer back"}</div>
          </div>
        )}
        {notice && !liveToast && typing === null && phase === "live" && (
          <div className="absolute inset-x-0 flex justify-center pointer-events-none" style={{ bottom: 24 }}>
            <div className="glass toast t-dark rise" role="status" style={{ padding: "12px 16px", color: "#fcfcfc" }}>
              {notice}
              {saved && <button type="button" className="button button--secondary pointer-events-auto" onClick={() => { revealItemInDir(saved).catch(() => { }); }}>Show</button>}
            </div>
          </div>
        )}
      </div>
      <GoLiveDialog open={liveSetup} options={liveOptions} connecting={live === "connecting"} badKey={liveEnd === "key"} problem={liveEnd ? endMessage(liveEnd, liveOptions.site) : null} onChange={changeLive} onStart={startLive} onClose={() => { setLiveSetup(false); if (live === "connecting") endLive(); }} />
      <ConfirmDialog open={leaving && streaming} title="End your stream?" detail={`You are live on ${site}. Closing this window ends it.`} action="End stream" cancel="Keep playing" onConfirm={() => { getCurrentWindow().destroy(); }} onCancel={() => { setLeaving(false); invoke("cancel_quit").catch(() => { }); }} />
      <ControllerDialog open={mapping} onClose={() => setMapping(false)} />
    </div>
  );
}
