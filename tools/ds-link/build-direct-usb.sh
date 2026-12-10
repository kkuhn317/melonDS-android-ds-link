#!/usr/bin/env bash
set -euo pipefail

radio="$(cd -- "$(dirname -- "$0")" && pwd)"
app="$(cd -- "$radio/../.." && pwd)"
root="${DS_LINK_BUILD_DIR:-$app/.ds-link-build}"
lkl="${DS_LINK_LKL_DIR:-$root/lkl-a145620752c43f1dbc558731bda4e1a37e7e97c6}"
package="$root/direct-usb-package"
export JAVA_HOME="${JAVA_HOME:-$root/jdk21}"
export PATH="$JAVA_HOME/bin:$PATH"
export ANDROID_HOME="${ANDROID_HOME:-$root/sdk}"
export ANDROID_SDK_ROOT="$ANDROID_HOME"
export GRADLE_USER_HOME="${GRADLE_USER_HOME:-$root/gradle-cache}"
llvm="$ANDROID_HOME/ndk/28.0.13004108/toolchains/llvm/prebuilt/linux-x86_64/bin"

out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
mkdir -p "$package/assets" "$package/jniLibs/arm64-v8a"
python3 "$radio/prepare_bridge.py" "$lkl/tools/lkl/tests/vanilla-lkl-real-bridge.c" "$out/usb_bridge.inc"
"$llvm/aarch64-linux-android28-clang" -shared -fPIC -O2 -pthread \
    -I"$out" -I"$radio" -I"$lkl/tools/lkl/include" \
    "$radio/receiver.c" "$lkl/tools/lkl/liblkl.a" -llog \
    -Wl,-z,max-page-size=16384 -Wl,--no-undefined -o "$out/libdslinkradio.so"
"$llvm/llvm-strip" --strip-unneeded "$out/libdslinkradio.so"
install -m 644 "$out/libdslinkradio.so" "$package/jniLibs/arm64-v8a/libdslinkradio.so"
firmware="${DS_LINK_FIRMWARE:-/usr/lib/firmware/rtw88/rtw8822b_fw.bin.xz}"
case "$firmware" in
    *.xz) xz -dc -- "$firmware" > "$package/assets/rtw8822b_fw.bin" ;;
    *) install -m 644 -- "$firmware" "$package/assets/rtw8822b_fw.bin" ;;
esac
cp "${DS_LINK_FIRMWARE_LICENSE:-/usr/share/licenses/kernel-firmware-realtek/LICENCE.rtlwifi_firmware.txt}" \
    "$package/assets/LICENCE.rtlwifi_firmware.txt"
cp "$lkl/COPYING" "$package/assets/LKL-COPYING.txt"
printf '%s\n' 'LKL source: https://github.com/vanilla-wiiu/lkl/tree/a145620752c43f1dbc558731bda4e1a37e7e97c6' \
    > "$package/assets/LKL-source.txt"

core_patch="$radio/core-timed-ack.patch"
if ! patch --dry-run --silent --force --reverse -d "$app/melonDS-android-lib" -p1 < "$core_patch" >/dev/null; then
    patch --batch --forward -d "$app/melonDS-android-lib" -p1 < "$core_patch"
fi
cd "$app"
gradle_flags=()
if [[ ${DS_LINK_GRADLE_OFFLINE:-0} == 1 ]]; then
    gradle_flags+=(--offline)
fi
bash ./gradlew "${gradle_flags[@]}" --no-daemon :app:assemblePlayStoreProdDebug \
    -PdsRadioHost=127.0.0.1 "-PdsDirectUsbPackage=$package"
apk=$(find app/build/outputs/apk/playStoreProd/debug -maxdepth 1 -name '*.apk' -print -quit)
tools="$ANDROID_HOME/build-tools/37.0.0"
"$tools/apksigner" verify --print-certs "$apk"
"$tools/aapt" dump badging "$apk" | grep -E '^(package:|application-label:|native-code:)'
unzip -Z1 "$apk" | grep -E '^lib/arm64-v8a/lib(dslinkradio|melonDS-android-frontend)[.]so$'
target="$root/delivery/melonDS-direct-usb-disconnect-trace.apk"
mkdir -p -- "$(dirname -- "$target")"
install -m 644 "$apk" "$target"
sha256sum "$target"
