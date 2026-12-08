#!/usr/bin/env bash
# =============================================================================
# scripts/package_macos_release.sh — Signed macOS Release Packager for SV++
#
# Modes:
#   --mode mas     Mac App Store sandboxed SV++.app + signed SV++-<ver>-mas.pkg
#                  (built with -DSVPP_MAS_SANDBOX=ON, minimal MAS entitlements)
#   --mode direct  Direct-distributed SV++.app (Studio + CLI) + signed .dmg
#                  (optional --notarize via xcrun notarytool + stapler)
#
# Zero secrets live in this script. Signing identities come from Keychain
# (or env vars) and notarization uses a Keychain profile or ASC API key.
# =============================================================================
set -euo pipefail
export COPYFILE_DISABLE=1

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "${REPO_ROOT}"

MODE=""
VERSION="1.7.0"
BUILD_NUMBER="1"
MIN_MACOS="14.0"
OUT_DIR="${REPO_ROOT}/out/dist/macos"
SKIP_BUILD=0
DO_NOTARIZE=0
NOTARY_PROFILE="${SVPP_NOTARY_PROFILE:-}"
PROFILE_PATH="${SVPP_MAS_PROVISIONING_PROFILE:-}"

TEAM_ID="${SVPP_APPLE_TEAM_ID:-D5QC3DXKLB}"
MAS_APP_SIGN_ID="${SVPP_MAS_APP_SIGN_ID:-Apple Distribution: Mayur Kubavat (${TEAM_ID})}"
MAS_INSTALLER_SIGN_ID="${SVPP_MAS_INSTALLER_SIGN_ID:-3rd Party Mac Developer Installer: Mayur Kubavat (${TEAM_ID})}"
DIRECT_APP_SIGN_ID="${SVPP_DIRECT_APP_SIGN_ID:-Developer ID Application: Mayur Kubavat (${TEAM_ID})}"

usage() {
  cat <<'EOF'
Usage: scripts/package_macos_release.sh --mode <mas|direct> [options]

Options:
  --mode <mas|direct>       Release channel (required)
  --version <semver>        CFBundleShortVersionString (default: 1.7.0)
  --build <int>             CFBundleVersion (default: 1)
  --min-macos <ver>         LSMinimumSystemVersion (default: 14.0)
  --out-dir <dir>           Output directory (default: out/dist/macos)
  --profile <path>          .provisionprofile for --mode mas (auto-detected if omitted)
  --skip-build              Reuse existing built binaries & apps/svpp-studio/dist
  --notarize                Notarize & staple --mode direct .dmg (requires --notary-profile
                            or ASC_API_KEY_PATH / ASC_API_KEY_ID / ASC_API_ISSUER_ID)
  --notary-profile <name>   Keychain profile name created with `xcrun notarytool store-credentials`
  -h, --help                Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode) MODE="${2:?}"; shift 2 ;;
    --version) VERSION="${2:?}"; shift 2 ;;
    --build) BUILD_NUMBER="${2:?}"; shift 2 ;;
    --min-macos) MIN_MACOS="${2:?}"; shift 2 ;;
    --out-dir) OUT_DIR="${2:?}"; shift 2 ;;
    --profile) PROFILE_PATH="${2:?}"; shift 2 ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --notarize) DO_NOTARIZE=1; shift ;;
    --notary-profile) NOTARY_PROFILE="${2:?}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ "${MODE}" != "mas" && "${MODE}" != "direct" ]]; then
  echo "ERROR: --mode must be 'mas' or 'direct'" >&2
  usage >&2
  exit 2
fi

MAS_BUILD_DIR="${REPO_ROOT}/out/build/release-mas"
DIRECT_BUILD_DIR="${REPO_ROOT}/out/build/release"

if [[ "${SKIP_BUILD}" -eq 0 ]]; then
  echo "==> Building fresh SV++ Studio frontend (apps/svpp-studio/dist/)"
  (
    cd apps/svpp-studio
    if [[ ! -d node_modules ]]; then
      npm ci
    fi
    npm run build
  )

  if [[ "${MODE}" == "mas" ]]; then
    echo "==> Building C++23 Mac App Store sandbox binary (-DSVPP_MAS_SANDBOX=ON, minos=${MIN_MACOS})"
    cmake -S "${REPO_ROOT}" -B "${MAS_BUILD_DIR}" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_CXX_STANDARD=23 \
      -DCMAKE_CXX_EXTENSIONS=OFF \
      -DCMAKE_OSX_DEPLOYMENT_TARGET="${MIN_MACOS}" \
      -DSVPP_USE_STATIC_FMT=ON \
      -DSVPP_BUILD_TESTS=OFF \
      -DSVPP_ENABLE_WARNINGS_AS_ERRORS=ON \
      -DSVPP_ENABLE_CRAVE=OFF \
      -DSVPP_ENABLE_FC4SC=OFF \
      -DSVPP_ENABLE_LP=OFF \
      -DSVPP_MAS_SANDBOX=ON
    cmake --build "${MAS_BUILD_DIR}" --target svpp-studio -j 6
  else
    echo "==> Building C++23 Direct release binaries (svpp + svpp-studio, minos=${MIN_MACOS})"
    cmake --preset release -DCMAKE_OSX_DEPLOYMENT_TARGET="${MIN_MACOS}" -DSVPP_MAS_SANDBOX=OFF
    cmake --build --preset release --target svpp svpp-studio -j 6
  fi
fi

if [[ "${MODE}" == "mas" ]]; then
  # Strictly require the dedicated SVPP_MAS_SANDBOX=ON build — never fall back to direct or /Applications
  STUDIO_BIN="${MAS_BUILD_DIR}/apps/svpp-studio/host/svpp-studio"
else
  STUDIO_BIN="${DIRECT_BUILD_DIR}/apps/svpp-studio/host/svpp-studio"
fi
CLI_BIN="${DIRECT_BUILD_DIR}/apps/svpp/svpp"
DIST_DIR="${REPO_ROOT}/apps/svpp-studio/dist"

if [[ "${MODE}" == "direct" && "${SKIP_BUILD}" -eq 1 ]]; then
  if [[ ! -x "${STUDIO_BIN}" && -x "/Applications/SV++.app/Contents/MacOS/svpp-studio" ]]; then
    STUDIO_BIN="/Applications/SV++.app/Contents/MacOS/svpp-studio"
  fi
  if [[ ! -x "${CLI_BIN}" && -x "/Applications/SV++.app/Contents/MacOS/svpp" ]]; then
    CLI_BIN="/Applications/SV++.app/Contents/MacOS/svpp"
  fi
  if [[ ! -f "${DIST_DIR}/index.html" && -f "/Applications/SV++.app/Contents/Resources/dist/index.html" ]]; then
    DIST_DIR="/Applications/SV++.app/Contents/Resources/dist"
  fi
fi

if [[ ! -x "${STUDIO_BIN}" ]]; then
  if [[ "${MODE}" == "mas" ]]; then
    echo "ERROR: MAS sandbox svpp-studio binary (-DSVPP_MAS_SANDBOX=ON) not found at ${STUDIO_BIN}. Run without --skip-build or build ${MAS_BUILD_DIR} first." >&2
  else
    echo "ERROR: svpp-studio binary not found at ${STUDIO_BIN}" >&2
  fi
  exit 1
fi
if [[ "${MODE}" == "direct" && ! -x "${CLI_BIN}" ]]; then
  echo "ERROR: svpp CLI binary not found at ${CLI_BIN}" >&2
  exit 1
fi
if [[ ! -f "${DIST_DIR}/index.html" ]]; then
  echo "ERROR: Studio frontend dist not found at ${DIST_DIR}/index.html" >&2
  exit 1
fi

# Verify Studio UI dist is up-to-date when reusing existing build artifacts
if [[ "${SKIP_BUILD}" -eq 1 && -d "${REPO_ROOT}/apps/svpp-studio/src" ]]; then
  newer_src="$(find "${REPO_ROOT}/apps/svpp-studio/src" -type f -newer "${DIST_DIR}/index.html" -print -quit 2>/dev/null || true)"
  if [[ -n "${newer_src}" ]]; then
    echo "WARNING: Studio UI dist (${DIST_DIR}/index.html) is older than ${newer_src}; rebuild with 'npm run build' or omit --skip-build." >&2
  fi
fi

STAGE_DIR="${OUT_DIR}/${MODE}"
APP_DIR="${STAGE_DIR}/SV++.app"
MACOS_DIR="${APP_DIR}/Contents/MacOS"
FRAMEWORKS_DIR="${APP_DIR}/Contents/Frameworks"
RESOURCES_DIR="${APP_DIR}/Contents/Resources"
UVM_DEST_DIR="${APP_DIR}/Contents/share/uvm"

rm -rf "${STAGE_DIR}"
mkdir -p "${MACOS_DIR}" "${FRAMEWORKS_DIR}" "${RESOURCES_DIR}/dist" "${UVM_DEST_DIR}"

echo "==> Generating SV++ AppIcon.icns & compiled Assets.car (App Store Connect logo)"
python3 scripts/generate_app_icon.py --icns "${RESOURCES_DIR}/AppIcon.icns"
ASSET_TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${ASSET_TMP_DIR}"' EXIT
ICONSET_DIR="${ASSET_TMP_DIR}/AppIcon.iconset"
APPICONSET_DIR="${ASSET_TMP_DIR}/Assets.xcassets/AppIcon.appiconset"
mkdir -p "${APPICONSET_DIR}"
iconutil -c iconset -o "${ICONSET_DIR}" "${RESOURCES_DIR}/AppIcon.icns"
cp "${ICONSET_DIR}"/*.png "${APPICONSET_DIR}/"
cat > "${ASSET_TMP_DIR}/Assets.xcassets/Contents.json" <<'JSON'
{ "info": { "author": "xcode", "version": 1 } }
JSON
cat > "${APPICONSET_DIR}/Contents.json" <<'JSON'
{
  "images": [
    { "filename": "icon_16x16.png",      "idiom": "mac", "scale": "1x", "size": "16x16" },
    { "filename": "icon_16x16@2x.png",   "idiom": "mac", "scale": "2x", "size": "16x16" },
    { "filename": "icon_32x32.png",      "idiom": "mac", "scale": "1x", "size": "32x32" },
    { "filename": "icon_32x32@2x.png",   "idiom": "mac", "scale": "2x", "size": "32x32" },
    { "filename": "icon_128x128.png",    "idiom": "mac", "scale": "1x", "size": "128x128" },
    { "filename": "icon_128x128@2x.png", "idiom": "mac", "scale": "2x", "size": "128x128" },
    { "filename": "icon_256x256.png",    "idiom": "mac", "scale": "1x", "size": "256x256" },
    { "filename": "icon_256x256@2x.png", "idiom": "mac", "scale": "2x", "size": "256x256" },
    { "filename": "icon_512x512.png",    "idiom": "mac", "scale": "1x", "size": "512x512" },
    { "filename": "icon_512x512@2x.png", "idiom": "mac", "scale": "2x", "size": "512x512" }
  ],
  "info": { "author": "xcode", "version": 1 }
}
JSON
xcrun actool \
  --compile "${RESOURCES_DIR}" \
  --platform macosx \
  --minimum-deployment-target "${MIN_MACOS}" \
  --app-icon AppIcon \
  --output-partial-info-plist "${ASSET_TMP_DIR}/assetcatalog_generated_info.plist" \
  "${ASSET_TMP_DIR}/Assets.xcassets" >/dev/null
if [[ ! -s "${RESOURCES_DIR}/Assets.car" ]]; then
  echo "ERROR: actool failed to generate ${RESOURCES_DIR}/Assets.car" >&2
  exit 1
fi

echo "==> Assembling ${APP_DIR} (mode=${MODE}, version=${VERSION} (${BUILD_NUMBER}))"
cp "${STUDIO_BIN}" "${MACOS_DIR}/svpp-studio"
chmod 755 "${MACOS_DIR}/svpp-studio"

if [[ "${MODE}" == "direct" ]]; then
  cp "${CLI_BIN}" "${MACOS_DIR}/svpp"
  chmod 755 "${MACOS_DIR}/svpp"
  ln -sf svpp "${MACOS_DIR}/sv++"
fi

cp -R "${DIST_DIR}/." "${RESOURCES_DIR}/dist/"

# Bundle ALL pure-SV UVM 1.2 library files and fail hard if any required file is missing
if [[ ! -d "${REPO_ROOT}/share/uvm" ]]; then
  echo "ERROR: missing required UVM runtime directory at ${REPO_ROOT}/share/uvm" >&2
  exit 1
fi
rm -rf "${UVM_DEST_DIR}"
mkdir -p "${UVM_DEST_DIR}"
cp -R "${REPO_ROOT}/share/uvm/." "${UVM_DEST_DIR}/"
for uvm_req in uvm_pkg.sv uvm_macros.svh base/uvm_root.svh seq/uvm_sequence.svh reg/uvm_reg.svh LICENSE.txt NOTICE.txt; do
  if [[ ! -s "${UVM_DEST_DIR}/${uvm_req}" ]]; then
    echo "ERROR: required UVM file missing or empty after copy: ${UVM_DEST_DIR}/${uvm_req}" >&2
    exit 1
  fi
done
for extra_share in uvm-ms vams; do
  if [[ -d "${REPO_ROOT}/share/${extra_share}" ]]; then
    rm -rf "${APP_DIR}/Contents/share/${extra_share}"
    mkdir -p "${APP_DIR}/Contents/share/${extra_share}"
    cp -R "${REPO_ROOT}/share/${extra_share}/." "${APP_DIR}/Contents/share/${extra_share}/"
  fi
done

# Render Info.plist from template, inject Xcode/SDK DT* metadata & CFBundleIconName, and validate
sed \
  -e "s/@VERSION@/${VERSION}/g" \
  -e "s/@BUILD_NUMBER@/${BUILD_NUMBER}/g" \
  -e "s/@MIN_MACOS@/${MIN_MACOS}/g" \
  "${REPO_ROOT}/packaging/macos/Info.plist.in" > "${APP_DIR}/Contents/Info.plist"

PLIST_PATH="${APP_DIR}/Contents/Info.plist"
SDK_VER="$(xcrun --sdk macosx --show-sdk-version 2>/dev/null || echo '15.0')"
SDK_BUILD="$(xcrun --sdk macosx --show-sdk-build-version 2>/dev/null || echo '24A335')"
HOST_OS_BUILD="$(sw_vers -buildVersion 2>/dev/null || echo "${SDK_BUILD}")"
XCODE_VER_RAW="$(xcodebuild -version 2>/dev/null | awk '/^Xcode /{v=$2} END{print (v ? v : "16.0")}')"
XCODE_BUILD="$(xcodebuild -version 2>/dev/null | awk '/^Build version /{v=$3} END{print (v ? v : "16A242d")}')"
# Format DTXcode as 4-digit MMmm (e.g. 27.2 -> 2720, 16.2 -> 1620)
XCODE_MAJOR="${XCODE_VER_RAW%%.*}"
XCODE_MINOR_PART="${XCODE_VER_RAW#*.}"
XCODE_MINOR="${XCODE_MINOR_PART%%.*}"
[[ "${XCODE_MINOR}" == "${XCODE_VER_RAW}" ]] && XCODE_MINOR="0"
DT_XCODE="$(printf '%02d%d0' "${XCODE_MAJOR}" "${XCODE_MINOR}")"

plist_set() {
  local key="$1"
  local val="$2"
  /usr/libexec/PlistBuddy -c "Set :${key} ${val}" "${PLIST_PATH}" 2>/dev/null || \
    /usr/libexec/PlistBuddy -c "Add :${key} string ${val}" "${PLIST_PATH}"
}
plist_set "CFBundleIconName" "AppIcon"
plist_set "BuildMachineOSBuild" "${HOST_OS_BUILD}"
plist_set "DTCompiler" "com.apple.compilers.llvm.clang.1_0"
plist_set "DTPlatformBuild" "${SDK_BUILD}"
plist_set "DTPlatformName" "macosx"
plist_set "DTPlatformVersion" "${SDK_VER}"
plist_set "DTSDKBuild" "${SDK_BUILD}"
plist_set "DTSDKName" "macosx${SDK_VER}"
plist_set "DTXcode" "${DT_XCODE}"
plist_set "DTXcodeBuild" "${XCODE_BUILD}"
# Strip NSAppTransportSecurity in MAS mode (WKWebView uses svpp:// + svppRpc; no HTTP localhost)
if [[ "${MODE}" == "mas" ]]; then
  /usr/libexec/PlistBuddy -c "Delete :NSAppTransportSecurity" "${PLIST_PATH}" 2>/dev/null || true
fi
plutil -lint "${PLIST_PATH}" >/dev/null

# Track original source directories of vendored dylibs so @loader_path/* resolves reliably
DYLIB_ORIGIN_MAP="${STAGE_DIR}/.dylib_origins.tsv"
: > "${DYLIB_ORIGIN_MAP}"

lookup_origin_dir() {
  local base="$1"
  awk -F'\t' -v b="${base}" '$1 == b { print $2; exit }' "${DYLIB_ORIGIN_MAP}"
}

record_origin_dir() {
  local base="$1"
  local dir="$2"
  if [[ -z "$(lookup_origin_dir "${base}")" ]]; then
    printf '%s\t%s\n' "${base}" "${dir}" >> "${DYLIB_ORIGIN_MAP}"
  fi
}

# Recursively resolve @rpath/* or @loader_path/* non-system dylibs
resolve_relative_lib() {
  local ref="$1"
  local source_bin="$2"
  local rel="${ref#@rpath/}"
  rel="${rel#@loader_path/}"
  local rpath candidate origin_dir

  origin_dir="$(lookup_origin_dir "$(basename "${source_bin}")")"
  if [[ -n "${origin_dir}" && -f "${origin_dir}/${rel}" ]]; then
    echo "${origin_dir}/${rel}"
    return 0
  fi

  while IFS= read -r rpath; do
    [[ -z "${rpath}" ]] && continue
    candidate="${rpath}/${rel}"
    if [[ -f "${candidate}" ]]; then
      echo "${candidate}"
      return 0
    fi
  done < <(otool -l "${source_bin}" | awk '/cmd LC_RPATH/{f=1;next} f && /path /{print $2; f=0}')

  for candidate in \
    "/opt/homebrew/lib/${rel}" \
    /opt/homebrew/opt/*/lib/"${rel}" \
    "/usr/local/lib/${rel}" \
    /usr/local/opt/*/lib/"${rel}" \
    "${HOME}/.local/opt/accellera"/*/lib/"${rel}" \
    "${HOME}/.local/opt/accellera"/*/lib-macosxarm64/"${rel}"; do
    if [[ -f "${candidate}" ]]; then
      echo "${candidate}"
      return 0
    fi
  done
  return 1
}

vendor_deps_for_binary() {
  local target="$1"
  local dep real_dep base dest rel_loader
  while IFS= read -r dep; do
    [[ -z "${dep}" ]] && continue
    case "${dep}" in
      /System/Library/*|/usr/lib/*|@executable_path/*) continue ;;
      @loader_path/*)
        rel_loader="${dep#@loader_path/}"
        if [[ -f "${FRAMEWORKS_DIR}/${rel_loader}" ]]; then
          install_name_tool -change "${dep}" "@executable_path/../Frameworks/${rel_loader}" "${target}"
          continue
        fi
        real_dep="$(resolve_relative_lib "${dep}" "${target}")" || {
          echo "ERROR: could not resolve ${dep} referenced by ${target}" >&2
          exit 1
        }
        ;;
      @rpath/*)
        real_dep="$(resolve_relative_lib "${dep}" "${target}")" || {
          echo "ERROR: could not resolve ${dep} referenced by ${target}" >&2
          exit 1
        }
        ;;
      *)
        real_dep="${dep}"
        ;;
    esac
    if [[ ! -f "${real_dep}" ]]; then
      echo "ERROR: missing dylib ${real_dep} referenced by ${target}" >&2
      exit 1
    fi
    base="$(basename "${real_dep}")"
    dest="${FRAMEWORKS_DIR}/${base}"
    record_origin_dir "${base}" "$(dirname "${real_dep}")"
    if [[ ! -f "${dest}" ]]; then
      cp -L "${real_dep}" "${dest}"
      chmod 755 "${dest}"
      install_name_tool -id "@executable_path/../Frameworks/${base}" "${dest}"
    fi
    install_name_tool -change "${dep}" "@executable_path/../Frameworks/${base}" "${target}"
  done < <(otool -L "${target}" | tail -n +2 | awk '{print $1}')
}

strip_host_rpaths() {
  local target="$1"
  local rpath
  while IFS= read -r rpath; do
    [[ -z "${rpath}" ]] && continue
    case "${rpath}" in
      /opt/homebrew*|/usr/local*|/Users/*|/tmp/*|/var/*)
        install_name_tool -delete_rpath "${rpath}" "${target}"
        ;;
    esac
  done < <(otool -l "${target}" | awk '/cmd LC_RPATH/{f=1;next} f && /path /{print $2; f=0}')
}

echo "==> Vendoring non-system dylibs into Contents/Frameworks/"
vendor_deps_for_binary "${MACOS_DIR}/svpp-studio"
if [[ "${MODE}" == "direct" ]]; then
  vendor_deps_for_binary "${MACOS_DIR}/svpp"
fi

# Fixed-point pass for transitive dependencies inside Contents/Frameworks/
prev_count=-1
while true; do
  shopt -s nullglob
  dylibs=("${FRAMEWORKS_DIR}"/*.dylib)
  shopt -u nullglob
  curr_count="${#dylibs[@]}"
  if [[ "${curr_count}" -gt 0 ]]; then
    for dylib in "${dylibs[@]}"; do
      vendor_deps_for_binary "${dylib}"
    done
  fi
  if [[ "${curr_count}" -eq "${prev_count}" ]]; then
    break
  fi
  prev_count="${curr_count}"
done
rm -f "${DYLIB_ORIGIN_MAP}"

# Strip host-local LC_RPATH entries and audit Mach-O linkage purity
echo "==> Stripping host-local LC_RPATHs & auditing Mach-O linkage purity"
audit_targets=("${MACOS_DIR}/svpp-studio")
if [[ "${MODE}" == "direct" ]]; then
  audit_targets+=("${MACOS_DIR}/svpp")
fi
shopt -s nullglob
for dylib in "${FRAMEWORKS_DIR}"/*.dylib; do
  audit_targets+=("${dylib}")
done
shopt -u nullglob

for bin in "${audit_targets[@]}"; do
  strip_host_rpaths "${bin}"
  bad_refs="$(otool -L "${bin}" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local|/Users|/Library|/tmp|/var|@rpath/)' || true)"
  if [[ -n "${bad_refs}" ]]; then
    echo "ERROR: non-portable dylib reference(s) remain in ${bin}:" >&2
    echo "${bad_refs}" >&2
    exit 1
  fi
  bad_rpaths="$(otool -l "${bin}" | awk '/cmd LC_RPATH/{f=1;next} f && /path /{print $2; f=0}' | grep -E '^(/opt/homebrew|/usr/local|/Users|/tmp|/var)' || true)"
  if [[ -n "${bad_rpaths}" ]]; then
    echo "ERROR: host-local LC_RPATH(s) remain in ${bin}:" >&2
    echo "${bad_rpaths}" >&2
    exit 1
  fi
done

if [[ "${MODE}" == "mas" ]]; then
  # Locate Mac App Store provisioning profile if not passed explicitly
  if [[ -z "${PROFILE_PATH}" ]]; then
    shopt -s nullglob
    for cand in "${HOME}/Library/MobileDevice/Provisioning Profiles"/*.provisionprofile; do
      if security cms -D -i "${cand}" 2>/dev/null | grep -q "com.mayurkubavat.svpp"; then
        PROFILE_PATH="${cand}"
        break
      fi
    done
    shopt -u nullglob
  fi
  if [[ -z "${PROFILE_PATH}" || ! -f "${PROFILE_PATH}" ]]; then
    echo "ERROR: Mac App Store provisioning profile for com.mayurkubavat.svpp not found. Pass --profile <path>." >&2
    exit 1
  fi
  cp "${PROFILE_PATH}" "${APP_DIR}/Contents/embedded.provisionprofile"

  SIGN_ID="${MAS_APP_SIGN_ID}"
  BASE_ENTITLEMENTS="${REPO_ROOT}/packaging/macos/entitlements-mas.plist"
  # Guard against forbidden entitlements in MAS plist (including network.server, Guideline 2.4.5)
  if grep -Eq 'disable-library-validation|allow-jit|allow-unsigned-executable-memory|temporary-exception|network\.server' "${BASE_ENTITLEMENTS}"; then
    echo "ERROR: forbidden entitlement found in ${BASE_ENTITLEMENTS}" >&2
    exit 1
  fi
  # Merge com.apple.application-identifier & com.apple.developer.team-identifier from the
  # embedded provisioning profile (matching Xcode archive signing and fixing ITMS-90886 so
  # MAS builds are eligible for macOS TestFlight without hardcoding Team IDs in git).
  ENTITLEMENTS="${ASSET_TMP_DIR}/entitlements-mas-merged.plist"
  python3 - "${BASE_ENTITLEMENTS}" "${APP_DIR}/Contents/embedded.provisionprofile" "${PLIST_PATH}" "${ENTITLEMENTS}" <<'PYEOF'
import plistlib, subprocess, sys

base_path, profile_path, info_path, out_path = sys.argv[1:5]
with open(base_path, "rb") as f:
    ent = plistlib.load(f)
with open(info_path, "rb") as f:
    bundle_id = plistlib.load(f).get("CFBundleIdentifier", "")

cms = subprocess.check_output(["security", "cms", "-D", "-i", profile_path], stderr=subprocess.DEVNULL)
prof = plistlib.loads(cms)
prof_ent = prof.get("Entitlements", {})

app_id = prof_ent.get("com.apple.application-identifier")
team_id = prof_ent.get("com.apple.developer.team-identifier")
if not isinstance(app_id, str) or not app_id.endswith(f".{bundle_id}"):
    print(f"ERROR: provisioning profile application-identifier {app_id!r} does not match bundle id {bundle_id!r}", file=sys.stderr)
    sys.exit(1)

ent["com.apple.application-identifier"] = app_id
if isinstance(team_id, str) and team_id:
    ent["com.apple.developer.team-identifier"] = team_id

with open(out_path, "wb") as f:
    plistlib.dump(ent, f, fmt=plistlib.FMT_XML)
PYEOF
else
  SIGN_ID="${DIRECT_APP_SIGN_ID}"
  ENTITLEMENTS="${REPO_ROOT}/packaging/macos/entitlements-direct.plist"
fi

plutil -lint "${ENTITLEMENTS}" >/dev/null

# Clean extended attributes & Finder detritus before codesign
find "${APP_DIR}" -name '.DS_Store' -delete
xattr -cr "${APP_DIR}"

echo "==> Signing vendored frameworks and SV++.app with: ${SIGN_ID}"
shopt -s nullglob
for dylib in "${FRAMEWORKS_DIR}"/*.dylib; do
  codesign --force --sign "${SIGN_ID}" --options runtime --timestamp "${dylib}"
done
shopt -u nullglob

if [[ "${MODE}" == "direct" ]]; then
  codesign --force --sign "${SIGN_ID}" --options runtime --timestamp \
    --entitlements "${ENTITLEMENTS}" "${MACOS_DIR}/svpp"
fi

codesign --force --sign "${SIGN_ID}" --options runtime --timestamp \
  --entitlements "${ENTITLEMENTS}" "${APP_DIR}"

echo "==> Verifying code signature"
codesign --verify --deep --strict --verbose=2 "${APP_DIR}"

if [[ "${MODE}" == "mas" ]]; then
  PKG_PATH="${STAGE_DIR}/SV++-${VERSION}-mas.pkg"
  echo "==> Building signed Mac App Store installer package: ${PKG_PATH}"
  productbuild \
    --component "${APP_DIR}" /Applications \
    --sign "${MAS_INSTALLER_SIGN_ID}" \
    "${PKG_PATH}"
  pkgutil --check-signature "${PKG_PATH}"
  "${REPO_ROOT}/scripts/verify_macos_bundle.sh" --mode mas --app "${APP_DIR}" --pkg "${PKG_PATH}"
  echo "SUCCESS: Mac App Store package ready at ${PKG_PATH}"
else
  DMG_ROOT="${STAGE_DIR}/dmg-root"
  DMG_PATH="${STAGE_DIR}/SV++-${VERSION}-arm64.dmg"
  mkdir -p "${DMG_ROOT}"
  cp -R "${APP_DIR}" "${DMG_ROOT}/SV++.app"
  ln -s /Applications "${DMG_ROOT}/Applications"

  echo "==> Creating signed DMG: ${DMG_PATH}"
  hdiutil create -volname "SV++ ${VERSION}" \
    -srcfolder "${DMG_ROOT}" \
    -ov -format UDZO \
    "${DMG_PATH}"
  codesign --force --sign "${SIGN_ID}" --timestamp "${DMG_PATH}"
  codesign --verify --verbose=2 "${DMG_PATH}"
  rm -rf "${DMG_ROOT}"

  "${REPO_ROOT}/scripts/verify_macos_bundle.sh" --mode direct --app "${APP_DIR}" --dmg "${DMG_PATH}"

  if [[ "${DO_NOTARIZE}" -eq 1 ]]; then
    echo "==> Submitting ${DMG_PATH} to Apple notary service"
    if [[ -n "${NOTARY_PROFILE}" ]]; then
      xcrun notarytool submit "${DMG_PATH}" --keychain-profile "${NOTARY_PROFILE}" --wait
    elif [[ -n "${ASC_API_KEY_PATH:-}" && -n "${ASC_API_KEY_ID:-}" && -n "${ASC_API_ISSUER_ID:-}" ]]; then
      xcrun notarytool submit "${DMG_PATH}" \
        --key "${ASC_API_KEY_PATH}" \
        --key-id "${ASC_API_KEY_ID}" \
        --issuer "${ASC_API_ISSUER_ID}" \
        --wait
    else
      echo "ERROR: --notarize requires --notary-profile <name> or ASC_API_KEY_PATH/ID/ISSUER_ID env vars." >&2
      exit 1
    fi
    xcrun stapler staple "${DMG_PATH}"
    xcrun stapler validate "${DMG_PATH}"
  fi
  echo "SUCCESS: Direct release DMG ready at ${DMG_PATH}"
fi
