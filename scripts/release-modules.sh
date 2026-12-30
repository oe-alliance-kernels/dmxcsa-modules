#!/bin/bash
# Collect every dmxcsa-*.ko from the deploy folders of a build environment,
# have the build host pack the installers next to them (release-assets.sh) and
# publish modules and installers together as a release in the modules repo.
# NEUTRINO_OUT names the folders build-neutrino.sh filled on the same host,
# their modules come along. Nothing is fetched back from a release: whether a
# file there is the same is told by the digest GitHub keeps of it.
#
#   BUILD_SSH='ssh user@buildhost' BUILDENV=/path/to/buildenv \
#       [NEUTRINO_OUT='/path/to/out-ni /path/to/out-ddt'] \
#       scripts/release-modules.sh [--dry-run] [--publish] [--replace] [--add [--overwrite]] [--boxes=<file>]
#
# --dry-run       only lists the modules found, nothing is fetched or uploaded
# --publish       publish right away instead of creating a draft
# --replace       bring an existing release of this version up to these modules:
#                 new and changed ones go up, those no longer built go, the notes
#                 are renewed; the release itself stays
# --add           add the modules the existing release of this version lacks,
#                 with the installers of their boxes; a module it has stays as
#                 it is
# --overwrite     with --add: replace the modules it has as well, where they differ
#
# A replaced asset starts its download count from zero again, so a module that
# is the same as the one in the release is never uploaded again, and an
# installer only where a module of its box is new or changed.
# --boxes=<file>  only the modules of the boxes listed there, one name per line;
#                 <box>-<kernel version> takes just that one of its modules
#
# A test version, <version>-next<n>, becomes a prerelease: the latest release
# stays what it is.
set -euo pipefail

REPO=${MODULES_REPO:-oe-alliance-kernels/dmxcsa-modules}
: "${BUILD_SSH:?set BUILD_SSH, e.g. 'ssh user@buildhost'}"
: "${BUILDENV:?set BUILDENV to the build environment on the build host}"
glob='builds/*/*/*/tmp/deploy/images/*/dmxcsa-*.ko'
# the Neutrino modules: dmxcsa-ni_<box>-… and dmxcsa-ddt_<box>-…
nglob=
for d in ${NEUTRINO_OUT:-}; do
	nglob="$nglob $d/dmxcsa-*.ko"
done

dry=0
publish=0
replace=0
add=0
overwrite=0
boxes=
for a in "$@"; do
	case $a in
	--dry-run) dry=1 ;;
	--publish) publish=1 ;;
	--replace) replace=1 ;;
	--add) add=1 ;;
	--overwrite) overwrite=1 ;;
	--boxes=*) boxes=${a#--boxes=}; [ -r "$boxes" ] || { echo "cannot read $boxes" >&2; exit 2; } ;;
	*) echo "unknown option: $a" >&2; exit 2 ;;
	esac
done
[ $add = 0 ] || [ $replace = 0 ] || { echo "--add and --replace exclude each other" >&2; exit 2; }
[ $overwrite = 0 ] || [ $add = 1 ] || { echo "--overwrite goes with --add" >&2; exit 2; }

# the box of a module: dmxcsa-<box>-<kernel version>[-<variant>].ko
listed() {
	local b=${1#dmxcsa-}
	[ -z "$boxes" ] || tr -d '\r' < "$boxes" | grep -qxF -e "${b%%-*}" -e "${b%.ko}"
}

if [ $dry = 1 ]; then
	$BUILD_SSH "cd '$BUILDENV' && ls $glob $nglob" | sed 's|.*/||' | sort |
		while read -r k; do listed "$k" && echo "$k"; done |
		tee /dev/stderr | wc -l | sed 's/^/modules: /'
	exit 0
fi

top=$(cd "$(dirname "$0")/.." && pwd)
ver=$(sed -n 's/.*DMXCSA_VERSION[^"]*"\([^"]*\)".*/\1/p' "$top/src/dmxcsa.h" | head -1)
tag="$ver"
pre=()
case $ver in *-next*) pre=(--prerelease --latest=false) ;; esac
exists=0
gh release view "$tag" -R "$REPO" >/dev/null 2>&1 && exists=1
if [ $add = 1 ]; then
	[ $exists = 1 ] || { echo "no release $tag in $REPO to add to" >&2; exit 1; }
else
	[ $exists = 0 ] || [ $replace = 1 ] || { echo "release $tag exists in $REPO; pass --replace to replace it" >&2; exit 1; }
	notes=$(awk -v h="## $ver" 'index($0,h)==1{f=1;next} /^## /{f=0} f' "$top/CHANGELOG.md")
	[ -n "$notes" ] || { echo "no CHANGELOG section '## $ver'" >&2; exit 1; }
fi
# the tag sits on the "src: <version>" commit and has to be pushed first; its
# time is the time stamp inside the installers, so they come out the same
# however often they are built
epoch=$(git -C "$top" log -1 --format=%ct "refs/tags/$tag^{commit}" 2>/dev/null) ||
	{ echo "no tag $tag here: fetch it, or set and push it first" >&2; exit 1; }

# gh uploads from here, so the files pass through a folder that is removed again
work=$(mktemp -d)
stage=$(mktemp -d)
trap 'cd /; rm -rf "$work" "$stage"' EXIT
mkdir "$stage/scripts"
cp "$top/scripts/release-assets.sh" "$stage/scripts/"
cp -r "$top/packaging" "$stage/"
[ -z "$boxes" ] || cp "$boxes" "$stage/boxes"
echo "packing on the build host"
tar -c -C "$stage" . | $BUILD_SSH "set -e; d=\$(mktemp -d); trap 'rm -rf \"\$d\"' EXIT
	tar -x -C \"\$d\"; mkdir \"\$d/out\"; cd '$BUILDENV'
	for f in $glob $nglob; do [ ! -e \"\$f\" ] || cp \"\$f\" \"\$d/out/\"; done
	bash \"\$d/scripts/release-assets.sh\" '$ver' '$epoch' \"\$d/out\" ${boxes:+\"\$d/boxes\"} >&2
	tar -c -C \"\$d/out\" ." | tar -x -C "$work"
cd "$work"
ls dmxcsa-*.ko > /dev/null 2>&1 || { echo "no modules" >&2; exit 1; }
echo "$(ls *.ko | wc -l) modules, $(ls *.ipk *.deb 2>/dev/null | wc -l) installers"

# the box of a file: dmxcsa-<box>-<kernel>.ko or dmxcsa_<version>_<box>.ipk/.deb;
# bm750 is the Vu+ Duo under the name VTI gives it
boxof() {
	local b
	case $1 in
	*.ko) b=${1#dmxcsa-}; b=${b%%-*} ;;
	*) b=${1#dmxcsa_"$ver"_}; b=${b%.*} ;;
	esac
	[ "$b" != bm750 ] || b=vuduo
	echo "$b"
}
# name<TAB>sha256 of the assets of the release
have=
[ $exists = 0 ] || have=$(gh api "repos/$REPO/releases/tags/$tag" --jq '.assets[] | [.name, (.digest // "" | ltrimstr("sha256:"))] | @tsv')
digest() { awk -F'\t' -v n="$1" '$1 == n { print $2 }' <<< "$have"; }
inrel() { cut -f1 <<< "$have" | grep -qxF "$1"; }

# gh in batches: 900 file names go beyond what a Windows command line takes
upload() {
	[ $# -gt 0 ] || return 0
	printf '%s\n' "$@" | xargs -n 100 gh release upload "$tag" -R "$REPO" --clobber
}

if [ $exists = 0 ]; then
	# a draft first, filled, and published once everything is in it
	badge="![Downloads](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2F${REPO//\//%2F}%2Fbadges%2Fdownloads-$tag.json&style=flat-square)"
	gh release create "$tag" -R "$REPO" --verify-tag --draft --title "$tag" \
		--notes "$badge"$'\n\n'"$notes" ${pre[@]+"${pre[@]}"}
	echo "uploading $(ls | wc -l) files"
	upload $(ls)
	if [ $publish = 1 ]; then
		gh release edit "$tag" -R "$REPO" --draft=false ${pre[@]+--latest=false}
	else
		echo "draft created; publish it with: gh release edit $tag -R $REPO --draft=false"
	fi
else
	# the modules that go up: new ones, and changed ones unless --add keeps them
	mods=() gone=() touched=" "
	for k in *.ko; do
		d=$(digest "$k")
		if ! inrel "$k"; then
			echo "new:       $k"
		elif [ "$d" = "$(sha256sum < "$k" | cut -d' ' -f1)" ]; then
			echo "unchanged: $k"; continue
		elif [ $add = 1 ] && [ $overwrite = 0 ]; then
			echo "in the release already: $k"; continue
		else
			echo "changed:   $k"
		fi
		mods+=("$k")
		touched="$touched$(boxof "$k") "
	done
	# with --replace over all boxes, what is no longer built goes
	if [ $replace = 1 ] && [ -z "$boxes" ]; then
		while read -r n; do
			[ -n "$n" ] && [ ! -e "$n" ] || continue
			case $n in dmxcsa-*.ko|dmxcsa_*.ipk|dmxcsa_*.deb) gone+=("$n") ;; esac
		done <<< "$(cut -f1 <<< "$have")"
	fi
	# an installer holds all modules of its box: each one of them that stays
	# in the release has to be here
	for n in $(cut -f1 <<< "$have" | grep -E '^dmxcsa-.*\.ko$' || true); do
		[[ $touched == *" $(boxof "$n") "* ]] && [ ! -e "$n" ] || continue
		[[ " ${gone[*]-} " == *" $n "* ]] && continue
		echo "the release has $n, not built here: its box's installer would lack it" >&2
		exit 1
	done
	# the installers that go up: new ones, and those of a box a module came for
	inst=()
	for f in *.ipk *.deb; do
		[ -e "$f" ] || continue
		if ! inrel "$f"; then
			[ $add = 1 ] && [[ $touched != *" $(boxof "$f") "* ]] && continue
			inst+=("$f")
		elif [[ $touched == *" $(boxof "$f") "* ]] && [ "$(digest "$f")" != "$(sha256sum < "$f" | cut -d' ' -f1)" ]; then
			inst+=("$f")
		fi
	done
	echo "uploading ${#mods[@]} modules, ${#inst[@]} installers"
	upload ${mods[@]+"${mods[@]}"} ${inst[@]+"${inst[@]}"}
	for n in ${gone[@]+"${gone[@]}"}; do
		echo "gone:      $n"
		gh release delete-asset "$tag" "$n" -R "$REPO" --yes
	done
	if [ $replace = 1 ]; then
		# the badge line on top stays
		badge=$(gh release view "$tag" -R "$REPO" --json body -q .body | grep -m1 '^!\[Downloads\]' || true)
		gh release edit "$tag" -R "$REPO" --title "$tag" --notes "${badge:+$badge$'\n\n'}$notes"
		[ $publish = 0 ] || gh release edit "$tag" -R "$REPO" --draft=false
	fi
fi

# the monitor plugin goes with the modules: plugin.yml attaches its installers
# to the latest release, where that one lacks them
if [ "$(gh release view "$tag" -R "$REPO" --json isDraft -q .isDraft)" = false ]; then
	gh workflow run plugin.yml -R "$REPO" --ref master
fi
echo "done: https://github.com/$REPO/releases/tag/$tag"
