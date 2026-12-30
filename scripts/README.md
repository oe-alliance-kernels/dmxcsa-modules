# Building and releasing the modules

The modules are built with bitbake inside the oe-alliance build environment, so
every module is compiled against the kernel and with the toolchain of its box.
A release then collects the modules from the deploy folders, has the build
host wrap them into installers and publishes both in the modules repo.

```
build env (bitbake dmxcsa-ko)  ->  tmp/deploy/images/<machine>/dmxcsa-<box>-<kernel version>.ko
release-assets.sh (build host) ->  ipk per box, deb for the Dream boxes
release-modules.sh             ->  release <version> in the modules repo
```

## Recipes

`recipes/` holds the recipes as they are used in the build environment, under
`meta-local/recipes-local/dmxcsa/`:

| file | builds |
|---|---|
| `dmxcsa.inc` | shared part: source, version, module build |
| `dmxcsa-ko_git.bb` | only the stripped module, deployed as `dmxcsa-<box>-<kernel version>.ko`, no packages |

The recipes take the current `master` (`AUTOREV`). The package version comes
from the newest git tag through the `gittag` class: tag `2.0-preview2` gives
`2.0-preview2`, later commits `2.0-preview2-git<count>+<hash>`. The tag is
`DMXCSA_VERSION` from `src/dmxcsa.h` as it stands, set by hand on the commit
that changes the version (`src: <version>`) and pushed before the release.

Nothing box specific is passed in by the recipes. The module's Makefile reads
it from the kernel configuration:

- bitslice backend: on ARMv7 both NEON and the 32-bit word, picked at load by
  the running kernel; elsewhere NEON with `CONFIG_KERNEL_MODE_NEON`, the 32-bit
  word otherwise
- `rebind`/`relink` defaults by driver family (Amlogic, Dreambox, HiSilicon,
  other Broadcom); a single box is set apart with `rebind-<box>` /
  `relink-<box>` / `pace-<box>` / `shadow-<box>` / `tap-rec-<box>` /
  `tap-kb-<box>` in
  `src/Makefile`, by the box name the recipe passes as `DMXCSA_BOX` or by the
  machine it passes as `DMXCSA_MACHINE` (one machine, one module for all the
  boxes made from it)

## One box

```sh
cd <buildenv>
MACHINE=<box> DISTRO=openatv DISTRO_TYPE=release make init
cd builds/openatv/release/<machine>
source ./env.source
bitbake dmxcsa-ko
```

`<box>` is the box name from `make list`, `<machine>` the build folder `make
init` reports for it. Boxes that share a machine share the folder; their
modules lie side by side in its deploy folder.

## dreamone and dreamtwo with the 4.9.113 kernel

Older images of these two boxes run kernel 4.9.113 (it reports itself as
`4.y`). The build environment only has 4.9.269, so the older kernel is built
from the `4.9.113` branch of the same kernel repository, with a copy of the
4.9.269 recipe under a name of its own. The files are in `recipes/kernel-4.9.113/`:

| file | goes to |
|---|---|
| `linux-meson64-4.9.113.bb` | `meta-oe-alliance/meta-brands/meta-dream/recipes-linux/`, next to the 4.9.269 recipe - the same recipe with branch and version changed, without `PROVIDES` |
| `linux-meson64-4.9.113/defconfig` | the same folder - the kernel configuration of the 4.9.113 images |
| `kernel-4.9.113.conf` | `meta-local/recipes-local/dmxcsa/` |

The kernel recipe has to sit in the Dream layer, not in `meta-local`:
`meta-local` is parsed for every machine, and the recipe needs an include that
only exists with the Dream layer.

It must not be named `linux-meson64_<version>.bb`. The machine prefers the
kernel version `4.9.%`, and of two `linux-meson64` recipes matching that,
bitbake takes the first one it parsed, not the newest - the 4.9.113 kernel
would then become the default of these boxes.

```sh
cd <buildenv>
MACHINE=dreamone DISTRO=openatv DISTRO_TYPE=release make init
cd builds/openatv/release/dms922x
source ./env.source
bitbake -R <buildenv>/meta-local/recipes-local/dmxcsa/kernel-4.9.113.conf dmxcsa-ko
```

and the same with `MACHINE=dreamtwo`. The conf selects the 4.9.113 kernel for
this one call and sets `DMXCSA_KVER`, because the branch's sources no longer
carry the `113`. It also gives the 4.9.113 kernel a source and build tree of
its own under `tmp/work-shared/<machine>/`: the kernel trees there are shared
by all recipes of a machine, and a module would otherwise be built against
whichever kernel was unpacked last. The result is `dmxcsa-<box>-4.9.113.ko`,
next to the 4.9.269 module. Without `-R` the same command builds against
4.9.269 again.

`build-all.sh` does this step itself, after all boxes are through; its
`EXTRA_KERNELS` list names the boxes and the kernel. In `results.tsv` these
builds appear as `<box>@4.9.113`.

## HiSilicon boxes with the 4.4.35 kernel

The mv200 boxes of abcom, airdigital, gfutures and maxytec moved from 4.4.35
to 4.4.176 (oe-alliance-core `fc9eaa0317`). Images with both kernels are in
use, and the build environment only has recipes for 4.4.176 since. The old
recipes are kept in `recipes/kernel-4.4.35/` under names of their own,
`linux-<brand>-4.4.35.bb`, with `PV` set in the file as the name no longer
carries it:

| file | goes to |
|---|---|
| `linux-<brand>-4.4.35.bb` | `meta-oe-alliance/meta-brands/meta-<brand>/recipes-linux/` |
| `linux-<brand>-4.4.35/` | the same folder - defconfigs, patches and the files the recipe fetches |
| `kernel-4.4.35.conf` | `meta-local/recipes-local/dmxcsa/` |

The conf appends `-4.4.35` to the kernel provider of the machine, which is
`linux-<brand>` for all four brands, and gives the kernel trees of their own
as for 4.9.113. Build the 4.4.176 module of a box first, then the 4.4.35 one:

```sh
bitbake dmxcsa-ko
bitbake -R <buildenv>/meta-local/recipes-local/dmxcsa/kernel-4.4.35.conf dmxcsa-ko
```

`build-all.sh` builds all boxes first and the `EXTRA_KERNELS` after, which
keeps that order.

## All boxes

```sh
BUILDENV=<buildenv> setsid nohup scripts/build-all.sh > build-all.out 2>&1 < /dev/null &
```

Builds every box of `make list` and then the second kernels, which takes
hours. The boxes named in `FIRST="box box@kernel …"` go first, one after the
other; then the list runs in two halves side by side, cut where the build dir
changes so the two never share one; then the second kernels, and at the end
once more whatever failed. In `~/dmxcsa-ko-all/` (or `$OUT`):

- `progress.log` - the box being built
- `results.tsv` - per box: result, seconds, module path, vermagic, built-in
  `rebind`/`relink`, whether NEON is used (`dual` on 32-bit arm)
- `log/<box>.log` - the bitbake output

Starting it again continues with the boxes that are not `OK` yet. It stops when
less than `MIN_FREE_GB` (150) is free; a machine takes roughly 2 GB.

Do not push to `master` while it runs: the boxes built afterwards would take
the new commit.

`kparam.py <module> rebind relink` prints the defaults built into a module.

## Release

On a machine with `gh` logged in and ssh access to the build host:

```sh
git tag -a <version> -m "dmxcsa <version>" <commit of src: <version>>
git push origin refs/tags/<version>
export BUILD_SSH='ssh user@buildhost' BUILDENV=<buildenv>
scripts/release-modules.sh --dry-run    # list the modules found, nothing else
scripts/release-modules.sh              # create the release as a draft
gh release edit <version> -R oe-alliance-kernels/dmxcsa-modules --draft=false
```

The script takes every `dmxcsa-*.ko` in the deploy folders, checks that each
carries the version of `src/dmxcsa.h` and uses that version's section of
`CHANGELOG.md` as release notes. `--publish` publishes right away. `--replace`
brings an existing release of the version up to the modules found: new and
changed modules go up, those no longer built are deleted, the notes are
renewed; the release itself stays.
`--boxes=<file>` takes only the modules of the boxes listed in the file, one
name per line: the build environment knows more boxes than the images are
built for.

`NEUTRINO_OUT='<out-ni> <out-ddt>'` adds the modules `build-neutrino.sh` left in
those folders on the build host, `dmxcsa-ni_<box>-…` and `dmxcsa-ddt_<box>-…`.
The neutrino-images boxes with opkg get installers;
the Coolstream and ddt boxes get the module alone, set up by hand as the README
of the modules repo describes.

`--add` fills up a release that is out already - a new box, a box with a new
kernel. It uploads only the modules the release lacks; one it has is left as it
is. `--overwrite` replaces those as well, where they differ - a box that
installed the package of this version does not get the new module, as the
version stays the same. The installer of a box a module came for goes up
again, since it carries all modules of its box; each one the release keeps of
that box has to be built here too, or the script stops. With `--boxes=<file>`
it stays with the boxes in question.

The installers are packed on the build host by `release-assets.sh`, next to
the modules, and go up together with them: nothing is fetched back from a
release. It works from the module files alone: box name from the file name
(box names have no `-`), kernel path from the vermagic, a deb in addition for
`dm*`, `dreamone` and `dreamtwo`. A new release is filled as a draft and
published once everything is in it; then the script starts the plugin
workflow, which attaches the monitor plugin.

A file replaced in a release starts its download count from zero. So the
script uploads no file the release has with the same content: it compares a
module's sha256 with the digest GitHub keeps for each file. The installers are
reproducible (every time stamp is the commit time of the tag), and one goes up
only where it is new, or a module of its box is new or changed. With
`--replace` over all boxes, modules and installers no longer built are
deleted.

## Neutrino: boxes with an older kernel

`build-neutrino.sh` builds the neutrino-images boxes that NI moved to another
kernel once more against the old one, as `box@<kernel>` in its list: hd60,
hd61, multibox and multiboxse with 4.4.35, which NI built them with until it
moved them to 4.4.176. Version, sources, patches and configuration of the old
kernel come from the last ni-buildsystem commit that had it, checked out as a
worktree `<BSDIR>-<kernel>` next to the build system; toolchain, compiler
flags and the binutils patches stay those of today. The module goes out as
`dmxcsa-ni_<box>-<kernel>.ko`, the installer of the box carries both.

`DMXCSA_VERSION=<tag>` makes the NI recipe build that tag instead of master,
for modules added to a release later.

## When a build stops with `scripts/mod/modpost: No such file or directory`

A build of that machine was interrupted earlier. Clean the kernel scripts and
build again:

```sh
bitbake -c clean make-mod-scripts
```
