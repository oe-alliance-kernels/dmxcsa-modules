#!/bin/bash
# Build dmxcsa for every box of a Neutrino build system, one after the other:
# ni-buildsystem (neutrino-images.de) or buildsystem-ddt. The recipe of
# recipes/neutrino/<system>/ has to be in place there. The modules are
# collected in OUT as dmxcsa-<system>_<box>-<kernel version>.ko; results.tsv
# lists per box whether the build worked. Starting it again resumes: boxes
# already OK in results.tsv are skipped.
#
# box@<kernel> builds a box once more against a kernel NI built it with before
# (NI only): version, sources, patches and configuration of that kernel come
# from the last ni-buildsystem commit that had it (ni_pin below), checked out
# next to BSDIR as <BSDIR>-<kernel>. Toolchain, compiler flags and the binutils
# patches stay those of the box's current kernel; the module only needs the old
# kernel's symbols.
#
# One build system builds one box at a time, both may run side by side.
#
#   SYSTEM=ni|ddt BSDIR=/path/to/buildsystem [OUT=~/dmxcsa-<system>] [BOXES="box ..."] \
#       [DMXCSA_VERSION=<tag>] scripts/build-neutrino.sh
#
# The recipe builds the newest of master; DMXCSA_VERSION builds a tag instead
# (NI only), for modules added to a release later on.
#
# Meant to run detached, the toolchains take a while:
#   setsid nohup scripts/build-neutrino.sh > build-neutrino.out 2>&1 < /dev/null &
: "${SYSTEM:?set SYSTEM to ni or ddt}"
: "${BSDIR:?set BSDIR to the build system}"
O=${OUT:-$HOME/dmxcsa-$SYSTEM}

# the order of the boxes; Coolstream and the 2.6 Dreambox and dcube last
case $SYSTEM in
ni)
	ALL="hd51 bre2ze4k h7 e4hdultra protek4k
		hd60 hd61 multibox multiboxse
		hd60@4.4.35 hd61@4.4.35 multibox@4.4.35 multiboxse@4.4.35
		vusolo4k vuduo4k vuduo4kse vuultimo4k vuzero4k vuuno4k vuuno4kse
		vuduo
		apollo shiner kronos kronos_v2 nevis" ;;
ddt)
	ALL="hd51 h7 bre2ze4k e4hdultra
		vusolo4k vuuno4k vuultimo4k vuzero4k vuuno4kse vuduo4k vuduo4kse
		dm900 dm920
		vuduo vuduo2 vuuno vuultimo
		dm800se dm800sev2 dm8000 dm7020hd dm820 dm7080
		ufs910 ufs912 ufs913 ufs922 tf7700 fortis_hdbox octagon1008 atevio7500
		ipbox55 ipbox99 ipbox9900 cuberevo cuberevo_mini cuberevo_mini2
		cuberevo_250hd cuberevo_2000hd cuberevo_3000hd spark spark7162
		dm800 dcube" ;;
*) echo "SYSTEM is ni or ddt" >&2; exit 2 ;;
esac
BOXES=${BOXES:-$ALL}

mkdir -p "$O/log"
[ -s "$O/results.tsv" ] || printf "box\tresult\tsecs\tko\tvermagic\n" > "$O/results.tsv"
export TERM=dumb

# the last ni-buildsystem commit with an older kernel: 4.4.35 of hd60, hd61,
# multibox and multiboxse, before they moved to 4.4.176 (010cfd94)
ni_pin() {
	case $1 in
	4.4.35) echo e869f82ef619d7a45705900cfaa3c9190e2a8c18 ;;
	*) return 1 ;;
	esac
}

# NI: the box is given on the command line; a toolchain is shared by all boxes
# of the same arch and kernel version. Only the toolchain and the kernel are
# built, not the image, so the target folder is made by hand.
build_ni() {
	b=${1%@*}
	mk() { make BOXMODEL="$b" "$@"; }
	cross=$BSDIR/cross/$(mk -s --no-print-directory crosstool.show | cut -d' ' -f1)
	# a failed toolchain build leaves bin/ with only its config in it
	if ! ls "$cross"/bin/*-gcc > /dev/null 2>&1; then
		mk build-clean deps-clean crosstool-ng || return 1
	fi
	old=()
	if [ "$1" != "$b" ]; then
		kv=${1#*@}
		ref=$BSDIR-$kv
		if [ ! -d "$ref" ]; then
			pin=$(ni_pin "$kv") || { echo "no ni-buildsystem commit for $kv" >&2; return 1; }
			git worktree add -q --detach "$ref" "$pin" || return 1
		fi
		IFS='|' read -r v date site cfg patch < <(cd "$ref" &&
			make -s --no-print-directory BOXMODEL="$b" \
				--eval='ni-kernel: ; @echo "$(KERNEL_VERSION)|$(KERNEL_DATE)|$(KERNEL_SITE)|$(notdir $(KERNEL_CONFIG))|$(KERNEL_PATCH)"' \
				ni-kernel | tail -1)
		[ "$v" = "$kv" ] || { echo "$b has no kernel $kv in $ref" >&2; return 1; }
		# the binutils fixes go with the toolchain, so those of today
		now=$(mk -s --no-print-directory --eval='ni-patch: ; @echo $(KERNEL_PATCH)' ni-patch | tail -1)
		p=
		for x in $patch; do
			case $x in binutils/*) ;; *) p="$p $ref/package/kernel/patches/$x" ;; esac
		done
		for x in $now; do
			case $x in binutils/*) p="$p $BSDIR/package/kernel/patches/$x" ;; esac
		done
		old=(KERNEL_VERSION="$kv" KERNEL_DATE="$date" KERNEL_SITE="$site"
			KERNEL_CONFIG="$ref/package/kernel/files/$cfg" KERNEL_PATCH="${p# }"
			CROSS_DIR="$cross")
	fi
	# the kernels of some boxes are packed as uImage
	[ -x host/bin/mkimage ] || mk host-u-boot || return 1
	# every box has its own target and stamps, by kernel and name
	IFS='|' read -r target deps < <(mk -s --no-print-directory "${old[@]}" \
		--eval='ni-dirs: ; @echo "$(TARGET_DIR)|$(DEPS_DIR)"' ni-dirs | tail -1)
	[ -n "$target" ] && [ -n "$deps" ] || { echo "no folders for $b" >&2; return 1; }
	# the Coolstream kernels put their image there
	mkdir -p "$target/var/update"
	rm -f "$deps"/kernel* "$deps"/dmxcsa
	mk "${old[@]}" ${DMXCSA_VERSION:+DMXCSA_VERSION=$DMXCSA_VERSION} dmxcsa || return 1
	(cd "$BSDIR" && ls -t "${target#"$BSDIR"/}"/lib/modules/*/extra/dmxcsa.ko | head -1)
}

# ddt: the box goes into config; a toolchain is shared by all boxes of the same
# arch, gcc and kernel version, the SH4 boxes share one of STLinux
build_ddt() {
	b=$1
	arch=$(sed -n 's/^ARCHIVE=//p' config)
	./make.sh "$b" < /dev/null > /dev/null || return 1
	[ -z "$arch" ] || grep -q '^ARCHIVE=' config || echo "ARCHIVE=$arch" >> config
	gcc=$(make -s --no-print-directory \
		--eval='dmxcsa-gcc: ; @echo $(if $(filter sh4,$(BOXARCH)),$(CROSS_DIR),$(CROSS_BASE))/bin/$(TARGET)-gcc' \
		dmxcsa-gcc)
	# the toolchain is built against this box's kernel source as well
	rm -f .deps/kernel.do_prepare .deps/kernel.do_compile .deps/dmxcsa
	if [ ! -x "$gcc" ]; then
		# its stamp is one for all toolchains
		rm -f .deps/crosstool
		make crosstool || return 1
	fi
	# the 3.4 kernels of dm820 and dm7080 are built with two goals at once, both
	# update the configuration and may trip over each other; once more then
	make dmxcsa || make dmxcsa || return 1
	ls -t tufsbox/cdkroot/lib/modules/*/extra/dmxcsa.ko | head -1
}

for b in $BOXES; do
	grep -qP "^$b\tOK\t" "$O/results.tsv" && continue
	echo "$b start $(date +%H:%M:%S)" >> "$O/progress.log"
	t0=$(date +%s)
	# the last line of a build that worked names the module
	k=
	( cd "$BSDIR" && build_$SYSTEM "$b" ) > "$O/log/$b.log" 2>&1 < /dev/null &&
		k=$(tail -1 "$O/log/$b.log")
	secs=$(( $(date +%s) - t0 ))
	if [ -n "$k" ] && [ -f "$BSDIR/$k" ]; then
		vm=$(strings "$BSDIR/$k" | grep -m1 '^vermagic=' | cut -d= -f2-)
		kv=${vm%% *}
		out=$O/dmxcsa-${SYSTEM}_${b%@*}-$kv.ko
		cp "$BSDIR/$k" "$out"
		printf "%s\tOK\t%s\t%s\t%s\n" "$b" "$secs" "$out" "$vm" >> "$O/results.tsv"
	else
		err=$(grep -E 'Error [0-9]|error:|\[ERROR\]' "$O/log/$b.log" | grep -v '(ignored)' | head -1 | cut -c1-200 | tr '\t' ' ')
		printf "%s\tFAIL\t%s\t\t%s\n" "$b" "$secs" "$err" >> "$O/results.tsv"
	fi
done
echo "DONE $(date +%H:%M:%S)" >> "$O/progress.log"
