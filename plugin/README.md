# dmxcsa Monitor

[![Version](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2Foe-alliance-kernels%2Fdmxcsa-modules%2Fbadges%2Fplugin-version.json)](https://github.com/oe-alliance-kernels/dmxcsa-modules/releases/latest)
[![Downloads](https://img.shields.io/endpoint?url=https%3A%2F%2Fraw.githubusercontent.com%2Foe-alliance-kernels%2Fdmxcsa-modules%2Fbadges%2Fplugin-downloads.json)](https://github.com/oe-alliance-kernels/dmxcsa-modules/releases/latest)

Enigma2 plugin that shows the live state of the dmxcsa module: share of
descrambled packets, packets without a key, late and bad control words, the
playback delay, a 60-second history and the module's event log. The blue
button opens the dmxcsa settings (on/off, CW delay compensation, decoder start
delay and CW notifications); the plugin sets them at every start on images that
do not do so themselves. Where the image has no CW notifications of its own,
the plugin shows them, also while the monitor is closed.

Runs on Python 2.7 and 3, openATV and other OE-Alliance images as well as
DreamOS. The installers (`.ipk`, and `.deb` for DreamOS) come with the latest
release of the modules; the version is `VERSION` in `monitor.py`, and a new
one is attached there when it reaches `master`.

[`plugin-neutrino/`](../plugin-neutrino/) holds a Lua port for Neutrino with
the same look and translations; see the main README for its installation. It
runs only while it is open, so it has no CW notifications and does not set
the module after a reload.

## Author

Written by [keggy6893](https://github.com/keggy6893), first published in
[keggy6893/Ms-VTI](https://github.com/keggy6893/Ms-VTI). It is maintained here
with the author's permission, which covers changing and distributing it.

## License

This folder is **not** under the GPL of the rest of this repository.
Copyright (C) 2026 keggy6893, all rights reserved; see [LICENSE](LICENSE).
