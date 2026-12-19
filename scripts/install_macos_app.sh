#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "$0")/.."

APP_NAME="SV++"
BUNDLE_DIR="/Applications/${APP_NAME}.app"
MACOS_DIR="${BUNDLE_DIR}/Contents/MacOS"
RESOURCES_DIR="${BUNDLE_DIR}/Contents/Resources"
LOCAL_BIN_DIR="${HOME}/.local/bin"
SVPP_VERSION="$(sed -nE 's/^[[:space:]]*VERSION[[:space:]]+([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' CMakeLists.txt | head -n 1)"
SVPP_VERSION="${SVPP_VERSION:-1.12.0}"

echo "==> Generating Apple Calendar–style SV++ AppIcon.icns & SVG assets"
ICON_TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${ICON_TMP_DIR}"' EXIT
python3 scripts/generate_app_icon.py --icns "${ICON_TMP_DIR}/AppIcon.icns"

echo "==> Building SV++ React/Vite frontend (apps/svpp-studio/dist/)"
(
    cd apps/svpp-studio
    if [[ ! -d node_modules ]]; then
        npm ci
    fi
    npm run build
)

echo "==> Building pure-C++23 release binaries (svpp & svpp-studio) v${SVPP_VERSION}"
cmake --preset release
cmake --build --preset release --target svpp svpp-studio -j "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"

BIN_PATH="out/build/release/apps/svpp-studio/host/svpp-studio"
CLI_PATH="out/build/release/apps/svpp/svpp"
if [[ ! -x "${BIN_PATH}" || ! -x "${CLI_PATH}" ]]; then
    echo "ERROR: expected release binaries at ${BIN_PATH} and ${CLI_PATH}"
    exit 1
fi

echo "==> Packaging ${BUNDLE_DIR} (zero Rust, native macOS WKWebView)"
rm -rf "${BUNDLE_DIR}"
mkdir -p "${MACOS_DIR}" "${RESOURCES_DIR}/dist"
cp "${BIN_PATH}" "${MACOS_DIR}/svpp-studio"
cp "${CLI_PATH}" "${MACOS_DIR}/svpp"
ln -sf svpp "${MACOS_DIR}/sv++"
cp -R apps/svpp-studio/dist/. "${RESOURCES_DIR}/dist/"
if [[ -d share/uvm ]]; then
    rm -rf "${BUNDLE_DIR}/Contents/share/uvm"
    mkdir -p "${BUNDLE_DIR}/Contents/share/uvm"
    cp -R share/uvm/. "${BUNDLE_DIR}/Contents/share/uvm/"
fi
for extra_share in uvm2020 uvm-ms vams; do
    if [[ -d "share/${extra_share}" ]]; then
        rm -rf "${BUNDLE_DIR}/Contents/share/${extra_share}"
        mkdir -p "${BUNDLE_DIR}/Contents/share/${extra_share}"
        cp -R "share/${extra_share}/." "${BUNDLE_DIR}/Contents/share/${extra_share}/"
    fi
done
chmod +x "${MACOS_DIR}/svpp-studio" "${MACOS_DIR}/svpp"

if [[ -f "${ICON_TMP_DIR}/AppIcon.icns" ]]; then
    cp "${ICON_TMP_DIR}/AppIcon.icns" "${RESOURCES_DIR}/AppIcon.icns"
fi

cat > "${BUNDLE_DIR}/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key>
  <string>SV++</string>
  <key>CFBundleDisplayName</key>
  <string>SV++</string>
  <key>CFBundleIdentifier</key>
  <string>com.mayurkubavat.svpp</string>
  <key>CFBundleVersion</key>
  <string>${SVPP_VERSION}</string>
  <key>CFBundleShortVersionString</key>
  <string>${SVPP_VERSION}</string>
  <key>CFBundleExecutable</key>
  <string>svpp-studio</string>
  <key>CFBundleIconFile</key>
  <string>AppIcon</string>
  <key>CFBundlePackageType</key>
  <string>APPL</string>
  <key>NSHighResolutionCapable</key>
  <true/>
</dict>
</plist>
PLIST

echo "==> Installing CLI into ${LOCAL_BIN_DIR} (svpp + sv++ symlink)"
mkdir -p "${LOCAL_BIN_DIR}"
rm -f "${LOCAL_BIN_DIR}/svpp" "${LOCAL_BIN_DIR}/sv++"
ln -sf "${MACOS_DIR}/svpp" "${LOCAL_BIN_DIR}/svpp"
ln -sf svpp "${LOCAL_BIN_DIR}/sv++"
if [[ -d share/uvm ]]; then
    rm -rf "${HOME}/.local/share/uvm"
    mkdir -p "${HOME}/.local/share/uvm"
    cp -R share/uvm/. "${HOME}/.local/share/uvm/"
fi
for extra_share in uvm2020 uvm-ms vams; do
    if [[ -d "share/${extra_share}" ]]; then
        rm -rf "${HOME}/.local/share/${extra_share}"
        mkdir -p "${HOME}/.local/share/${extra_share}"
        cp -R "share/${extra_share}/." "${HOME}/.local/share/${extra_share}/"
    fi
done

echo "Installed ${BUNDLE_DIR} and ${LOCAL_BIN_DIR}/sv++ cleanly."
