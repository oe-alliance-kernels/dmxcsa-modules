#!/bin/bash
# Turn a folder of dmxcsa-*.ko into the assets of a release: the modules of
# the boxes not listed go, every module has to be of the version, and each box
# gets its installers next to its modules, an opkg (.ipk) and, for the Dream
# boxes, a Debian (.deb) one. release-modules.sh runs this on the build host,
# where the modules are, so nothing has to be fetched back from a release.
#
#   scripts/release-assets.sh <version> <epoch> <folder> [<boxes file>]
#
# <epoch> is the time stamp of every file in the installers: the same modules
# give the same installer, byte for byte. Needs ar, readelf, fakeroot,
# dpkg-deb, xz and GNU tar.
set -euo pipefail

VER=$1
EPOCH=$2
DIR=$(cd "$3" && pwd)
BOXES=${4:-}
top=$(cd "$(dirname "$0")/.." && pwd)
cd "$DIR"

# the box of a module: dmxcsa-<box>-<kernel version>[-<variant>].ko;
# <box>-<kernel version> in the list takes just that one of its modules
for KO in dmxcsa-*.ko; do
	[ -e "$KO" ] || { echo "no modules in $DIR" >&2; exit 1; }
	if [ -n "$BOXES" ]; then
		B=${KO#dmxcsa-}
		tr -d '\r' < "$BOXES" | grep -qxF -e "${B%%-*}" -e "${B%.ko}" || { rm -f "$KO"; continue; }
	fi
	grep -a -q "version=$VER" "$KO" || { echo "$KO is not version '$VER'" >&2; exit 1; }
done

# a test version counts as older than the release it leads to, which the
# package managers read from a ~, and no tag may hold one
PVER=$(printf %s "$VER" | sed 's/-next/~next/')
# every time stamp is the epoch, the archives are sorted, gzip leaves out name
# and time, and the modes do not follow the umask
umask 022
export SOURCE_DATE_EPOCH=$EPOCH
TAR="tar --numeric-owner --owner=0 --group=0 --mode=go-w --mtime=@$EPOCH --sort=name"
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT

for KO in dmxcsa-*.ko; do
	[ -e "$KO" ] || exit 0
	BOX=${KO#dmxcsa-}; BOX=${BOX%%-*}
	mkdir -p "$W/m-$BOX"; cp "$KO" "$W/m-$BOX/"
done

for M in "$W"/m-*; do
	BOX=${M##*/m-}
	N=$(ls "$M" | wc -l)
	KO=$(ls "$M"/*.ko | head -1)
	# the Neutrino modules carry their build system in front of the box:
	# ni_<box> for neutrino-images, ddt_<box> for buildsystem-ddt. Only the NI
	# boxes with opkg get an installer, with NI's own way of loading; on the
	# others the module is installed by hand
	case "$BOX" in
		ddt_*|ni_apollo|ni_shiner|ni_kronos|ni_kronos_v2|ni_nevis)
			echo "== $BOX  modules=$N  module only =="
			continue ;;
		ni_*) ARCH=${BOX#ni_}; DESC="$ARCH (neutrino-images)"; PK=$top/packaging/ni ;;
		*) ARCH=$BOX; DESC=$BOX; PK=$top/packaging ;;
	esac
	# a Debian installer for the Dream boxes, its architecture from the module
	case "$BOX" in dm[0-9]*|dreamone|dreamtwo) DEB=true ;; *) DEB=false ;; esac
	# DreamOS runs 4.9.113 on these two: without a module for it, no .deb
	case "$BOX" in
		dreamone|dreamtwo) ls "$M"/*-4.9.113*.ko > /dev/null 2>&1 || DEB=false ;;
	esac
	case "$(readelf -h "$KO" | sed -n 's/^ *Machine: *//p')" in
		AArch64) DA=arm64 ;;
		ARM) DA=armhf ;;
		MIPS*) DA=mipsel ;;
		*) DA= ;;
	esac
	echo "== $BOX  modules=$N  deb=$DEB $DA =="

	# the modules come along in /tmp, postinst moves the one for the running
	# kernel into place. So the module file belongs to no package, and the
	# module package of the feed can take it over.
	D="$W/d-$BOX"
	install -d -m 1777 "$D/tmp"
	cp "$M"/*.ko "$D/tmp/"

	# control + maintainer scripts, which learn the module names
	C="$W/c-$BOX"
	mkdir -p "$C"
	sed -e "s/@VER@/$PVER/" -e "s/@BOX@/$DESC/" -e "s/@ARCH@/$ARCH/" "$top/packaging/control.in" > "$C/control"
	MODS=$(cd "$M" && ls *.ko | tr '\n' ' ' | sed 's/ $//')
	sed -e "s/@MODULES@/$MODS/" "$PK/postinst" > "$C/postinst"; chmod 755 "$C/postinst"
	sed -e "s/@MODULES@/$MODS/" "$PK/prerm" > "$C/prerm"; chmod 755 "$C/prerm"

	# ---- ipk (opkg): an ar archive of debian-binary, control and data ----
	I="$W/i-$BOX"
	mkdir -p "$I"
	$TAR -cf - -C "$C" . | gzip -9n > "$I/control.tar.gz"
	# files only: on an upgrade opkg tries to unlink the folders of the old
	# package that the new one lacks, "/" included, and fails loudly
	$TAR --no-recursion -cf - -C "$D" $(cd "$D" && find . -type f | sort) | gzip -9n > "$I/data.tar.gz"
	echo "2.0" > "$I/debian-binary"
	( cd "$I" && ar rcD "$DIR/dmxcsa_${VER}_${BOX}.ipk" debian-binary control.tar.gz data.tar.gz )

	# Some images know a box by another machine name (VTI calls the Vu+ Duo
	# bm750). The box gets the same installer under that name too.
	case "$BOX" in
		vuduo) ALIAS=bm750 ;;
		*) ALIAS= ;;
	esac
	if [ -n "$ALIAS" ]; then
		sed -i "s/^Architecture: .*/Architecture: $ALIAS/" "$C/control"
		$TAR -cf - -C "$C" . | gzip -9n > "$I/control.tar.gz"
		( cd "$I" && ar rcD "$DIR/dmxcsa_${VER}_${ALIAS}.ipk" debian-binary control.tar.gz data.tar.gz )
	fi

	# ---- deb (dpkg) for the Dream boxes; Architecture from the kernel arch ----
	if [ "$DEB" = "true" ] && [ -n "$DA" ]; then
		DB="$W/deb-$BOX"
		mkdir -p "$DB/DEBIAN"
		cp -a "$D/." "$DB/"
		sed -e "s/@VER@/$PVER/" -e "s/@BOX@/$BOX/" -e "s/@ARCH@/$DA/" "$top/packaging/control.in" > "$DB/DEBIAN/control"
		cp "$C/postinst" "$C/prerm" "$DB/DEBIAN/"
		fakeroot dpkg-deb -Z xz --build "$DB" "$DIR/dmxcsa_${VER}_${BOX}.deb" > /dev/null
	fi
done
