#!/bin/sh
#
# Assembles Shoe.app.
#
# Usage: make-bundle.sh <Shoe.app> <shoe> <shoeclient> <shoed> <Info.plist> <shoe.icns> <terminfo dir> <themes dir> <macOS themes dir>

set -eu

app=$1 shoe=$2 shoeclient=$3 shoed=$4 plist=$5 icns=$6 terminfo=$7 themes=$8 macos_themes=$9

rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"

# shoed (persistent sessions) is started by shoe, from next to it
cp "$shoe" "$shoeclient" "$shoed" "$app/Contents/MacOS/"
cp "$plist" "$app/Contents/Info.plist"
cp "$icns" "$app/Contents/Resources/shoe.icns"
cp -R "$terminfo" "$app/Contents/Resources/terminfo"
cp -R "$themes" "$app/Contents/Resources/themes"
cp "$macos_themes"/* "$app/Contents/Resources/themes/"

# shoed for Linux, to install on other machines (built by footd-linux.sh,
# next to macos/ in the build directory; release builds only)
for shoed_linux in "$(dirname "$app")"/../shoed-linux/shoed-linux-*; do
    case $shoed_linux in *.key|*'*'*) continue ;; esac
    cp "$shoed_linux" "$app/Contents/Resources/"
done
printf 'APPL????' > "$app/Contents/PkgInfo"

# Ad-hoc signature (required on Apple Silicon); replace with a real
# identity for distribution
codesign --force --deep --sign - --timestamp=none "$app" 2>/dev/null
