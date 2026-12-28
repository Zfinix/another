interface BatteryProps {
  percent: number;
  charging: boolean;
}

const LOW = 20;
const WIDTH = 19;

/** The percentage beside a bar that fills to match, as phones show it. */
export function Battery({ percent, charging }: BatteryProps) {
  const color = charging ? "var(--live)" : percent <= LOW ? "var(--rec)" : "currentColor";
  return (
    <span className="battery" role="img" aria-label={`Battery ${percent}%${charging ? ", charging" : ""}`}>
      {percent}%
      <svg width="27" height="13" viewBox="0 0 27 13" aria-hidden="true">
        <rect x=".5" y=".5" width="23" height="12" rx="3.8" fill="none" stroke="currentColor" opacity=".45" />
        <path d="M25 4.4V8.6C25.8 8.3 26.4 7.5 26.4 6.5S25.8 4.7 25 4.4Z" fill="currentColor" opacity=".5" />
        <rect x="2.5" y="2.5" width={Math.max(2, (WIDTH * percent) / 100)} height="8" rx="2" fill={color} />
        {charging && <path className="battery-bolt" d="M13.4 1.2 8.2 7.3H11.6L10.6 11.8 15.8 5.7H12.4Z" />}
      </svg>
    </span>
  );
}
