import type { LiveEnd } from "@/lib/live";
import { openMirror } from "./mirror";
import { isMac } from "./os";

export interface Console {
  id: string;
  name: string;
  host: string;
  state: "ready" | "standby" | "unknown" | "offline";
  /** What is running on it right now, when it says. */
  app: string;
  paired: boolean;
}

export interface Consoles {
  available: boolean;
  signed_in: boolean;
  /** Whether paired consoles can be reached over the internet. */
  away: boolean;
  consoles: Console[];
}

export interface Controller {
  name: string;
  battery?: number;
  charging?: boolean;
  kind?: "dualsense" | "xbox" | "other";
}

/** How the controller shakes and pushes back while playing. */
export interface Feel {
  vibration: "off" | "light" | "normal" | "strong";
  triggers: boolean;
  /** Whether an Xbox controller's View button presses Create, and Share the touchpad. */
  swapView: boolean;
}

export const DEFAULT_FEEL: Feel = { vibration: "normal", triggers: true, swapView: false };

export const VIBRATION: Record<Feel["vibration"], { label: string; strength: number }> = {
  off: { label: "Off", strength: 0 },
  light: { label: "Light", strength: 0.5 },
  normal: { label: "Normal", strength: 1 },
  strong: { label: "Strong", strength: 1.6 },
};

export type Ps5Event =
  | { event: "waking" }
  | { event: "away" }
  | { event: "connected" }
  | { event: "controller"; name: string }
  | { event: "mic"; on: boolean; name?: string; error?: string }
  | { event: "mic_level"; level: number }
  | { event: "keyboard"; open: boolean; text: string }
  | { event: "recording"; on: boolean; path: string; error?: string }
  | { event: "clip"; path: string; error?: string }
  | { event: "live"; state: "connecting" | "on" | "slow" | "good" | "reconnecting" | "off"; reason: LiveEnd }
  | { event: "live_mic"; on: boolean; error?: string }
  | { event: "login_pin"; incorrect: boolean }
  | { event: "login_refused" }
  | { event: "quit"; reason: string };

export const STATE_LABEL: Record<Console["state"], string> = {
  ready: "On",
  standby: "Rest mode",
  unknown: "Found",
  offline: "Not found",
};

export function controllerLabel(controller: Controller | null) {
  return controller?.name ?? `No controller connected to this ${isMac ? "Mac" : "computer"}`;
}

const WINDOW_SIZE: [number, number] = [1296, 780];

/** Opens the PS5's own window, or brings it forward when it is already open. */
export function openPs5(console: Console) {
  return openMirror({ serial: `ps5-${console.id}`, title: console.name, model: "PS5", brand: "playstation", path: "Remote Play", ps5: console.id }, WINDOW_SIZE);
}
