import { openMirror } from "./mirror";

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
  consoles: Console[];
}

export type Ps5Event =
  | { event: "waking" }
  | { event: "connected" }
  | { event: "controller"; name: string }
  | { event: "mic"; on: boolean; name?: string; error?: string }
  | { event: "mic_level"; level: number }
  | { event: "login_pin"; incorrect: boolean }
  | { event: "quit"; reason: string };

export const STATE_LABEL: Record<Console["state"], string> = {
  ready: "On",
  standby: "Rest mode",
  unknown: "Found",
  offline: "Not found",
};

export function controllerLabel(controller: { name: string; battery?: number } | null) {
  if (!controller) return "No controller connected to this Mac";
  return controller.battery === undefined ? controller.name : `${controller.name}, ${controller.battery}%`;
}

const WINDOW_SIZE: [number, number] = [1296, 780];

/** Opens the PS5's own window, or brings it forward when it is already open. */
export function openPs5(console: Console) {
  return openMirror({ serial: `ps5-${console.id}`, title: console.name, model: "PS5", brand: "playstation", path: "Remote Play", ps5: console.id }, WINDOW_SIZE);
}
