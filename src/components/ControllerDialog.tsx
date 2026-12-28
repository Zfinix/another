import { useEffect, useRef, useState } from "react";
import { AppDialog, DialogTitle } from "@/components/ui/dialog";
import { Battery } from "@/components/Battery";
import { CellSelect } from "@/components/ui/select";
import { Switch } from "@/components/ui/switch";
import { ControllerMap } from "@/components/ControllerMap";
import { useController } from "@/hooks/useController";
import { usePs5Feel } from "@/hooks/usePs5Feel";
import { usePs5Keys } from "@/hooks/usePs5Keys";
import { isMac } from "@/lib/os";
import { controllerLabel, VIBRATION, type Feel } from "@/lib/ps5";
import { assignKey, canAssign, CONTROLS, DEFAULT_KEYS, heldControls, swapView, type Control } from "@/lib/ps5Buttons";

const VIBRATIONS = (Object.keys(VIBRATION) as Feel["vibration"][]).map((value) => ({ value, label: VIBRATION[value].label }));
const VIEW_BUTTON = [{ value: "touchpad", label: "Touchpad" }, { value: "create", label: "Create" }];

interface ControllerDialogProps {
  open: boolean;
  onClose: () => void;
}

/** Shows the controller with the keyboard key for each control, and lets every one be changed. */
export function ControllerDialog({ open, onClose }: ControllerDialogProps) {
  const { keys, saveKeys } = usePs5Keys();
  const { feel, saveFeel } = usePs5Feel();
  const { controller, pressed } = useController(open);
  const xbox = controller?.kind === "xbox";
  const swapped = xbox && feel.swapView;
  const [editing, setEditing] = useState<Control | null>(null);
  const [typed, setTyped] = useState(0);
  const held = useRef(new Set<string>());
  const assigned = useRef("");

  useEffect(() => {
    if (!open) return;
    const holding = held.current;
    const release = () => {
      holding.clear();
      setTyped(0);
    };
    const onKey = (e: KeyboardEvent) => {
      if ((isMac ? e.metaKey : e.ctrlKey) || !canAssign(e.code)) return;
      const down = e.type === "keydown";
      if (editing) {
        e.preventDefault();
        e.stopPropagation();
        if (!down || e.repeat) return;
        assigned.current = e.code;
        saveKeys(assignKey(keys, editing, e.code));
        setEditing(null);
        return;
      }
      if (!down && assigned.current === e.code) {
        assigned.current = "";
        e.preventDefault();
        return;
      }
      if (down) holding.add(e.code);
      else holding.delete(e.code);
      setTyped(heldControls(holding, keys));
    };
    window.addEventListener("keydown", onKey, true);
    window.addEventListener("keyup", onKey, true);
    window.addEventListener("blur", release);
    return () => {
      window.removeEventListener("keydown", onKey, true);
      window.removeEventListener("keyup", onKey, true);
      window.removeEventListener("blur", release);
    };
  }, [open, editing, keys, saveKeys]);

  useEffect(() => {
    if (open) return;
    setEditing(null);
    setTyped(0);
    held.current.clear();
  }, [open]);

  const changed = (Object.keys(CONTROLS) as Control[]).some((control) => keys[control] !== DEFAULT_KEYS[control]);

  return (
    <AppDialog open={open} onOpenChange={(next) => !next && onClose()} label="Controller" top={40} className="dialog scroll" style={{ maxWidth: 1000, padding: 32, gap: 32 }}>
      <header className="flex items-center gap-4">
        <div className="flex-1 min-w-0 flex flex-col gap-1">
          <DialogTitle className="h2">Controller</DialogTitle>
          <span className="meta flex items-center gap-3">
            <span className="truncate">{controllerLabel(controller)}</span>
            {controller?.battery !== undefined && <Battery percent={controller.battery} charging={controller.charging ?? false} />}
          </span>
        </div>
        <button type="button" className="button button--secondary" disabled={!changed} onClick={() => { saveKeys(DEFAULT_KEYS); setEditing(null); }}>Reset keys</button>
        <button type="button" className="button button--primary" onClick={onClose}>Done</button>
      </header>
      <ControllerMap xbox={xbox} swapped={swapped} keys={keys} editing={editing} pressed={(swapped ? swapView(pressed) : pressed) | typed} onEdit={(control) => setEditing((now) => (now === control ? null : control))} />
      <span className="meta text-center" role="status">
        {editing ? `Press a key for ${CONTROLS[editing].label}` : "Click a control to change its key. Press anything on the controller or keyboard to see it light up."}
      </span>
      <div className="pad-settings grid grid-cols-2 gap-2">
        <CellSelect label="Vibration" value={feel.vibration} options={VIBRATIONS} onChange={(vibration) => saveFeel({ ...feel, vibration })} />
        {xbox
          ? <CellSelect label="View button" value={feel.swapView ? "create" : "touchpad"} options={VIEW_BUTTON} onChange={(button) => saveFeel({ ...feel, swapView: button === "create" })} />
          : <div className="row"><span>Adaptive triggers</span><Switch label="Adaptive triggers" checked={feel.triggers && controller?.kind !== "other"} disabled={controller?.kind === "other"} onCheckedChange={(triggers) => saveFeel({ ...feel, triggers })} /></div>}
      </div>
    </AppDialog>
  );
}
