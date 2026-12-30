#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."

build_dir="${FASTCONTROL_BUILD_DIR:-build-release}"
dist_dir="${FASTCONTROL_DIST_DIR:-dist}"
mkdir -p "$dist_dir"
folder="$(mktemp -d)"
trap 'rm -rf "$folder"' EXIT

scripts/build-speech.sh arm64 "$folder/speech"
cp scripts/setup-speech.sh "$folder/speech/setup.sh"

cmake -S . -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 \
  -DSTATIC_OPENSSL=ON \
  -DENABLE_SCREEN_HOST=ON
cmake --build "$build_dir" --target fastcontrol parakeet_ane -j 2

scripts/package-macos-app.sh --no-build "$build_dir" "$folder/FastControl.app"

ln -s "FastControl.app/Contents/MacOS/fastcontrol" "$folder/fastcontrol"
if [[ -x "$folder/FastControl.app/Contents/MacOS/parakeet-ane" ]]; then
  ln -s "FastControl.app/Contents/MacOS/parakeet-ane" "$folder/parakeet-ane"
fi
if [[ -f "$folder/FastControl.app/Contents/Resources/freefall_bridge.py" ]]; then
  ln -s "FastControl.app/Contents/Resources/freefall_bridge.py" "$folder/freefall_bridge.py"
fi

if otool -L "$folder/FastControl.app/Contents/MacOS/fastcontrol" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
  echo "Relay Binary Has An Unbundled Library Dependency" >&2
  otool -L "$folder/FastControl.app/Contents/MacOS/fastcontrol" >&2
  exit 1
fi
codesign --verify --deep --strict --verbose=1 "$folder/FastControl.app"
"$folder/FastControl.app/Contents/MacOS/fastcontrol" -speech-status >/dev/null

cp contrib/com.fastcontrol.plist "$folder/"
cp contrib/fastcontrol-repair.command "$folder/"
cp -R licenses "$folder/"

tar_entries=(FastControl.app fastcontrol com.fastcontrol.plist fastcontrol-repair.command licenses speech)
[[ -L "$folder/parakeet-ane" ]] && tar_entries+=(parakeet-ane)
[[ -L "$folder/freefall_bridge.py" ]] && tar_entries+=(freefall_bridge.py)

archive_path="$dist_dir/fastcontrol_darwin_arm64.tar.gz"
COPYFILE_DISABLE=1 tar -czf "$archive_path" -C "$folder" "${tar_entries[@]}"

if tar -tzf "$archive_path" | grep -qE '(^|/)\._'; then
  echo "Release Archive Contains Unexpected AppleDouble Entries" >&2
  exit 1
fi

verify_dir="$folder/verify-extract"
mkdir -p "$verify_dir"
tar -xzf "$archive_path" -C "$verify_dir"
[[ -d "$verify_dir/FastControl.app" ]] || { echo "Extracted Archive Missing FastControl.app" >&2; exit 1; }
[[ -L "$verify_dir/fastcontrol" && -x "$verify_dir/fastcontrol" ]] || { echo "Extracted Archive Missing fastcontrol Symlink" >&2; exit 1; }
codesign --verify --deep --strict "$verify_dir/FastControl.app"
if otool -L "$verify_dir/FastControl.app/Contents/MacOS/fastcontrol" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
  echo "Extracted Relay Binary Has An Unbundled Library Dependency" >&2
  exit 1
fi

dmg_name="FastControl_macOS_arm64.dmg"
scripts/package-macos-dmg.sh "$folder/FastControl.app" "$dist_dir/$dmg_name"

if [[ -f android/app/build/outputs/apk/release/app-release.apk ]]; then
  apk_version="$(sed -n 's/.*versionName = "\([^"]*\)".*/\1/p' android/app/build.gradle.kts)"
  [[ -n "$apk_version" ]]
  apk_name="fastcontrol_android_v${apk_version}.apk"
  cp android/app/build/outputs/apk/release/app-release.apk "$dist_dir/$apk_name"
fi

cd "$dist_dir"
shasum -a 256 fastcontrol_darwin_arm64.tar.gz > SHA256SUMS_darwin_arm64
shasum -a 256 "$dmg_name" > SHA256SUMS_darwin_dmg
cp SHA256SUMS_darwin_arm64 SHA256SUMS
cat SHA256SUMS_darwin_dmg >> SHA256SUMS
if [[ -n "${apk_name:-}" ]]; then
  shasum -a 256 "$apk_name" > SHA256SUMS_android
  cat SHA256SUMS_android >> SHA256SUMS
fi
