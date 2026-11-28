#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

APP_NAME="SVL"
BUNDLE_DIR="/Applications/${APP_NAME}.app"
MACOS_DIR="${BUNDLE_DIR}/Contents/MacOS"
RESOURCES_DIR="${BUNDLE_DIR}/Contents/Resources"

echo "==> Building SVL React/Vite frontend (apps/svl-studio/dist/)"
(
    cd apps/svl-studio
    if [[ ! -d node_modules ]]; then
        npm ci
    fi
    npm run build
)

echo "==> Building pure-C++23 release binaries (svl & svl-studio)"
cmake --preset release
cmake --build --preset release --target svl svl-studio

BIN_PATH="out/build/release/apps/svl-studio/host/svl-studio"
CLI_PATH="out/build/release/apps/svl/svl"
if [[ ! -x "${BIN_PATH}" || ! -x "${CLI_PATH}" ]]; then
    echo "ERROR: expected release binaries at ${BIN_PATH} and ${CLI_PATH}"
    exit 1
fi

echo "==> Packaging ${BUNDLE_DIR} (zero Rust, native macOS WKWebView)"
rm -rf "${BUNDLE_DIR}"
mkdir -p "${MACOS_DIR}" "${RESOURCES_DIR}/dist"
cp "${BIN_PATH}" "${MACOS_DIR}/svl-studio"
cp "${CLI_PATH}" "${MACOS_DIR}/svl"
cp -R apps/svl-studio/dist/. "${RESOURCES_DIR}/dist/"
chmod +x "${MACOS_DIR}/svl-studio" "${MACOS_DIR}/svl"

if [[ -f "apps/svl-studio/assets/icons/icon.icns" ]]; then
    cp "apps/svl-studio/assets/icons/icon.icns" "${RESOURCES_DIR}/AppIcon.icns"
fi

cat > "${BUNDLE_DIR}/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key>
  <string>SVL</string>
  <key>CFBundleDisplayName</key>
  <string>SVL</string>
  <key>CFBundleIdentifier</key>
  <string>dev.svl.studio</string>
  <key>CFBundleVersion</key>
  <string>0.5.0</string>
  <key>CFBundleShortVersionString</key>
  <string>0.5.0</string>
  <key>CFBundleExecutable</key>
  <string>svl-studio</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>NSHighResolutionCapable</key>
  <true/>
</dict>
</plist>
PLIST

echo "Installed ${BUNDLE_DIR} cleanly."
