# melonDS USB Dev

This Android build hosts Nintendo DS local wireless games through a TP-Link
Archer T3U v1 or Archer T4U v3 attached to an ARM64 Android device over USB OTG.
Android grants the app access to the adapter. The USB bridge, radio driver, and
emulator run on the phone. v48 is the disconnect-trace build. After a session,
return to the ROM list to copy the USB Link report.

The Android frontend starts at
[`909647b`](https://github.com/rafaelvcaetano/melonDS-android/commit/909647ba95ce903797e0112fedae570732bfd9cc).
The upstream submodules retain their original URLs and pinned commits, including
melonDS Android core `240e514e9978a1bd3c9c50e00230075f5bf85072`.
The Android source changes are committed here. The build script applies
[`core-timed-ack.patch`](core-timed-ack.patch) to the checked-out core.

## Build the debug APK

Use a Linux x86-64 host with JDK 21, the Android SDK (including platform and
build tools 37), NDK `28.0.13004108`, and the normal Linux kernel build tools
(including Python 3, GNU make, flex, bison, patch, and xz). You also need the
Realtek `rtw8822b_fw.bin` firmware and its license. The scripts default to the
openSUSE firmware paths. Set `DS_LINK_FIRMWARE` and `DS_LINK_FIRMWARE_LICENSE`
if your distribution uses different paths.

From the repository root, with the SDK and JDK paths in `ANDROID_HOME` and
`JAVA_HOME`:

```sh
git submodule update --init --recursive
mkdir -p .ds-link-build
lkl_rev=a145620752c43f1dbc558731bda4e1a37e7e97c6
curl -fL "https://github.com/vanilla-wiiu/lkl/archive/$lkl_rev.tar.gz" |
    tar -xz -C .ds-link-build
bash tools/ds-link/build-lkl.sh
bash tools/ds-link/build-direct-usb.sh
```

The APK is written to
`.ds-link-build/delivery/melonDS-direct-usb-disconnect-trace.apk`.
`DS_LINK_BUILD_DIR` can relocate the output and working directory.
`DS_LINK_LKL_DIR` can point to a separate copy of the pinned LKL tree.
The build uses a local Android debug signing key. Updating an installed
melonDS USB Dev build requires the same signing key as that installation.

See the [upstream Android license](../../LICENSE) and the license of each
dependency in its source tree.
