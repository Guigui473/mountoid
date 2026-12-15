#!/usr/bin/env bash
# Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds dist/Mountoid.app and dist/Mountoid-<version>-<arch>.zip (macOS).
#
# Prerequisites:  Xcode command line tools, Homebrew,
#                 brew install libusb pkg-config
#                 brew install --cask macfuse
#
# Environment:    PROJECT_URL  link opened by the "Help" menu
#                 BUNDLE_ID    bundle identifier (default io.github.mountoid)
#                 SIGN_ID      codesign identity (default "-" = ad-hoc)
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
VERSION=$(cat "$ROOT/VERSION")
ARCH=$(uname -m)
DIST="$ROOT/dist"
APP="$DIST/Mountoid.app"
FW="$APP/Contents/Frameworks"
PROJECT_URL=${PROJECT_URL:-https://github.com/Guigui473/mountoid}
BUNDLE_ID=${BUNDLE_ID:-io.github.mountoid}
SIGN_ID=${SIGN_ID:--}

step() { printf '\n\033[1m==> %s\033[0m\n' "$*"; }
die()  { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

[ "$(uname -s)" = Darwin ] || die "macOS only (use 'make -C core' on Linux)"
command -v swift >/dev/null || die "Swift missing: xcode-select --install"
command -v pkg-config >/dev/null || die "pkg-config missing: brew install pkg-config"
pkg-config --exists libusb-1.0 || die "libusb missing: brew install libusb"
ls /usr/local/lib/libfuse3*.dylib >/dev/null 2>&1 || die "macFUSE missing: brew install --cask macfuse"

step "Helper mountoid-fs (C, bundled libmtp + libusb + libfuse3)"
make -C "$ROOT/core" clean >/dev/null
make -C "$ROOT/core" VERSION="$VERSION"

step "Menu bar app (Swift)"
# SwiftPM keeps a SQLite build database: outside the source tree, so that a
# checkout on an iCloud-synced Desktop/Documents does not break the build
# ("accessing build database ... disk I/O error").
SCRATCH="${MOUNTOID_BUILD_DIR:-$HOME/Library/Caches/Mountoid/swift-build}"
mkdir -p "$SCRATCH"
(cd "$ROOT/app" && swift build -c release --scratch-path "$SCRATCH")
BIN_DIR=$(cd "$ROOT/app" && swift build -c release --scratch-path "$SCRATCH" --show-bin-path)

step "Bundle $APP"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" "$FW"
cp "$BIN_DIR/Mountoid" "$APP/Contents/MacOS/Mountoid"
cp "$ROOT/core/build/mountoid-fs" "$APP/Contents/MacOS/mountoid-fs"
sed -e "s|@VERSION@|$VERSION|g" -e "s|@PROJECT_URL@|$PROJECT_URL|g" \
    -e "s|@BUNDLE_ID@|$BUNDLE_ID|g" \
    "$ROOT/app/Resources/Info.plist" > "$APP/Contents/Info.plist"
iconutil -c icns "$ROOT/app/Resources/AppIcon.iconset" -o "$APP/Contents/Resources/AppIcon.icns"
# Icon of the phone's volume (desktop, Finder sidebar), served by mountoid-fs.
iconutil -c icns "$ROOT/app/Resources/VolumeIcon.iconset" -o "$APP/Contents/Resources/VolumeIcon.icns"
cp "$ROOT/LICENSE" "$APP/Contents/Resources/LICENSE.txt"

# Copy libusb (and anything else from Homebrew) next to the helper. libfuse3 is NOT bundled: it
# must match the macFUSE installed on the Mac (/usr/local/lib).
bundle_deps() {
    local target=$1 loader=$2
    otool -L "$target" | tail -n +2 | awk '{print $1}' | while read -r lib; do
        case "$lib" in
            /usr/lib/*|/System/*|@*) continue ;;
            */libfuse*) continue ;;
        esac
        local base
        base=$(basename "$lib")
        if [ ! -f "$FW/$base" ]; then
            echo "    + $base"
            cp -L "$lib" "$FW/$base"
            chmod u+w "$FW/$base"
            install_name_tool -id "@rpath/$base" "$FW/$base" 2>/dev/null
            bundle_deps "$FW/$base" "@loader_path"
        fi
        install_name_tool -change "$lib" "$loader/$base" "$target" 2>/dev/null
    done
}
bundle_deps "$APP/Contents/MacOS/mountoid-fs" "@executable_path/../Frameworks"

step "Code signature ($([ "$SIGN_ID" = - ] && echo ad-hoc || echo "$SIGN_ID"))"
for f in "$FW"/*.dylib; do
    [ -e "$f" ] && codesign --force --sign "$SIGN_ID" --timestamp=none "$f"
done
codesign --force --sign "$SIGN_ID" --timestamp=none "$APP/Contents/MacOS/mountoid-fs"
codesign --force --sign "$SIGN_ID" --timestamp=none "$APP"
codesign --verify --deep --strict "$APP"

step "Self-test"
"$APP/Contents/MacOS/mountoid-fs" version
otool -L "$APP/Contents/MacOS/mountoid-fs" | sed 's/^/    /'

ZIP="$DIST/Mountoid-$VERSION-$ARCH.zip"
rm -f "$ZIP"
ditto -c -k --keepParent "$APP" "$ZIP"
step "Done: $APP"
echo "    $ZIP"
