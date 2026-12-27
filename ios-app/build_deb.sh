#!/bin/bash
# Package built iLinux.app into Sileo/Zebra/dpkg-compatible .deb archives:
#   1) RootHide (iphoneos-arm64e -> ./Applications/iLinux.app, Dopamine RootHide)
#   2) Rootless (iphoneos-arm64  -> ./var/jb/Applications/iLinux.app, Dopamine/palera1n rootless)
#   3) Rootful  (iphoneos-arm    -> ./Applications/iLinux.app)
# All packages auto-sign with ldid (BEFORE first launch) and run uicache in postinst.
set -euo pipefail

APP_SRC="${1:-build/Payload/iLinux.app}"
OUT_DIR="${2:-build}"
VERSION="${3:-0.4.0}"

if [ ! -d "$APP_SRC" ]; then
    echo "error: $APP_SRC not found" >&2
    exit 1
fi

build_one() {
    local ARCH="$1"       # iphoneos-arm64e (roothide), iphoneos-arm64 (rootless), iphoneos-arm (rootful)
    local MODE="$2"       # roothide | rootless | rootful
    local PREFIX=""
    [ "$MODE" = "rootless" ] && PREFIX="/var/jb"
    local APP_DST="${PREFIX}/Applications/iLinux.app"
    local DEB_NAME="com.ilinux.ios_${VERSION}_${ARCH}.deb"
    local STAGE="${OUT_DIR}/.deb_stage_${ARCH}"

    rm -rf "$STAGE"
    mkdir -p "$STAGE/DEBIAN" "$STAGE/data${PREFIX}/Applications"
    cp -R "$APP_SRC" "$STAGE/data${APP_DST}"

    chmod 0755 "$STAGE/data${APP_DST}/iLinux" \
               "$STAGE/data${APP_DST}/ilinux-ios" \
               "$STAGE/data${APP_DST}/sign_on_device.sh"
    if [ -f "$STAGE/data${APP_DST}/Frameworks/MoltenVK.framework/MoltenVK" ]; then
        chmod 0755 "$STAGE/data${APP_DST}/Frameworks/MoltenVK.framework/MoltenVK"
    fi

    local INSTALLED_KB
    INSTALLED_KB=$(du -sk "$STAGE/data" | awk '{print $1}')

    cat > "$STAGE/DEBIAN/control" <<EOF
Package: com.ilinux.ios
Name: iLinux
Version: ${VERSION}
Architecture: ${ARCH}
Section: Terminal_Support
Maintainer: zzz <dasabi1919810@gmail.com>
Author: zzz
Installed-Size: ${INSTALLED_KB}
Description: Userland Linux ELF runtime, terminal & Metal X11/VNC display for iOS
 Runs unmodified aarch64 Linux ELF binaries (Alpine musl & Debian glibc) in pure
 userland with Apple AMX/CBLAS, Metal/MoltenVK Vulkan ICD, synthetic AF_NETLINK
 (ip a/link/route), UTF-8 Chinese IME, live Xvfb/VNC Metal display, and copy/paste.
EOF

    if [ "$MODE" = "roothide" ]; then
        cat > "$STAGE/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
# Dynamically locate the active RootHide jbroot path
JBROOT=""
if [ -n "${DPKG_ROOT:-}" ] && [ -d "${DPKG_ROOT}/Applications/iLinux.app" ]; then
    JBROOT="$DPKG_ROOT"
elif command -v jbroot >/dev/null 2>&1; then
    CAND="$(jbroot /Applications/iLinux.app 2>/dev/null || true)"
    [ -d "$CAND" ] && JBROOT="$(dirname "$(dirname "$CAND")")"
fi
if [ -z "$JBROOT" ]; then
    for d in /var/containers/Bundle/Application/.jbroot-*; do
        if [ -d "$d/Applications/iLinux.app" ]; then
            JBROOT="$d"
            break
        fi
    done
fi
APP_DIR="${JBROOT}/Applications/iLinux.app"
ENT="$APP_DIR/ilx-ent.plist"

LDID="$(command -v ldid 2>/dev/null || echo "${JBROOT}/usr/bin/ldid")"
if [ -x "$LDID" ] && [ -f "$ENT" ] && [ -d "$APP_DIR" ]; then
    echo "[iLinux RootHide] Signing binaries in $APP_DIR..."
    "$LDID" -S"$ENT" "$APP_DIR/iLinux"
    "$LDID" -S"$ENT" "$APP_DIR/ilinux-ios"
    if [ -f "$APP_DIR/Frameworks/MoltenVK.framework/MoltenVK" ]; then
        "$LDID" -S "$APP_DIR/Frameworks/MoltenVK.framework/MoltenVK"
    fi
else
    echo "[iLinux RootHide] WARNING: ldid not found; run $APP_DIR/sign_on_device.sh before first launch!"
fi

UICACHE="$(command -v uicache 2>/dev/null || echo "${JBROOT}/usr/bin/uicache")"
if [ -x "$UICACHE" ] && [ -d "$APP_DIR" ]; then
    echo "[iLinux RootHide] Refreshing SpringBoard icon cache..."
    "$UICACHE" -p "$APP_DIR" || true
fi
exit 0
EOF
        cat > "$STAGE/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = "remove" ] || [ "$1" = "purge" ]; then
    JBROOT="${DPKG_ROOT:-}"
    if [ -z "$JBROOT" ]; then
        for d in /var/containers/Bundle/Application/.jbroot-*; do
            [ -d "$d/usr/bin" ] && JBROOT="$d" && break
        done
    fi
    UICACHE="$(command -v uicache 2>/dev/null || echo "${JBROOT}/usr/bin/uicache")"
    [ -x "$UICACHE" ] && "$UICACHE" -u "${JBROOT}/Applications/iLinux.app" || true
fi
exit 0
EOF
    else
        local SH_BIN="${PREFIX}/bin/sh"
        cat > "$STAGE/DEBIAN/postinst" <<EOF
#!${SH_BIN}
set -e
APP_DIR="${APP_DST}"
ENT="\$APP_DIR/ilx-ent.plist"

LDID="\$(command -v ldid 2>/dev/null || echo ${PREFIX}/usr/bin/ldid)"
if [ -x "\$LDID" ] && [ -f "\$ENT" ]; then
    echo "[iLinux] Signing binaries with unified x18 + Metal/GPU entitlements..."
    "\$LDID" -S"\$ENT" "\$APP_DIR/iLinux"
    "\$LDID" -S"\$ENT" "\$APP_DIR/ilinux-ios"
    if [ -f "\$APP_DIR/Frameworks/MoltenVK.framework/MoltenVK" ]; then
        "\$LDID" -S "\$APP_DIR/Frameworks/MoltenVK.framework/MoltenVK"
    fi
else
    echo "[iLinux] WARNING: ldid not found; run \$APP_DIR/sign_on_device.sh before first launch!"
fi

UICACHE="\$(command -v uicache 2>/dev/null || echo ${PREFIX}/usr/bin/uicache)"
if [ -x "\$UICACHE" ]; then
    echo "[iLinux] Refreshing SpringBoard icon cache..."
    "\$UICACHE" -p "\$APP_DIR" || true
fi
exit 0
EOF
        cat > "$STAGE/DEBIAN/postrm" <<EOF
#!${SH_BIN}
set -e
APP_DIR="${APP_DST}"
UICACHE="\$(command -v uicache 2>/dev/null || echo ${PREFIX}/usr/bin/uicache)"
if [ "\$1" = "remove" ] || [ "\$1" = "purge" ]; then
    if [ -x "\$UICACHE" ]; then
        "\$UICACHE" -u "\$APP_DIR" || true
    fi
fi
exit 0
EOF
    fi

    chmod 0755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/postrm"
    chmod 0644 "$STAGE/DEBIAN/control"

    COPYFILE_DISABLE=1 tar --no-xattrs -czf "$STAGE/control.tar.gz" -C "$STAGE/DEBIAN" --uid 0 --gid 0 ./control ./postinst ./postrm
    COPYFILE_DISABLE=1 tar --no-xattrs -czf "$STAGE/data.tar.gz" -C "$STAGE/data" --uid 0 --gid 0 .

    python3 - "$STAGE" "${OUT_DIR}/${DEB_NAME}" <<'PYEOF'
import os, sys, time

stage, out_deb = sys.argv[1], sys.argv[2]
now = int(time.time())

def ar_member(name: str, data: bytes) -> bytes:
    hdr = (
        f"{name:<16}"
        f"{now:<12}"
        f"{0:<6}"
        f"{0:<6}"
        f"{'100644':<8}"
        f"{len(data):<10}"
        f"`\n"
    ).encode("ascii")
    assert len(hdr) == 60
    pad = b"\n" if (len(data) % 2 == 1) else b""
    return hdr + data + pad

with open(os.path.join(stage, "control.tar.gz"), "rb") as f:
    ctrl = f.read()
with open(os.path.join(stage, "data.tar.gz"), "rb") as f:
    data = f.read()

with open(out_deb, "wb") as f:
    f.write(b"!<arch>\n")
    f.write(ar_member("debian-binary", b"2.0\n"))
    f.write(ar_member("control.tar.gz", ctrl))
    f.write(ar_member("data.tar.gz", data))
PYEOF

    rm -rf "$STAGE"
    ls -lh "${OUT_DIR}/${DEB_NAME}"
}

build_one "iphoneos-arm64e" "roothide"
build_one "iphoneos-arm64"  "rootless"
build_one "iphoneos-arm"    "rootful"
