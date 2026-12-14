#!/bin/sh
set -eu
if readelf -d phantom-nordic | grep -q libhidapi; then echo "HIDAPI must be linked statically"; exit 1; fi
arch=$(dpkg --print-architecture)
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/DEBIAN"
install -m755 postinst "$root/DEBIAN/postinst"
cat > "$root/DEBIAN/control" <<CONTROL
Package: phantom-nordic
Version: 0.2.1
Architecture: $arch
Section: utils
Priority: optional
Maintainer: Phantom Nordic local build <local@localhost>
Depends: libadwaita-1-0 (>= 1.5), libgtk-4-1 (>= 4.12), libudev1, libglib2.0-0t64, libstdc++6 (>= 14), libc6 (>= 2.38), libgcc-s1, udev
Description: Unofficial native GTK configuration tool for Phantom Pro Nordic
 Experimental Linux port for the CompX 4K receiver, with offline demo.
CONTROL
install -Dm755 phantom-nordic "$root/usr/bin/phantom-nordic"
install -Dm644 io.github.phantom.Nordic.desktop "$root/usr/share/applications/io.github.phantom.Nordic.desktop"
install -Dm644 70-phantom-nordic.rules "$root/usr/lib/udev/rules.d/70-phantom-nordic.rules"
install -Dm644 LICENSE "$root/usr/share/doc/phantom-nordic/copyright"
install -Dm644 HIDAPI-COPYRIGHT "$root/usr/share/doc/phantom-nordic/HIDAPI-COPYRIGHT"
install -Dm644 README.md "$root/usr/share/doc/phantom-nordic/README.md"
dpkg-deb --root-owner-group -Zxz --build "$root" "phantom-nordic_0.2.1_${arch}.deb"
