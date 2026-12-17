# Changelog

## 1.0.7

- While the module holds the stream back for a late CW, the blocks of the
  history are grey (no data). Until now they were green although the
  picture may stand still. The block in which the late CW comes in is
  yellow as before.
- The monitor and its settings have their own size for skins in WQHD
  (2560x1440). Until now they were drawn in the size for Full HD there,
  which is too small.

## 1.0.6

- The settings can test how the module copes with a late or wrong CW:
  pick BAD or a number of ms below the settings and press yellow. The
  monitor then shows the effect. Until now this took a shell on the
  receiver. The yellow key is only there while a channel is being
  descrambled.

## 1.0.5

- The titles and the legend follow the language of the image. Until now
  they were part of the background pictures and always German.
- "Data rate" is called "Bitrate".
- The box line shows the right name on images without BoxInfo: a Vu+
  under VTi was called dm8000 and broke the line in two, an Xtrend was
  called dm800se. Now it reads e.g. vuduo4klite or et9500.
- Module parameters set by hand stay. Until now the plugin set them back
  after 10 s at most; now it writes the settings only at the start of
  enigma2, when they are changed and when the module was loaded anew.
- The CW delay compensation goes up to 6000 ms, and a fixed value is
  where the delay starts and is raised from there like the automatic
  one. Both need a dmxcsa newer than 2.0.2; older ones stop at 5000 ms
  and keep a fixed value. Images that keep this setting themselves offer
  their own values.

## 1.0.4

- The dmxcsa load next to the CPU is the share of the whole box in the
  last second, from the module's new "load" line, so the two can be
  compared; older modules still give their average over the channel.
- The dmxcsa load has a decimal comma like the other numbers.
- The bar of the last 30 seconds stands still while nothing is
  descrambled and goes on with the next CSA-ALT channel, without a grey
  block for the switch.
- The text of the status pill sits centered next to its dot.

## 1.0.3

- A line under the chain shows the reader and the ECM time from the
  softcam's `ecm.info`: green below 500 ms, yellow below 1500 ms, red above.
- The settings go to the module again when it was loaded anew while
  enigma2 runs; until now it then ran with its defaults, e.g. an automatic
  delay where a fixed one was set.
- A fixed delay shows "fixed" again.
- Channel names on Python 2 images (VTI) no longer lose characters.
- A port for Neutrino (Lua), with the same translations.

## 1.0.2

- The blue button opens the dmxcsa settings: on/off, CW delay
  compensation, decoder start delay and, where the image shows toasts, CW
  notifications. Images that keep these settings themselves keep doing so;
  on the others the plugin writes them to the module at every start.
- The monitor shows its version next to the author.

## 1.0.1

- Runs on Python 2.7 as well as 3, so on DreamOS and VTI too.
- The box line names box and image on images without BoxInfo as well.

## 1.0.0

- The live monitor of keggy6893's dmxcsa Updater as a plugin of its own:
  in the plugin and extensions menu, green shows `/proc/dmxcsa`, yellow the
  late and bad control words, with a 30-second history. No updater,
  services or OSCam changes.
