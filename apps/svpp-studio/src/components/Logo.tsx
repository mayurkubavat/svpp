// Unified D3 Suite SVG Logo Family:
// Pure-white macOS squircle + subtle graphite inner die keyline + centered bold
// `#1D1D1F` base glyph + tool-specific Silicon accent color:
//   - sv++         (`sv++`, Silicon Indigo  #5856D6)
//   - InFormal     (`in⊢`,  Silicon Emerald #248A3D)
//   - svlang       (`sv//`, Silicon Blue    #007AFF)
//   - SiliconPaper (`sp◇`,  Silicon Copper  #EA580C)

import { useId } from "react";

/** Identifier of a tool in the unified Silicon Suite logo family. */
export type SuiteToolId = "svpp" | "informal" | "svlang" | "siliconpaper";

/** Brand glyph and accent specification for a Silicon Suite tool icon. */
export interface SuiteBrandSpec {
  id: SuiteToolId;
  name: string;
  role: string;
  base: string;
  accent: string;
  hex: string;
  accentName: string;
  letterSpacing: string;
}

/** Registry of SVG glyph and color tokens for all Silicon Suite tools. */
export const SUITE_BRANDS: Record<SuiteToolId, SuiteBrandSpec> = {
  svpp: {
    id: "svpp",
    name: "sv++",
    role: "Simulator",
    base: "sv",
    accent: "++",
    hex: "#5856D6",
    accentName: "Silicon Indigo",
    letterSpacing: "-0.6",
  },
  informal: {
    id: "informal",
    name: "InFormal",
    role: "Formal Prover",
    base: "in",
    accent: "⊢",
    hex: "#248A3D",
    accentName: "Silicon Emerald",
    letterSpacing: "-0.45",
  },
  svlang: {
    id: "svlang",
    name: "svlang",
    role: "Compiler / Lint",
    base: "sv",
    accent: "//",
    hex: "#007AFF",
    accentName: "Silicon Blue",
    letterSpacing: "-0.55",
  },
  siliconpaper: {
    id: "siliconpaper",
    name: "SiliconPaper",
    role: "Arch Diagrams",
    base: "sp",
    accent: "◇",
    hex: "#EA580C",
    accentName: "Silicon Copper",
    letterSpacing: "-0.45",
  },
};

/** Renders the squircle SVG brand icon for any Silicon Suite tool. */
export function SuiteLogo({
  tool,
  size = 24,
  className = "svpp-logo",
  title,
}: {
  tool: SuiteToolId;
  size?: number;
  className?: string;
  title?: string;
}) {
  const spec = SUITE_BRANDS[tool];
  const uid = useId().replace(/:/g, "");
  const clipId = `suite-clip-${spec.id}-${uid}`;
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 64 64"
      fill="none"
      role={title ? "img" : undefined}
      aria-label={title}
      aria-hidden={title ? undefined : true}
      data-suite-tool={spec.id}
      data-testid={`suite-logo-${spec.id}`}
      className={className}
    >
      {title && <title>{title}</title>}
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
          letterSpacing={spec.letterSpacing}
        >
          <tspan fill="#1D1D1F">{spec.base}</tspan>
          <tspan fill={spec.hex}>{spec.accent}</tspan>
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

/** Renders the `sv++` squircle SVG icon. */
export function SvppLogo({ size = 24, className, title }: { size?: number; className?: string; title?: string }) {
  return <SuiteLogo tool="svpp" size={size} className={className} title={title} />;
}

/** Renders the `InFormal` squircle SVG icon. */
export function InformalLogo({ size = 24, className, title }: { size?: number; className?: string; title?: string }) {
  return <SuiteLogo tool="informal" size={size} className={className} title={title} />;
}

/** Renders the `svlang` squircle SVG icon. */
export function SvlangLogo({ size = 24, className, title }: { size?: number; className?: string; title?: string }) {
  return <SuiteLogo tool="svlang" size={size} className={className} title={title} />;
}

/** Renders the `SiliconPaper` squircle SVG icon. */
export function SiliconPaperLogo({ size = 24, className, title }: { size?: number; className?: string; title?: string }) {
  return <SuiteLogo tool="siliconpaper" size={size} className={className} title={title} />;
}

/** Convenience wrapper rendering the default `sv++` logo at `size` pixels. */
export function Logo({ size = 18 }: { size?: number }) {
  return <SvppLogo size={size} />;
}
