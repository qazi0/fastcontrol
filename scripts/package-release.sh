#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p dist
folder="$(mktemp -d)"
trap 'rm -rf "$folder"' EXIT
scripts/build-speech.sh arm64 "$folder/speech"
cp scripts/setup-speech.sh "$folder/speech/setup.sh"
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 -DSTATIC_OPENSSL=ON
cmake --build build-release --target fastcontrol parakeet_ane -j 2
install -m 755 build-release/fastcontrol "$folder/fastcontrol"
if [[ -x build-release/parakeet-ane ]]; then
  install -m 755 build-release/parakeet-ane "$folder/parakeet-ane"
fi
if [[ -f scripts/freefall_bridge.py ]]; then
  install -m 755 scripts/freefall_bridge.py "$folder/freefall_bridge.py"
fi
if otool -L "$folder/fastcontrol" | tail -n +2 | awk '{print $1}' | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
  echo "Relay Binary Has An Unbundled Library Dependency" >&2
  otool -L "$folder/fastcontrol" >&2
  exit 1
fi
"$folder/fastcontrol" -speech-status >/dev/null
cp contrib/com.fastcontrol.plist "$folder/"
cp contrib/fastcontrol-repair.command "$folder/"
cp -R licenses "$folder/"
tar_entries=(fastcontrol com.fastcontrol.plist fastcontrol-repair.command licenses speech)
[[ -x "$folder/parakeet-ane" ]] && tar_entries+=(parakeet-ane)
[[ -f "$folder/freefall_bridge.py" ]] && tar_entries+=(freefall_bridge.py)
tar -czf dist/fastcontrol_darwin_arm64.tar.gz -C "$folder" "${tar_entries[@]}"
if [[ -f android/app/build/outputs/apk/release/app-release.apk ]]; then
  apk_version="$(sed -n 's/.*versionName = "\([^"]*\)".*/\1/p' android/app/build.gradle.kts)"
  [[ -n "$apk_version" ]]
  apk_name="fastcontrol_android_v${apk_version}.apk"
  cp android/app/build/outputs/apk/release/app-release.apk "dist/$apk_name"
fi
cd dist
shasum -a 256 fastcontrol_darwin_arm64.tar.gz > SHA256SUMS_darwin_arm64
cp SHA256SUMS_darwin_arm64 SHA256SUMS
if [[ -n "${apk_name:-}" ]]; then
  shasum -a 256 "$apk_name" > SHA256SUMS_android
  cat SHA256SUMS_android >> SHA256SUMS
fi
