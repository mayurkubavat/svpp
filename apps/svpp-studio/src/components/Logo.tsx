// Crisp Apple Calendar–style `sv++` SVG mark (pure white squircle, coral-red
// top bar `#FF3B30`, bold black `#1D1D1F` centerpiece `sv++`).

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
        <rect x="3" y="3" width="58" height="17" fill="#FF3B30" />
        <rect x="3" y="19.5" width="58" height="1" fill="#D92D20" fillOpacity="0.35" />
        <text
          x="32"
          y="14.5"
          textAnchor="middle"
          fill="#FFFFFF"
          fontFamily="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
          fontSize="8"
          fontWeight="700"
          letterSpacing="1.2"
        >
          SIM
        </text>
        <text
          x="32"
          y="46.5"
          textAnchor="middle"
          fill="#1D1D1F"
          fontFamily="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
          fontSize="22"
          fontWeight="800"
          letterSpacing="-0.8"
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
