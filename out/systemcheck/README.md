# System Check (built for iOS 15 on the OnePlus 2)

`build/SystemCheck.ipa` (and `ipa/SystemCheck.ipa` at the repo root) is xiongnemo's System Check app
(https://github.com/xiongnemo/ios-system-check, MIT license, see `LICENSE-ios-system-check`), commit `c71696e`
(origin/main, Version 1.8 build 58, 2026-12-23), built on 2026-12-23 with Xcode 13.4.1's iPhoneOS 15.5 SDK
(`minos 15.0`). The app and its test shaders (`alioth-tests.metallib`, unchanged v3 file) are inside the IPA.
Also staged under `build-v1.8/`; the earlier 1.4 build is backed up at `/tmp/SystemCheck-1.4-backup.ipa`.

Our changes for that build (all in `op2-ios15sdk.patch`, saved from `git diff` in `src/`):

- `effects.m`: the two iOS 16 camera properties (`supportedMaxPhotoDimensions`, `maxPhotoDimensions`) reached
  through key-value coding, so the app compiles against the iOS 15.5 SDK.
- `metal.m`: `MTLGPUFamilyMetal3` written as `(MTLGPUFamily)5001`, the iOS 16 SDK enum value.
- `ldid-codesign.sh`: stands in for `ldid -S<entitlements>` in the app's `build.sh`, with an ad-hoc `codesign`.

To rebuild without `xcrun` (which hangs here):

```
export DEVELOPER_DIR="$HOME/xcode-13.4.1/Xcode.app/Contents/Developer"
export SDK="$DEVELOPER_DIR/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS15.5.sdk"
export CC="$DEVELOPER_DIR/Toolchains/XcodeDefault.xctoolchain/usr/bin/clang"
export PATH="$DEVELOPER_DIR/Toolchains/XcodeDefault.xctoolchain/usr/bin:$PATH"
export LDID="$PWD/ldid-codesign.sh"
export METALLIB="$PWD/build/alioth-tests-v3.metallib"
export OUT="$PWD/build-v1.8"
(cd src && bash build.sh)
```
