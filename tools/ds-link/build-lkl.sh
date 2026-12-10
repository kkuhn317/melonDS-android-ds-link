#!/usr/bin/env bash
set -euo pipefail

radio="$(cd -- "$(dirname -- "$0")" && pwd)"
app="$(cd -- "$radio/../.." && pwd)"
root="${DS_LINK_BUILD_DIR:-$app/.ds-link-build}"
source="${DS_LINK_LKL_DIR:-$root/lkl-a145620752c43f1dbc558731bda4e1a37e7e97c6}"
llvm="${ANDROID_HOME:-$root/sdk}/ndk/28.0.13004108/toolchains/llvm/prebuilt/linux-x86_64/bin"
export PATH="$llvm:$PATH"

cd "$source"
python3 "$radio/prepare_rate.py" drivers/net/wireless/realtek/rtw88/usb.c
python3 "$radio/prepare_join.py" drivers/net/wireless/realtek/rtw88/tx.c
python3 "$radio/prepare_multiplayer.py" drivers/net/wireless/realtek/rtw88
# The app supplies firmware from an asset. It does not load signed modules.
for config in arch/lkl/configs/defconfig .config; do
    if [[ -f "$config" ]]; then
        scripts/config --file "$config" -d SYSTEM_TRUSTED_KEYRING -d BTRFS_FS -d XFS_FS
    fi
done
make -j8 -C tools/lkl LLVM=1 CROSS_COMPILE=aarch64-linux-android28 \
    CLANG_TARGET_FLAGS_lkl=aarch64-linux-gnu LKL_CC="$llvm/aarch64-linux-android28-clang" \
    "$source/tools/lkl/liblkl.a"
