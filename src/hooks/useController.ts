import { useEffect, useState } from "react";
import { Channel, invoke } from "@tauri-apps/api/core";

type ControllerEvent = { event: "controller"; name: string; battery?: number } | { event: "pressed"; controls: number };

let watches = 0;

/** The controller connected to this Mac and what is pressed on it, while `active`. */
export function useController(active: boolean) {
  const [controller, setController] = useState<{ name: string; battery?: number } | null>(null);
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
        setController(message.name ? { name: message.name, battery: message.battery } : null);
        setPressed(0);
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
