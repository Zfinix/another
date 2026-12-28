import type { usePs5SignIn } from "@/hooks/usePs5SignIn";

interface Ps5SignInProps {
  account: ReturnType<typeof usePs5SignIn>;
  onCancel: () => void;
}

/** What to do in the browser, and a place for the address when it was not picked up. */
export function BrowserSteps({ account }: Pick<Ps5SignInProps, "account">) {
  const { link, setLink, signIn } = account;
  return (
    <div className="flex flex-col gap-4">
      <div className="list">
        <div className="row"><span>Sign in on the page that opened</span><span className="value">1</span></div>
        <div className="row"><span>When it says “redirect”, copy the page's address</span><span className="value">2</span></div>
        <div className="row"><span>Come back here</span><span className="value">3</span></div>
      </div>
      <div className="field">
        <input aria-label="Address of the last page" value={link} placeholder="Or paste the address here" spellCheck={false} onChange={(e) => setLink(e.target.value)} onKeyDown={(e) => e.key === "Enter" && link.trim() && signIn()} />
      </div>
    </div>
  );
}

export function SignInButtons({ account, onCancel }: Ps5SignInProps) {
  const { inBrowser, link, busy, signIn, useBrowser } = account;
  return (
    <>
      <button type="button" className="button button--secondary" style={{ marginRight: "auto" }} disabled={busy} onClick={useBrowser}>{inBrowser ? "Open the page again" : "Use my browser"}</button>
      <button type="button" className="button button--secondary" onClick={onCancel}>Cancel</button>
      <button type="button" className="button button--primary" disabled={busy || (inBrowser && !link.trim())} onClick={signIn}>{busy ? <span className="spinner" style={{ borderColor: "rgba(255,255,255,.3)", borderTopColor: "#fff" }} /> : inBrowser ? "Continue" : "Sign in"}</button>
    </>
  );
}
