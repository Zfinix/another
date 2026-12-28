export type LiveSite = "youtube" | "twitch" | "kick" | "facebook" | "tiktok" | "custom";
export type LiveQuality = "1080p" | "720p";
export type LivePhase = "off" | "connecting" | "on" | "reconnecting";
export type LiveEnd = "" | "key" | "unreachable" | "lost";

export interface LiveOptions {
  site: LiveSite;
  /** Server addresses, for the sites that give one with the key. */
  servers?: Partial<Record<LiveSite, string>>;
  quality: LiveQuality;
  mic: boolean;
  record: boolean;
}

interface Site {
  name: string;
  /** What to call it in a sentence. */
  called: string;
  /** The page that shows the stream key. */
  key?: string;
  dashboard?: string;
  dashboardName: string;
  hint: string;
  steps: string;
  /** Gives a server address with the key. */
  server?: boolean;
  /** The app ID that lets people sign in instead of copying a key. */
  signIn?: string;
  /** Makes a new key for every stream. */
  fresh?: boolean;
}

export const SITES: Record<LiveSite, Site> = {
  youtube: {
    name: "YouTube",
    called: "YouTube",
    key: "https://www.youtube.com/live_dashboard",
    dashboard: "https://www.youtube.com/live_dashboard",
    dashboardName: "YouTube Studio",
    hint: "Set your title and who can watch in YouTube Studio.",
    steps: "Choose Stream on the left and copy the stream key. The first time, YouTube can take 24 hours to turn on live streaming.",
  },
  twitch: {
    name: "Twitch",
    called: "Twitch",
    key: "https://dashboard.twitch.tv/settings/stream",
    dashboard: "https://dashboard.twitch.tv/stream-manager",
    dashboardName: "Twitch dashboard",
    hint: "Set your title and category in your Twitch dashboard.",
    steps: "Copy your stream key on the page that opens.",
  },
  kick: {
    name: "Kick",
    called: "Kick",
    key: "https://dashboard.kick.com/channel/stream",
    dashboard: "https://dashboard.kick.com/stream",
    dashboardName: "Kick dashboard",
    hint: "Set your title and category in your Kick dashboard.",
    steps: "Copy the stream key under Stream URL and Key.",
  },
  facebook: {
    name: "Facebook",
    called: "Facebook",
    key: "https://www.facebook.com/live/producer",
    dashboard: "https://www.facebook.com/live/producer",
    dashboardName: "Live Producer",
    hint: "Set your title and who can watch in Live Producer.",
    steps: "Choose streaming software and copy the stream key. Turn on the persistent key to use it again next time.",
  },
  tiktok: {
    name: "TikTok",
    called: "TikTok",
    key: "https://www.tiktok.com/live/producer",
    dashboard: "https://www.tiktok.com/live/producer",
    dashboardName: "TikTok Live",
    hint: "TikTok gives you a new key for every stream.",
    steps: "Copy the server address, come back, then copy the key. TikTok only gives keys to accounts it has approved.",
    server: true,
    fresh: true,
  },
  custom: {
    name: "Other",
    called: "your server",
    dashboardName: "streaming page",
    hint: "Set your title on the site you stream to.",
    steps: "Works with Restream and any site that gives you a server address and a stream key.",
    server: true,
  },
};

export const LIVE_QUALITIES: { value: LiveQuality; label: string }[] = [
  { value: "1080p", label: "1080p at 60 fps" },
  { value: "720p", label: "720p at 60 fps" },
];

export const LIVE_KEY = "ps5_live";
export const LIVE_DEFAULTS: LiveOptions = { site: "youtube", quality: "1080p", mic: true, record: false };

/** Why a stream ended without being asked to. */
export function endMessage(reason: Exclude<LiveEnd, "">, site: LiveSite): { title: string; detail: string; action: string } {
  const { called, dashboardName } = SITES[site];
  const start = called[0].toUpperCase() + called.slice(1);
  if (reason === "key") {
    const detail = site === "youtube" ? "Copy it again. A new channel can wait 24 hours to go live" : `Copy it again from your ${dashboardName}`;
    return { title: `${start} did not accept that key`, detail, action: "Change key" };
  }
  if (reason === "unreachable") return { title: `Could not reach ${called}`, detail: "Check your internet and try again", action: "Try again" };
  return { title: "Your stream stopped", detail: `${start} could not be reached for a minute`, action: "Go live again" };
}

export function liveClock(seconds: number): string {
  const two = (value: number) => String(value).padStart(2, "0");
  const hours = Math.floor(seconds / 3600);
  const rest = `${two(Math.floor(seconds / 60) % 60)}:${two(seconds % 60)}`;
  return hours ? `${hours}:${rest}` : rest;
}
