# macOS Distribution & Signing (`com.mayurkubavat.svpp`)

Zero secrets are stored in this repository. All signing certificates and private keys live in your macOS Keychain (locally) or GitHub Actions Encrypted Secrets (in CI).

## Files
- `packaging/macos/Info.plist.in` — Bundle metadata (`com.mayurkubavat.svpp`, `Developer Tools` category, ATS local networking for `127.0.0.1`, SV/VCD/FST document types, non-exempt encryption declaration).
- `packaging/macos/entitlements-mas.plist` — Mandatory App Sandbox entitlements for Mac App Store builds (`app-sandbox`, `files.user-selected.read-write`, `network.server`, `network.client`).
- `packaging/macos/entitlements-direct.plist` — Hardened Runtime entitlements for Direct Notarized `.dmg` builds (`disable-library-validation` so `sv++` can `dlopen` user DPI-C / VPI `.dylib`s).
- `scripts/package_macos_release.sh` — Builds, recursively vendors non-system `.dylib`s into `Contents/Frameworks/` (rewriting load paths via `install_name_tool`), signs, verifies, and packs `.pkg` (`--mode mas`) or `.dmg` (`--mode direct`).
- `.github/workflows/macos-release.yml` — Ephemeral-Keychain CI workflow for tagged or manual macOS releases.

## Local Release Commands

### 1. Mac App Store (`.pkg`)
```bash
./scripts/package_macos_release.sh --mode mas --version 1.0.0 --build 1
# Upload out/dist/macos/mas/SV++-1.0.0-mas.pkg via Apple Transporter app or:
# xcrun altool --upload-package out/dist/macos/mas/SV++-1.0.0-mas.pkg \
#   --type macos --apple-id 6840538592 --bundle-id com.mayurkubavat.svpp \
#   --bundle-version 1 --bundle-short-version-string 1.0.0 \
#   --apiKey <KEY_ID> --apiIssuer <ISSUER_ID>
```

### 2. Direct Notarized (`.dmg` with full CLI + DPI-C/VPI)
Store notarization credentials once in your macOS Keychain:
```bash
xcrun notarytool store-credentials "svpp-notary" \
  --apple-id "mkubavat01@gmail.com" \
  --team-id "D5QC3DXKLB"
```
Build, sign, notarize, and staple:
```bash
./scripts/package_macos_release.sh --mode direct --version 1.0.0 --build 1 \
  --notarize --notary-profile svpp-notary
```
