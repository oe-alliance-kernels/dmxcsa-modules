# dmxcsa

Descramble CSA-ALT inside the kernel, so the userspace player does not have to
— and, where userspace has no software descrambler of its own, without changing
userspace at all.

CSA-ALT cannot be offloaded to the hardware descrambler: the stream and the
block stage need *different* keys, while every hardware descrambler takes
exactly one control word per parity. That is settled at the silicon level on
the affected SoCs, not just at the interface. So the only way is software — and
that software usually lives in the userspace player, which not every image has.

```
tuner → demux E (the service's, untouched) ──► sections, ecm, recordings, hardware descrambler
                   │ tap, as a recording would
                   ▼
            [dmxcsa: csa-alt] → dvr S → demux S (shadow) ──► decoder: clock, picture, sound
                   ▲
     keys, pids and algorithm from the ca ioctls the CA client writes
```

This is the arrangement a userspace software descrambler uses, moved into the
kernel. Free and plain-csa services never touch the module.

## State

Runs across kernels 3.2 to 7.x and three CPU families (arm64, arm and mips).
One csa-alt service on the decoder, any number read alongside.
What each target reports, and why it needs what it needs, is derived from the
survey script `boxinfo/dmxcsa-boxinfo.sh` in the modules repo.

| | |
|---|---|
| Idle: free and hardware-descrambled services | indistinguishable from no module |
| Csa-alt service: picture, sound, clock | yes; a/v offset +15 ms (plain path: +6 ms) |
| Zapping to and from it | clean, every start and stop on its own hardware core |
| Loaded at boot, before the player | yes - an init script, or a systemd unit, waits for the demux and loads it |
| Recording and timeshift of a csa-alt service | yes - descrambled on the way out of the read |
| Late control words | yes - a playback delay, automatic by default, on every path: decoder, recording, timeshift, stream, and a sound the player plays itself |
| Recording one service while watching another | yes - same transponder or second tuner, the other one free, plain csa or csa-alt |
| Streaming a csa-alt service | yes - a reader like a recording |
| Picture in picture and four windows at once | yes - every further decoder gets a shadow of its own, also with csa-alt services from different tuners |

Every problem on the way was a deviation from what a userspace software
descrambler does. Look there first.

## Layout

```
src/            the module
  dvb/            the backend for Linux DVB demux and ca devices
    dvb.c           ca and demux hooks, slots, tap, shadow, decoder hand-over
                    and the playback paths
    nexus_tap.c     the Broadcom recpump as the tap, nexus_find.c finds it
                    where the driver hashes its names
    playpump.c      the et playback pump fed under both its locks
    stm_pti.c       the transport processor of the SH4 boxes
  cnxt/           the backend for the Coolstream HD2's cnxt driver
    cnxt.c          the same as dvb/dvb.c, on the driver's own calls
  status.c        /proc/dmxcsa and the files in /sys/module/dmxcsa, written
                  from what a backend fills in (status.h)
  params.c        the parameters every backend has
  engine.c        the descrambler of one slot on one path
  line.c          the playback delay line
  delay.c         the rules of the delay: where it starts, how a late word
                  raises it, how a path waits for a word that is late
  words.c         the control words: taking a new one in, the checksum
                  count, test_cw
  csa_kernel.c    stands in for libdvbcsa's dvbcsa_bs_algo.c (see below)
  csa_neon.c      runs the bitslice under kernel_neon_begin() on arm
  csa_dual.c      32-bit arm: NEON or the 32-bit word, picked at load
  csa_part.h      one word's half of that, for csa_neon_part.c and
                  csa_uint32_part.c
  kcompat.h       lets libdvbcsa build unchanged inside a kernel module
  libdvbcsa/      submodule, github.com/oe-mirrors/libdvbcsa (GPL-2)
recipes/        the bitbake recipes of the build environment
scripts/        build and release, see scripts/README.md
```

### Why `csa_kernel.c` exists

libdvbcsa keeps a `struct dvbcsa_bs_pkt_buf` — 12 KB — on the stack inside
`dvbcsa_bs_decrypt()`. In userspace that is free; a kernel stack is 16 KB
in total. The rest of that file is three one-liners and a debug dump, so the
whole file is left out of the build and replaced, with the buffer handed in
by the caller and reused. The two load/store helpers are `static` upstream
and are reproduced unchanged.

### Why `kcompat.h` exists

The kernel builds with `-Wundef` and `-Werror`, so every `HAVE_*` that
libdvbcsa tests must *exist*, not merely be absent. The shim answers for the
autoconf header, maps allocation onto `kmalloc` (claiming
`HAVE_POSIX_MEMALIGN`, because that branch carries no `#warning`), and
stubs out `printf`/`assert`, which only appear in paths we never call. It
is pulled in via `-include`, so every other libdvbcsa file stays
byte-identical to upstream and can be refreshed without carrying a patch.

## Hard-won details

- **`DVBCSA_ENDIAN_LITTLE` must be defined.** autoconf sets it; a hand-made
  `config.h` does not. Without it the bitslice transposition takes the
  big-endian branch. The key schedule still comes out right and an
  encrypt/decrypt round trip still matches - only a known-answer test
  against the real library shows it. Same for `HAVE_ATTRIBUTE_MAY_ALIAS`.
- **Never two demux nodes on one tuner.** The second one starves the first
  one's section filters: the CA client gets one ecm and no more.
- **Never change a node's source while anything is open on it.** The vendor
  driver maps a node to a hardware core by its source and loses track of
  filters started before the change ("video pcr stop ignored ... was started
  for dmx0", "failed to stop pid ... on lost source"). Userspace keeps section
  filters open even in standby. So the service's node is left alone and only
  the decoder's filters move, each stopped where it was started.
- **Clock, picture, sound - in that order.** The driver looks for the clock
  on the node the picture filter is started on. Without it there the sync
  falls back to the system clock and the sound runs free.
- **Never drop data to be polite.** The feed to the decoder must wait for
  it without holding the lock; giving way by abandoning the rest of a buffer
  froze the picture as soon as a recording read alongside.
- **Keep the lock across a dvr write that returns at once.** Let go there, a
  recording descrambled alongside on another core and the sound decoder
  stalled for 150 ms, again and again. Only the Amlogic driver, which waits
  inside the write, gets it let go.
- **The descrambler index is counted per ca node.** Two services on two
  tuners both arrive as index 0. A slot is a node and an index.
- **Do not replace the hardware descrambler.** A whole-stream tap bypasses
  it, so routing every service through the module would mean descrambling
  plain csa in software too. Tried, rejected.
- **Keep a csa-alt slot away from the hardware descrambler.** Given the pids
  and control words it runs plain csa over those packets before we see
  them. The pids arrive before the mode does, so they are taken back.
- **Pair demux and dvr the way a pvr playback does:** source `DMX_SOURCE_DVR0`
  on node N, data into `dvrN`. Source `DVR0+n` with another dvr gives neither
  picture nor sections.
- **All demux nodes share one `file_operations`** inside the demux driver (ca
  and net nodes each have their own on the heap). Hook once and tell the
  nodes apart by minor; hooking per device cost four oopses.
- **`CA_SET_DESCR_MODE` is answered with EINVAL** by the vendor driver,
  which does not know it. The module acknowledges it for csa and csa-alt.
- **Discard all-zero control word halves.** The CA client sends both parities,
  but the half it did not renew is zeroed, so it is dropped.
- **Flush a batch when it is full.** One read holds more packets than one
  batch; what does not fit must not be left scrambled.
- **A batch is as wide as the bitslice word.** The NEON word takes 128
  packets and costs about the same for a few as for all of them; capped at 64,
  every batch ran half empty.
- **What has come due is gathered before it is descrambled.** A tap that hands
  over a few packets per read filled a batch to a fraction each time, and every
  piece went through the dvr on its own. It waits until there is enough for
  full batches, or until it has waited 100 ms past the delay: 64 KB on
  HiSilicon and Amlogic, elsewhere enigma2's SoftCSA sizes, 32 KB and 4 KB
  while the sound is MPEG, whose Broadcom decoders run dry on large writes.
  Not while the pace runs: the tap's blocks come due whole, and the rest of
  one kept back came out as a late block of its own.
- **Where the sound decoder has next to nothing in hand, the batch is opened
  ahead of its time.** The gfutures drivers for Broadcom ARM chips (hd51, e4hd
  and their kin) decode AC3 passed through with two frames or less in hand and
  skip one each time they are used up, which writes of 32 KB did. Writes of
  4 KB kept it fed, at twice the cpu for batches three quarters empty. So the
  stream is opened in full batches while it waits out the delay, as long as the
  word in force opens it, and goes out in pieces of 16 packets as they come due.
  With the delay off, 4 KB go out. The `feed_steady` switch turns it off there
  and on elsewhere.
- **On big and little cores the workers keep to the big ones.** Left to
  itself, the scheduler put them on the little cores, where a batch took twice
  as long. The little cores are known by their part numbers.
- **The CA client needs no patch and is not the problem.** When it stops
  delivering, the module is doing something to its demux.
- **Fast channel change bypasses the demux for the picture.** Where a driver
  keeps the next services' pictures ready on devices of its own, the picture
  goes from the tuner to the decoder without any demux filter. For a csa-alt
  service the module does not pass the hand-over on and starts the picture
  through a filter on the service's node instead; free and plain csa services
  keep the fast change. On a Vu+ the decoder is stopped before it is frozen
  and started: userspace has let it go on by then, though no picture has come,
  and the driver takes it for playing. A freeze then waits 1.8 s for a first
  picture, and a play does not start it. Userspace's calls wait until it runs.
  The node is found by its tuner, seen when userspace sets it. Loaded while a
  player runs, the module has missed that for a node already in use, and learns
  it from the device instead.
- **The next services are read along, still scrambled.** Begun at the channel
  change, the picture waited for the next key frame and then for that one's
  time, 1.3 to 4.8 s in all. So each csa-alt service a fast channel change
  device keeps ready has a recpump of its own, and the last 4 s of it are kept.
  Key frames are told by the random access flag, which is never scrambled. On
  the change the path takes the recpump over and starts at the youngest key
  frame whose time has come; how far that is behind is the delay it starts
  with. On a vuuno4k the picture came 0.7 s after the key instead of 2.8 s. A
  service not kept ready is read from its start, before its first word.
- **Some drivers refuse O_NONBLOCK when the dvr is opened** (EINVAL);
  userspace opens it without. There it is set after the open, as fcntl()
  does, so the worker still never waits inside the decoder.
- **Some drivers take dvr writes only on the last node** (EINVAL on the
  others), the one userspace plays back on first. A node that refuses is
  left; the last one becomes the shadow only where all between refuse.
- **Some drivers take a tap only as a recording sets its own up**: opened
  read only, a 1 MB buffer, the filter set on the pat and started apart, the
  service's pids added to it. Where the usual tap is refused, taps are set up
  that way from then on.
- **Where the tap is a recording's, a recording reads along.** Such a driver
  takes a pid into one recording of a node only, and refused the recording of
  the service on the screen its picture and sound. While a recording, a
  timeshift or a stream reads pids the decoder shows, the tap leaves them to
  it, and what it reads goes on into the decoder's line as well.
- **A further decoder of a node gets a shadow of its own** (a picture in
  picture of the same service, the windows of a mosaic), fed the same packets
  through a dvr of its own. All shadows read the playback source userspace
  plays back from too, as a software descrambler in userspace has it.
- **A dvr is fed only while its decoder is open.** The Vu+ driver asks the
  video decoder it last saw on a node whenever a dvr write finds no room, also
  after userspace closed it: a window of a mosaic closed, its dvr fed on until
  full, and the driver called into the freed decoder. A further decoder's dvr
  now goes with its last filter, and no dvr is fed while its video decoder is
  closed.
- **A mosaic is fed once all its windows run.** On a Broadcom driver a window
  of a mosaic started on its tuner while the playpump fed the others took the
  box down. While the decoders are in a mosaic, no dvr is written until four
  of them play and none runs on the scrambled packets of its tuner; the pace
  then starts anew. A mosaic whose pictures userspace feeds from the readers,
  with only the sound on a decoder, is not held.
- **A further decoder can keep its clock on its shadow.** Where the clock
  filter is held off the shadow, the path's own decoder runs by its sound; on
  one driver the windows of a mosaic have none and stuttered without their
  clock, on the Vu+ 4K drivers measured a window stayed black with it and its
  dvr ran full. It is held by default; `rebind` 128 starts it, also at run
  time, from the next channel change on.
- **Only the path's own decoder is waited for.** One thread feeds all decoders
  of a node: a window of a mosaic whose decoder took nothing filled its dvr,
  and waiting for it froze the window beside it as well. A further decoder's
  dvr that is full loses what does not fit.
- **Every decoder's dvr gets its pids renumbered.** Some drivers sort what is
  written to a dvr out by pid alone, whatever source the shadow reads: two
  services with the same picture pid in a mosaic showed the same one, broken,
  in both windows, and a picture in picture of the same service got every
  packet twice. Each decoder's dvr gets the pids in a range of its own, and
  its filters on the shadow ask for those.
- **A path is set up once its service has a word.** A software descrambler in
  userspace hands a decoder over only then. Set up at once, the four windows of
  a mosaic came up back to back, and the Broadcom driver hung; waiting for each
  window's word staggers them on its own.
- **Our own files only ever in kernel threads.** The tap, the shadows and
  their dvrs are opened, set up and closed by threads of the module, never in
  the call of the process that brought them about, and closed at once rather
  than by a worker of the kernel later. Drivers tie what a file sets up to the
  process it was set up in: on a Vu+, a restart of enigma2 took the pids off a
  tap of ours that was still open.
- **The pace lead is one block's bytes at the rate in hand.** The schedule
  hangs on the newest pcr in hand; the next block comes about a block later, as
  long as the driver takes to fill one at the service's rate. A block is about
  the same many bytes on every service of a driver, only its span in time grows
  when the rate drops. So the lead is the time one block - its size learned
  from the blocks before, any service's - plays at the rate in hand (the pcr
  span of what is buffered over its bytes), 1.75x with 100 ms on top, at most
  2000 ms, set when the path starts and kept. Taken from the gap between the
  first two blocks, it was one noisy sample: the same service got another lead
  on every zap, and a gap in ms shrinks in bytes when the rate drops. The first
  picture after a zap comes about a lead later.
- **Each block is checked as it comes.** Its first pcr is set against the
  schedule when the block comes in; one due in less than 20 ms, late already or
  only close, is counted. The schedule stays as set up at the start: a late
  block goes out at once and the decoder's own stock bridges it. Moved back by
  what a block lacked, the decoder went without data that long and kept that
  much less in hand for good. Checked only as it went out, a block was
  counted late once the decoder had waited for it, and from 70 ms only.
- **A pid let go elsewhere sets the tap up again.** Some drivers keep one pid
  channel per pid and hand it to every filter on it: when somebody else's pes
  filter on a pid of our tap was closed, the pid left the tap too, while the
  tap still counted it as running. The tap is set up again then - not for a
  filter only stopped, which takes nothing with it.
- **A process that ends takes its paths with it first.** When the first
  decoder filter of an ending process is released, all its filters count as
  gone and their paths are taken down before its other files close and the
  driver tears down what it set up.
- **A full slot makes room.** A player that never takes its pids back off a
  slot fills it up, and the pids of the service now playing no longer got in:
  its packets went on scrambled. The oldest pid goes instead.
- **A softcam may bend csa-alt words.** One that checks the csa checksum
  rewrites bytes 3 and 7 where it does not match; csa-alt words carry none, so
  they no longer open anything. The status shows when most words pass the
  check, which by chance only one in 256 does.
- **A pid alone does not name a service.** A pid is unique only on its
  transponder, and a service kept ready for the fast change keeps its slot. A
  plain csa service that shares a pid with it must stay on the hardware: a
  decoder counts as ours only where its other filters, the sound beside the
  picture, are in the same slot.
- **Some drivers hand the tap over in blocks.** A second of the stream at once
  and then nothing starves the small buffers of the sound decoder. Behind such
  a tap the decoder's stream goes on paced by its pcr, the packets between two
  pcrs evenly in between, as the tuner would hand them over, a lead behind.
  Not every decoder takes it: the
  et9x00 hands over in blocks too, but its decoder ran dry on the pace and
  repeated frames, while fed what has come due at once it plays clean. There
  the pace is off, and on the et5x00 and et6x00 with drivers of the same
  Xtrend release. On the bcm7405 Dreamboxes (dm800sev2 and its siblings) the
  blocks come late too often: each moves the pace back for good, the lead
  grows by seconds until the pace drops packets, so it is off there as well
  (`pace-<box>` in `src/Makefile`).
- **On the Broadcom Nexus boxes the tap is a recpump of our own.** The Vu+
  and Gigablue drivers record a tap through a Nexus recpump that hands over
  only once 376 KB (Vu+) or 188 KB (Gigablue) piled up: made for a disk, a
  second of the stream at once and then nothing, which starved the small
  buffers of the sound decoder. Both export the Nexus api, Gigablue from a
  module of its own: a recpump of our own on the parser band of the service's
  demux, read every few ms, brings the same packets in pieces of a few KB. The
  Vu+ driver has a parser band per tuner (the tuner's number plus 4),
  Gigablue's one per demux node, of its number. Nothing of the driver is
  changed. On a vuuno4k the first packets after a zap came 61 ms after the
  video decoder stopped instead of 444 ms, the first write to the decoder
  204 ms after instead of 725 ms. There the pace does not run. The gfutures
  drivers (e4hd, hd51 and their kin) build Nexus in with every name hashed
  and export none of it: there the recpump's functions are found by their
  shape (`src/dvb/nexus_find.c`), against the same Nexus of the vuuno4k that
  names them, and the parser band is again the demux node's number. On an
  E4HD Ultra the tap came in blocks of 188 KB up to 331 ms apart before, now
  evenly with at most 11 KB waiting. The Xtrend et5x00, et6x00 and et9x00
  carry an older Nexus within their driver module, whose recpump is looked for
  the same way (`recpump-<box>` in `src/Makefile`). Where the functions are not
  found, the driver hands the tap over in blocks as before, and the pace
  spreads them out.
- **The playback pump of the et5x00, et6x00 and et9x00 is fed under both its
  locks** (`src/dvb/playpump.c`, `playpump-lock-<box>` in `src/Makefile`). Their
  driver writes to the pump under one lock, while its scheduler counts off what
  has been played under another. Where the two met, the pump lost count, took
  itself for full some minutes later and the picture stood still for good.
- **The tap's buffer stays at 2048 KB.** Some drivers throw away a block the
  tap has no room for (a Gigablue went silent below about 200 KB).
  `tap-kb-<box>` in `src/Makefile` is left for a box that needs another size.

## Building

```sh
git clone --recurse-submodules https://github.com/oe-alliance-kernels/dmxcsa-modules
```

Build from such a clone: the "Source code" archives of a release leave the
`src/libdvbcsa` submodule empty.

See `src/Makefile` for the exact kernel-tree invocation, and note the
`recordmcount` pitfall documented there.

### Build-time configuration

Several things are chosen **per target** and passed by the build driver,
because they depend on the target's kernel and drivers, not on the module. They
belong in the build matrix, not in the sources:

| | |
|---|---|
| `DMXCSA_SIMD` | bitslice backend: `neon`, `uint64`, `uint32` or `dual`, a make variable (the Makefile turns it into the matching `-DDVBCSA_USE_*`). Chosen by the Makefile when not passed: ARMv7 builds `dual`, both NEON and `uint32`, and uses NEON where the running kernel has kernel mode NEON and the CPU has NEON (kernel mode NEON is an option of the 32-bit kernel, kernels of one version come with and without it); arm64 uses `neon`; mips and others `uint32`. Passed, it builds that one alone. |
| `-DDMXCSA_REBIND=<bits>` | what is replayed on a decoder whose filters moved (see the `rebind` switch). The combination a target needs depends on its decoder driver; `0` (or `64` alone) leaves the decoder hooks out entirely. |
| `-DDMXCSA_PACE=0` | for boxes whose decoder does not take the pace (see the `pace` switch). |
| `-DDMXCSA_TAP_KB=<kb>` | the tap's buffer in KB, for a box that needs another than 2048 (see the `tap_kb` switch). |
| `-DDMXCSA_SHADOW_LAST` | for boxes whose driver leads only the last demux node to its decoder: the shadow is that node (see the `shadow` switch). |
| `-DDMXCSA_RELINK=1` | for drivers that leave a freed pid channel on old keys (see the `relink` switch). |
| `-DDMXCSA_TAP_RECORDING` | for boxes whose driver feeds only a tap set up like a recording's (see the `tap_recording` switch); `tap-rec-<box>` in `src/Makefile`. |
| `-DDMXCSA_RECPUMP` | for boxes with the older Nexus within their driver module, whose recpump is then looked for; `recpump-<box>` in `src/Makefile`. |
| `-DDMXCSA_PLAYPUMP_LOCK` | for boxes whose playback pump loses count without its scheduler's lock held; `playpump-lock-<box>` in `src/Makefile`. |
| `-DDMXCSA_FEED_BIG`, `-DDMXCSA_FEED_WAIT_MS=<ms>` | set by `src/Makefile` for the families whose decoders take large writes, HiSilicon and Amlogic; what has come due goes to the decoder once 32 KB are there (4 KB while the sound is MPEG), 64 KB in these families, or after 100 ms at the latest; HiSilicon waits 20 ms, as its sound otherwise comes about 100 ms ahead of its time on some services. |
| `-DDMXCSA_SOFTDEP='"demux …"'` | the dvb driver module(s) to load before this one, as the `MODULE_SOFTDEP` pre-dependency. Default `"demux"`; where the driver is a separate module, name it too so the load order holds. |

The first line of `/proc/dmxcsa` carries, after the version, what the build
was made from: `dmxcsa 2.0-preview3-12-g191a2a4` for 12 commits to the module
past the tag and the last of them, `-dirty` with changes on top, nothing where
the module is that of the tag. `DMXCSA_LABEL=<name>` as a
make variable appends a name for a test build. The module version, and with it
the packages, stays the bare version.

The `-D…` ones go into `KCFLAGS`. Older kernels (3.x) built with a recent GCC
additionally need `-std=gnu11` there.

## Requirements

- a CA client writing locally (`pmt_mode` 0..5, boxtype not PC) with
  `extended_cw_api = 1`, so `CA_SET_DESCR_MODE` carries the algorithm
- where the userspace player has a software descrambler of its own, disable
  it, otherwise it sets up a second detour and the two work against each other
- the module goes to `/lib/modules/<ver>/extra/` and is loaded at boot,
  after the dvb drivers and before the player (see below). It is not meant to
  be loaded or unloaded by hand while the player runs: the player looks for it
  only when it starts
- a player without a software descrambler needs none of this

### Loading at boot

The dvb drivers must be there when the module loads - it hooks their demux,
ca and decoder nodes and gives up without them - and the softcam and the
player must open those nodes only after it. The drivers come up at a
different point of the boot on each platform (by modutils early on, by a
platform init script such as the Vu+ one at S65), so the module is not
loaded through `/etc/modules-load.d`. An init script waits for the demux
node instead and loads it then:

```sh
#!/bin/sh
[ "$1" = start ] || exit 0
i=0
while [ ! -e /dev/dvb/adapter0/demux0 ] && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done
modprobe dmxcsa
exit 0
```

- **sysvinit:** `/etc/init.d/dmxcsa`, started at `S66` in `rcS.d`.
- **systemd (DreamOS):** the same loader as `/usr/lib/dmxcsa/load`, run by
  `dmxcsa.service` before `enigma2.service`.

The package of the feed brings the same init script. The installers of the
modules repo set it up as well and remove `/etc/modules-load.d/*dmxcsa*.conf`
and `/etc/modprobe.d/dmxcsa.conf`: a second way to load would race the dvb
driver.

The SH4 images of the Neutrino and Titan world have no such init scripts;
there the module goes where their own boot loads extra modules, after the
STM drivers (`pti`, `stmdvb`, `player2`) and before the softcam and the
player. The module of the box (`ufs910`, `ufs912`, `ufs913`, `ufs922`, ...)
is copied to the box as `dmxcsa.ko` first:

- **Neutrino** (DDT, BPanther): rcS loads every line of
  `/var/etc/modules.extra` with `insmod` right after `player2`:

  ```sh
  mkdir -p /var/etc/dmxcsa
  cp /tmp/dmxcsa-<version>-<box>.ko /var/etc/dmxcsa/dmxcsa.ko
  grep -qx /var/etc/dmxcsa/dmxcsa.ko /var/etc/modules.extra 2>/dev/null ||
  	echo /var/etc/dmxcsa/dmxcsa.ko >> /var/etc/modules.extra
  ```

- **Titan:** `/var/etc/autostart/start.sh` loads the drivers in
  `startPlayer`; the module is loaded on the line after it. `/mnt/config`
  outlasts a restart, `/tmp` does not:

  ```sh
  mkdir -p /mnt/config/dmxcsa
  cp /tmp/dmxcsa-<version>-<box>.ko /mnt/config/dmxcsa/dmxcsa.ko
  grep -q mnt/config/dmxcsa /var/etc/autostart/start.sh ||
  	sed -i '/^[[:space:]]*startPlayer[[:space:]]*$/a insmod /mnt/config/dmxcsa/dmxcsa.ko' /var/etc/autostart/start.sh
  ```

  Where `startPlayer` is called with arguments the `sed` finds no line; the
  `insmod` line then goes after it by hand. The ufs910 restarts with
  `init 6` (`reboot` only halts it).

An update replaces `dmxcsa.ko` and restarts the box; to remove it, the line
goes from `modules.extra` or `start.sh` and the directory with it.

Module options are not set in `/etc/modprobe.d`. The defaults are worked out
per build target and at load; to try another value, write it to
`/sys/module/dmxcsa/parameters/` (until the next restart).

`prebuffer` depends on the receiver or amplifier behind the box, not on the
box, and has no default worth building in. Where the image has no setting for
it, it goes on the `modprobe` line of the init script (`modprobe dmxcsa
prebuffer=1500`); an update of the package writes the init script anew.

## Playback delay

A control word that comes after its crypto period has started leaves the
start of that period undecryptable. The packets are held back long enough for
even a late word to be there when they leave.

- Every way the service leaves the module is a path with its own delay line
  and its own descrambler per slot: the decoder fed through the shadow, and
  each reader - recording, timeshift, stream, and a sound the player plays
  itself. The delay belongs to the service's node and is the same for all
  paths on it, so picture and a sound read from the node stay together.
- The descrambler keeps two registers per parity, follows the period through
  the stream with eight packets of the new parity before it counts, and proves
  the word in force on the first pes start of a period. A period no word opens
  goes to the decoder marked as it came; to a reader its payload is dropped and
  the clock kept.
- Automatic starts at 100 ms. When a word opens its period late, that
  shortfall plus a fifth of it, at least 100 ms, is added at once, in one
  step, up to 6000 ms. A shortfall that even 6000 ms would not cover leaves the delay as it is, and so does the first word after a
  period no word opened: it ends an outage of its source, so how late it
  came says nothing about the delay. All descramblers on the node are
  credited with the step, so the same late word is not counted twice.
- A period whose word has not come is waited for: the path stops at its first
  packet and goes on with it once the word is there, until that packet is
  6000 ms old. The order stays, so the stragglers of the period before still
  get its word. Only a missing word is waited for, after a period that did
  open; stray packets of the other parity and a service that keeps its word
  are told by the packets ahead. For the decoder the delay is raised before
  anything goes out, so wait and raise are one pause, and when no word came
  what was held back is left out and the stream goes on at the delay it had.
  Sound userspace plays itself waits by the same rules and leaves out its
  first 500 ms after a wait: only a gap makes the player take up the clock
  again. Nothing waits with the delay off or on the SH4 receivers whose
  driver keeps the parity bits to itself.
- The delay only grows: a word no later than it covers counts as on time, and
  it is never lowered while the service plays. A path set up anew for the
  same service keeps it; another service starts at 100 ms again.
- A word for the parity coming out is the next period's once the word in
  force has opened the running one; until then it is the running period's
  own, late word, takes over at once and is measured. The next period's word
  waits and takes over as that period starts coming out, before its first
  packet. So does a word that comes within a second after the output turned
  away from its parity: stragglers of the period left still need the old one.
- A raise stops the stream to the decoder for as long as it buys, while the
  box's clock runs on. The clock references and time stamps stay as they
  came: the decoder's clock runs on behind the wall, as at a fixed delay.
  Moved on by the raise, they were a jump in the time line the decoder's clock
  on the slow mipsel boxes could not catch; the picture froze and burst. The
  pace's schedule does move on by the raise, past the gap, so the lead it
  keeps stays what it was set to at the start; left as it was, every block
  came that much later than its due, and each raise ate the lead for good.
  On Amlogic the driver's clock runs on through the pause and does not follow
  the stream back, so the sound counted as late for good and was thrown away
  after a raise of about a second or more. There the clock is set back by the
  raise, by the driver's own call, at the moment the raise is decided. The
  driver ignores steps of 250 ms and less; those are made in two.

## Status and switches

`/proc/dmxcsa` is laid out in sections, a label and its value on each line:
the state and the settings in force; the counters since the module was
loaded; the same counters for the service now playing, since it came up, with
its delay, line, tap and pace; the decoder filters; the readers (recordings,
timeshift, streams); and the slots with their keys, key table (`wait` until
the first pes start has shown it), pids and packets. `bad` pes starts should
stay 0. A path set up anew for the same service - after a dark period, or when
the shadow moved - keeps counting for it.

For userspace, under `/sys/module/dmxcsa/`:

| | |
|---|---|
| `active` | the demux nodes that carry a csa-alt service, one number each |
| `shadows` | for each node whose decoder runs on a shadow `<node>:<shadow>`, e.g. `0:10`; there the stream is clear, for readers such as bitrate or audio channel detection. Only the node's own decoder, not further ones |
| `latecw` | the last 16 control words that came late, a line each, oldest first: the local time the softcam's log has, the date as ISO (`2026-12-01 21:55:49`, the zone of `/etc/localtime`), the word as `cw=` in upper case hex as in that log, `late=<ms>ms`, `delay=<ms>ms` or `<before>><after>ms`, `result=raised\|limit\|max\|fixed` (raised; more than the delay can take; at its ceiling; set by hand), `buffer=<used>/<size>KB` of the delay line then, and the service's `video=` and `audio=` pids |
| `badcw` | the last 16 control words that came but did not open their period, as in `latecw`: the time, `cw=` and the service's `video=` and `audio=` pids. A word that only came late is in `latecw` |
| `drops` | the last 16 times the stream to the decoder lost data or ran late, one line per kind and second: the time, `kind=` with `count=` and `kb=`, and `video=` `audio=`. Kinds: `tap-overflow` (the driver's tap buffer ran over), `tap-gap` (packets missing from the driver already), `line-full` (the delay line full, with `buffer=<used>/<size>KB`), `line-skip` (its head too old, skipped), `pace-full` (the pace buffer full, with `lead=`), `pace-late` (a block later than its pace, with `late=` `lead=`; nothing lost, but a stall), `write-fail` (the decoder took nothing, with `error=`), `further` (a further decoder's dvr full), `decoder-unfed` (nothing written to the decoder for 500 ms up to 3 s, with `longest=`; longer counts as a dark period) |

All five wake whoever waits on them (`POLLPRI`) when they change; read them
again from the start then. The `shadow` parameter reads the node asked for or,
when the module picks, the one it picked last for the first path (the middle
node right after loading); a further decoder's shadow shows in neither.

On the shadow the decoder's pids are renumbered. A filter set there on one of
the service's own pids is moved to its stand-in, and a ts reader gets its
packets back under the pid it asked for, so readers use the pids of the
service as on the live demux.

Parameters, under `/sys/module/dmxcsa/parameters/`:

| | |
|---|---|
| `enabled` | 0 keeps the module out entirely; default 1 (writable) |
| `delay` | playback delay in ms: -1 automatic (default), 0 off, up to 5000 fixed; read when a service starts (writable) |
| `debug` | 1 logs table probes, bad pes starts, delay details, late pace blocks and decoder pauses from 100 ms (from 500 ms they are always logged), 2 also every pes filter, every command to the audio and video decoder and every demux start, stop and source, 3 also every ca call; default 0 (writable) |
| `shadow` | the demux node the decoder runs on; -1 (default) takes one nobody else has set a source on, near the middle, and gets its dvr as source each time; on boxes whose driver leads only the last node to the decoder (`shadow-<box> := last` in `src/Makefile`: osmini, osminiplus) that one. A node set while running is taken from the next channel change on, to try one a driver leads to its decoder; -1 picks again, `last` takes the last node, also at load (`modprobe dmxcsa shadow=last`) (writable) |
| `adapter` | the dvb adapter, 0 (load time only) |
| `rebind` | what is replayed on a decoder whose filters moved: 1 stop/play, 2 select source, 4 stream type, 16 no clock reference on the shadow, 32 the full start sequence, 64 the path is not set up anew after a dark period (for drivers where stopping the clock filter stops the system time until userspace starts the picture again), 128 with 16 a further decoder (picture in picture, window of a mosaic) still gets its clock reference on its shadow, from the next channel change on; -1 (default) takes the build target's value - 23 Broadcom, 55 HiSilicon, 17 the other Dreamboxes, 64 Amlogic, 0 others - and adds 32 where the driver has fast channel change devices, whose decoders stay paused after a player paused them (55 on the Vu+ Uno 4K); reading gives the value in force; 128 is never set by itself. The decoder hooks are put in at load only when a bit other than 64 is set (writable) |
| `prebuffer` | ms the decoder's stream starts with in hand, 0-2000: the first packets of a service are held that much longer and then go at once, and the decoder keeps that much buffered for good, for receivers or amplifiers that drop sound when the stream comes just in time (AC3/DTS passthrough). The channel change takes that much longer. Defaults to 0; read when a service starts (writable) |
| `pace` | 1 paces the decoder's stream by its pcr behind a tap that hands over in blocks, 0 never; from the next channel change. Defaults to 1, 0 where a decoder does not take it (`pace-<box>` in `src/Makefile`: et5x00, et6x00, et9x00, dm500hd, dm500hdv2, dm7020hd, dm7020hdv2, dm800se, dm800sev2) (writable) |
| `fcc_ahead` | 1 reads the csa-alt services a fast channel change device keeps ready along, for the picture to come at once, 0 begins with the channel change, for testing. Defaults to 1 (writable) |
| `recpump` | 1 reads the tap from a recpump of our own where the driver has the Nexus api, exported or found by its shape, 0 leaves it to the driver as on a box that has not, for testing; from the next channel change. Defaults to 1 (writable) |
| `feed_steady` | 1 descrambles the decoder's stream ahead of its time, in full batches while it waits out the delay, and hands it over in many small pieces; while a late word is waited for, the decoders are paused through their owner's files and go on once they stood as long as the delay was raised by; 0 gathers what has come due, as on most receivers; -1 (default) is 1 where the decoder needs it, the ARM drivers whose Nexus is found by its shape, else 0. Not used while the pace runs; with the delay off, 4 KB go out at a time, at more cpu. Read when a service starts (writable) |
| `tap_kb` | the tap's buffer in KB, 64-8192; from the next channel change. Defaults to 2048 (`tap-kb-<box>` in `src/Makefile` for another per box). A Vu+ driver hands over no more than the tap has room for, other drivers throw away a block that does not fit (writable) |
| `tap_recording` | 1 sets the tap up the way a recording sets its own up, for drivers that feed only such a tap; a running tap is set up anew at once. Defaults to 0, 1 on u57 boxes (`tap-rec-<box>` in `src/Makefile`) (writable) |
| `relink` | 1 links csa-alt pids to their slot and takes them back after every filter start, for drivers that leave a freed pid channel on old keys. Defaults to 1 on Dreamboxes other than DreamOne and DreamTwo, 0 elsewhere (`relink-<box>` in `src/Makefile`) (writable) |
| `test_cw` | for testing, the next new csa-alt word: a number of ms (100-5000) holds it back that long, `bad` makes it wrong; reading shows what is still waiting (writable) |

## License

GPL-2.0-or-later; see `LICENSE`. `src/libdvbcsa/` is a submodule pointing at
third-party code by the libdvbcsa authors; everything else is written for this
project.
