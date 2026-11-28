#!/usr/bin/env python3
"""Deterministic Apple Calendar–style `sv++` icon generator (SVG + macOS `.icns`).

Generates:
  - `apps/svpp-studio/assets/svpp-icon.svg` (1024x1024 macOS Big Sur/Sequoia squircle)
  - `apps/svpp-studio/public/favicon.svg`   (64x64 crisp favicon / header mark)
  - `apps/svpp-studio/public/logo.svg`      (64x64 studio logo asset)
  - Optional macOS `.icns` via `rsvg-convert` + `iconutil` (`--icns <path>`)
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

MACOS_MASTER_SVG = """<svg xmlns="http://www.w3.org/2000/svg" width="1024" height="1024" viewBox="0 0 1024 1024" fill="none">
  <defs>
    <filter id="cardShadow" x="56" y="64" width="912" height="920" filterUnits="userSpaceOnUse" color-interpolation-filters="sRGB">
      <feDropShadow dx="0" dy="18" stdDeviation="22" flood-color="#000000" flood-opacity="0.16"/>
    </filter>
    <linearGradient id="bodyWhite" x1="512" y1="96" x2="512" y2="928" gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#FFFFFF"/>
      <stop offset="100%" stop-color="#F5F5F7"/>
    </linearGradient>
    <clipPath id="squircleClip">
      <rect x="96" y="96" width="832" height="832" rx="188" ry="188"/>
    </clipPath>
  </defs>

  <!-- Clean white macOS squircle body with subtle depth shadow (D3 Die Keyline + Silicon Indigo) -->
  <g filter="url(#cardShadow)">
    <g clip-path="url(#squircleClip)">
      <rect x="96" y="96" width="832" height="832" fill="url(#bodyWhite)"/>
      <!-- Subtle graphite inner die keyline -->
      <rect x="148" y="148" width="728" height="728" rx="142" ry="142" fill="none" stroke="#1D1D1F" stroke-opacity="0.11" stroke-width="7"/>
      <!-- Centered bold centerpiece: sv++ at 150% scale with Silicon Indigo ++ -->
      <text
        x="512"
        y="518"
        text-anchor="middle"
        dominant-baseline="central"
        font-family="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
        font-size="240"
        font-weight="800"
        letter-spacing="-8.4"
      ><tspan fill="#1D1D1F">sv</tspan><tspan fill="#5856D6">++</tspan></text>
    </g>
    <!-- Crisp macOS hairline border -->
    <rect
      x="98"
      y="98"
      width="828"
      height="828"
      rx="186"
      ry="186"
      stroke="#000000"
      stroke-opacity="0.09"
      stroke-width="4"
    />
  </g>
</svg>
"""

COMPACT_FAVICON_SVG = """<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64" fill="none">
  <defs>
    <clipPath id="favClip">
      <rect x="3" y="3" width="58" height="58" rx="14" ry="14"/>
    </clipPath>
  </defs>
  <g clip-path="url(#favClip)">
    <rect x="3" y="3" width="58" height="58" fill="#FFFFFF"/>
    <rect x="7" y="7" width="50" height="50" rx="10.5" ry="10.5" fill="none" stroke="#1D1D1F" stroke-opacity="0.12" stroke-width="0.75"/>
    <text
      x="32"
      y="32.5"
      text-anchor="middle"
      dominant-baseline="central"
      font-family="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
      font-size="17.25"
      font-weight="800"
      letter-spacing="-0.6"
    ><tspan fill="#1D1D1F">sv</tspan><tspan fill="#5856D6">++</tspan></text>
  </g>
  <rect x="3.5" y="3.5" width="57" height="57" rx="13.5" ry="13.5" stroke="#D1D1D6" stroke-width="1"/>
</svg>
"""

ICONSET_SPECS = [
    ("icon_16x16.png", 16),
    ("icon_16x16@2x.png", 32),
    ("icon_32x32.png", 32),
    ("icon_32x32@2x.png", 64),
    ("icon_128x128.png", 128),
    ("icon_128x128@2x.png", 256),
    ("icon_256x256.png", 256),
    ("icon_256x256@2x.png", 512),
    ("icon_512x512.png", 512),
    ("icon_512x512@2x.png", 1024),
]


def render_png(svg_path: Path, png_path: Path, size: int) -> None:
    rsvg = shutil.which("rsvg-convert")
    if rsvg:
        subprocess.run(
            [rsvg, "-w", str(size), "-h", str(size), "-o", str(png_path), str(svg_path)],
            check=True,
        )
        return
    raise RuntimeError("rsvg-convert not found; install librsvg or pass --svg-only")


def build_icns(master_svg: Path, icns_out: Path) -> None:
    iconutil = shutil.which("iconutil")
    if not iconutil:
        raise RuntimeError("iconutil not found (macOS required to build .icns)")
    icns_out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="svpp_icon_") as tmp:
        iconset = Path(tmp) / "AppIcon.iconset"
        iconset.mkdir()
        for fname, px in ICONSET_SPECS:
            render_png(master_svg, iconset / fname, px)
        subprocess.run([iconutil, "-c", "icns", str(iconset), "-o", str(icns_out)], check=True)


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description="Generate Apple Calendar–style sv++ SVG & .icns assets")
    parser.add_argument(
        "--icns",
        type=Path,
        default=None,
        help="Optional output path for compiled macOS AppIcon.icns",
    )
    parser.add_argument(
        "--svg-only",
        action="store_true",
        help="Only write SVG assets into apps/svpp-studio/ (skip .icns compilation)",
    )
    args = parser.parse_args()

    master_svg = repo_root / "apps" / "svpp-studio" / "assets" / "svpp-icon.svg"
    favicon_svg = repo_root / "apps" / "svpp-studio" / "public" / "favicon.svg"
    logo_svg = repo_root / "apps" / "svpp-studio" / "public" / "logo.svg"

    master_svg.parent.mkdir(parents=True, exist_ok=True)
    favicon_svg.parent.mkdir(parents=True, exist_ok=True)
    master_svg.write_text(MACOS_MASTER_SVG, encoding="utf-8")
    favicon_svg.write_text(COMPACT_FAVICON_SVG, encoding="utf-8")
    logo_svg.write_text(COMPACT_FAVICON_SVG, encoding="utf-8")
    print(f"Wrote {master_svg.relative_to(repo_root)}, {favicon_svg.relative_to(repo_root)}, {logo_svg.relative_to(repo_root)}")

    if args.icns is not None and not args.svg_only:
        build_icns(master_svg, args.icns)
        print(f"Built {args.icns}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
