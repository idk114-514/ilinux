#!/bin/sh
# Run this on the jailbroken iPhone BEFORE launching iLinux.app the first time!
# (Signing before first run avoids XNU's unsigned-binary kill cache.)
set -e
APP_DIR="$(cd "$(dirname "$0")" && pwd)"
ENT="$APP_DIR/ilx-ent.plist"

LDID="$(command -v ldid 2>/dev/null || echo /var/jb/usr/bin/ldid)"
if [ ! -x "$LDID" ]; then
    echo "error: ldid not found in PATH or /var/jb/usr/bin/ldid" >&2
    exit 1
fi

echo "Signing iLinux.app with unified x18 + Metal/GPU entitlements using $LDID..."
"$LDID" -S"$ENT" "$APP_DIR/iLinux"
"$LDID" -S"$ENT" "$APP_DIR/ilinux-ios"
if [ -f "$APP_DIR/Frameworks/MoltenVK.framework/MoltenVK" ]; then
    "$LDID" -S "$APP_DIR/Frameworks/MoltenVK.framework/MoltenVK"
fi
echo "Done! Install to /Applications/iLinux.app (or /var/jb/Applications/iLinux.app / TrollStore) and run uicache if needed."
