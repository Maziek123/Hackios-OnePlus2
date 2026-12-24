#!/usr/bin/env bash
# Flappy Bird (github.com/brandonplank/flappybird, MIT code; the art is .GEARS's, see its README) for iOS 15 on the
# OnePlus 2: compiled directly with Xcode 13.4.1's tools, no project build scripts run. Changes are made in work/ (src/
# stays as cloned):
# - Swift 5.7 short forms spelled out for Swift 5.6; no IQKeyboardManager (the game has no text fields)
# - SpriteKit's fps and node counters on
# - no asset catalogue and no storyboards: actool/ibtool need CoreSimulator, which is not installed here. The window is
#   made in SceneDelegate, the 1 s loading screen is left out, and the sprites are plain PNGs packed at start.
set -euo pipefail
cd "$(dirname "$0")"
export DEVELOPER_DIR=$HOME/xcode-13.4.1/Xcode.app/Contents/Developer
SDK=$DEVELOPER_DIR/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS15.5.sdk
APP="Payload/FlappyBird.app"; W=work
rm -rf "$W" Payload; mkdir -p "$W" "$APP/fonts"
cp -R "src/Flappy Bird/." "$W/"
sed -i '' -e '/IQKeyboardManager/d' "$W/Delegates/AppDelegate.swift"
sed -i '' -e 's/showsFPS = false/showsFPS = true/' -e 's/showsNodeCount = false/showsNodeCount = true/' "$W/Controllers/Game/GameViewController.swift"
python3 -I adapt.py
# Swift 5.7's "let x else" / "if let x {" spelled out for Xcode 13.4.1's Swift 5.6
find "$W" -name '*.swift' -print0 | xargs -0 perl -pi -e 's/\b(let|var) (\w+)(?=\s*(?:else\b|,\s*(?:let|var)\b|\{\s*$))/$1 $2 = $2/g if /\b(?:guard|if|while)\b/'
find "$W" -name '*.swift' -print0 | xargs -0 xcrun -sdk iphoneos swiftc -sdk "$SDK" -target arm64-apple-ios13.0 -O -swift-version 5 \
	-module-name Flappy_Bird -o "$APP/FlappyBird" -framework UIKit -framework SpriteKit -framework GameplayKit
cat > "$W/vars.sed" <<'S'
s/\$(DEVELOPMENT_LANGUAGE)/en/
s/\$(EXECUTABLE_NAME)/FlappyBird/
s/\$(PRODUCT_BUNDLE_IDENTIFIER)/org.brandonplank.flappybird/
s/\$(PRODUCT_NAME)/Flappy Bird/
s/\$(PRODUCT_BUNDLE_PACKAGE_TYPE)/APPL/
s/\$(MARKETING_VERSION)/4.5/
s/\$(CURRENT_PROJECT_VERSION)/1/
s/\$(PRODUCT_MODULE_NAME)/Flappy_Bird/
S
python3 -I plist.py
sed -f "$W/vars.sed" "$W/Info.plist" > "$APP/Info.plist"
printf 'APPL????' > "$APP/PkgInfo"
mkdir -p "$APP/textures"
for d in "$W"/Assets.xcassets/textures.spriteatlas/*.imageset; do cp "$d"/*.png "$APP/textures/$(basename "$d" .imageset).png"; done
cp "$APP/textures/silver-medal.png" "$APP/silver-medal.png"   # ResultBoard.swift asks the app's main folder for this one: red X
cp "$W/Assets.xcassets/AppIcon.appiconset/120.png" "$APP/AppIcon60x60@2x.png"
cp "$W/Assets.xcassets/AppIcon.appiconset/180.png" "$APP/AppIcon60x60@3x.png"
cp "$W"/fonts/*.ttf "$APP/fonts/"; cp "$W"/sounds/* "$W"/game/*.sks "$APP/"
codesign -s - --force "$APP"
