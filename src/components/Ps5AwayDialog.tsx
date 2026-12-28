import { AppDialog, DialogTitle } from "@/components/ui/dialog";
import { DeviceTile } from "@/components/DeviceTile";
import { BrowserSteps, SignInButtons } from "@/components/Ps5SignIn";
import { usePs5SignIn } from "@/hooks/usePs5SignIn";

interface Ps5AwayDialogProps {
  open: boolean;
  onClose: () => void;
  onSignedIn: () => void;
}

/** Signs in to PlayStation so a paired PS5 can be reached over the internet. */
export function Ps5AwayDialog({ open, onClose, onSignedIn }: Ps5AwayDialogProps) {
  const account = usePs5SignIn(open ? "away" : undefined, onSignedIn);
  return (
    <AppDialog open={open} onOpenChange={(next) => !next && onClose()} className="dialog" label="Play away from home" top={120}>
      <header className="flex items-start gap-4">
        <DeviceTile maker="playstation" size="md" />
        <div className="flex-1 flex flex-col gap-1">
          <DialogTitle className="title">Play away from home</DialogTitle>
          <span className="meta">Your PS5 stays at home and you play from anywhere with good internet</span>
        </div>
      </header>
      {account.inBrowser
        ? <BrowserSteps account={account} />
        : <span className="meta">Sign in with the account you use on this PS5, on PlayStation's own page. Your password goes only to Sony. You do this once.</span>}
      {account.error && <span className="meta" role="alert" style={{ color: "var(--rec)" }}>{account.error}</span>}
      <footer className="flex justify-end gap-2"><SignInButtons account={account} onCancel={onClose} /></footer>
    </AppDialog>
  );
}
