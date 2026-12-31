#!/usr/bin/env bash
set -euo pipefail

# Build FastControl native iOS app for both iOS Simulator (arm64) and real iOS devices (arm64),
# and package an unsigned FastControl_iOS.ipa ready for SideStore / AltStore / Sideloadly / Xcode.

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT_DIR="${1:-$REPO_ROOT/dist}"
TARGET_MODE="${2:-all}" # all | sim | device

mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

WEBFS_C="$REPO_ROOT/build-ios-common/webfs_data.c"
mkdir -p "$REPO_ROOT/build-ios-common"
python3 "$REPO_ROOT/scripts/embed_web.py" "$REPO_ROOT/web" "$WEBFS_C"

build_slice() {
    local sdk_name="$1"       # iphoneos | iphonesimulator
    local min_ver_flag="$2"   # -miphoneos-version-min=16.0 | -mios-simulator-version-min=16.0
    local build_dir="$3"
    local app_dir="$build_dir/FastControl.app"

    local sdk_path
    sdk_path="$(xcrun --sdk "$sdk_name" --show-sdk-path)"
    local cc
    cc="$(xcrun --sdk "$sdk_name" --find clang)"
    local cxx
    cxx="$(xcrun --sdk "$sdk_name" --find clang++)"

    mkdir -p "$build_dir/obj" "$app_dir"

    local common_flags=(
        -arch arm64
        -isysroot "$sdk_path"
        "$min_ver_flag"
        -O2
        -fstack-protector-strong
    )

    local third_party_srcs=(
        "$REPO_ROOT/third_party/yyjson.c"
        "$REPO_ROOT/third_party/monocypher/monocypher.c"
        "$REPO_ROOT/third_party/monocypher/monocypher-ed25519.c"
        "$REPO_ROOT/third_party/qrcodegen/qrcodegen.c"
    )

    local core_srcs=(
        "$REPO_ROOT/src/screen/core/md_wire.c"
        "$REPO_ROOT/src/screen/core/md_crypto.c"
        "$REPO_ROOT/src/screen/core/md_pairing.c"
        "$REPO_ROOT/src/screen/core/md_fec.c"
        "$REPO_ROOT/src/screen/core/md_reliable.c"
        "$REPO_ROOT/src/screen/core/md_abr.c"
        "$REPO_ROOT/src/screen/core/md_transport.c"
    )

    local obj_files=()

    for src in "${third_party_srcs[@]}"; do
        local base
        base="$(basename "$src" .c)"
        local obj="$build_dir/obj/tp_${base}.o"
        "$cc" "${common_flags[@]}" -std=c11 -w \
            -I"$REPO_ROOT/third_party" \
            -I"$REPO_ROOT/third_party/monocypher" \
            -I"$REPO_ROOT/third_party/qrcodegen" \
            -c "$src" -o "$obj"
        obj_files+=("$obj")
    done

    for src in "${core_srcs[@]}"; do
        local base
        base="$(basename "$src" .c)"
        local obj="$build_dir/obj/core_${base}.o"
        "$cc" "${common_flags[@]}" -std=c17 -Wall -Wextra -Wpedantic -Wshadow -Werror \
            -I"$REPO_ROOT/include" \
            -I"$REPO_ROOT/src/screen/core" \
            -I"$REPO_ROOT/third_party/monocypher" \
            -I"$REPO_ROOT/third_party/qrcodegen" \
            -c "$src" -o "$obj"
        obj_files+=("$obj")
    done

    local webfs_obj="$build_dir/obj/webfs_data.o"
    "$cc" "${common_flags[@]}" -std=c17 -w \
        -I"$REPO_ROOT/ios/compat" \
        -c "$WEBFS_C" -o "$webfs_obj"
    obj_files+=("$webfs_obj")

    local ios_srcs=(
        "$REPO_ROOT/ios/Sources/FcIosSpki.mm"
        "$REPO_ROOT/ios/Sources/FcIosScreenViewController.mm"
        "$REPO_ROOT/ios/Sources/FcIosApp.mm"
    )
    for src in "${ios_srcs[@]}"; do
        local base
        base="$(basename "$src" .mm)"
        local obj="$build_dir/obj/ios_${base}.o"
        "$cxx" "${common_flags[@]}" -std=c++17 -fobjc-arc -Wall -Wextra -Werror \
            -I"$REPO_ROOT/ios/compat" \
            -I"$REPO_ROOT/ios/Sources" \
            -I"$REPO_ROOT/include" \
            -I"$REPO_ROOT/third_party" \
            -c "$src" -o "$obj"
        obj_files+=("$obj")
    done

    "$cxx" "${common_flags[@]}" -fobjc-arc \
        "${obj_files[@]}" \
        -framework Foundation \
        -framework UIKit \
        -framework WebKit \
        -framework Security \
        -framework AVFoundation \
        -framework AudioToolbox \
        -framework CoreMedia \
        -framework CoreVideo \
        -framework CoreGraphics \
        -framework QuartzCore \
        -framework VideoToolbox \
        -o "$app_dir/FastControl"

    cp "$REPO_ROOT/ios/Info.plist" "$app_dir/Info.plist"
    plutil -convert binary1 "$app_dir/Info.plist"

    # Generate crisp opaque iOS app icons + compiled Assets.car via actool
    if [ -f "$REPO_ROOT/web/icon-512.png" ]; then
        sips -z 120 120 "$REPO_ROOT/web/icon-512.png" --out "$app_dir/AppIcon60x60@2x.png" >/dev/null 2>&1
        sips -z 180 180 "$REPO_ROOT/web/icon-512.png" --out "$app_dir/AppIcon60x60@3x.png" >/dev/null 2>&1
        sips -z 152 152 "$REPO_ROOT/web/icon-512.png" --out "$app_dir/AppIcon76x76@2x.png" >/dev/null 2>&1
        local xcassets="$build_dir/Assets.xcassets"
        mkdir -p "$xcassets/AppIcon.appiconset"
        sips -z 1024 1024 "$REPO_ROOT/web/icon-512.png" --out "$xcassets/AppIcon.appiconset/icon-1024.png" >/dev/null 2>&1
        cat > "$xcassets/Contents.json" <<'JSON'
{"info":{"author":"xcode","version":1}}
JSON
        cat > "$xcassets/AppIcon.appiconset/Contents.json" <<'JSON'
{"images":[{"filename":"icon-1024.png","idiom":"universal","platform":"ios","size":"1024x1024"}],"info":{"author":"xcode","version":1}}
JSON
        xcrun actool "$xcassets" --compile "$app_dir" --platform "$sdk_name" \
            --minimum-deployment-target 16.0 --app-icon AppIcon \
            --output-partial-info-plist "$build_dir/assetcatalog_info.plist" >/dev/null 2>&1 || true
    fi

    if [ "$sdk_name" = "iphonesimulator" ]; then
        codesign --force --sign - "$app_dir" >/dev/null
    fi

    echo "BUILT_APP=$app_dir"
}

if [ "$TARGET_MODE" = "all" ] || [ "$TARGET_MODE" = "sim" ]; then
    build_slice "iphonesimulator" "-mios-simulator-version-min=16.0" "$REPO_ROOT/build-ios-sim"
fi

if [ "$TARGET_MODE" = "all" ] || [ "$TARGET_MODE" = "device" ]; then
    build_slice "iphoneos" "-miphoneos-version-min=16.0" "$REPO_ROOT/build-ios-device"
    local_stage="$(mktemp -d "${TMPDIR:-/tmp}/fc-ios-ipa.XXXXXX")"
    mkdir -p "$local_stage/Payload"
    cp -R "$REPO_ROOT/build-ios-device/FastControl.app" "$local_stage/Payload/FastControl.app"
    rm -f "$OUT_DIR/FastControl_iOS.ipa"
    (cd "$local_stage" && zip -qr "$OUT_DIR/FastControl_iOS.ipa" Payload)
    shasum -a 256 "$OUT_DIR/FastControl_iOS.ipa" | awk '{print $1 "  FastControl_iOS.ipa"}' > "$OUT_DIR/SHA256SUMS_ios"
    ls -lh "$OUT_DIR/FastControl_iOS.ipa"
    cat "$OUT_DIR/SHA256SUMS_ios"
fi
