# dmxcsa-modules

[![License: GPL v2](https://img.shields.io/badge/License-GPL%20v2-blue.svg)](https://www.gnu.org/licenses/old-licenses/gpl-2.0.html)
[![Build Status](https://github.com/oe-alliance-kernels/dmxcsa-modules/actions/workflows/plugin.yml/badge.svg)](https://github.com/oe-alliance-kernels/dmxcsa-modules/actions/workflows/plugin.yml)
[![Latest Version](https://img.shields.io/github/v/release/oe-alliance-kernels/dmxcsa-modules?label=Latest%20Version&color=darkviolet)](https://github.com/oe-alliance-kernels/dmxcsa-modules/releases/latest)
[![Latest Release](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2Foe-alliance-kernels%2Fdmxcsa-modules%2Fbadges%2Frelease-date.json)](https://github.com/oe-alliance-kernels/dmxcsa-modules/releases/latest)
[![Downloads](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2Foe-alliance-kernels%2Fdmxcsa-modules%2Fbadges%2Fdownloads.json)](https://github.com/oe-alliance-kernels/dmxcsa-modules/releases)

`dmxcsa` descrambles **CSA-ALT** inside the kernel, so the userspace player does
not have to. One scrambled service is handled in software by the module; free
and plain-CSA services stay on the hardware path, untouched.

This repository contains the **kernel modules** and the ready-to-use
**opkg (`.ipk`) and Debian (`.deb`) installers**, one per receiver, published as
GitHub **Releases**.

## How it works

![How dmxcsa works](docs/how-it-works.svg)

The module taps the service's demux node the way a recording would, descrambles
the stream in software, and plays the result to the decoder through a second
"shadow" demux node. Keys, pids and the algorithm come from the CA ioctls a
local CA client writes.

## Install

Download the package for your receiver from the latest
[Release](../../releases/latest) and install it. The
[search page](https://oe-alliance-kernels.github.io/dmxcsa-modules/) finds the
files of a receiver by its box name.

**opkg receivers** (most enigma2 images):

```sh
opkg install dmxcsa_<version>_<box>.ipk
```

The box name is the one `opkg print-architecture` lists. VTI names the Vu+ Duo
`bm750`, so there it is `dmxcsa_<version>_bm750.ipk`.

**Debian-based receivers** (certain Dreamboxes):

```sh
dpkg -i dmxcsa_<version>_<box>.deb
```

The installer puts the module for the running kernel into
`/lib/modules/<kernel>/extra/`, runs `depmod`, and sets up boot autoload so the
module loads after the DVB driver.
**Reboot** afterwards.

Where the feed of the image carries dmxcsa, the installer takes over from its
packages, and a newer dmxcsa from the feed takes over again on the next upgrade.

## Checking status

The module exports a live status page and a few sysfs files.

```sh
cat /proc/dmxcsa
```

shows, in sections with a label and its value on each line: the state, the
last message and the settings in force; the counters since the module was
loaded; the same counters for the service now playing, since it came up,
with its playback delay, delay line, tap and pace; the decoder filters; the
readers (recordings, timeshift, streams); and the slots with their keys, key
table (`wait` until the first PES start has shown it), pids and packets.
`bad` PES starts should stay 0.

```sh
cat /sys/module/dmxcsa/active
```

lists the demux node numbers currently being descrambled (empty when idle). The
module raises a sysfs/uevent notification whenever this changes, so a client can
subscribe instead of polling.

```sh
cat /sys/module/dmxcsa/shadows
```

lists, for each demux node whose decoder runs on a shadow, `<node>:<shadow>`,
e.g. `0:10` (empty when idle). On the shadow the stream is already clear, so
readers such as a bitrate display, an audio channel probe or HDR detection read
it there, with the pids of the service as on the live demux; the module moves
their filters to the pids it uses on the shadow and gives TS packets back under
the pid asked for. Like `active`, it notifies when it changes.

```sh
cat /sys/module/dmxcsa/latecw
cat /sys/module/dmxcsa/badcw
```

keep the last 16 control words that came too late for the playback delay
(`latecw`) and that came but did not open their period (`badcw`), a line each,
oldest first. A line starts with the local time and the control word as the
log of the CA client shows them, so the two can be laid side by side:

```
2026-12-01 22:08:18  cw=0123456789ABCDEF late=654ms delay=100>884ms result=raised buffer=248/511KB video=04ff audio=0503
2026-12-01 22:31:52  cw=FEDCBA9876543210 video=04ff audio=0503
```

`latecw` adds how late the word came, the delay before and after, whether it
was raised (`raised`; `limit` more than the delay can take; `max` at its
ceiling) and the fill of the delay line. Both notify when
a line is added.

```sh
cat /sys/module/dmxcsa/drops
```

keeps the last 16 times the stream to the decoder lost data or ran late, one
line per kind and second, in the same form:

```
2026-12-02 09:14:03  kind=pace-full count=37 kb=412 lead=1000ms video=02ff audio=0302
2026-12-02 09:14:20  kind=line-full count=12 kb=96 buffer=894/894KB video=02ff audio=0302
```

| `kind=` | where |
|---|---|
| `tap-overflow` | the driver's tap buffer ran over |
| `tap-gap` | packets were missing from the driver already |
| `line-full` | the delay line was full |
| `line-skip` | the head of the delay line was too old and was skipped |
| `pace-full` | the pace buffer was full |
| `pace-late` | a block came later than its pace; nothing lost, but a stall |
| `write-fail` | the decoder took nothing |
| `further` | the dvr of a further decoder (picture in picture) was full |
| `decoder-unfed` | nothing went to the decoder for 500 ms up to 3 s (`longest=`); longer counts as a dark period |

When picture or sound break up, this file shows whether data went missing on
the way to the decoder and where.

## Playback delay

A control word that comes after its crypto period has started leaves the start
of that period undecryptable: picture and sound break up for a moment. So
dmxcsa holds the stream back briefly before it goes on, long enough for even a
late word to be there when the packets leave. Recordings, timeshift and
streams are held back by the same amount, so picture and sound stay together.

The delay is automatic by default:

- It starts at 100 ms when a service comes up, or at the value set (see
  below).
- When a word comes later than the delay covers, the delay is raised at the
  next period boundary, in one step, by that shortfall plus a margin of a
  fifth of it, at least 100 ms, up to 6000 ms. The picture may stop for that
  moment.
- From then on the raised delay covers every later word that comes as late
  as that, without any break: such words no longer count as late and do not
  show up in `latecw`. Only a word that is later still raises the delay
  again. The delay is never lowered while the service plays.
- It is not raised for a word that even 6000 ms would not cover, nor for the
  first word after a period that no word opened: that ends an outage of the
  source and says nothing about the delay needed.
- What was learned stays while the service plays, also when its stream is set
  up anew after a dark period. Changing to another service starts at 100 ms,
  or at the value set, again.

Nothing is lost to a late word, whatever the delay is set to: where the word
of a period is missing, the stream stops at its first packet and goes on from
there once the word is in, up to 6000 ms after that packet came. A recording,
a timeshift or a stream is complete then, the picture on the screen stands
once, for as long as the delay grows, and goes on where it stopped. When no
word comes in that time, the screen skips what was held back and keeps the
delay it had. Only `0` switches the waiting off too.

Every raise is listed in `latecw` (see above), the delay in force is the
`delay` line of `/proc/dmxcsa`.

The `delay` parameter sets it:

```sh
# start at 800 ms (up to 6000), raised from there like automatic
echo 800 > /sys/module/dmxcsa/parameters/delay

# no delay: a late word costs the start of its period, nothing is raised
echo 0 > /sys/module/dmxcsa/parameters/delay

# automatic again (default)
echo -1 > /sys/module/dmxcsa/parameters/delay
```

A new value applies from the next channel change on and holds until the next
reboot.

## Parameters

Parameters are read from `/sys/module/dmxcsa/parameters/<name>`. The writable
ones are changed at runtime, e.g. `echo 1 > /sys/module/dmxcsa/parameters/debug`;
they hold until the next reboot. Options in `/etc/modprobe.d/` are not
supported: the installers and the boot script remove
`/etc/modprobe.d/dmxcsa.conf`. The right values come with the module.

| Parameter | Default | Writable | Meaning |
|---|---|---|---|
| `adapter` | `0` | load only | DVB adapter the module works on |
| `enabled` | `1` | yes | `0` = stay out entirely |
| `delay` | `-1` | yes | playback delay in ms: `-1` automatic, `0` off, up to `6000` where it starts, raised from there like automatic; see [Playback delay](#playback-delay) |
| `debug` | `0` | yes | `1` log table probes, bad PES starts, delay details, late pace blocks and decoder pauses from 100 ms (from 500 ms they are always logged); `2` also every PES filter, every command to the audio and video decoder and every demux start, stop and source; `3` also every CA call |
| `shadow` | `-1`; `last` on osmini, osminiplus | yes | demux node the decoder runs on while descrambling, from the next channel change on: `-1` picks an unused one near the middle, `last` takes the last node, a number that node. Read, it gives the node asked for or the one picked; the node in use per service is in `shadows` |
| `prebuffer` | `0` | yes | ms the decoder's stream starts with in hand, `0`–`2000`: the first packets of a channel are held that much longer and then go at once, and the decoder keeps that much buffered for good. For receivers and amplifiers that drop sound with AC3/DTS passthrough when the stream comes just in time; the channel change takes that much longer. From the next channel change on |
| `pace` | `1`; `0` on et5x00, et6x00, et9x00, dm500hd, dm500hdv2, dm7020hd, dm7020hdv2, dm800se, dm800sev2 | yes | `1` = behind a tap that hands over in blocks, the stream goes to the decoder paced by its PCR; `0` = never, what is due goes on at once; from the next channel change on |
| `recpump` | `1` | yes | `1` = on the Broadcom Nexus receivers (Vu+, Gigablue, AXAS E4HD and the other gfutures ones) the stream is read evenly from a recorder of the module's own; `0` = the driver hands it over in blocks, as on the other receivers, for testing; from the next channel change on |
| `feed_steady` | `-1` | yes | `1` = the decoder gets the stream in many small pieces instead of a few large ones, against short sound dropouts with AC3 passed through, and while it waits for a late control word the picture and the sound are paused for as long as the delay is raised by; `0` = in large pieces; `-1` = `1` on the AX51, Mutant51, E4HD Ultra and the other Broadcom ARM receivers with a gfutures driver, else `0`. Not used while the pace runs. From the next channel change on |
| `tap_kb` | `2048` | yes | the tap's buffer in KB, `64`–`8192`; from the next channel change on |
| `tap_recording` | `0`; `1` on u57 boxes (protek4kx2 and others) | yes | `1` = the tap is set up the way a recording sets its own up, for drivers that feed only such a tap; a running tap is set up anew at once |
| `relink` | `0`; `1` on Dreamboxes other than DreamOne and DreamTwo | yes | `1` = CSA-ALT pids are re-linked to their slot and taken back after every filter start, so a channel the driver left on old keys is let through |
| `rebind` | `-1` | yes | bitmask for decoders whose filters moved: `1` stop/play, `2` + select source, `4` + stream type, `16` no PCR on the shadow, `32` the full start sequence, `64` the path is not set up anew after a dark period, `128` with `16` a further decoder (picture in picture, mosaic window) still gets its PCR on its shadow; from the next channel change on. `-1` takes the receiver's value at load: `23` Broadcom, `55` HiSilicon, `17` the other Dreamboxes, `64` Amlogic, `0` others, plus `32` where the driver has fast channel change (e.g. `55` on the Vu+ Uno 4K). Read, it gives the value in force |
| `test_cw` | — | yes | testing aid for the next control word (see below) |

Defaults with receivers named after them are built into the module for those
receivers; the installed module already carries the right ones, so you
normally leave them alone. `shadow`, `pace` and `recpump` can be changed
while running to try another value: set it, change the channel and back, and
see whether picture and sound come.

`prebuffer` is the exception: it depends on the receiver or amplifier behind
the box, so the module has no value for it. Where the image has no setting
for it, set it on the `modprobe` line of `/etc/init.d/dmxcsa`:

```sh
modprobe dmxcsa prebuffer=1500
```

An update of dmxcsa writes the init script anew; the value has to be set
again after it.

### Testing with `test_cw`

`test_cw` tampers with the **next** control word once, to check how the chain
copes:

```sh
# make the next control word wrong
echo bad > /sys/module/dmxcsa/parameters/test_cw

# hold the next control word back by 850 ms (100–6000 allowed)
echo 850 > /sys/module/dmxcsa/parameters/test_cw
```

Watch the effect in `/proc/dmxcsa`.

### Neutrino receivers

The modules for Neutrino are built against the kernels of its two build
systems and carry it in front of the box name: `ni_<box>` for
[neutrino-images](https://github.com/neutrino-images/ni-buildsystem),
`ddt_<box>` for [buildsystem-ddt](https://github.com/Duckbox-Developers/buildsystem-ddt).

**neutrino-images with opkg** (hd5x, hd6x and Vu+ boxes):

```sh
opkg install dmxcsa_<version>_ni_<box>.ipk
```

It sets the module up the way the dmxcsa package of neutrino-images does:
`/lib/modules/<kernel>/extra/dmxcsa.ko`, loaded by `/etc/init.d/dmxcsa` at
`S66` once the DVB demux is there. **Reboot** afterwards.

The other Neutrino receivers have no installer. Copy the module of the box to
`/tmp` (FTP or scp) and set it up by hand:

**neutrino-images, Coolstream** (apollo, shiner, kronos, kronos_v2, nevis):

```sh
k=/lib/modules/$(uname -r)/extra
mkdir -p $k
cp /tmp/dmxcsa-ni_<box>-<kernel>.ko $k/dmxcsa.ko
cat > /etc/init.d/dmxcsa <<'EOF'
#!/bin/sh
[ "$1" = start ] || exit 0
i=0
while [ ! -e /dev/dvb/adapter0/demux0 ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
insmod /lib/modules/$(uname -r)/extra/dmxcsa.ko $(grep -E '^[a-z_]+=[0-9-]+$' /var/tuxbox/config/dmxcsa.conf 2>/dev/null)
EOF
chmod 755 /etc/init.d/dmxcsa
ln -sf ../init.d/dmxcsa /etc/rcS.d/S66dmxcsa
```

**buildsystem-ddt, SH4** (all but ipbox55, ipbox99, ipbox9900 and tf7700):
`/var/etc/modules.extra` is loaded right after the DVB driver.

```sh
mkdir -p /var/etc/dmxcsa
cp /tmp/dmxcsa-ddt_<box>-<kernel>.ko /var/etc/dmxcsa/dmxcsa.ko
grep -qx /var/etc/dmxcsa/dmxcsa.ko /var/etc/modules.extra 2>/dev/null ||
	echo /var/etc/dmxcsa/dmxcsa.ko >> /var/etc/modules.extra
```

**buildsystem-ddt, all others** (ARM and MIPS, ipbox55/99/9900, tf7700): their
`modules.extra` comes before the DVB driver or not at all, so a line in
`/etc/init.d/rcS` loads the module just before Neutrino starts. A new image
brings its own `rcS`, run the last two commands again then; they also replace
the line of an earlier version of this guide, which left out the settings of
the [monitor](#dmxcsa-monitor-for-neutrino).

```sh
mkdir -p /var/etc/dmxcsa
cp /tmp/dmxcsa-ddt_<box>-<kernel>.ko /var/etc/dmxcsa/dmxcsa.ko
sed -i '/dmxcsa\.ko/d' /etc/init.d/rcS
sed -i '/^[[:space:]]*until false/i i=0; while [ ! -e /dev/dvb/adapter0/demux0 ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done; insmod /var/etc/dmxcsa/dmxcsa.ko $(grep -E "^[a-z_]+=[0-9-]+$" /var/tuxbox/config/dmxcsa.conf 2>/dev/null)' /etc/init.d/rcS
```

On the box the module is always called `dmxcsa.ko`. **Reboot** afterwards.

#### dmxcsa Monitor for Neutrino

The [dmxcsa Monitor](plugin/) as a Lua plugin, for every Neutrino receiver.
On neutrino-images with opkg:

```sh
opkg install neutrino-plugin-dmxcsamonitor_<plugin version>-r0_all.ipk
```

On all others unpack `neutrino-plugin-dmxcsamonitor_<plugin version>.zip`
into `/var/tuxbox/plugins`: on the PC and copy its content there by FTP, or on
the box from `/tmp`:

```sh
unzip -o /tmp/neutrino-plugin-dmxcsamonitor_<plugin version>.zip -d /var/tuxbox/plugins
```

Then reload the plugins in Neutrino's service menu, or restart Neutrino; the
monitor shows up in the plugin list. Its settings take effect with the next
channel switch and stay for the next load of the module: in the line of
dmxcsa in `/var/etc/modules.extra` where the module is loaded from there,
otherwise in `/var/tuxbox/config/dmxcsa.conf`, which the loaders above pass to
`insmod`.

## What a Release contains

Each release (tagged by its version, e.g. `2.0-preview3`) provides, per receiver:

| File | What it is |
|---|---|
| `dmxcsa-<box>-<kernel version>.ko` | the raw kernel module |
| `dmxcsa_<version>_<box>.ipk` | opkg installer (module + autoload) |
| `dmxcsa_<version>_<box>.deb` | Debian installer (selected Dreamboxes) |
| `dmxcsa-ni_<box>-<kernel version>.ko` | the module for neutrino-images |
| `dmxcsa_<version>_ni_<box>.ipk` | opkg installer for neutrino-images (boxes with opkg) |
| `dmxcsa-ddt_<box>-<kernel version>.ko` | the module for buildsystem-ddt |

and the [dmxcsa Monitor](plugin/) plugin: for all enigma2 receivers as
`enigma2-plugin-extensions-dmxcsamonitor_<plugin version>-r0_all.ipk` and
`.deb`, for Neutrino as `neutrino-plugin-dmxcsamonitor_<plugin version>-r0_all.ipk`
(neutrino-images with opkg) and `.zip`. A new plugin version replaces them in
the latest release.

Each module is built against that receiver's exact kernel, so it matches the
running kernel's version magic (and, where the kernel uses it, its symbol
versions).

Some receivers come with two modules, and their installer picks the one for
the running kernel:

- dreamone and dreamtwo: one module per kernel version (4.9.269 and 4.9.113)

On 32-bit arm the module carries the descrambler for NEON and for the plain
32-bit word and uses NEON where the running kernel has kernel mode NEON, so
kernels of one version with and without it take the same module.

## Requirements

- a local CA client that writes the descrambler keys with
  **`extended_cw_api = 1`** (so the algorithm is signalled to the kernel)
- where the userspace player has a software descrambler of its own, disable it,
  otherwise the two work against each other

## Source

The module's source is in [`src/`](src/), with how it works inside, how to
build it and its pitfalls in [`src/README.md`](src/README.md); the build
recipes are in [`recipes/`](recipes/), the build and release scripts in
[`scripts/`](scripts/). Each release is tagged on the commit that sets its
version.

libdvbcsa is a submodule, so clone with it:

```sh
git clone --recurse-submodules https://github.com/oe-alliance-kernels/dmxcsa-modules
```

The "Source code" archives of a release leave `src/libdvbcsa` empty.

## License

GPL-2.0-or-later, see [LICENSE](LICENSE).

The dmxcsa Monitor plugin in [`plugin/`](plugin/) is the exception: it is by
keggy6893, kept here with the author's permission and under the author's own
license, see [`plugin/LICENSE`](plugin/LICENSE).
