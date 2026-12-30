#!/bin/bash
set -euo pipefail

repo="qazi0/fastcontrol"
version="${FASTCONTROL_VERSION:-latest}"
skip_speech="${FASTCONTROL_SKIP_SPEECH:-0}"
case "${1:-}" in --skip-speech) skip_speech=1;; "") ;; *) echo "Usage: install.sh [--skip-speech]" >&2; exit 1;; esac
platform="$(uname -s)"
case "$platform" in
Darwin)
mac_version="$(sw_vers -productVersion)"
mac_major="${mac_version%%.*}"
if (( mac_major < 14 )); then echo "fastcontrol requires macOS 14.0 or newer." >&2; exit 1; fi
[[ "$(sysctl -n hw.optional.arm64 2>/dev/null || true)" == 1 ]] || { echo "fastcontrol Supports Apple Silicon Macs Only" >&2; exit 1; }
arch=arm64
os=darwin
checksums=SHA256SUMS
;;
Linux)
case "$(uname -m)" in aarch64|arm64) arch=arm64;; x86_64) arch=amd64;; *) echo "fastcontrol Supports Linux ARM64 And x86_64" >&2; exit 1;; esac
os=linux
checksums="SHA256SUMS_linux_$arch"
command -v curl >/dev/null || { echo "Install curl First" >&2; exit 1; }
command -v sha256sum >/dev/null || { echo "Install coreutils First" >&2; exit 1; }
;;
*) echo "fastcontrol Requires macOS Or Linux" >&2; exit 1;;
esac

temp="$(mktemp -d)"
stage_dir=""
app_dir_override="${FASTCONTROL_APP_DIR:-}"
if [[ -n "$app_dir_override" && "$app_dir_override" != /* ]]; then
  app_dir_override="$PWD/$app_dir_override"
fi
cleanup_install() {
  [[ -n "${stage_dir:-}" ]] && rm -rf "$stage_dir"
  [[ -n "${temp:-}" ]] && rm -rf "$temp"
}
trap cleanup_install EXIT

asset="fastcontrol_${os}_${arch}.tar.gz"
if [[ "$version" == latest ]]; then base="https://github.com/$repo/releases/latest/download"; else base="https://github.com/$repo/releases/download/$version"; fi
if [[ -n "${FASTCONTROL_PACKAGE_DIRECTORY:-}" ]]; then
 cp "$FASTCONTROL_PACKAGE_DIRECTORY/$asset" "$temp/$asset"
 cp "$FASTCONTROL_PACKAGE_DIRECTORY/$checksums" "$temp/SHA256SUMS"
else
 curl -fL --retry 3 --max-time 300 "$base/$asset" -o "$temp/$asset"
 curl -fL --retry 3 --max-time 60 "$base/$checksums" -o "$temp/SHA256SUMS"
fi
cd "$temp"
awk -v asset="$asset" '$2 == asset { print }' SHA256SUMS > selected-checksum
if [[ ! -s selected-checksum ]]; then echo "Release checksum is missing." >&2; exit 1; fi
if [[ "$platform" == Linux ]]; then sha256sum -c selected-checksum; else shasum -a 256 -c selected-checksum; fi
tar -xzf "$asset"
[[ -x speech/whisper-cli ]] || { echo "This release has no bundled speech runtime. Install the latest release." >&2; exit 1; }

dir="$HOME/.fastcontrol"
mkdir -p "$dir"
if [[ "$platform" == Darwin ]]; then mkdir -p "$HOME/Library/LaunchAgents"; fi
chmod 700 "$dir"

app_dest=""
bin_path="$dir/fastcontrol"

if [[ "$platform" == Darwin && -d FastControl.app ]]; then
  if [[ -n "$app_dir_override" ]]; then
    app_dir="$app_dir_override"
    mkdir -p "$app_dir"
  elif [[ -d /Applications && -w /Applications ]]; then
    app_dir="/Applications"
  else
    app_dir="$HOME/Applications"
    mkdir -p "$app_dir"
  fi
  app_dest="$app_dir/FastControl.app"

  if [[ -L "$app_dest" ]] || [[ -e "$app_dest" && ! -d "$app_dest" ]]; then
    echo "Refusing to replace symlink or non-directory at $app_dest" >&2
    exit 1
  fi
  if [[ -d "$app_dest" ]]; then
    existing_plist="$app_dest/Contents/Info.plist"
    if [[ -L "$app_dest/Contents" || -L "$existing_plist" || ! -f "$existing_plist" ]] ||
       [[ "$(/usr/bin/plutil -extract CFBundleIdentifier raw -o - "$existing_plist" 2>/dev/null || true)" != "com.fastcontrol.app" ]]; then
      echo "Refusing to replace directory without FastControl bundle ID at $app_dest" >&2
      exit 1
    fi
  fi

  stage_dir="$(mktemp -d "$app_dir/.fc-install.XXXXXXXX")"
  /usr/bin/ditto FastControl.app "$stage_dir/FastControl.app"
  /usr/bin/xattr -dr com.apple.quarantine "$stage_dir/FastControl.app" 2>/dev/null || true
  /usr/bin/codesign --verify --deep --strict "$stage_dir/FastControl.app"

  if [[ -d "$app_dest" ]]; then
    mv "$app_dest" "$stage_dir/FastControl.old.app"
  fi
  if ! mv "$stage_dir/FastControl.app" "$app_dest"; then
    if [[ -d "$stage_dir/FastControl.old.app" ]]; then
      mv "$stage_dir/FastControl.old.app" "$app_dest" || true
    fi
    echo "Failed to install FastControl.app to $app_dest" >&2
    exit 1
  fi
  /usr/bin/xattr -dr com.apple.quarantine "$app_dest" 2>/dev/null || true
  /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$app_dest" 2>/dev/null || true

  bin_path="$app_dest/Contents/MacOS/fastcontrol"
  ln -sfn "$bin_path" "$dir/fastcontrol.next"
  mv -f "$dir/fastcontrol.next" "$dir/fastcontrol"
  if [[ -x "$app_dest/Contents/MacOS/parakeet-ane" ]]; then
    ln -sfn "$app_dest/Contents/MacOS/parakeet-ane" "$dir/parakeet-ane.next"
    mv -f "$dir/parakeet-ane.next" "$dir/parakeet-ane"
  elif [[ -x parakeet-ane ]]; then
    install -m 755 parakeet-ane "$dir/parakeet-ane.next"
    mv "$dir/parakeet-ane.next" "$dir/parakeet-ane"
  fi
  if [[ -f "$app_dest/Contents/Resources/freefall_bridge.py" ]]; then
    ln -sfn "$app_dest/Contents/Resources/freefall_bridge.py" "$dir/freefall_bridge.py.next"
    mv -f "$dir/freefall_bridge.py.next" "$dir/freefall_bridge.py"
  elif [[ -f freefall_bridge.py ]]; then
    install -m 755 freefall_bridge.py "$dir/freefall_bridge.py.next"
    mv "$dir/freefall_bridge.py.next" "$dir/freefall_bridge.py"
  fi
else
  install -m 755 fastcontrol "$dir/fastcontrol.next"
  mv "$dir/fastcontrol.next" "$dir/fastcontrol"
  if [[ -x parakeet-ane ]]; then
    install -m 755 parakeet-ane "$dir/parakeet-ane.next"
    mv "$dir/parakeet-ane.next" "$dir/parakeet-ane"
  fi
  if [[ -f freefall_bridge.py ]]; then
    install -m 755 freefall_bridge.py "$dir/freefall_bridge.py.next"
    mv "$dir/freefall_bridge.py.next" "$dir/freefall_bridge.py"
  fi
fi

mkdir -p "$dir/speech" "$dir/models"
install -m 755 speech/whisper-cli "$dir/speech/whisper-cli.next"
"$dir/speech/whisper-cli.next" --version >/dev/null
mv "$dir/speech/whisper-cli.next" "$dir/speech/whisper-cli"
cp speech/Whisper-LICENSE.txt "$dir/speech/"
cp -R licenses "$dir/"
status="$("$dir/fastcontrol" -speech-status)"
if [[ "$skip_speech" != 1 && "$status" != *'"available":true'* ]] && [[ -t 1 && -r /dev/tty ]]; then
  printf 'Install the speech model now? [Y/n] ' > /dev/tty
  read -r choice < /dev/tty || choice=y
  case "$choice" in n|N|no|NO) skip_speech=1;; esac
fi
if [[ "$skip_speech" == 1 ]]; then
  echo "Speech model setup skipped. You can install it from the Android microphone button."
else
  bash speech/setup.sh "$dir"
fi

if [[ "$platform" == Linux ]]; then
 if [[ "${FASTCONTROL_NO_SERVICE:-0}" == 1 ]]; then
  echo "Installed fastcontrol files to $dir (service registration skipped)."
  exit 0
 fi
 if command -v systemctl >/dev/null && systemctl --user show-environment >/dev/null 2>&1; then
  mkdir -p "$HOME/.config/systemd/user"
  [[ -f "$HOME/.config/systemd/user/fastcontrol.service" ]] || cp fastcontrol.service "$HOME/.config/systemd/user/fastcontrol.service"
  systemctl --user import-environment PATH
  systemctl --user daemon-reload
  systemctl --user enable fastcontrol.service
  systemctl --user restart fastcontrol.service
  systemctl --user is-active --quiet fastcontrol.service
 else
  pidfile="$dir/relay.pid"
  if [[ -f "$pidfile" ]]; then
   read -r previous_pid < "$pidfile" || true
   if [[ "${previous_pid:-}" =~ ^[0-9]+$ ]]; then
    previous_binary="$(readlink "/proc/$previous_pid/exe" 2>/dev/null || true)"
    if [[ "$previous_binary" == "$dir/fastcontrol" || "$previous_binary" == "$dir/fastcontrol (deleted)" ]]; then kill "$previous_pid"; fi
   fi
  fi
  cd "$HOME"
  nohup "$dir/fastcontrol" -no-qr -tls >> "$dir/relay.log" 2>&1 < /dev/null &
  relay_pid=$!
  echo "$relay_pid" > "$pidfile"
  sleep 1
  kill -0 "$relay_pid" 2>/dev/null || { echo "Relay Did Not Start. See $dir/relay.log" >&2; exit 1; }
  echo "Started In The Background. A systemd User Service Is Needed For Automatic Login Startup."
 fi
 echo "Installed fastcontrol. Show the pairing QR: $dir/fastcontrol -pair"
 if [[ -t 1 ]]; then "$dir/fastcontrol" -pair || true; fi
 exit 0
fi

plist_set_string() {
  local plist_file="$1"
  local key_path="$2"
  local value="$3"
  local esc="${value//\\/\\\\}"
  esc="${esc//\"/\\\"}"
  /usr/libexec/PlistBuddy -c "Set ${key_path} \"${esc}\"" "$plist_file"
}

plist="$HOME/Library/LaunchAgents/com.fastcontrol.plist"
plist_changed=0
if [[ ! -f "$plist" ]]; then
  cp com.fastcontrol.plist "$plist.next"
  plist_set_string "$plist.next" ":ProgramArguments:0" "$bin_path"
  plist_set_string "$plist.next" ":StandardOutPath" "$dir/relay.log"
  plist_set_string "$plist.next" ":StandardErrorPath" "$dir/relay.log"
  mv "$plist.next" "$plist"
  plist_changed=1
else
  current_prog="$(/usr/libexec/PlistBuddy -c 'Print :ProgramArguments:0' "$plist" 2>/dev/null || true)"
  if [[ "$current_prog" != "$bin_path" ]]; then
    case "$current_prog" in
      ""|"$dir/fastcontrol"|"$HOME/.fastcontrol/fastcontrol"|*/FastControl.app/Contents/MacOS/fastcontrol)
        plist_set_string "$plist" ":ProgramArguments:0" "$bin_path"
        plist_changed=1
        ;;
    esac
  fi
fi

install -m 755 fastcontrol-repair.command "$dir/repair.command"
mkdir -p "$HOME/Applications"
ln -sfn "$dir/repair.command" "$HOME/Applications/fastcontrol Recovery.command"
printf '#!/bin/bash\n"$HOME/.fastcontrol/fastcontrol" -pair\nread -r -p "Press Return to close. " ignored\n' > "$dir/pair.command"
chmod 755 "$dir/pair.command"
ln -sfn "$dir/pair.command" "$HOME/Applications/fastcontrol Pair.command"

if [[ "$(/usr/libexec/PlistBuddy -c 'Print :ProgramArguments' "$plist")" != *"-tls"* ]]; then
  /usr/libexec/PlistBuddy -c 'Add :ProgramArguments: string -tls' "$plist"
  plist_changed=1
fi

if [[ "${FASTCONTROL_NO_SERVICE:-0}" == 1 ]]; then
  echo "Installed FastControl to ${app_dest:-$dir} (service registration skipped)."
  exit 0
fi

label="gui/$(id -u)/com.fastcontrol"
if launchctl print "$label" >/dev/null 2>&1; then
  if [[ "$plist_changed" == 1 ]]; then
    launchctl bootout "$label" 2>/dev/null || true
    for ((i=0; i<20; i++)); do
      launchctl print "$label" >/dev/null 2>&1 || break
      sleep 0.1
    done
    bootstrapped=0
    for ((attempt=0; attempt<5; attempt++)); do
      if launchctl bootstrap "gui/$(id -u)" "$plist"; then
        bootstrapped=1
        break
      fi
      sleep 0.2
    done
    if [[ "$bootstrapped" != 1 ]]; then
      echo "Failed to reload $label from updated LaunchAgent plist." >&2
      exit 1
    fi
  else
    launchctl kickstart -k "$label"
  fi
else
  launchctl bootstrap "gui/$(id -u)" "$plist"
fi
if [[ -n "$app_dest" ]]; then
  echo "Installed FastControl to $app_dest. Show the pairing QR: $dir/fastcontrol -pair"
  echo "For Live Screen control on macOS, open System Settings > Privacy & Security > Screen & System Audio Recording and Accessibility, click +, select FastControl ($app_dest), then restart: launchctl kickstart -k $label"
else
  echo "Installed fastcontrol. Show the pairing QR: $dir/fastcontrol -pair"
  echo "For Live Screen control on macOS, grant Screen Recording and Accessibility to $dir/fastcontrol in System Settings > Privacy & Security, then restart: launchctl kickstart -k $label"
fi
if [[ -t 1 ]]; then "$dir/fastcontrol" -pair || true; fi
