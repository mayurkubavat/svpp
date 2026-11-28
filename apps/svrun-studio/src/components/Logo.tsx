export function Logo({ size = 18 }: { size?: number }) {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 64 64"
      fill="none"
      aria-hidden="true"
      className="svrun-logo"
    >
      <rect
        x="4"
        y="4"
        width="56"
        height="56"
        rx="12"
        fill="var(--surface)"
        stroke="var(--accent)"
        strokeWidth="3"
      />
      <path
        d="M12 40 H22 V24 H34 V40 H44 V24 H52"
        stroke="var(--st-one)"
        strokeWidth="4"
        strokeLinecap="round"
        strokeLinejoin="round"
      />
      <circle cx="34" cy="24" r="4" fill="var(--st-cex)" />
    </svg>
  );
}
