#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
NO_BUILD="${FASTCONTROL_NO_BUILD:-0}"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-build) NO_BUILD=1; shift ;;
        --) shift; break ;;
        -*) echo "Error: Unknown Option $1" >&2; exit 2 ;;
        *) break ;;
    esac
done
BUILD_DIR="${1:-${REPO_ROOT}/build-release}"
DESTINATION="${2:-${REPO_ROOT}/dist/FastControl.app}"
BUNDLE_ID="com.fastcontrol.app"

if [[ "${NO_BUILD}" != "1" ]]; then
    echo "==> Configuring And Building Release Static-OpenSSL Host In ${BUILD_DIR}"
    nice -n 15 cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
        -DSTATIC_OPENSSL=ON \
        -DENABLE_SCREEN_HOST=ON
    nice -n 15 cmake --build "${BUILD_DIR}" --target fastcontrol parakeet_ane -j 2
else
    echo "==> Using Prebuilt Release Binary From ${BUILD_DIR}"
fi

BINARY="${BUILD_DIR}/fastcontrol"
if [[ ! -x "${BINARY}" ]]; then
    echo "Error: Executable Not Found At ${BINARY}" >&2
    exit 1
fi

APP_VERSION="$(python3 -c '
import re, sys
txt = open(sys.argv[1], "r", encoding="utf-8").read()
m = re.search(r"project\s*\(\s*fastcontrol\b[^)]*\bVERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", txt)
print(m.group(1) if m else "1.0.0")
' "${REPO_ROOT}/CMakeLists.txt")"

DESTINATION="$(python3 -c 'import os,sys; print(os.path.abspath(sys.argv[1]))' "${DESTINATION}")"
PARENT="$(dirname "${DESTINATION}")"
mkdir -p "${PARENT}"

if [[ -L "${DESTINATION}" ]] || [[ -e "${DESTINATION}" && ! -d "${DESTINATION}" ]]; then
    echo "Error: Refusing To Replace Symlink Or File At ${DESTINATION}" >&2
    exit 1
fi
if [[ -d "${DESTINATION}" ]]; then
    PLIST="${DESTINATION}/Contents/Info.plist"
    if [[ -L "${DESTINATION}/Contents" || -L "${PLIST}" || ! -f "${PLIST}" ]] ||
       [[ "$(plutil -extract CFBundleIdentifier raw -o - "${PLIST}" 2>/dev/null || true)" != "${BUNDLE_ID}" ]]; then
        echo "Error: Refusing To Replace Directory Without FastControl Bundle ID: ${DESTINATION}" >&2
        exit 1
    fi
fi

STAGE="$(mktemp -d "${PARENT}/.fc-package.XXXXXXXX")"
cleanup_stage() {
    python3 -c 'import shutil,sys; shutil.rmtree(sys.argv[1], ignore_errors=True)' "${STAGE}"
}
trap cleanup_stage EXIT

APP_PATH="${STAGE}/FastControl.app"
mkdir -p "${APP_PATH}/Contents/MacOS" "${APP_PATH}/Contents/Resources"

cp -p "${BINARY}" "${APP_PATH}/Contents/MacOS/fastcontrol"
chmod 755 "${APP_PATH}/Contents/MacOS/fastcontrol"

if [[ -f "${REPO_ROOT}/src/speech/parakeet_ane.swift" ]]; then
    PARAKEET_BIN="${BUILD_DIR}/parakeet-ane"
    if [[ "${NO_BUILD}" != "1" ]] && [[ ! -x "${PARAKEET_BIN}" || "${REPO_ROOT}/src/speech/parakeet_ane.swift" -nt "${PARAKEET_BIN}" ]]; then
        echo "==> Compiling Native Apple Neural Engine Parakeet Runner"
        nice -n 15 swiftc -O "${REPO_ROOT}/src/speech/parakeet_ane.swift" -o "${PARAKEET_BIN}"
    fi
    if [[ -x "${PARAKEET_BIN}" ]]; then
        cp -p "${PARAKEET_BIN}" "${APP_PATH}/Contents/MacOS/parakeet-ane"
        chmod 755 "${APP_PATH}/Contents/MacOS/parakeet-ane"
    fi
fi

if [[ -f "${REPO_ROOT}/assets/FastControl.icns" ]]; then
    cp -p "${REPO_ROOT}/assets/FastControl.icns" "${APP_PATH}/Contents/Resources/FastControl.icns"
fi

if [[ -f "${REPO_ROOT}/scripts/freefall_bridge.py" ]]; then
    cp -p "${REPO_ROOT}/scripts/freefall_bridge.py" "${APP_PATH}/Contents/Resources/freefall_bridge.py"
    chmod 755 "${APP_PATH}/Contents/Resources/freefall_bridge.py"
fi

if [[ -f "${REPO_ROOT}/LICENSE" ]]; then
    cp -p "${REPO_ROOT}/LICENSE" "${APP_PATH}/Contents/Resources/LICENSE"
fi

cat > "${APP_PATH}/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleDisplayName</key>
    <string>FastControl</string>
    <key>CFBundleExecutable</key>
    <string>fastcontrol</string>
    <key>CFBundleIconFile</key>
    <string>FastControl</string>
    <key>CFBundleIdentifier</key>
    <string>${BUNDLE_ID}</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>FastControl</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>${APP_VERSION}</string>
    <key>CFBundleVersion</key>
    <string>${APP_VERSION}</string>
    <key>LSApplicationCategoryType</key>
    <string>public.app-category.developer-tools</string>
    <key>LSMinimumSystemVersion</key>
    <string>14.0</string>
    <key>LSUIElement</key>
    <true/>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>NSHumanReadableCopyright</key>
    <string>Copyright 2026 Siraj Qazi. MIT License.</string>
    <key>NSLocalNetworkUsageDescription</key>
    <string>FastControl Uses The Local Network To Connect Your Paired Phone For Agent Control And Live Screen Streaming.</string>
    <key>NSBonjourServices</key>
    <array>
        <string>_fastcontrol._tcp.</string>
    </array>
    <key>NSScreenCaptureUsageDescription</key>
    <string>FastControl Captures Your Display Or Selected Window Using ScreenCaptureKit When You Open Live Screen.</string>
    <key>NSAudioCaptureUsageDescription</key>
    <string>FastControl Captures System Audio When Stream Audio Is Enabled During Live Screen.</string>
    <key>NSAccessibilityUsageDescription</key>
    <string>FastControl Uses Accessibility Permission To Deliver Remote Mouse, Keyboard, And Dictation Input.</string>
    <key>CFBundleURLTypes</key>
    <array>
        <dict>
            <key>CFBundleURLName</key>
            <string>FastControl Pairing</string>
            <key>CFBundleURLSchemes</key>
            <array>
                <string>fastcontrol</string>
            </array>
        </dict>
    </array>
    <key>NSAppTransportSecurity</key>
    <dict>
        <key>NSAllowsLocalNetworking</key>
        <true/>
        <key>NSAllowsArbitraryLoads</key>
        <true/>
    </dict>
    <key>NSSupportsAutomaticGraphicsSwitching</key>
    <true/>
</dict>
</plist>
PLIST

plutil -lint "${APP_PATH}/Contents/Info.plist" >/dev/null

echo "==> Verifying Zero External Non-System Dylibs"
if otool -L "${APP_PATH}/Contents/MacOS/fastcontrol" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
    echo "Error: FastControl Binary Has An Unbundled Library Dependency" >&2
    otool -L "${APP_PATH}/Contents/MacOS/fastcontrol" >&2
    exit 1
fi

xattr -cr "${APP_PATH}" 2>/dev/null || true

SIGN_ID="${FASTCONTROL_CODESIGN_IDENTITY:-${CODESIGN_IDENTITY:-}}"
EXPLICIT_SIGN=0
if [[ -n "${SIGN_ID}" ]]; then
    EXPLICIT_SIGN=1
elif [[ "${CI:-}" == "true" || "${GITHUB_ACTIONS:-}" == "true" || "${FASTCONTROL_CODESIGN_AUTO:-1}" == "0" ]]; then
    SIGN_ID="-"
else
    SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ {print $2; exit}')"
    if [[ -z "${SIGN_ID}" ]]; then
        SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ {print $2; exit}')"
    fi
    if [[ -z "${SIGN_ID}" ]]; then
        SIGN_ID="-"
    fi
fi

if [[ "${SIGN_ID}" == "-" || "${EXPLICIT_SIGN}" == "1" ]]; then
    codesign --force --deep --sign "${SIGN_ID}" "${APP_PATH}"
else
    if ! codesign --force --deep --sign "${SIGN_ID}" "${APP_PATH}"; then
        echo "Warning: Signing With Auto-Detected Identity Failed; Falling Back To Ad-Hoc Signing" >&2
        codesign --force --deep --sign - "${APP_PATH}"
    fi
fi
codesign --verify --deep --strict --verbose=1 "${APP_PATH}"

if [[ -d "${DESTINATION}" ]]; then
    BACKUP="${STAGE}/old.app"
    mv "${DESTINATION}" "${BACKUP}"
fi
mv "${APP_PATH}" "${DESTINATION}"
xattr -dr com.apple.quarantine "${DESTINATION}" 2>/dev/null || true
echo "==> Packaged ${DESTINATION} Successfully"
