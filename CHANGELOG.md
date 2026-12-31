# Changelog

## 2.2.0-next3

A test version, for a few receivers only. 2.1.0 stays the latest release.
Once installed it is listed as 2.2.0~next3.

- New: the Coolstream with Neutrino descrambles CSA-ALT: picture,
  recordings, timeshift, streams and picture in picture (still in
  progress), all sound tracks included. Needs a current OSCam
  2.26.12-12092+.
- Edision receivers: channels with CSA-ALT stayed without picture; the
  module did not find the demux devices.
- Neutrino: the module no longer takes a demux that belongs to a tuner.
  An E4HD Ultra with three tuners lost the third one with "channel not
  available" or a black picture.
- Neutrino: recordings showed up as picture in picture in
  `/sys/module/dmxcsa/outputs`.
- GTX Combo: the monitor plugin showed the main picture twice, as its
  own picture in picture. The load figures also count what the main
  picture's reader descrambles in its own reads: until now the share
  of the whole box shown by the load line, the since-load and the
  current service was too low, because the main picture is descrambled
  in that reader's thread.
- The notice of a wrong CW no longer shows over the main picture when
  the CW belongs to a recording or a picture in picture of another
  channel.
- `/proc/dmxcsa` names what each reader is: main picture, picture in
  picture, sound, or recording, timeshift or stream.
- Internal: the module is rebuilt so it can carry a backend for each
  kind of receiver driver — one for Linux DVB, one for the Coolstream
  HD2, more to follow. Everything they have in common sits in one
  place, what is driver-specific in a backend of its own. What the
  module shows and how it is set up stay the same.

## 2.2.0-next2

A test version, for a few receivers only. 2.1.0 stays the latest release.
Once installed it is listed as 2.2.0~next2.

- Vu+ with fast channel change: the sound now and then stayed silent after
  a channel change, until the next one, while the picture played. The
  sound now starts once the picture has been taken over from the fast
  channel change.
- New in `/sys/module/dmxcsa/outputs`:
  - `fe=` the tuner a picture, recording or stream comes from,
  - `shadow=` the shadow demux of each decoder, also for picture in picture,
  - `key=` whether the even or the odd control word is in use,
  - `lead=` how many ms before its period the last control word came,
    negative when it came late,
  - `raised=` how often the automatic delay was raised on this channel,
  - `ahead=` the delay a channel started with when it came from the fast
    channel change: it starts on a key frame kept ready, so it runs that
    far behind live. 0 when it did not start from there.
  The monitor plugin 1.1.1 shows them.
- The counts of a channel go on when its decoder starts over after the
  control words came back or the shadow demux moved. They began at 0.
- `test_cw` takes the control word that is used next, also when the
  softcam sends the next one early, and every new word until one of them
  hits, at most four. `bad@demux2` or `3000@demux2` aims it at the
  channel on that demux only.

## 2.2.0-next1

A test version, for a few receivers only. 2.1.0 stays the latest release.
Once installed it is listed as 2.2.0~next1.

- New: `/sys/module/dmxcsa/outputs` has a line for each place descrambled
  data goes to: the main picture, picture in picture, a recording,
  timeshift or stream, and under DreamOS its own picture in picture and the
  sound. Each names its channel with transport stream and network, its
  role, the CA system in use, the control words, the delay, the picture and
  its counts. The monitor plugin 1.1.0 shows a page for each.
- `/proc/dmxcsa` names the transport stream, the network and the CA system
  in use for each decoder, and its own channel for every recording,
  timeshift and stream.
- Only the CA system the softcam descrambles with is shown, not every one
  the channel is sent with.
- The kernel log lines of late and bad control words and of drops name the
  demux and the channel.
- PIDs, channels, CA systems and tables are written in upper case, as the
  softcam and ecm.info show them.
- AC3 passed through: the sound no longer skips frames after a late
  control word raised the delay. The decoders now pause for exactly as long
  as the delay was raised.
- Vu+ with fast channel change and a picture in picture: the main picture
  zapped to a channel on the transponder of the picture in picture could
  stay black while its sound played.

## 2.1.0

- A control word that comes late no longer costs a piece of the stream. Live
  playback, recordings, timeshift and streams stop where the new period
  begins and go on at the same packet once the word is there, for up to 6
  seconds, also right after they have started. Live, the picture stands for
  that long once, and the delay is raised in the same go.
- The playback delay goes up to 6000 ms, before 5000. A delay set by hand is
  where it starts: a late word raises it like the automatic one. 0 still
  holds nothing back.
- How late a word came is counted from when it arrived, also for recordings.
- `enabled=0` switches off recordings, timeshift and streams as well.
- Xtrend ET9x00: the picture no longer stands still for good after some
  minutes. Where the module's writes met the driver's own bookkeeping, the
  driver lost count of what it had played; the module now writes with both
  of the driver's locks held. The stream also comes evenly, from a recording
  pump of the module's own instead of in blocks. The ET5x00 and ET6x00 run
  the same driver release and get the same.
- Vu+ Solo² clones (driver dvb-bcm7356 of March 2017): channels are
  descrambled. The module for the Solo² serves the original and the clone.
- Vu+ with fast channel change: the picture of a CSA-ALT channel that was
  kept ready comes after some 0.7 s, before 2.8 s on average. The module
  reads such a channel along while it is kept ready and starts at its
  latest key frame. `fcc_ahead=0` turns that off.
- Vu+ with fast channel change: a picture could stay black until the next
  channel change. The decoder is now always stopped before it is started.
  The picture is also taken over where the module was loaded while a
  channel was already playing.
- Reading `/proc/dmxcsa` in the very moment of a fast channel change no
  longer locks up the receiver. The monitor plugin reads it all the time.
- Gigablue 4K, AC3 passed through: the sound comes with the picture. It
  took up to 20 s on the Quad 4K Pro, and seconds on the UE 4K and Quad 4K.
- hd51, e4hd and their kin, AC3 passed through: the sound no longer skips.
  Its decoder keeps two frames or less in hand and is now fed evenly in
  small pieces. `feed_steady=0` turns that off.
- DreamOne and DreamTwo: the sound comes back by itself after the delay was
  raised. It stayed away until the next channel change.
- DreamOS: the sound waits for a late control word like the picture, and is
  back with it after the delay was raised.
- Packets without a payload are no longer counted as scrambled: the status
  showed up to a third of the packets as not descrambled on a channel that
  played cleanly.
- `/proc/dmxcsa`: where a service runs on the driver's tap although the box
  has recpumps, its tap line says why.

## 2.0.2

- SAT>IP on Vu+ receivers: a CSA-ALT channel that comes in over the
  network (vtuner) has picture and sound again. Since 2.0-preview5 the
  module recorded the stream itself from the tuner, which such a channel
  does not come from; there it now takes the driver's stream again. A
  vtuner is known by the driver having no tuner for it, or, where the
  driver names one anyway (Solo SE, Solo², Duo², Uno 4K, Solo 4K), by
  "vtuner" in the tuner's name in `/proc/bus/nim_sockets`, as satipclient
  sets it.
- Vu+ Duo, Solo, Uno and Ultimo (kernel 3.9.6): the stream to the decoder
  is no longer paced. The driver hands it over in blocks longer than the
  pace's lead, the decoder ran dry again and again and after 5 to 20
  minutes took nothing more.
- A driver with demux nodes of their own kind, beside the usual ones (a
  Solo² clone), no longer keeps the module from loading: such a node is
  left out and named in the kernel log.
- `/proc/dmxcsa` has a new `load` line under `clock`: what dmxcsa ran in
  the last second against all cores of the box, counted as `top` does.
  "since load" and "this service" still give the share of one core over
  their span.
- 32-bit arm: one module carries NEON and the plain 32-bit word and picks
  NEON when it loads, if CPU and kernel offer it. The second module
  without NEON is gone.
- The module builds for kernels from 6.4, for arm64 from 5.16, and for
  arm64 kernels with preemptible NEON or without kprobes (WeTek Play 2 on
  kernel 7.3.4).

## 2.0.1

- Late control words: the playback delay rises the moment a late word is
  seen, no longer at the next period boundary seconds later. Picture and
  sound stall once instead of twice, and the delay rises only once when
  several paths (picture in picture, a recording) see the same late word.
- With `prebuffer` set, the decoder's cushion is laid in again after the
  delay rose; so far a raise used it up until the next channel change.
- `test_cw` holds back the word of a slot that descrambles, no longer that
  of an idle one.
- Neutrino (neutrino-images): HD60, HD61, Multibox and Multibox SE get
  their module also for kernel 4.4.35, which images from before the move to
  4.4.176 still run. The installer picks the one for the running kernel.
- VTI knows the Vu+ Duo as `bm750`; its installer comes as
  `dmxcsa_<version>_bm750.ipk` too.
- The modules keep the names of all their functions (in 2.0.0 most had
  none), so a kernel crash log says where it happened.

## 2.0.0

The first release beyond the previews; it carries on from 2.0-preview5.

- Vu+ receivers: timeshift and recordings work again while a CSA-ALT
  channel plays. The module's own recorder took the driver's first
  recording slot; it now takes numbers above the driver's slots, worked
  out from what the driver tells about its transport.
- Vu+ receivers with MIPS (Solo2, Duo2, Solo SE): the first CSA-ALT
  channel no longer crashes the module.
- New switch `prebuffer` under `/sys/module/dmxcsa/parameters/`: the
  decoder's stream starts with that many ms in hand (0-2000) and keeps
  them, for AV receivers and amplifiers that drop sound with AC3/DTS
  passthrough. The channel change takes that much longer.
- Neutrino (buildsystem-ddt): the modules for Vu+ Solo 4K, Uno 4K,
  Ultimo 4K, Uno 4K SE, Zero 4K, dm900 and dm920 load again; they were
  built as position independent code (now built with `-fno-PIE`) and
  asked for a `_GLOBAL_OFFSET_TABLE_` no kernel has.
- `/proc/dmxcsa`: the state line reads `active` while a channel is being
  descrambled, `enabled, idle` while there is nothing to do and
  `disabled` when switched off.

## 2.0-preview5

- Vu+ and Gigablue receivers: the stream no longer comes from the driver in
  blocks of 376 KB (Vu+) or 188 KB (Gigablue) but from a recorder of the
  module's own, evenly in pieces of a few KB. Picture and sound start sooner
  after a channel change (on a vuuno4k the first packets arrive 61 ms after
  the switch instead of 444 ms), and there are no more short hangs when the
  bitrate drops.
- AXAS E4HD Ultra and the other gfutures receivers (e4hd, hd51 drivers): the
  same even stream. Their driver hides the names of its functions; the module
  finds them by their shape when it loads. Where it does not find them, it
  falls back to the driver's blocks and spreads them out as before, and the
  kernel log says why, down to the functions it missed.
- New: SH4 receivers with the STM PTI (STx7100, STx7105, STx7111) on the
  2.6.32 kernels of Neutrino, Titan and the other SH4 images, also with
  oscam's box types ufs910, duckbox and dbox2. The README explains how to load
  the module on Neutrino and Titan.
- New: modules for Neutrino, built against the kernels of neutrino-images
  (`dmxcsa-ni_<box>-…`, with an opkg installer for the boxes that have opkg)
  and buildsystem-ddt (`dmxcsa-ddt_<box>-…`), the Coolstream receivers and the
  Dreambox dm800 (2.6.18) included. The README explains how to set them up
  where there is no installer.
- Late control words: when the playback delay rises, picture and sound play on
  clean after a short freeze at the raise. Slow receivers (MIPS) no longer
  break up until the next channel change.
- Higher delays: from about 4.4 s on, channels with long control word periods
  no longer show garbage or a short hang at the start of a period.
- Receivers whose driver hands the stream over in blocks: the start cushion
  is sized from the blocks and is the same on every channel change.
- Closing teletext or another filter on a channel's pid no longer interrupts
  picture and sound. The module watches whether the driver keeps the pid
  instead of going by a list of boxes.
- HiSilicon receivers: the sound no longer runs about 100 ms ahead of the
  picture on some channels.
- New switch `recpump` under `/sys/module/dmxcsa/parameters/` to leave the
  stream to the driver for testing. The README names every parameter with
  its default.
- Diagnostics: `/proc/dmxcsa` names where each channel's stream comes from
  (recpump, demux, recording or paced), and shows the longest pause to the
  decoder, what a block spans, the CPU clock and the picture size. A pause
  of 500 ms and more, which no decoder bridges, is logged as a dropout.
  `debug=1` logs every late block.
- The module file is smaller.

## 2.0-preview4

- Vu+ and Gigablue receivers: far fewer short hiccups of picture and sound -
  at the start after switching channels, on channels with a high bitrate and
  when the bitrate drops. The module no longer loses step when the driver ends
  a read inside a packet, paces the blocks the driver hands over by the
  channel's bitrate, sends out between the pieces of a block and checks every
  block as it comes; on Vu+ it gives the driver a 256 KB buffer for shorter
  blocks.
- Switching channels: on Vu+ with Fast Channel Change a quick switch no longer
  leaves the next channel without picture, a new channel no longer takes over
  the playback delay of the one before, and after a short outage of the source
  the same channel keeps its delay, so a late control word no longer stops
  picture and sound again.
- Recordings, timeshift and streams of the channel being watched are no longer
  descrambled a second time and cost hardly any extra CPU load. Bitrate and
  audio channel detection get the clear stream under the channel's own pids,
  and `/sys/module/dmxcsa/shadows` names the node each decoder runs on.
- Slow receivers (MIPS): faster descrambling, and the stream is read in a
  thread of its own, so the driver no longer loses data while the module
  descrambles. The playback delay line grows in blocks instead of copying
  itself, and a short backlog is worked off instead of dropped.
- More receivers: Edision, osmini/osminiplus, protek4kx2 and u57 play CSA-ALT
  channels; Xtrend et9x00/et5x00/et6x00 and older Dreamboxes such as the
  dm800se v2 play without judder. The recipe passes the box name, so settings
  for a single box apply.
- New switches under `/sys/module/dmxcsa/parameters/`: `pace` and `tap_kb`
  for the playback of drivers that hand over in blocks, `tap_recording` for
  drivers that feed only a tap set up like a recording's, and `shadow` can be
  changed while running (also `last`).
- Diagnostics: `/proc/dmxcsa` is laid out in sections and shows the build, the
  CPU share and where the time goes, the playback lead and the blocks the
  driver hands over; `/sys/module/dmxcsa/drops`, `latecw` and `badcw` keep the
  last dropouts and late or wrong control words.

## 2.0-preview3

- Much lower CPU load: CSA-ALT now takes a fraction of a core, on a HiSilicon
  box about a fifth of before. On DreamOne/DreamTwo the work runs on the fast
  cores.
- PiP and QuadPiP (mosaic): all windows start reliably, also with several
  CSA-ALT channels from different tuners, a window that does not start no
  longer leaves the others black, and closing a window no longer crashes the
  receiver on Vu+.
- DreamOne/DreamTwo under DreamOS: the picture in picture window is no longer
  black on CSA-ALT channels.
- Recording a CSA-ALT channel while watching another no longer makes the sound
  stutter.
- Receivers that hand the stream over in blocks (several Broadcom models):
  smoother start and fewer sound dropouts, also with MPEG audio.
- Restarting enigma2 or switching between players no longer leaves a CSA-ALT
  channel without picture on Vu+.
- More receivers: HiSilicon models on both the old 4.4.35 and the new 4.4.176
  kernel, GTMedia GT/GTX Combo, kernels up to 7.x.

## 2.0-preview2

- Late control words cause fewer dropouts: the playback delay adapts at once and
  no longer jumps up after a short outage of the source.
- Picture in picture: CSA-ALT channels show a picture in the small window too,
  also when it comes from a second tuner.
- Vu+ receivers with Fast Channel Change: CSA-ALT channels show a picture again
  and no longer freeze after watching a recording.
- Vu+ receivers: far fewer sound dropouts in the first seconds after switching
  to a CSA-ALT channel.
- DreamOne/DreamTwo: no longer freeze under DreamOS when switching channels, and
  the sound comes back by itself after a short dropout.
- Receivers whose DVB devices are numbered differently, such as older Dreamboxes
  on kernel 3.2, play live TV again with the module installed.
- More receivers: newer kernels, DM900/DM920 without NEON, DreamOne/DreamTwo with
  the 4.9.113 kernel.

## 2.0 preview1

First public preview.

- in-kernel CSA-ALT descrambler with a software bitslice engine
- per-service shadow demux with a playback delay buffer, automatic or fixed
- control words, pids and algorithm taken from the CA ioctls (`extended_cw_api = 1`)
- live status at `/proc/dmxcsa` and a sysfs active-node attribute
- prebuilt modules plus opkg and Debian installers per receiver, with boot autoload
