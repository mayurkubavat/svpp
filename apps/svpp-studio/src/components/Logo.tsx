// Crisp clean-white macOS squircle `sv++` SVG mark (pure white background,
// centered bold black `#1D1D1F` `sv++` wordmark).

export function Logo({ size = 18 }: { size?: number }) {
  const clipId = `svpp-cal-clip-${size}`;
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 64 64"
      fill="none"
      aria-hidden="true"
      className="svpp-logo"
    >
      <defs>
        <clipPath id={clipId}>
          <rect x="3" y="3" width="58" height="58" rx="14" ry="14" />
        </clipPath>
      </defs>
      <g clipPath={`url(#${clipId})`}>
        <rect x="3" y="3" width="58" height="58" fill="#FFFFFF" />
        <text
          x="32"
          y="32"
          textAnchor="middle"
          dominantBaseline="central"
          fill="#1D1D1F"
          fontFamily="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
          fontSize="11.5"
          fontWeight="800"
          letterSpacing="-0.3"
        >
          sv++
        </text>
      </g>
      <rect
        x="3.5"
        y="3.5"
        width="57"
        height="57"
        rx="13.5"
        ry="13.5"
        stroke="#D1D1D6"
        strokeWidth="1.2"
      />
    </svg>
  );
}
