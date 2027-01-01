# Changelog

## 1.3.0

- On images without CW notifications of their own, such as DreamOS, the
  plugin shows them itself, also while the monitor is closed: black when
  a CW came too late and the delay was raised, yellow when the delay is
  at its maximum, red when a CW is wrong. They need dmxcsa 2.0.0 or newer
  and can be switched off in the settings.
- The Finnish and Turkish translations are complete.

## 1.2.1

- Without a loaded dmxcsa module the monitor no longer raises an error
  every second and shows that the module is not loaded.
- New translations: Finnish and Turkish.

## 1.2.0

- The history bar runs from left to right, the newest second at the
  right end of what is filled. When it starts a new round, its first
  block names the key still in force, odd or even.
- Where the line of the decoder box is too narrow, the packets without
  a CW are shortened, to 166k or 1,2M.
- The arrows of the chain take the colour of the box they come from.
- The capacity is reckoned at the highest clock of the cores the module
  descrambles on and in full batches, so a governor that lowers the
  clock or a small bitrate no longer makes it look low.
- On a slow box the monitor draws less often, up to every five seconds,
  and only what changed, so that it leaves the CPU to the descrambler.
  On a box with more cores only its own drawing counts, so fast boxes
  draw every second.
- The backgrounds take less space.

## 1.1.1

- Every box of the chain names its type in the corner and shows a line
  of detail: the tuner, the share of the descrambling capacity and the
  crypto period, the delay and how often it was raised, the picture and
  the packets without a CW. Tuner, shadow and decoder turn yellow or red
  on a problem. The row with errors and delay is gone.
- Beside the arrow from the softcam to dmxcsa stands the lead of the CW,
  how long before its period it came. The softcam box takes its colour
  from it, so a slow ECM time stays green as long as the delay covers it.
- The softcam box also works with the other formats of the ecm.info, and
  its time follows every entry the softcam writes.
- Each block of the history shows its second, and the blocks where a
  crypto period begins are marked with odd or even: yellow when the CW
  came too late for the delay, red when it was wrong.
- The test in the settings goes to the service of the page shown, and
  its hint stays on screen for a few seconds.
- The capacity of the box stands in the system line.
- The shadow box says FCC when the service started from what the fast
  channel change kept ready, the reason why the delay is above 100 ms
  right after the zap.
- The time of the box stands at the right of the line with the box and
  its image.

## 1.1.0

- Every service the module descrambles has a page of its own: the main
  picture, picture in picture, a recording or a stream, each with its
  name and its own figures. UP and DOWN change the page, and the key bar
  says so when there is more than one. Pages come and go while the
  monitor is open.
- The reader, CAID and ECM time of the softcam are shown in a box of
  their own under dmxcsa, for the service of the page, together with the
  name of the softcam. The box is green, yellow or red by the ECM time.
- The arrows of the hint in the details window are shown with every skin.
  Until now they were missing under DreamOS with the Merlin skin, and the
  hint stayed in English there.

## 1.0.7

- While the module holds the stream back for a late CW, the blocks of the
  history are grey (no data). Until now they were green although the
  picture may stand still. The block in which the late CW comes in is
  yellow as before.
- The monitor and its settings have their own size for skins in WQHD
  (2560x1440). Until now they were drawn in the size for Full HD there,
  which is too small.
- The events hide the CWs, so a screenshot of them can be posted as it is.
  The green key shows them and hides them again.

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
