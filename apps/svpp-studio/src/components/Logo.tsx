// Crisp clean-white macOS squircle `sv++` SVG mark — D3 (Die Keyline +
// Silicon Indigo `++`, 150% scale): pure-white squircle, subtle graphite inner
// keyline, centered bold `#1D1D1F` `sv` + `#5856D6` `++`.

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
        <rect
          x="7"
          y="7"
          width="50"
          height="50"
          rx="10.5"
          ry="10.5"
          fill="none"
          stroke="#1D1D1F"
          strokeOpacity="0.12"
          strokeWidth="0.75"
        />
        <text
          x="32"
          y="32.5"
          textAnchor="middle"
          dominantBaseline="central"
          fontFamily="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
          fontSize="17.25"
          fontWeight="800"
          letterSpacing="-0.6"
        >
          <tspan fill="#1D1D1F">sv</tspan>
          <tspan fill="#5856D6">++</tspan>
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
