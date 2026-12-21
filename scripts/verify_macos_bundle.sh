#!/usr/bin/env bash
# =============================================================================
# scripts/verify_macos_bundle.sh — Standalone macOS Bundle & Release Gate
#
# Verifies SV++.app (and optional .pkg / .dmg) for Mac App Store & Direct
# release purity:
#   1. Bundle layout & required assets (Studio dist, AppIcon.icns, profile/CLI)
#   2. Contents/share/uvm completeness (uvm_pkg.sv, uvm_macros.svh, uvm_seq.svh, uvm_reg.svh)
#   3. Info.plist lint, required MAS keys, & declared document types
#   4. Mach-O otool -L & LC_RPATH linkage purity (ZERO /opt/homebrew, /usr/local,
#      /Users, or unresolved @rpath references; all @executable_path/@loader_path
#      targets present in Contents/Frameworks)
#   5. codesign --verify --deep --strict, embedded entitlements audit (MAS
#      sandbox + zero forbidden exceptions), pkgutil --check-signature (.pkg),
#      and DMG signature verification (.dmg)
# =============================================================================
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MODE=""
APP_DIR=""
PKG_PATH=""
DMG_PATH=""
SKIP_CODESIGN=0

usage() {
  cat <<'EOF'
Usage: scripts/verify_macos_bundle.sh [options]

Options:
  --mode <mas|direct>   Expected channel (auto-detected if omitted)
  --app <path>          Path to SV++.app (auto-detects out/dist/macos/{mas,direct}/SV++.app if omitted)
  --pkg <path>          Path to MAS .pkg to verify with pkgutil --check-signature
  --dmg <path>          Path to Direct .dmg to verify with codesign --verify
  --skip-codesign       Skip codesign/pkgutil signature checks (for unsigned staging inspection)
  -h, --help            Show this help
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode) MODE="${2:?}"; shift 2 ;;
    --app) APP_DIR="${2:?}"; shift 2 ;;
    --pkg) PKG_PATH="${2:?}"; shift 2 ;;
    --dmg) DMG_PATH="${2:?}"; shift 2 ;;
    --skip-codesign) SKIP_CODESIGN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "ERROR: unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

FAILURES=0

pass() {
  echo "  [PASS] $1"
}

fail() {
  echo "  [FAIL] $1" >&2
  FAILURES=$((FAILURES + 1))
}

verify_one_bundle() {
  local mode="$1"
  local app="$2"
  local pkg="$3"
  local dmg="$4"

  echo "==> Verifying macOS bundle (mode=${mode}): ${app}"

  if [[ ! -d "${app}" ]]; then
    fail "App bundle directory not found: ${app}"
    return
  fi

  local contents="${app}/Contents"
  local macos_dir="${contents}/MacOS"
  local fw_dir="${contents}/Frameworks"
  local res_dir="${contents}/Resources"
  local info_plist="${contents}/Info.plist"
  local uvm_dir="${contents}/share/uvm"

  # 1. Core bundle structure
  if [[ -x "${macos_dir}/svpp-studio" ]]; then
    pass "Contents/MacOS/svpp-studio executable present"
  else
    fail "Missing executable ${macos_dir}/svpp-studio"
  fi

  if [[ -s "${res_dir}/AppIcon.icns" ]]; then
    pass "Contents/Resources/AppIcon.icns present"
  else
    fail "Missing or empty ${res_dir}/AppIcon.icns"
  fi

  if [[ "${mode}" == "mas" ]]; then
    if [[ -s "${res_dir}/Assets.car" ]]; then
      pass "Contents/Resources/Assets.car present"
    else
      fail "Missing or empty compiled asset catalog ${res_dir}/Assets.car"
    fi
  fi

  if [[ -s "${res_dir}/dist/index.html" ]]; then
    pass "Contents/Resources/dist/index.html present"
  else
    fail "Missing or empty Studio UI bundle at ${res_dir}/dist/index.html"
  fi

  if [[ "${mode}" == "mas" ]]; then
    if [[ -s "${contents}/embedded.provisionprofile" ]]; then
      pass "MAS embedded.provisionprofile present"
    else
      fail "Missing or empty ${contents}/embedded.provisionprofile"
    fi
    if [[ -e "${macos_dir}/svpp" || -e "${macos_dir}/sv++" ]]; then
      fail "MAS bundle must not ship extra CLI binaries (svpp/sv++) in Contents/MacOS"
    else
      pass "MAS bundle contains GUI binary only (no extra CLI binaries)"
    fi
  elif [[ "${mode}" == "direct" ]]; then
    if [[ -x "${macos_dir}/svpp" ]]; then
      pass "Direct bundle Contents/MacOS/svpp CLI executable present"
    else
      fail "Direct bundle missing executable ${macos_dir}/svpp"
    fi
  fi

  # 2. Contents/share/uvm completeness (unmodified Accellera UVM 1.2)
  local uvm_missing=0
  local uvm_file
  for uvm_file in uvm_pkg.sv uvm_macros.svh base/uvm_root.svh seq/uvm_sequence.svh reg/uvm_reg.svh LICENSE.txt NOTICE.txt; do
    if [[ ! -s "${uvm_dir}/${uvm_file}" ]]; then
      fail "Missing or empty bundled UVM file: ${uvm_dir}/${uvm_file}"
      uvm_missing=1
    fi
  done
  if [[ "${uvm_missing}" -eq 0 ]]; then
    pass "Contents/share/uvm complete (Accellera UVM 1.2: uvm_pkg.sv, uvm_macros.svh, base/, seq/, reg/, LICENSE.txt, NOTICE.txt)"
  fi

  # 3. Info.plist lint & required keys
  if [[ ! -f "${info_plist}" ]]; then
    fail "Missing ${info_plist}"
  else
    if plutil -lint "${info_plist}" >/dev/null 2>&1; then
      pass "Info.plist passes plutil -lint"
    else
      fail "Info.plist failed plutil -lint"
    fi

    if python3 - "${info_plist}" "${mode}" <<'PYEOF'
import plistlib, sys

plist_path = sys.argv[1]
mode = sys.argv[2]
with open(plist_path, "rb") as f:
    d = plistlib.load(f)

errors = []
expected = {
    "CFBundleIdentifier": "com.mayurkubavat.svpp",
    "CFBundleExecutable": "svpp-studio",
    "CFBundleName": "SV++",
    "CFBundlePackageType": "APPL",
    "LSApplicationCategoryType": "public.app-category.developer-tools",
    "ITSAppUsesNonExemptEncryption": False,
    "NSHighResolutionCapable": True,
}
for k, v in expected.items():
    if d.get(k) != v:
        errors.append(f"{k}={d.get(k)!r} (expected {v!r})")

for k in ("CFBundleShortVersionString", "CFBundleVersion", "LSMinimumSystemVersion"):
    val = d.get(k)
    if not isinstance(val, str) or not val.strip() or "@" in val:
        errors.append(f"{k}={val!r} is missing or has unsubstituted template token")

ats = d.get("NSAppTransportSecurity")
if isinstance(ats, dict) and ats.get("NSAllowsArbitraryLoads") is True:
    errors.append("NSAppTransportSecurity.NSAllowsArbitraryLoads must not be True")
if mode == "mas":
    if ats is not None:
        errors.append(f"MAS bundle should not declare NSAppTransportSecurity (got {ats!r})")
    for k in ("CFBundleIconName", "DTXcode", "DTSDKName"):
        if not isinstance(d.get(k), str) or not d.get(k).strip():
            errors.append(f"MAS Info.plist missing {k}")
elif mode == "direct":
    if not isinstance(ats, dict) or ats.get("NSAllowsLocalNetworking") is not True:
        errors.append(f"Direct NSAppTransportSecurity.NSAllowsLocalNetworking must be True (got {ats!r})")

exts = set()
for dt in d.get("CFBundleDocumentTypes", []):
    if isinstance(dt, dict):
        for ext in dt.get("CFBundleTypeExtensions", []):
            exts.add(str(ext).lower())
required_exts = {"sv", "svh", "v", "vcd", "fst", "svppw"}
missing_exts = sorted(required_exts - exts)
if missing_exts:
    errors.append(f"CFBundleDocumentTypes missing extensions: {missing_exts}")

if errors:
    for e in errors:
        print(f"    Info.plist error: {e}", file=sys.stderr)
    sys.exit(1)
PYEOF
    then
      pass "Info.plist required keys, versions, ATS local networking & document types (.sv/.svh/.v/.vcd/.fst/.svppw) valid"
    else
      fail "Info.plist semantic validation failed"
    fi
  fi

  # 4. Mach-O otool -L & LC_RPATH linkage purity
  local targets=()
  local item
  shopt -s nullglob
  for item in "${macos_dir}"/*; do
    if [[ -f "${item}" && ! -L "${item}" ]]; then
      targets+=("${item}")
    fi
  done
  for item in "${fw_dir}"/*.dylib; do
    if [[ -f "${item}" && ! -L "${item}" ]]; then
      targets+=("${item}")
    fi
  done
  shopt -u nullglob

  local linkage_bad=0
  local bin dep bad_refs bad_rpaths ref_base
  for bin in "${targets[@]}"; do
    # Audit otool -L load paths
    bad_refs="$(otool -L "${bin}" | tail -n +2 | awk '{print $1}' | grep -E '^(/opt/homebrew|/usr/local|/Users|/Library|/tmp|/var|@rpath/)' || true)"
    if [[ -n "${bad_refs}" ]]; then
      fail "Non-portable dylib reference(s) in ${bin}: $(echo "${bad_refs}" | tr '\n' ' ')"
      linkage_bad=1
    fi

    # Verify every @executable_path/../Frameworks/* or @loader_path/* target exists inside Contents/Frameworks
    while IFS= read -r dep; do
      [[ -z "${dep}" ]] && continue
      case "${dep}" in
        /System/Library/*|/usr/lib/*) ;;
        @executable_path/../Frameworks/*)
          ref_base="${dep#@executable_path/../Frameworks/}"
          if [[ ! -f "${fw_dir}/${ref_base}" ]]; then
            fail "Missing vendored framework target ${fw_dir}/${ref_base} (referenced by ${bin})"
            linkage_bad=1
          fi
          ;;
        @loader_path/*)
          ref_base="${dep#@loader_path/}"
          if [[ ! -f "$(dirname "${bin}")/${ref_base}" && ! -f "${fw_dir}/${ref_base}" ]]; then
            fail "Missing @loader_path target ${dep} (referenced by ${bin})"
            linkage_bad=1
          fi
          ;;
        *)
          fail "Unexpected non-system linkage path '${dep}' in ${bin}"
          linkage_bad=1
          ;;
      esac
    done < <(otool -L "${bin}" | tail -n +2 | awk '{print $1}')

    # Audit LC_RPATH entries for host-local build/Homebrew/user paths
    bad_rpaths="$(otool -l "${bin}" | awk '/cmd LC_RPATH/{f=1;next} f && /path /{print $2; f=0}' | grep -E '^(/opt/homebrew|/usr/local|/Users|/tmp|/var)' || true)"
    if [[ -n "${bad_rpaths}" ]]; then
      fail "Host-local LC_RPATH entry left in ${bin}: $(echo "${bad_rpaths}" | tr '\n' ' ')"
      linkage_bad=1
    fi
  done

  if [[ "${linkage_bad}" -eq 0 ]]; then
    pass "Mach-O otool -L & LC_RPATH purity verified across ${#targets[@]} binary/dylib target(s) (0 external leaks)"
  fi

  # 4b. Verify Mach-O LC_BUILD_VERSION minos <= Info.plist LSMinimumSystemVersion (prevents ITMS-90208 & launch crash)
  local min_os=""
  min_os="$(/usr/libexec/PlistBuddy -c 'Print :LSMinimumSystemVersion' "${info_plist}" 2>/dev/null || echo '14.0')"
  if [[ "${mode}" == "mas" ]]; then
    if python3 - "${min_os}" "${targets[@]}" <<'PYEOF'
import re, subprocess, sys

def parse_ver(v: str) -> tuple[int, ...]:
    parts = [int(x) for x in re.findall(r"\d+", v)]
    while len(parts) < 3:
        parts.append(0)
    return tuple(parts[:3])

limit = parse_ver(sys.argv[1])
errors = []
for bin_path in sys.argv[2:]:
    out = subprocess.check_output(["otool", "-l", bin_path], text=True)
    m = re.search(r"cmd LC_BUILD_VERSION[\s\S]*?minos\s+([0-9.]+)", out)
    if not m:
        errors.append(f"{bin_path}: missing LC_BUILD_VERSION minos")
        continue
    minos = m.group(1)
    if parse_ver(minos) > limit:
        errors.append(f"{bin_path}: minos {minos} > LSMinimumSystemVersion {sys.argv[1]}")
if errors:
    for e in errors:
        print(f"    Deployment target error: {e}", file=sys.stderr)
    sys.exit(1)
PYEOF
    then
      pass "Mach-O LC_BUILD_VERSION minos <= LSMinimumSystemVersion (${min_os}) across ${#targets[@]} target(s)"
    else
      fail "Mach-O deployment target (minos) exceeds LSMinimumSystemVersion (${min_os})"
    fi

    # 4c. Verify MAS binary imports zero server-socket or forbidden process/dlopen symbols
    local bad_syms=""
    bad_syms="$(nm -u "${macos_dir}/svpp-studio" | grep -E '(^| )(_bind|_listen|_accept|_system|_popen|_fork|_posix_spawn|_dlopen)$' || true)"
    if [[ -n "${bad_syms}" ]]; then
      fail "MAS svpp-studio imports forbidden symbol(s): $(echo "${bad_syms}" | tr '\n' ' ')"
    else
      pass "MAS svpp-studio imports zero server-socket (_bind/_listen/_accept) or forbidden process/dlopen symbols"
    fi

    # 4d. Verify MAS bundle has zero Tcl.framework or libtcl linkage
    local tcl_refs=""
    local bin_tcl=""
    for bin in "${targets[@]}"; do
      bin_tcl="$(otool -L "${bin}" | tail -n +2 | awk '{print $1}' | grep -E '(Tcl\.framework|libtcl)' || true)"
      if [[ -n "${bin_tcl}" ]]; then
        tcl_refs+="${bin}: $(echo "${bin_tcl}" | tr '\n' ' ') "
      fi
    done
    if [[ -n "${tcl_refs}" ]]; then
      fail "MAS bundle links forbidden Tcl library: ${tcl_refs}"
    else
      pass "MAS bundle has zero Tcl.framework or libtcl linkage"
    fi
  fi

  # 5. Code signature, entitlements, .pkg & .dmg checks
  if [[ "${SKIP_CODESIGN}" -eq 0 ]]; then
    if codesign --verify --deep --strict --verbose=2 "${app}" >/dev/null 2>&1; then
      pass "codesign --verify --deep --strict passed on SV++.app"
    else
      fail "codesign --verify --deep --strict failed on ${app}"
      codesign --verify --deep --strict --verbose=2 "${app}" 2>&1 || true
    fi

    # Extract embedded entitlements XML and verify channel compliance
    local ent_xml=""
    ent_xml="$(codesign -d --entitlements - --xml "${app}" 2>/dev/null || true)"
    if [[ -z "${ent_xml}" ]]; then
      fail "No embedded entitlements found on signed ${app}"
    else
      if ENT_XML="${ent_xml}" python3 - "${mode}" "${contents}/embedded.provisionprofile" <<'PYEOF'
import os, plistlib, subprocess, sys

mode = sys.argv[1]
profile_path = sys.argv[2]
raw = os.environ["ENT_XML"].encode("utf-8", errors="surrogateescape")
start = raw.find(b"<?xml")
if start < 0:
    print("    Unable to locate XML plist in codesign entitlements output", file=sys.stderr)
    sys.exit(1)
d = plistlib.loads(raw[start:])

errors = []
if mode == "mas":
    for req in ("com.apple.security.app-sandbox", "com.apple.security.files.user-selected.read-write"):
        if d.get(req) is not True:
            errors.append(f"MAS bundle missing required entitlement {req}=true")
    if os.path.isfile(profile_path):
        cms = subprocess.check_output(["security", "cms", "-D", "-i", profile_path], stderr=subprocess.DEVNULL)
        prof_ent = plistlib.loads(cms).get("Entitlements", {})
        for key in ("com.apple.application-identifier", "com.apple.developer.team-identifier"):
            expected_val = prof_ent.get(key)
            if expected_val and d.get(key) != expected_val:
                errors.append(
                    f"MAS bundle entitlement {key}={d.get(key)!r} does not match provisioning profile {expected_val!r} (ITMS-90886)"
                )
    forbidden_exact = {
        "com.apple.security.network.server",
        "com.apple.security.cs.disable-library-validation",
        "com.apple.security.cs.allow-jit",
        "com.apple.security.cs.allow-unsigned-executable-memory",
        "com.apple.security.cs.disable-executable-page-protection",
    }
    for k, v in d.items():
        if v and (k in forbidden_exact or k.startswith("com.apple.security.temporary-exception.")):
            errors.append(f"MAS bundle contains forbidden entitlement: {k}={v!r}")
elif mode == "direct":
    if d.get("com.apple.security.app-sandbox") is True:
        errors.append("Direct bundle unexpectedly enabled app-sandbox")

if errors:
    for e in errors:
        print(f"    Entitlement error: {e}", file=sys.stderr)
    sys.exit(1)
PYEOF
      then
        pass "Embedded entitlements valid for mode=${mode}"
      else
        fail "Embedded entitlements audit failed for mode=${mode}"
      fi
    fi

    if [[ -n "${pkg}" ]]; then
      if [[ ! -f "${pkg}" ]]; then
        fail "MAS package not found: ${pkg}"
      else
        local pkg_out=""
        if pkg_out="$(pkgutil --check-signature "${pkg}" 2>&1)" && grep -q "Status: signed" <<<"${pkg_out}"; then
          pass "pkgutil --check-signature passed on $(basename "${pkg}")"
        else
          fail "pkgutil --check-signature failed on ${pkg}"
          echo "${pkg_out}" >&2
        fi
      fi
    fi

    if [[ -n "${dmg}" ]]; then
      if [[ ! -f "${dmg}" ]]; then
        fail "Direct DMG not found: ${dmg}"
      elif codesign --verify --verbose=2 "${dmg}" >/dev/null 2>&1; then
        pass "codesign --verify passed on $(basename "${dmg}")"
      else
        fail "codesign --verify failed on ${dmg}"
      fi
    fi
  else
    echo "  [SKIP] Signature & embedded entitlements checks (--skip-codesign)"
  fi
}

# Resolve target bundle(s) when invoked with defaults
if [[ -n "${APP_DIR}" ]]; then
  if [[ -z "${MODE}" ]]; then
    if [[ -f "${APP_DIR}/Contents/embedded.provisionprofile" ]]; then
      MODE="mas"
    else
      MODE="direct"
    fi
  fi
  verify_one_bundle "${MODE}" "${APP_DIR}" "${PKG_PATH}" "${DMG_PATH}"
else
  FOUND_ANY=0
  DIST_ROOT="${REPO_ROOT}/out/dist/macos"
  if [[ -z "${MODE}" || "${MODE}" == "mas" ]]; then
    if [[ -d "${DIST_ROOT}/mas/SV++.app" ]]; then
      FOUND_ANY=1
      auto_pkg="${PKG_PATH}"
      if [[ -z "${auto_pkg}" ]]; then
        shopt -s nullglob
        pkgs=("${DIST_ROOT}/mas"/SV++*-mas.pkg)
        shopt -u nullglob
        if [[ "${#pkgs[@]}" -gt 0 ]]; then
          auto_pkg="${pkgs[0]}"
        fi
      fi
      verify_one_bundle "mas" "${DIST_ROOT}/mas/SV++.app" "${auto_pkg}" ""
    fi
  fi
  if [[ -z "${MODE}" || "${MODE}" == "direct" ]]; then
    if [[ -d "${DIST_ROOT}/direct/SV++.app" ]]; then
      FOUND_ANY=1
      auto_dmg="${DMG_PATH}"
      if [[ -z "${auto_dmg}" ]]; then
        shopt -s nullglob
        dmgs=("${DIST_ROOT}/direct"/SV++*.dmg)
        shopt -u nullglob
        if [[ "${#dmgs[@]}" -gt 0 ]]; then
          auto_dmg="${dmgs[0]}"
        fi
      fi
      verify_one_bundle "direct" "${DIST_ROOT}/direct/SV++.app" "" "${auto_dmg}"
    fi
  fi
  if [[ "${FOUND_ANY}" -eq 0 ]]; then
    echo "ERROR: No SV++.app bundle found under ${DIST_ROOT}. Pass --app <path> or run scripts/package_macos_release.sh first." >&2
    exit 1
  fi
fi

if [[ "${FAILURES}" -gt 0 ]]; then
  echo "FAILED: ${FAILURES} bundle verification check(s) failed." >&2
  exit 1
fi

echo "ALL CHECKS PASSED: macOS bundle verification clean."
