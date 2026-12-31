#!/usr/bin/env bash
# FastControl Android Host One-Command Setup (UID-2000 Turbo Mode + Tier 2 Permissions)
#
# Configures an ADB-connected Android device so FastControl can run as an always-on,
# zero-popup, up to 120 fps remote host over LAN or Tailscale with USB unplugged.
set -euo pipefail

PKG="net.siraj.fastcontrol"
MAIN_CLASS="net.siraj.fastcontrol.host.shell.ShellHostMain"
BOOTSTRAP_RECEIVER="net.siraj.fastcontrol/.host.HostShellBootstrapReceiver"
ACTION_SECRET="net.siraj.fastcontrol.ACTION_SHELL_SECRET"
A11Y_COMPONENT="net.siraj.fastcontrol/.host.FastControlAccessibilityService"
DAEMON_PORT="47919"
SECRET_FILE="/data/local/tmp/fastcontrol_shell.secret"
PID_FILE="/data/local/tmp/fastcontrol_shell.pid"
LOG_FILE="/data/local/tmp/fastcontrol_shell.log"

SERIAL=""
INSTALL_APK=""
MODE="setup"
ENABLE_A11Y=1

usage() {
    cat <<'EOF'
Usage: scripts/setup-android-host.sh [options]

Options:
  -s <serial>            Target ADB device serial (auto-detects if exactly one device is connected)
  --install-apk <path>   Install or update the FastControl APK before starting the shell daemon
  --status               Probe the running shell daemon and display capabilities/health
  --stop                 Cleanly shut down the running shell daemon on the device
  --skip-accessibility   Do not append FastControlAccessibilityService to enabled_accessibility_services
  -h, --help             Show this help message
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -s|--serial)
            [ $# -ge 2 ] || { echo "Error: -s requires a device serial" >&2; exit 2; }
            SERIAL="$2"
            shift 2
            ;;
        --install-apk)
            [ $# -ge 2 ] || { echo "Error: --install-apk requires an APK path" >&2; exit 2; }
            INSTALL_APK="$2"
            shift 2
            ;;
        --status)
            MODE="status"
            shift
            ;;
        --stop)
            MODE="stop"
            shift
            ;;
        --skip-accessibility)
            ENABLE_A11Y=0
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Error: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

command -v adb >/dev/null 2>&1 || {
    echo "Error: adb not found in PATH. Install Android platform-tools first." >&2
    exit 1
}

if [ -z "$SERIAL" ]; then
    CONNECTED=$(adb devices | awk 'NR>1 && $2=="device" {print $1}')
    COUNT=$(printf '%s\n' "$CONNECTED" | awk 'NF {c++} END {print c+0}')
    if [ "$COUNT" -eq 0 ]; then
        echo "Error: no authorized ADB devices connected. Connect your phone via USB and accept debugging." >&2
        exit 1
    elif [ "$COUNT" -gt 1 ]; then
        echo "Error: multiple ADB devices connected. Pass -s <serial>:" >&2
        adb devices -l >&2
        exit 1
    fi
    SERIAL="$CONNECTED"
fi

ADB=(adb -s "$SERIAL")

adb_shell() {
    "${ADB[@]}" shell "$@"
}

resolve_apk_path() {
    adb_shell "pm path $PKG" | head -n 1 | cut -d: -f2 | tr -d '\r\n'
}

generate_secret_hex() {
    if command -v openssl >/dev/null 2>&1; then
        openssl rand -hex 32
    else
        head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n'
    fi
}

run_probe() {
    local apk="$1"
    adb_shell "CLASSPATH='$apk' app_process /system/bin '$MAIN_CLASS' --probe --port '$DAEMON_PORT' --secret-file '$SECRET_FILE'" | tr -d '\r'
}

stop_daemon() {
    local apk="$1"
    if [ -n "$apk" ]; then
        adb_shell "CLASSPATH='$apk' app_process /system/bin '$MAIN_CLASS' --stop --port '$DAEMON_PORT' --secret-file '$SECRET_FILE'" >/dev/null 2>&1 || true
    fi
    adb_shell "
        if [ -f '$PID_FILE' ]; then
            old_pid=\$(cat '$PID_FILE' 2>/dev/null || true)
            if [ -n \"\$old_pid\" ]; then
                for _ in 1 2 3 4 5 6 7 8 9 10; do
                    kill -0 \"\$old_pid\" 2>/dev/null || break
                    sleep 0.1
                done
                if kill -0 \"\$old_pid\" 2>/dev/null; then
                    kill \"\$old_pid\" 2>/dev/null || true
                    for _ in 1 2 3 4 5 6 7 8 9 10; do
                        kill -0 \"\$old_pid\" 2>/dev/null || break
                        sleep 0.1
                    done
                fi
                if kill -0 \"\$old_pid\" 2>/dev/null; then
                    kill -9 \"\$old_pid\" 2>/dev/null || true
                fi
            fi
            rm -f '$PID_FILE'
        fi
    " >/dev/null 2>&1 || true
}

if [ -n "$INSTALL_APK" ]; then
    [ -f "$INSTALL_APK" ] || { echo "Error: APK not found: $INSTALL_APK" >&2; exit 1; }
    echo "Installing APK onto $SERIAL..."
    "${ADB[@]}" install -r -g "$INSTALL_APK"
fi

APK_PATH=$(resolve_apk_path)
if [ -z "$APK_PATH" ]; then
    echo "Error: package $PKG is not installed on $SERIAL. Pass --install-apk <path> or install FastControl first." >&2
    exit 1
fi

MODEL=$(adb_shell "getprop ro.product.model" | tr -d '\r\n')
ANDROID_VER=$(adb_shell "getprop ro.build.version.release" | tr -d '\r\n')
SDK_INT=$(adb_shell "getprop ro.build.version.sdk" | tr -d '\r\n')

if [ "$MODE" = "stop" ]; then
    echo "Stopping FastControl shell daemon on $MODEL ($SERIAL)..."
    stop_daemon "$APK_PATH"
    echo "Stopped."
    exit 0
fi

if [ "$MODE" = "status" ]; then
    echo "Device: $MODEL (Android $ANDROID_VER, API $SDK_INT, serial $SERIAL)"
    if OUT=$(run_probe "$APK_PATH" 2>&1); then
        echo "Daemon: RUNNING ($OUT)"
        exit 0
    else
        echo "Daemon: NOT RUNNING ($OUT)"
        exit 1
    fi
fi

echo "Configuring FastControl Android Host on $MODEL (Android $ANDROID_VER, API $SDK_INT, serial $SERIAL)..."

# 1. Pre-grant Tier 2 permissions and Doze whitelist so fallback works cleanly after reboot.
adb_shell "appops set '$PKG' PROJECT_MEDIA allow" >/dev/null 2>&1 || echo "Warning: PROJECT_MEDIA appop could not be set"
adb_shell "pm grant '$PKG' android.permission.WRITE_SECURE_SETTINGS" >/dev/null 2>&1 || true
adb_shell "dumpsys deviceidle whitelist +'$PKG'" >/dev/null 2>&1 || true
adb_shell "appops set '$PKG' RUN_ANY_IN_BACKGROUND allow" >/dev/null 2>&1 || true
adb_shell "settings put global settings_enable_monitor_phantom_procs false" >/dev/null 2>&1 || true
adb_shell "device_config set_sync_disabled_for_tests persistent" >/dev/null 2>&1 || true
adb_shell "device_config put activity_manager max_phantom_processes 2147483647" >/dev/null 2>&1 || true

# 2. Safely append FastControlAccessibilityService without clobbering existing accessibility services.
if [ "$ENABLE_A11Y" -eq 1 ]; then
    adb_shell "
        cur=\$(settings get secure enabled_accessibility_services 2>/dev/null || true)
        cur=\$(printf '%s' \"\$cur\" | tr -d '\r\n')
        case \"\$cur\" in
            ''|null)
                next='$A11Y_COMPONENT'
                ;;
            *'$A11Y_COMPONENT'*|*'net.siraj.fastcontrol/net.siraj.fastcontrol.host.FastControlAccessibilityService'*)
                next=\"\$cur\"
                ;;
            *)
                next=\"\$cur:$A11Y_COMPONENT\"
                ;;
        esac
        settings put secure enabled_accessibility_services \"\$next\"
        settings put secure accessibility_enabled 1
    " >/dev/null 2>&1 || echo "Warning: could not update enabled_accessibility_services"
fi

# 3. Stop any existing daemon cleanly before rotating secret and restarting.
stop_daemon "$APK_PATH"

# 4. Provision a fresh 32-byte shared secret in 0600 shell-owned file (never echoed or placed in host argv).
SECRET_HEX=$(generate_secret_hex)
printf '%s\n' "$SECRET_HEX" | "${ADB[@]}" shell "umask 077 && cat > '$SECRET_FILE' && chmod 600 '$SECRET_FILE'"
unset SECRET_HEX

# 5. Launch UID-2000 ShellHostMain detached on loopback TCP 127.0.0.1:47919 so it survives USB unplug.
adb_shell "
    umask 077
    : > '$LOG_FILE'
    if command -v setsid >/dev/null 2>&1; then
        CLASSPATH='$APK_PATH' nohup setsid app_process /system/bin --nice-name=fastcontrol_shell '$MAIN_CLASS' --port '$DAEMON_PORT' --secret-file '$SECRET_FILE' </dev/null >'$LOG_FILE' 2>&1 &
    else
        CLASSPATH='$APK_PATH' nohup app_process /system/bin --nice-name=fastcontrol_shell '$MAIN_CLASS' --port '$DAEMON_PORT' --secret-file '$SECRET_FILE' </dev/null >'$LOG_FILE' 2>&1 &
    fi
    echo \$! > '$PID_FILE'
"

# 6. Verify live loopback TCP socket and Android 11-16 capabilities via --probe before notifying the app.
PROBE_OUT=""
READY=0
for _ in 1 2 3 4 5 6 7 8 9 10; do
    if PROBE_OUT=$(run_probe "$APK_PATH" 2>&1); then
        READY=1
        break
    fi
    sleep 0.5
done

if [ "$READY" -ne 1 ]; then
    echo "Error: FastControl shell daemon failed to start on $SERIAL." >&2
    echo "Last probe output: $PROBE_OUT" >&2
    echo "Recent daemon log:" >&2
    adb_shell "tail -n 30 '$LOG_FILE' 2>/dev/null || true" >&2
    exit 1
fi

# 7. Deliver secret to the release-APK receiver (protected by android.permission.DUMP)
#    now that ShellHostMain is confirmed listening on 127.0.0.1:47919.
adb_shell "
    s=\$(cat '$SECRET_FILE' 2>/dev/null | tr -d '\r\n')
    if [ -n \"\$s\" ]; then
        am broadcast -n '$BOOTSTRAP_RECEIVER' -a '$ACTION_SECRET' -f 0x01000000 --user 0 --es secret \"\$s\" >/dev/null 2>&1 || true
    fi
"

echo "Turbo Mode shell daemon is active: $PROBE_OUT"
echo ""
echo "Next Steps:"
echo "  1. Open FastControl on $MODEL and enable Host Mode in Host Settings."
echo "  2. Pair with Mac FastControl.app by scanning the QR code, opening the fastcontrol://pair link, or selecting $MODEL on LAN."
echo "  3. You can safely unplug the USB cable now. Turbo Mode stays active until the phone reboots."
