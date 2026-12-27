#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Packs the built app and command-line tool as a .deb. Run by `make deb`, in native/:
#   linux/package-deb.sh VERSION BUILD_DIR
# Needs dpkg-dev (dpkg-shlibdeps), which works out the libraries the package depends on.
set -eu
version=$1 build=$2
arch=$(dpkg --print-architecture)
work=$build/deb
root=$work/debian/frameforty
rm -rf "$work"
share=$root/usr/share
install -D -m 755 -s "$build/frameforty" "$root/usr/bin/frameforty"
install -D -m 755 -s "$build/coolscan-native" "$root/usr/bin/coolscan-native"
install -D -m 644 linux/60-frameforty.rules "$root/usr/lib/udev/rules.d/60-frameforty.rules"
install -D -m 644 linux/local.frameforty.app.desktop "$share/applications/local.frameforty.app.desktop"
for s in 128 256 512; do
  install -D -m 644 "linux/icon-$s.png" "$share/icons/hicolor/${s}x$s/apps/local.frameforty.app.png"
done
install -D -m 644 /dev/stdin "$share/doc/frameforty/copyright" <<END
FrameForty: film scanning for the Nikon Coolscan IV ED (LS-40).
License: GPL-2.0-only (on Debian systems: /usr/share/common-licenses/GPL-2).
The protocol layer is derived from SANE's coolscan3.c, (c) 2007-08 Tower Technologies /
Alessandro Zummo, based on coolscan2.c by Andras Major, Ariel Garcia and Giuseppe Sacco.
END
# dpkg-shlibdeps needs a debian/control to run in; this minimal one is used for nothing else.
printf 'Source: frameforty\n\nPackage: frameforty\nArchitecture: any\n' > "$work/debian/control"
depends=$(cd "$work" && dpkg-shlibdeps -O debian/frameforty/usr/bin/* | sed -n 's/^shlibs:Depends=//p')
mkdir -p "$root/DEBIAN"
cat > "$root/DEBIAN/control" <<END
Package: frameforty
Version: $version
Architecture: $arch
Maintainer: FrameForty <frameforty@localhost>
Installed-Size: $(du -sk "$root/usr" | cut -f1)
Depends: $depends
Section: graphics
Priority: optional
Description: film scanning for the Nikon Coolscan IV ED (LS-40)
 Scans slides (MA-20) and film strips (SA-21) over USB, with infrared dust removal,
 colour and fade correction, and colour and black-and-white negative conversion.
 .
 The Coolscan V ED (LS-50) and Super Coolscan 5000 ED (LS-5000) should also work
 (slides, MA-21), but haven't been tested yet.
 .
 Includes the coolscan-native command.
END
mkdir -p "$build/dist"
dpkg-deb --root-owner-group --build "$root" "$build/dist/frameforty_${version}_$arch.deb"
