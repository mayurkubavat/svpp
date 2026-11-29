# Silicon Suite — Unified D3 Branding System

All four sibling Silicon verification tools share the **D3 Die Keyline** visual language:
pure-white macOS Big Sur/Sequoia squircle (`rx=188` on a `1024×1024` canvas), subtle graphite inner die keyline (`#1D1D1F` @ 11% opacity), and a centered heavy `#1D1D1F` typographic base paired with each tool's signature Silicon accent color.

| Tool | Glyph | Role | Accent Name | Hex | Master SVG | Compact SVG |
|---|---|---|---|---|---|---|
| **sv++** | `sv++` | Simulator | Silicon Indigo | `#5856D6` | `svpp-icon.svg` | `svpp-compact.svg` |
| **InFormal** | `in⊢` | Formal Prover | Silicon Emerald | `#248A3D` | `informal-icon.svg` | `informal-compact.svg` |
| **svlang** | `sv//` | Compiler / Lint | Silicon Blue | `#007AFF` | `svlang-icon.svg` | `svlang-compact.svg` |
| **SiliconPaper** | `sp◇` | Arch Diagrams | Silicon Copper | `#EA580C` | `siliconpaper-icon.svg` | `siliconpaper-compact.svg` |

## Regenerating Assets

```bash
# Regenerate SV++ app icons + all 4 D3 suite SVGs in docs/branding/
python3 scripts/generate_app_icon.py --suite --svg-only

# Optional: also render 256px PNGs and macOS .icns bundles (requires librsvg & iconutil)
python3 scripts/generate_app_icon.py --suite --suite-png --suite-icns
```
