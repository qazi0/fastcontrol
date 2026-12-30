#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
APP_SOURCE="${1:-${REPO_ROOT}/dist/FastControl.app}"
OUT_DMG="${2:-${REPO_ROOT}/dist/FastControl_macOS_arm64.dmg}"
VOL_NAME="${FASTCONTROL_DMG_VOLUME_NAME:-FastControl}"
BUNDLE_ID="com.fastcontrol.app"

if [[ -L "${APP_SOURCE}" || ! -d "${APP_SOURCE}" ]]; then
    echo "Error: FastControl.app Directory Not Found At ${APP_SOURCE}" >&2
    exit 1
fi

INFO_PLIST="${APP_SOURCE}/Contents/Info.plist"
if [[ -L "${APP_SOURCE}/Contents" || -L "${INFO_PLIST}" || ! -f "${INFO_PLIST}" ]] ||
   [[ "$(/usr/bin/plutil -extract CFBundleIdentifier raw -o - "${INFO_PLIST}" 2>/dev/null || true)" != "${BUNDLE_ID}" ]]; then
    echo "Error: Source Bundle Missing Expected Identifier (${BUNDLE_ID}): ${APP_SOURCE}" >&2
    exit 1
fi

if [[ -e "${APP_SOURCE}/Contents/MacOS/whisper-cli" ]]; then
    echo "Error: Refusing To Package Bloated whisper-cli Inside FastControl.app" >&2
    exit 1
fi

echo "==> Verifying Signed FastControl.app Before DMG Packaging"
if otool -L "${APP_SOURCE}/Contents/MacOS/fastcontrol" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
    echo "Error: FastControl Binary Has An Unbundled Library Dependency" >&2
    otool -L "${APP_SOURCE}/Contents/MacOS/fastcontrol" >&2
    exit 1
fi
/usr/bin/codesign --verify --deep --strict --verbose=1 "${APP_SOURCE}"

OUT_PARENT="$(dirname "${OUT_DMG}")"
mkdir -p "${OUT_PARENT}"
OUT_DMG="$(cd "${OUT_PARENT}" && pwd)/$(basename "${OUT_DMG}")"
OUT_PARENT="$(dirname "${OUT_DMG}")"

if [[ -L "${OUT_DMG}" || -d "${OUT_DMG}" ]]; then
    echo "Error: Refusing To Replace Symlink Or Directory At ${OUT_DMG}" >&2
    exit 1
fi

STAGE_ROOT="$(mktemp -d "${OUT_PARENT}/.fc-dmg-stage.XXXXXXXX")"
MOUNT_DIR=""
cleanup_dmg() {
    if [[ -n "${MOUNT_DIR:-}" && -d "${MOUNT_DIR}" ]]; then
        hdiutil detach "${MOUNT_DIR}" -quiet 2>/dev/null || hdiutil detach -force "${MOUNT_DIR}" -quiet 2>/dev/null || true
    fi
    if [[ -n "${STAGE_ROOT:-}" && -d "${STAGE_ROOT}" ]]; then
        rm -rf "${STAGE_ROOT}"
    fi
}
trap cleanup_dmg EXIT

SRC_DIR="${STAGE_ROOT}/src"
mkdir -p "${SRC_DIR}"
COPYFILE_DISABLE=1 /usr/bin/ditto --norsrc "${APP_SOURCE}" "${SRC_DIR}/FastControl.app"
/usr/bin/xattr -cr "${SRC_DIR}/FastControl.app" 2>/dev/null || true
find "${SRC_DIR}" -name '._*' -delete 2>/dev/null || true
/usr/bin/codesign --verify --deep --strict "${SRC_DIR}/FastControl.app"
ln -s /Applications "${SRC_DIR}/Applications"

TMP_DMG="${STAGE_ROOT}/FastControl.tmp.dmg"
echo "==> Building Compressed UDZO Disk Image (${VOL_NAME})"
COPYFILE_DISABLE=1 /usr/bin/hdiutil create \
    -volname "${VOL_NAME}" \
    -srcfolder "${SRC_DIR}" \
    -ov \
    -format UDZO \
    -imagekey zlib-level=9 \
    "${TMP_DMG}" >/dev/null
/usr/bin/xattr -cr "${TMP_DMG}" 2>/dev/null || true

echo "==> Verifying Mounted Read-Only DMG Contents And Signature"
MOUNT_DIR="${STAGE_ROOT}/mnt"
mkdir -p "${MOUNT_DIR}"
/usr/bin/hdiutil attach "${TMP_DMG}" -nobrowse -readonly -mountpoint "${MOUNT_DIR}" >/dev/null

[[ -d "${MOUNT_DIR}/FastControl.app" ]] || { echo "Error: Mounted DMG Missing FastControl.app" >&2; exit 1; }
[[ -L "${MOUNT_DIR}/Applications" && "$(readlink "${MOUNT_DIR}/Applications")" == "/Applications" ]] || {
    echo "Error: Mounted DMG Missing /Applications Symlink" >&2
    exit 1
}
if find "${MOUNT_DIR}/FastControl.app" -name '._*' | grep -q .; then
    echo "Error: Mounted DMG Contains Unexpected AppleDouble Entries" >&2
    exit 1
fi
/usr/bin/codesign --verify --deep --strict --verbose=1 "${MOUNT_DIR}/FastControl.app"
if otool -L "${MOUNT_DIR}/FastControl.app/Contents/MacOS/fastcontrol" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
    echo "Error: Mounted DMG Binary Has An Unbundled Library Dependency" >&2
    exit 1
fi

/usr/bin/hdiutil detach "${MOUNT_DIR}" -quiet
MOUNT_DIR=""

mv -f "${TMP_DMG}" "${OUT_DMG}"
DMG_SIZE="$(ls -lh "${OUT_DMG}" | awk '{print $5}')"
echo "==> Packaged ${OUT_DMG} (${DMG_SIZE}) Successfully"
