#!/usr/bin/env python3
"""Deterministic Apple Calendar–style D3 Suite icon generator (SVG + macOS `.icns`).

Generates:
  - `apps/svpp-studio/assets/svpp-icon.svg` (1024x1024 macOS Big Sur/Sequoia squircle)
  - `apps/svpp-studio/public/favicon.svg`   (64x64 crisp favicon / header mark)
  - `apps/svpp-studio/public/logo.svg`      (64x64 studio logo asset)
  - With `--suite`: unified D3 squircle + subtle graphite die-keyline SVGs into
    `docs/branding/` for all 4 sibling Silicon tools:
      * `svpp`         (`sv++`, Silicon Indigo `#5856D6`)
      * `informal`     (`in⊢`,  Silicon Emerald `#248A3D`)
      * `svlang`       (`sv//`, Silicon Blue `#007AFF`)
      * `siliconpaper` (`sp◇`,  Silicon Copper `#EA580C`)
  - Optional macOS asset catalog PNGs and manifest (`--appiconset <dir>`)
  - Optional macOS `.icns` via `rsvg-convert` + `iconutil` (`--icns <path>`)
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


@dataclass(frozen=True)
class SuiteBrand:
    """Visual identity parameters for one Silicon Suite tool icon."""

    tool_id: str
    display_name: str
    role: str
    base_glyph: str
    accent_glyph: str
    accent_hex: str
    accent_name: str
    letter_spacing_master: float = -8.0
    letter_spacing_compact: float = -0.6


SUITE_BRANDS: tuple[SuiteBrand, ...] = (
    SuiteBrand(
        tool_id="svpp",
        display_name="sv++",
        role="Simulator",
        base_glyph="sv",
        accent_glyph="++",
        accent_hex="#5856D6",
        accent_name="Silicon Indigo",
        letter_spacing_master=-8.4,
        letter_spacing_compact=-0.6,
    ),
    SuiteBrand(
        tool_id="informal",
        display_name="InFormal",
        role="Formal Prover",
        base_glyph="in",
        accent_glyph="⊢",
        accent_hex="#248A3D",
        accent_name="Silicon Emerald",
        letter_spacing_master=-6.0,
        letter_spacing_compact=-0.45,
    ),
    SuiteBrand(
        tool_id="svlang",
        display_name="svlang",
        role="Compiler / Lint",
        base_glyph="sv",
        accent_glyph="//",
        accent_hex="#007AFF",
        accent_name="Silicon Blue",
        letter_spacing_master=-8.0,
        letter_spacing_compact=-0.55,
    ),
    SuiteBrand(
        tool_id="siliconpaper",
        display_name="SiliconPaper",
        role="Arch Diagrams",
        base_glyph="sp",
        accent_glyph="◇",
        accent_hex="#EA580C",
        accent_name="Silicon Copper",
        letter_spacing_master=-6.0,
        letter_spacing_compact=-0.45,
    ),
)


def render_master_svg(brand: SuiteBrand) -> str:
    """Render the 1024x1024 master SVG icon for a suite brand."""
    uid = brand.tool_id
    return f"""<svg xmlns="http://www.w3.org/2000/svg"
     width="1024" height="1024" viewBox="0 0 1024 1024" fill="none">
  <defs>
    <filter id="cardShadow_{uid}" x="56" y="64" width="912" height="920"
            filterUnits="userSpaceOnUse" color-interpolation-filters="sRGB">
      <feDropShadow dx="0" dy="18" stdDeviation="22" flood-color="#000000" flood-opacity="0.16"/>
    </filter>
    <linearGradient id="bodyWhite_{uid}" x1="512" y1="96" x2="512" y2="928"
                    gradientUnits="userSpaceOnUse">
      <stop offset="0%" stop-color="#FFFFFF"/>
      <stop offset="100%" stop-color="#F5F5F7"/>
    </linearGradient>
    <clipPath id="squircleClip_{uid}">
      <rect x="96" y="96" width="832" height="832" rx="188" ry="188"/>
    </clipPath>
  </defs>

  <!-- White macOS squircle body with shadow (D3 Die Keyline + {brand.accent_name}) -->
  <g filter="url(#cardShadow_{uid})">
    <g clip-path="url(#squircleClip_{uid})">
      <rect x="96" y="96" width="832" height="832" fill="url(#bodyWhite_{uid})"/>
      <!-- Subtle graphite inner die keyline -->
      <rect x="148" y="148" width="728" height="728" rx="142" ry="142"
            fill="none" stroke="#1D1D1F" stroke-opacity="0.11" stroke-width="7"/>
      <!-- Centered bold centerpiece: {brand.base_glyph}{brand.accent_glyph} -->
      <text
        x="512"
        y="518"
        text-anchor="middle"
        dominant-baseline="central"
        font-family="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
        font-size="240"
        font-weight="800"
        letter-spacing="{brand.letter_spacing_master}"
      ><tspan fill="#1D1D1F">{brand.base_glyph}</tspan><tspan
        fill="{brand.accent_hex}">{brand.accent_glyph}</tspan></text>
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


def render_compact_svg(brand: SuiteBrand) -> str:
    """Render the 64x64 compact favicon/header SVG for a suite brand."""
    uid = brand.tool_id
    return f"""<svg xmlns="http://www.w3.org/2000/svg"
     width="64" height="64" viewBox="0 0 64 64" fill="none">
  <defs>
    <clipPath id="favClip_{uid}">
      <rect x="3" y="3" width="58" height="58" rx="14" ry="14"/>
    </clipPath>
  </defs>
  <g clip-path="url(#favClip_{uid})">
    <rect x="3" y="3" width="58" height="58" fill="#FFFFFF"/>
    <rect x="7" y="7" width="50" height="50" rx="10.5" ry="10.5"
          fill="none" stroke="#1D1D1F" stroke-opacity="0.12" stroke-width="0.75"/>
    <text
      x="32"
      y="32.5"
      text-anchor="middle"
      dominant-baseline="central"
      font-family="SF Pro Display, -apple-system, Helvetica Neue, Arial, sans-serif"
      font-size="17.25"
      font-weight="800"
      letter-spacing="{brand.letter_spacing_compact}"
    ><tspan fill="#1D1D1F">{brand.base_glyph}</tspan><tspan
      fill="{brand.accent_hex}">{brand.accent_glyph}</tspan></text>
  </g>
  <rect x="3.5" y="3.5" width="57" height="57" rx="13.5" ry="13.5"
        stroke="#D1D1D6" stroke-width="1"/>
</svg>
"""


MACOS_MASTER_SVG = render_master_svg(SUITE_BRANDS[0])
COMPACT_FAVICON_SVG = render_compact_svg(SUITE_BRANDS[0])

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
    """Rasterize an SVG file to a square PNG via ``rsvg-convert``."""
    rsvg = shutil.which("rsvg-convert")
    if rsvg:
        subprocess.run(
            [rsvg, "-w", str(size), "-h", str(size), "-o", str(png_path), str(svg_path)],
            check=True,
        )
        return
    raise RuntimeError("rsvg-convert not found; install librsvg or pass --svg-only")


def build_appiconset(master_svg: Path, out_dir: Path) -> None:
    """Render the macOS slots and their manifest directly for actool."""
    out_dir.mkdir(parents=True, exist_ok=True)
    images = []
    for name, pixels in ICONSET_SPECS:
        render_png(master_svg, out_dir / name, pixels)
        scale = 2 if name.endswith("@2x.png") else 1
        points = pixels // scale
        images.append({
            "filename": name,
            "idiom": "mac",
            "scale": f"{scale}x",
            "size": f"{points}x{points}",
        })
    catalog = {"images": images, "info": {"author": "xcode", "version": 1}}
    (out_dir / "Contents.json").write_text(json.dumps(catalog, indent=2) + "\n", encoding="utf-8")


def build_icns(master_svg: Path, icns_out: Path) -> None:
    """Compile a macOS ``.icns`` icon bundle from ``master_svg`` using ``iconutil``."""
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


def generate_suite(branding_dir: Path, build_pngs: bool, build_icns_files: bool) -> list[Path]:
    """Write SVG (and optional PNG/ICNS) assets for all Silicon Suite tools."""
    branding_dir.mkdir(parents=True, exist_ok=True)
    written: list[Path] = []
    for brand in SUITE_BRANDS:
        master_path = branding_dir / f"{brand.tool_id}-icon.svg"
        compact_path = branding_dir / f"{brand.tool_id}-compact.svg"
        master_path.write_text(render_master_svg(brand), encoding="utf-8")
        compact_path.write_text(render_compact_svg(brand), encoding="utf-8")
        written.extend([master_path, compact_path])
        if build_pngs:
            png_path = branding_dir / f"{brand.tool_id}-icon-256.png"
            render_png(master_path, png_path, 256)
            written.append(png_path)
        if build_icns_files:
            icns_path = branding_dir / f"{brand.tool_id}.icns"
            build_icns(master_path, icns_path)
            written.append(icns_path)
    return written


def main() -> int:
    """CLI entry point for generating SV++ and Silicon Suite icon assets."""
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description="Generate unified D3 Suite & sv++ Apple Calendar–style SVG / PNG / .icns assets"
    )
    parser.add_argument(
        "--appiconset",
        type=Path,
        help="Write macOS icon PNGs and Contents.json to this .appiconset directory",
    )
    parser.add_argument(
        "--icns",
        type=Path,
        default=None,
        help="Optional output path for compiled macOS AppIcon.icns",
    )
    parser.add_argument(
        "--svg-only",
        action="store_true",
        help="Only write SVG assets (skip PNG/.icns compilation)",
    )
    parser.add_argument(
        "--suite",
        action="store_true",
        help=(
            "Generate unified D3 Suite logos for sv++, InFormal, svlang, "
            "and SiliconPaper in docs/branding/"
        ),
    )
    parser.add_argument(
        "--suite-dir",
        type=Path,
        default=None,
        help="Target directory for --suite assets (default: <repo>/docs/branding)",
    )
    parser.add_argument(
        "--suite-png",
        action="store_true",
        help="Also render 256px PNG previews when using --suite (requires rsvg-convert)",
    )
    parser.add_argument(
        "--suite-icns",
        action="store_true",
        help=(
            "Also compile macOS .icns bundles for all 4 suite tools "
            "(requires rsvg-convert & iconutil)"
        ),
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
    print(
        f"Wrote {master_svg.relative_to(repo_root)}, "
        f"{favicon_svg.relative_to(repo_root)}, "
        f"{logo_svg.relative_to(repo_root)}"
    )

    if args.suite:
        out_dir = args.suite_dir or (repo_root / "docs" / "branding")
        written = generate_suite(
            out_dir,
            build_pngs=(args.suite_png and not args.svg_only),
            build_icns_files=(args.suite_icns and not args.svg_only),
        )
        rel_list = [
            str(p.relative_to(repo_root)) if p.is_relative_to(repo_root) else str(p)
            for p in written
        ]
        print(f"Wrote D3 Suite assets ({len(rel_list)} files): {', '.join(rel_list)}")

    if args.appiconset is not None and not args.svg_only:
        build_appiconset(master_svg, args.appiconset)
        print(f"Built {args.appiconset}")
    if args.icns is not None and not args.svg_only:
        build_icns(master_svg, args.icns)
        print(f"Built {args.icns}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
