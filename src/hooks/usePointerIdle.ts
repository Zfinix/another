import { useEffect, useState } from "react";

const POINTER_IDLE_MS = 3000;

/** Whether the pointer has been still for a while, so it can be hidden over a game. */
export function usePointerIdle(watching: boolean) {
  const [idle, setIdle] = useState(false);
  useEffect(() => {
    if (!watching) return;
    let x = NaN;
    let y = NaN;
    const rest = () => setIdle(true);
    let timer = setTimeout(rest, POINTER_IDLE_MS);
    const wake = () => {
      clearTimeout(timer);
      timer = setTimeout(rest, POINTER_IDLE_MS);
      setIdle(false);
    };
    // The page also reports a move when what is under a still pointer changes.
    const onMove = (e: MouseEvent) => {
      if (e.screenX === x && e.screenY === y) return;
      x = e.screenX;
      y = e.screenY;
      wake();
    };
    window.addEventListener("mousemove", onMove);
    window.addEventListener("mousedown", wake);
    return () => {
      clearTimeout(timer);
      setIdle(false);
      window.removeEventListener("mousemove", onMove);
      window.removeEventListener("mousedown", wake);
    };
  }, [watching]);
  return idle;
}
