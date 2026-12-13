# System Check (built for iOS 15 on the OnePlus 2)

`build/SystemCheck.ipa` is xiongnemo's System Check app (https://github.com/xiongnemo/ios-system-check, MIT license,
see `LICENSE-ios-system-check`), commit a12ce46 (2026-12-09), built on 2026-12-08 with Xcode 13.4.1's iPhoneOS 15.5
SDK. The app and its test shaders (`alioth-tests.metallib`) are inside the IPA.

Our two changes for that build:

- `op2-ios15sdk.patch`: two iOS 16 camera calls in `effects.m` made through key-value coding, so the app compiles
  against the iOS 15.5 SDK.
- `ldid-codesign.sh`: stands in for `ldid -S<entitlements>` in the app's `build.sh`, with an ad-hoc `codesign`.

To rebuild: clone the app at that commit, apply the patch, put `ldid-codesign.sh` on PATH as `ldid`, run `./build.sh`.
