// Zero-dependency crisp 16px stroke SVG icon library for SV++.
// Follows the macOS-native segmented toolbar aesthetic (1.85 stroke, round caps/joins).

import type { SVGProps } from "react";

/** Shared SVG props accepted by all SV++ monochrome stroke icon components. */
export interface IconProps extends SVGProps<SVGSVGElement> {
  size?: number;
}

function Svg({ size = 15, children, ...rest }: IconProps) {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 24 24"
      fill="none"
      stroke="currentColor"
      strokeWidth={1.9}
      strokeLinecap="round"
      strokeLinejoin="round"
      aria-hidden="true"
      {...rest}
    >
      {children}
    </svg>
  );
}

/** Open folder / file picker icon. */
export function FolderOpenIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M22 19a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h5l2 3h9a2 2 0 0 1 2 2z" />
    </Svg>
  );
}

/** Circular refresh / reload icon. */
export function RefreshIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M21 12a9 9 0 1 1-2.64-6.36" />
      <polyline points="21 3 21 9 15 9" />
    </Svg>
  );
}

/** Reset simulation to t=0 icon. */
export function ResetIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M3 12a9 9 0 1 0 3-6.7L3 8" />
      <path d="M3 3v5h5" />
    </Svg>
  );
}

/** Step single delta-cycle icon. */
export function StepDeltaIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M12 5L4 19h16L12 5z" />
      <path d="M18 5v6" />
    </Svg>
  );
}

/** Step single simulation time unit icon. */
export function StepTimeIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <polygon points="5 4 15 12 5 20 5 4" />
      <line x1="19" y1="5" x2="19" y2="19" />
    </Svg>
  );
}

/** Solid play / run ticks icon. */
export function PlayIcon({ size = 15, ...rest }: IconProps) {
  return (
    <svg
      width={size}
      height={size}
      viewBox="0 0 24 24"
      fill="currentColor"
      aria-hidden="true"
      {...rest}
    >
      <polygon points="6 4 20 12 6 20 6 4" />
    </svg>
  );
}

/** Fast-forward / run-to-end icon. */
export function FastForwardIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <polygon points="13 19 22 12 13 5 13 19" />
      <polygon points="2 19 11 12 2 5 2 19" />
    </Svg>
  );
}

/** Stop / pause simulation icon. */
export function StopPauseIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <rect x="6" y="6" width="12" height="12" rx="2" />
    </Svg>
  );
}

/** Magnifying glass zoom-in icon. */
export function ZoomInIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="11" cy="11" r="8" />
      <line x1="21" y1="21" x2="16.65" y2="16.65" />
      <line x1="11" y1="8" x2="11" y2="14" />
      <line x1="8" y1="11" x2="14" y2="11" />
    </Svg>
  );
}

/** Magnifying glass zoom-out icon. */
export function ZoomOutIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="11" cy="11" r="8" />
      <line x1="21" y1="21" x2="16.65" y2="16.65" />
      <line x1="8" y1="11" x2="14" y2="11" />
    </Svg>
  );
}

/** Diagonal expand / fit-full-trace icon. */
export function FitAllIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M15 3h6v6M9 21H3v-6M21 3l-7 7M3 21l7-7" />
    </Svg>
  );
}

/** Trace comparison / `svDiff` icon. */
export function DiffIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="6" cy="6" r="3" />
      <circle cx="18" cy="18" r="3" />
      <path d="M13 6h3a2 2 0 0 1 2 2v7M11 18H8a2 2 0 0 1-2-2V9" />
    </Svg>
  );
}

/** Floppy disk save-layout icon. */
export function SaveLayoutIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M19 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h11l5 5v11a2 2 0 0 1-2 2z" />
      <polyline points="17 21 17 13 7 13 7 21" />
      <polyline points="7 3 7 8 15 8" />
    </Svg>
  );
}

/** Upload / load-layout icon. */
export function LoadLayoutIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4" />
      <polyline points="17 8 12 3 7 8" />
      <line x1="12" y1="3" x2="12" y2="15" />
    </Svg>
  );
}

/** Causal driver cone (`svCone`) graph icon. */
export function ConeIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="18" cy="6" r="3" />
      <circle cx="6" cy="12" r="3" />
      <circle cx="18" cy="18" r="3" />
      <path d="M8.7 10.7l6.6-3.4M8.7 13.3l6.6 3.4" />
    </Svg>
  );
}

/** Flask icon for counterfactual What-If probes. */
export function WhatIfIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M9 3h6M10 3v6l-5 9a2 2 0 0 0 1.7 3h10.6a2 2 0 0 0 1.7-3l-5-9V3" />
    </Svg>
  );
}

/** Target dot icon for `svDebug` breakpoints and forces. */
export function BreakpointIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="12" cy="12" r="7" />
      <circle cx="12" cy="12" r="3" fill="currentColor" stroke="none" />
    </Svg>
  );
}

/** Pie chart icon for `svCov` coverage telemetry. */
export function CoverageIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M21.21 15.89A10 10 0 1 1 8 2.83" />
      <path d="M22 12A10 10 0 0 0 12 2v10z" />
    </Svg>
  );
}

/** Lightning bolt icon for `svPower` UPF domains. */
export function PowerIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <polygon points="13 2 3 14 12 14 11 22 21 10 12 10 13 2" />
    </Svg>
  );
}

/** Shield check icon for `svAssert` SVA assertions. */
export function AssertionsIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M12 22s8-4 8-10V5l-8-3-8 3v7c0 6 8 10 8 10z" />
      <polyline points="9 12 11 14 15 10" />
    </Svg>
  );
}

/** Warning triangle icon for `svDiag` diagnostics. */
export function DiagnosticsIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M10.29 3.86L1.82 18a2 2 0 0 0 1.71 3h16.94a2 2 0 0 0 1.71-3L13.71 3.86a2 2 0 0 0-3.42 0z" />
      <line x1="12" y1="9" x2="12" y2="13" />
      <line x1="12" y1="17" x2="12.01" y2="17" />
    </Svg>
  );
}

/** Sun icon for color theme switching. */
export function ThemeIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="12" cy="12" r="4" />
      <path d="M12 2v2M12 20v2M4.93 4.93l1.41 1.41M17.66 17.66l1.41 1.41M2 12h2M20 12h2M6.34 17.66l-1.41 1.41M19.07 4.93l-1.41 1.41" />
    </Svg>
  );
}

/** Command symbol (`⌘`) icon for the Command Palette. */
export function CommandIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M18 3a3 3 0 0 0-3 3v12a3 3 0 0 0 3 3 3 3 0 0 0 3-3 3 3 0 0 0-3-3H6a3 3 0 0 0-3 3 3 3 0 0 0 3 3 3 3 0 0 0 3-3V6a3 3 0 0 0-3-3 3 3 0 0 0-3 3 3 3 0 0 0 3 3h12a3 3 0 0 0 3-3 3 3 0 0 0-3-3z" />
    </Svg>
  );
}

/** Question mark icon for the Keyboard & Workflow Guide. */
export function HelpIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <circle cx="12" cy="12" r="10" />
      <path d="M9.09 9a3 3 0 0 1 5.83 1c0 2-3 3-3 3" />
      <line x1="12" y1="17" x2="12.01" y2="17" />
    </Svg>
  );
}

/** Plus (`+`) add-item icon. */
export function PlusIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <line x1="12" y1="5" x2="12" y2="19" />
      <line x1="5" y1="12" x2="19" y2="12" />
    </Svg>
  );
}

/** Trash bin delete-item icon. */
export function TrashIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <polyline points="3 6 5 6 21 6" />
      <path d="M19 6l-1 14a2 2 0 0 1-2 2H8a2 2 0 0 1-2-2L5 6" />
      <path d="M10 11v6M14 11v6" />
    </Svg>
  );
}

/** Downward arrow download / export icon. */
export function DownloadIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4" />
      <polyline points="7 10 12 15 17 10" />
      <line x1="12" y1="15" x2="12" y2="3" />
    </Svg>
  );
}

/** Collapsed tree chevron-right icon. */
export function ChevronRightIcon({ size = 12, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <polyline points="9 6 15 12 9 18" />
    </Svg>
  );
}

/** Expanded tree chevron-down icon. */
export function ChevronDownIcon({ size = 12, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <polyline points="6 9 12 15 18 9" />
    </Svg>
  );
}

/** Silicon chip icon for top-level module scopes in `svTree`. */
export function ScopeModuleIcon({ size = 14, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <rect x="4" y="4" width="16" height="16" rx="2.5" />
      <rect x="8.5" y="8.5" width="7" height="7" rx="1" />
      <path d="M9 1v3M15 1v3M9 20v3M15 20v3M1 9h3M1 15h3M20 9h3M20 15h3" />
    </Svg>
  );
}

/** Block icon for instantiated child module scopes in `svTree`. */
export function ScopeInstanceIcon({ size = 14, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <rect x="3" y="4" width="18" height="16" rx="2.5" />
      <line x1="8" y1="4" x2="8" y2="20" />
      <line x1="12" y1="9" x2="17" y2="9" />
      <line x1="12" y1="14" x2="17" y2="14" />
    </Svg>
  );
}

/** Bus port icon for SystemVerilog `interface` scopes in `svTree`. */
export function ScopeInterfaceIcon({ size = 14, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <path d="M7 7h10v10H7z" />
      <path d="M2 10h5M2 14h5M17 10h5M17 14h5" />
    </Svg>
  );
}

/** Stacked block icon for `generate` scopes in `svTree`. */
export function ScopeGenerateIcon({ size = 14, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <rect x="3" y="4" width="12" height="10" rx="1.5" />
      <path d="M7 14v3a1.5 1.5 0 0 0 1.5 1.5H19a1.5 1.5 0 0 0 1.5-1.5V9.5A1.5 1.5 0 0 0 19 8h-4" />
    </Svg>
  );
}

/** Cube package icon for SystemVerilog `package` scopes in `svTree`. */
export function ScopePackageIcon({ size = 14, ...rest }: IconProps) {
  return (
    <Svg size={size} {...rest}>
      <path d="M12 2.5L20 7v10l-8 4.5L4 17V7l8-4.5z" />
      <polyline points="4 7 12 11.5 20 7" />
      <line x1="12" y1="11.5" x2="12" y2="21.5" />
    </Svg>
  );
}

/** Left sidebar visibility toggle icon (`svTree`). */
export function PaneLeftIcon({ size = 14, active = true, ...rest }: IconProps & { active?: boolean }) {
  return (
    <Svg size={size} {...rest}>
      <rect x="3" y="4" width="18" height="16" rx="2" />
      <rect
        x="4"
        y="5"
        width="5"
        height="14"
        rx="1"
        fill="currentColor"
        stroke="none"
        opacity={active ? 0.88 : 0.16}
      />
    </Svg>
  );
}

/** Bottom dock region visibility toggle icon (`svSource` & `svCone`). */
export function PaneBottomIcon({ size = 14, active = true, ...rest }: IconProps & { active?: boolean }) {
  return (
    <Svg size={size} {...rest}>
      <rect x="3" y="4" width="18" height="16" rx="2" />
      <rect
        x="4"
        y="13"
        width="16"
        height="6"
        rx="1"
        fill="currentColor"
        stroke="none"
        opacity={active ? 0.88 : 0.16}
      />
    </Svg>
  );
}

/** Right sidebar visibility toggle icon (`svAgent`). */
export function PaneRightIcon({ size = 14, active = true, ...rest }: IconProps & { active?: boolean }) {
  return (
    <Svg size={size} {...rest}>
      <rect x="3" y="4" width="18" height="16" rx="2" />
      <rect
        x="15"
        y="5"
        width="5"
        height="14"
        rx="1"
        fill="currentColor"
        stroke="none"
        opacity={active ? 0.88 : 0.16}
      />
    </Svg>
  );
}

/** Activity rail icon for `svTree`. */
export function TreeRailIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <path d="M5 4v14h4" />
      <path d="M5 10h4" />
      <rect x="9" y="3" width="10" height="4" rx="1" />
      <rect x="9" y="8.5" width="10" height="4" rx="1" />
      <rect x="9" y="16" width="10" height="4" rx="1" />
    </Svg>
  );
}

/** Activity rail icon for `svWave`. */
export function WaveRailIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <polyline points="2 15 6 15 6 7 11 7 11 16 16 16 16 9 22 9" />
    </Svg>
  );
}

/** Activity rail icon for `svSource`. */
export function SourceRailIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <polyline points="8 7 3 12 8 17" />
      <polyline points="16 7 21 12 16 17" />
      <line x1="14" y1="5" x2="10" y2="19" />
    </Svg>
  );
}

/** Activity rail icon for `svConsole`. */
export function ConsoleRailIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <rect x="3" y="4" width="18" height="16" rx="2" />
      <polyline points="7 10 10 13 7 16" />
      <line x1="12" y1="16" x2="17" y2="16" />
    </Svg>
  );
}

/** Activity rail icon for `svUVM`. */
export function UvmRailIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <rect x="8" y="3" width="8" height="5" rx="1" />
      <rect x="3" y="15" width="7" height="5" rx="1" />
      <rect x="14" y="15" width="7" height="5" rx="1" />
      <path d="M12 8v3M6.5 15v-4h11v4" />
    </Svg>
  );
}

/** Activity rail icon for toggling Wide `svWave` layout. */
export function WideWaveLayoutIcon(props: IconProps) {
  return (
    <Svg {...props}>
      <rect x="3" y="4" width="18" height="16" rx="2" />
      <line x1="3" y1="12.5" x2="21" y2="12.5" />
      <line x1="9" y1="4" x2="9" y2="12.5" />
      <line x1="15" y1="4" x2="15" y2="12.5" />
    </Svg>
  );
}
