import { useEffect, useState } from "react";
import { Channel, invoke } from "@tauri-apps/api/core";
import type { Controller } from "@/lib/ps5";

type ControllerEvent = ({ event: "controller" } & Controller) | { event: "pressed"; controls: number };

let watches = 0;

/** The controller connected to this computer and what is pressed on it, while `active`. */
export function useController(active: boolean) {
  const [controller, setController] = useState<Controller | null>(null);
  const [pressed, setPressed] = useState(0);

  useEffect(() => {
    if (!active) return;
    const watch = ++watches;
    let live = true;
    const onEvent = new Channel<ControllerEvent>();
    onEvent.onmessage = (message) => {
      if (!live) return;
      if (message.event === "pressed") {
        setPressed(message.controls);
      } else {
        setController(message.name ? { name: message.name, battery: message.battery, charging: message.charging, kind: message.kind } : null);
        if (!message.name) setPressed(0);
      }
    };
    invoke("ps5_watch_controller", { watch, onEvent }).catch(() => { });
    return () => {
      live = false;
      setPressed(0);
      invoke("ps5_unwatch_controller", { watch }).catch(() => { });
    };
  }, [active]);

  return { controller, pressed };
}
