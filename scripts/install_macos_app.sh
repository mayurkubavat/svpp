#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

APP_NAME="SVRun Studio"
BUNDLE_DIR="/Applications/${APP_NAME}.app"
MACOS_DIR="${BUNDLE_DIR}/Contents/MacOS"
RESOURCES_DIR="${BUNDLE_DIR}/Contents/Resources"

echo "==> Building release binary (svrun-studio, native Metal wgpu)"
cargo build --release -p svrun-studio

BIN_PATH="target/release/svrun-studio"
if [[ ! -x "${BIN_PATH}" ]]; then
    echo "ERROR: expected release binary at ${BIN_PATH}"
    exit 1
fi

echo "==> Packaging ${BUNDLE_DIR}"
rm -rf "${BUNDLE_DIR}"
mkdir -p "${MACOS_DIR}" "${RESOURCES_DIR}"
cp "${BIN_PATH}" "${MACOS_DIR}/svrun-studio"
chmod +x "${MACOS_DIR}/svrun-studio"

# Generate a clean native macOS .icns icon (dark indigo tile with emerald waveform step)
ICONSET_DIR="$(mktemp -d)/AppIcon.iconset"
mkdir -p "${ICONSET_DIR}"
python3 - "${ICONSET_DIR}" <<'PY'
import os, struct, sys, zlib

out_dir = sys.argv[1]

def write_png(path, size):
    w = h = size
    rows = []
    for y in range(h):
        row = bytearray([0])
        ny = y / max(1, h - 1)
        for x in range(w):
            nx = x / max(1, w - 1)
            # Rounded square background
            cx, cy = abs(nx - 0.5), abs(ny - 0.5)
            r, g, b, a = 18, 24, 38, 255
            if cx > 0.42 and cy > 0.42 and ((cx - 0.42) ** 2 + (cy - 0.42) ** 2) > (0.08 ** 2):
                a = 0
            else:
                # Subtle border glow
                if cx > 0.45 or cy > 0.45:
                    r, g, b = 56, 189, 248
                # Draw digital waveform trace across middle
                wave_y = 0.65 if (nx < 0.25 or (0.50 <= nx < 0.72)) else 0.35
                on_horiz = abs(ny - wave_y) < 0.045 and 0.12 <= nx <= 0.88
                on_edge = (
                    (abs(nx - 0.25) < 0.032 or abs(nx - 0.50) < 0.032 or abs(nx - 0.72) < 0.032)
                    and 0.32 <= ny <= 0.68
                )
                if on_horiz or on_edge:
                    r, g, b = 64, 212, 134
            row.extend((r, g, b, a))
        rows.append(bytes(row))

    raw = b"".join(rows)
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)

for s in (16, 32, 64, 128, 256, 512):
    write_png(os.path.join(out_dir, f"icon_{s}x{s}.png"), s)
    if s <= 256:
        write_png(os.path.join(out_dir, f"icon_{s}x{s}@2x.png"), s * 2)
PY

if command -v iconutil >/dev/null 2>&1; then
    iconutil -c icns "${ICONSET_DIR}" -o "${RESOURCES_DIR}/AppIcon.icns" || true
fi
rm -rf "$(dirname "${ICONSET_DIR}")"

cat > "${BUNDLE_DIR}/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>SVRun Studio</string>
    <key>CFBundleExecutable</key>
    <string>svrun-studio</string>
    <key>CFBundleIconFile</key>
    <string>AppIcon</string>
    <key>CFBundleIdentifier</key>
    <string>dev.svrun.studio</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>SVRun Studio</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>0.3.0</string>
    <key>CFBundleVersion</key>
    <string>0.3.0</string>
    <key>LSMinimumSystemVersion</key>
    <string>13.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST

echo "==> Installed ${BUNDLE_DIR}"
