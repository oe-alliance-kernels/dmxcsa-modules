# -*- coding: utf-8 -*-
# Python 2.7 compatible (VTI) and Python 3.
from math import cos, radians, sin
from os import uname
from os.path import dirname, join
from re import match, search, sub
from time import time
from traceback import print_exc

from enigma import ePoint, eTimer, getDesktop, gRGB

from Components.ActionMap import ActionMap
from Components.config import KEY_LEFT, KEY_RIGHT, ConfigSelection, ConfigSubsection, ConfigYesNo, config, configfile
from Components.Label import Label
from Components.Pixmap import Pixmap
from Components.ScrollLabel import ScrollLabel
from Components.Sources.StaticText import StaticText
from Screens.Screen import Screen

try:  # OpenATV has it, VTi and older images do not.
	from Components.SystemInfo import BoxInfo, getBoxDisplayName
except ImportError:
	BoxInfo = getBoxDisplayName = None
try:
	from Tools.HardwareInfo import HardwareInfo
except ImportError:
	HardwareInfo = None
try:  # Images without it write the titles in the regular font.
	from enigma import getFontFaces
except ImportError:
	getFontFaces = None

from . import _

COLORS = {"g": 0x46d778, "a": 0xf0b428, "r": 0xe11423, "d": 0x2d2d32, "-": 0x2d2d32}
WHITE = 0xf5f5f5
GREY = 0x96969b


def readLines(path):
	try:
		with open(path) as fd:
			return fd.read().splitlines()
	except (IOError, OSError):
		return []


def readLine(path):
	lines = readLines(path)
	return lines[0] if lines else ""


class ImageInfo(object):
	@staticmethod
	def keyValues(path):  # Lines like key=value, as in /etc/image-version or /etc/os-release.
		result = {}
		for line in readLines(path):
			if "=" in line and "<" not in line:
				key, value = line.split("=", 1)
				result[key.strip().lower()] = value.strip().strip('"')
		return result

	def boxName(self):
		try:
			result = " ".join(getBoxDisplayName())
		except Exception:
			# Vu+ and Xtrend give a Dreambox as their model, e.g. dm8000 or dm800se, for old Dreambox plugins.
			vuModel = readLine("/proc/stb/info/vumodel").strip()
			boxType = readLine("/proc/stb/info/boxtype").strip()
			if vuModel:
				result = "vu{0}".format(vuModel)
			elif boxType and readLine("/proc/stb/info/model").startswith("dm"):  # A GigaBlue has only its brand there, but its own model.
				result = boxType
			else:
				try:
					result = HardwareInfo().get_device_name().strip()
				except Exception:
					result = ""
		return result or uname()[1]

	def imageName(self):
		try:  # OpenATV knows its image itself.
			return "{0} {1}".format(BoxInfo.getItem("displaydistro"), BoxInfo.getItem("imageversion"))
		except Exception:
			pass
		imageVersion = "\n".join(readLines("/etc/image-version"))
		image = self.keyValues("/etc/image-version")
		osRelease = self.keyValues("/etc/os-release")
		gemini = search(r"Gemini Project\s*([0-9]+(?:\.[0-9]+)*)", "\n".join(readLines("/etc/issue.net")))
		distro = image.get("creator") or image.get("distro")  # The creator keeps the spelling, like openATV.
		vti = search(r"(?m)^version\s*=\s*(\d{6,})", imageVersion)
		osId = osRelease.get("id")
		result = ""
		if gemini:
			result = "GP{0}".format(gemini.group(1))
		elif distro:
			result = distro
			version = image.get("version") or image.get("imageversion") or image.get("imgversion") or ""
			if version and not version.isdigit():
				result = "{0} {1}".format(result, version)
		elif vti and not osId:  # VTi writes only a number like version=1502021.
			digits = vti.group(1)[:6]
			if digits.startswith("0"):
				digits = digits[1:]
			if len(digits) >= 5:
				result = "VTi {0}.{1}.{2}".format(digits[0:2], digits[2:3], digits[3:5])
		if not result and osId:
			result = osRelease.get("pretty_name") or "{0} {1}".format(osRelease.get("id"), osRelease.get("version_id") or osRelease.get("version") or "").strip()
		if not result:
			pli = readLine("/proc/openpli/imageversion").split()
			if pli:
				result = "OpenPLi {0}".format(pli[0])
		if not result:  # Drop the getty escapes like \n, \l and %h.
			result = sub(r"\\.|%.", "", readLine("/etc/issue")).strip()
		return result

	def text(self):
		return "  ·  ".join(x for x in (self.boxName(), self.imageName()) if x)


imageInfo = ImageInfo()


class DmxcsaConfig(object):
	PARAMETERS = "/sys/module/dmxcsa/parameters"
	CHECK = 10000  # ms
	TEST = "test_cw"

	def __init__(self):
		self.entries = []
		self.parameters = []
		self.test = None
		self.module = None
		self.timer = None

	def setup(self):  # Takes the elements of the image and adds only the missing ones, which then also go to the module.
		if not self.entries:
			if not hasattr(config, "softcsa"):
				config.softcsa = ConfigSubsection()
			steps = list(range(250, 2001, 250)) + list(range(2500, 6001, 500))
			delays = [("0", _("Disabled")), ("-1", _("Automatic"))] + [(str(x), _("%d ms") % x) for x in steps]
			buffers = [("0", _("Disabled"))] + [(str(x), _("%d ms") % x) for x in range(100, 2001, 100)]
			self.add("enabled", "enabled", lambda: ConfigYesNo(default=True), _("Enable dmxcsa"), _("Switches the software descrambling of CSA-ALT channels on or off. Takes effect with the next channel switch."))
			self.add("playbackDelay", "delay", lambda: ConfigSelection(default="-1", choices=delays), _("CW delay compensation"), _("Compensates for CWs that arrive too late by delaying playback. 'Automatic' starts at a tenth of a second and raises the delay when a CW came too late, up to six seconds. A fixed value is the starting value instead and is raised in the same way when needed. Takes effect with the next channel switch."))
			self.add("bufferTime", "prebuffer", lambda: ConfigSelection(default="0", choices=buffers), _("Decoder start delay"), _("Select the delay to buffer descrambled data before starting playback. This can reduce AC3 audio dropouts by ensuring enough data is available when the decoder starts. Higher values are more stable but increase channel switch time."))
			if hasattr(config.softcsa, "notifications"):  # Only images with the toast messages have it.
				self.entries.append((config.softcsa.notifications, _("Show CW notifications"), _("Shows a short message on screen when a CW arrives too late or does not open the channel. The details are always written to the debug log.")))
			self.test = ConfigSelection(default="1000", choices=[("bad", "BAD")] + [(str(x), _("%d ms late") % x) for x in steps])  # Not a setting, never saved.
		return self.entries

	def add(self, name, parameter, create, title, description):
		if not hasattr(config.softcsa, name):  # Otherwise the image writes the value itself.
			setattr(config.softcsa, name, create())
			getattr(config.softcsa, name).addNotifier(lambda element: self.write(parameter, element.value))
		self.entries.append((getattr(config.softcsa, name), title, description))
		self.parameters.append((getattr(config.softcsa, name), parameter))

	@staticmethod
	def text(value):
		return str(int(value)) if value is True or value is False else str(value)

	def write(self, parameter, value):
		try:
			with open(join(self.PARAMETERS, parameter), "w") as fd:
				fd.write("{0}\n".format(self.text(value)))
		except (IOError, OSError):  # Module not loaded, without this parameter or refusing the value.
			pass

	def testWaiting(self):  # The test the module still has to do: "bad", a number of ms or nothing.
		return readLine(join(self.PARAMETERS, self.TEST)).strip()

	def start(self):  # The settings go to the module only when set; a module loaded anew starts from its defaults again.
		if self.timer is None:
			self.timer = eTimer()
			# OpenATV/OpenPLi: callback, VTI/old images: timeout.get(), DreamOS 2.x: timeout.connect()
			if hasattr(self.timer, "callback"):
				self.timer.callback.append(self.check)
			elif hasattr(self.timer.timeout, "get"):
				self.timer.timeout.get().append(self.check)
			else:
				self.timerConnection = self.timer.timeout.connect(self.check)  # keep reference, otherwise the connection is dropped
			self.timer.start(self.CHECK, False)
			self.check()

	def loadedAnew(self):  # A file of the module stays open: reading it fails once that module is gone, even when the next one is there already.
		if self.module:
			try:
				self.module.seek(0)
				self.module.read()
				return False
			except (IOError, OSError):
				self.module.close()
				self.module = None
		try:
			self.module = open(join(self.PARAMETERS, "enabled"), "rb", 0)  # Unbuffered, so that every read asks the module.
		except (IOError, OSError):  # Module not loaded.
			pass
		return self.module is not None

	def check(self):  # Only a module loaded anew gets the settings, a parameter set by hand stays.
		if self.loadedAnew():
			for element, parameter in self.parameters:
				want = self.text(element.value)
				have = readLine(join(self.PARAMETERS, parameter)).strip()
				if have and have != want:
					print("[DmxcsaMonitor] dmxcsa {0} is {1}, set to {2}".format(parameter, have, want))
					self.write(parameter, want)


dmxcsaConfig = DmxcsaConfig()


class Layout(object):
	# Positions on a 1280x720 canvas, scaled to the desktop.
	SUBTITLE = (72, 99, 400, 22)
	HISTORY_TITLE = (70, 516, 300, 22)
	PILL = (980, 60, 240, 40)
	BOXINFO = (760, 108, 460, 22)
	SYSINFO = (600, 130, 620, 18)
	RING_CENTER = (230, 300)
	RING_RADIUS = 125
	RING_DOTS = 48
	RING_DOT = 15
	PERCENT = (115, 255, 230, 60)
	RING_TITLE = (115, 316, 230, 22)
	PACKETS = (95, 343, 270, 24)
	LIVE = (60, 458, 340, 30)
	SERVICE = (420, 146, 800, 40)
	SUBLINE = (420, 186, 800, 26)
	ECM = (420, 302, 800, 20)
	CHAIN_X = 420
	CHAIN_Y = 228
	CHAIN_WIDTH = 165
	CHAIN_GAP = 40
	ROWS_X = 420
	ROWS_Y = 330
	ROWS_DX = 410
	ROWS_DY = 56
	HISTORY_Y = 520
	HISTORY_X0 = 70
	HISTORY_X1 = 1220
	HISTORY = 30
	HISTORY_HEIGHT = 38
	TEST = (72, 600, 1148, 26)
	LEGEND_RIGHT = 1219
	LEGEND_Y = 517
	LEGEND_BOX = 11
	LEGEND = ((_("no data"), 0x3d3d42), (_("ok"), COLORS["g"]), (_("warning"), COLORS["a"]), (_("disturbance"), COLORS["r"]))
	CHAIN_TITLES = (_("Tuner"), "dmxcsa", _("Shadow"), _("Video/Audio"))
	ROW_TITLES = (_("BITRATE"), _("PACKETS/S"), _("DATA"), _("TOTAL PACKETS"), _("ERRORS"), _("DELAY"))
	KEYS_Y = 642
	KEYS = (("key_red", 0xe11423, 60), ("key_green", 0x46d778, 280), ("key_yellow", 0xf4c400, 500), ("key_blue", 0x3c78f0, 720))
	AUTHOR = (900, 642, 320, 24)

	def __init__(self):
		width = getDesktop(0).size().width()
		self.factor, self.suffix = (16.0 / 9.0, "wqhd") if width >= 2500 else (4.0 / 3.0, "fhd") if width >= 1900 else (8.0 / 9.0, "hd")

	def scale(self, value):
		return int(round(value * self.factor))

	def window(self, width, height):
		desktop = getDesktop(0).size()
		return max(0, (desktop.width() - self.scale(width)) // 2), max(0, (desktop.height() - self.scale(height)) // 2)

	def chainX(self, index):
		return self.CHAIN_X + index * (self.CHAIN_WIDTH + self.CHAIN_GAP)

	def rowXY(self, index):
		return self.ROWS_X + index % 2 * self.ROWS_DX, self.ROWS_Y + index // 2 * self.ROWS_DY

	def keys(self, count):  # The colour keys of the windows for texts and settings.
		skin = []
		for name, color, x in self.KEYS[:count]:
			skin.append("<widget name=\"{5}box\" position=\"{0},{1}\" size=\"{2},{3}\" backgroundColor=\"#00{4:06x}\" zPosition=\"1\" />".format(self.scale(x - 30), self.scale(524), self.scale(16), self.scale(16), color, name))
			skin.append("<widget source=\"{0}\" render=\"Label\" position=\"{1},{2}\" size=\"{3},{4}\" font=\"Regular;{5}\" foregroundColor=\"#00ffffff\" backgroundColor=\"#000a0a0c\" transparent=\"1\" valign=\"center\" zPosition=\"2\" />".format(name, self.scale(x - 6), self.scale(518), self.scale(190), self.scale(28), self.scale(20)))
		return skin

	def historyX(self, index):
		width = (self.HISTORY_X1 - self.HISTORY_X0) / float(self.HISTORY)
		return self.HISTORY_X0 + index * width, width

	def ringXY(self, index):
		angle = radians(index * 360.0 / self.RING_DOTS - 90)
		return self.RING_CENTER[0] + self.RING_RADIUS * cos(angle), self.RING_CENTER[1] + self.RING_RADIUS * sin(angle)


class DmxcsaStatus(object):
	PROC = "/proc/dmxcsa"
	MODULE = "/sys/module/dmxcsa"
	COUNTERS = ("scrambled", "descrambled", "noKey", "pesBad", "writeErrors", "dropped")

	def readFile(self, path):
		try:
			with open(path) as fd:
				text = fd.read()
		except (IOError, OSError):
			text = None
		return text

	def read(self):
		text = self.readFile(self.PROC)
		status = None if text is None else self.parse(text)
		if status:
			status["events"] = tuple(self.lastLine(join(self.MODULE, x)) for x in ("latecw", "badcw"))
		return status

	def readEcm(self):  # Reader and ECM time from the ecm.info of the softcam, (None, None) without one.
		for path in ("/tmp/ecm.info", "/tmp/.oscam/ecm.info", "/var/tmp/.oscam/ecm.info", "/tmp/.ncam/ecm.info", "/var/tmp/.ncam/ecm.info", "/var/tmp/ecm.info"):
			text = self.readFile(path)
			if text is not None:
				break
		else:
			return None, None
		found = search(r"(?im)^\s*ecm\s*time\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)", text)
		milliseconds = None
		if found:
			value = float(found.group(1))
			milliseconds = int(round(value * 1000 if "." in found.group(1) else value))  # In ms, or in seconds with a decimal point.
		found = search(r"(?im)^\s*(?:reader|from)\s*:\s*(\S.*?)\s*$", text)
		return (found.group(1) if found else None), milliseconds

	def lastLine(self, path):
		lines = (self.readFile(path) or "").strip().splitlines()
		return lines[-1] if lines else ""

	def readLogs(self):
		parts = []
		for name, title in (("latecw", _("Late CWs")), ("badcw", _("Wrong CWs")), ("drops", _("Dropouts"))):
			text = self.readFile(join(self.MODULE, name))
			if text is None:
				text = _("not available")
			text = text.strip() or _("none")
			parts.append("{0} ({1})\n{2}".format(title, name, text))
		return "\n\n".join(parts)

	def parse(self, text):
		status = {"enabled": False, "active": False, "source": "", "target": "", "delay": "", "delayMs": "", "algo": "", "keys": "", "video": "", "cpu": None, "writes": 0}
		for counter in self.COUNTERS:
			status[counter] = 0
		version = readLine(join(self.MODULE, "version")).strip()
		if not version:
			found = search(r"^\s*dmxcsa\s+(\S+)", text)
			version = found.group(1) if found else ""
		status["version"] = sub(r"\s+", "-", version)
		found = search(r"\n\s*state\s+([^\n]+)", text)
		state = found.group(1).strip() if found else ""
		active = bool(match(r"active(?:[\s,]|$)", state))
		status["enabled"] = active or "enabled" in state
		chain = search(r"(demux\d+)\s+descrambled\s*->\s*(demux\d+)(?:\s*\((dvr\d+)\))?\s*->\s*decoder", state)
		if chain:
			status["active"] = True
			status["source"] = chain.group(1)
			status["target"] = chain.group(3) or chain.group(2)
		else:
			flowing = bool(search(r"->\s*descrambled", text)) or bool(search(r"CSA-ALT\b[^\n]*?[1-9]\d*\s*/\s*\d+", text))
			status["active"] = active or (status["enabled"] and (flowing or "descrambled" in state or "-> decoder" in state))
			found = search(r"(demux\d+)", state)
			if found:
				status["source"] = found.group(1)
			found = search(r"\bdvr\d+", state)
			if found:
				status["target"] = found.group(0)
		full = text
		found = search(r"\nthis service:[^\n]*(?:\n(?:[ \t][^\n]*)?)*", text)
		service = found.group(0) if found else ""
		found = search(r"(?m)^\s*load\s+(\d+(?:\.\d+)?)\s*%", text)
		if found:  # The module's share of all cores in the last second.
			status["cpu"] = float(found.group(1))
		else:  # Up to 2.0.1 only its share of one core over this service.
			found = search(r"cpu\s+(\d+(?:\.\d+)?)\s*%\s*of a core", service.split("\n", 2)[1] if service else "")
			if found:
				status["cpu"] = float(found.group(1))
		if service:  # The counters of the running service come first.
			head = full.split("\nthis service:", 1)[0]
			text = "{0}\n{1}".format(service, head)
		found = search(r"\n\s*video\s+(\d+)x(\d+)\s+(interlaced|progressive)?[^\n]*?(\d+(?:\.\d+)?)\s*fps", service or full)
		if found:
			status["video"] = "{0}{1}{2}".format(found.group(2), 'i' if found.group(3) == 'interlaced' else 'p', found.group(4).split('.')[0])
		packets = search(r"(\d+)\s+scrambled,\s*(\d+)\s+descrambled,\s*(\d+)\s+without key", text)
		if packets:
			status["scrambled"], status["descrambled"], status["noKey"] = (int(x) for x in packets.groups())
		pes = search(r"pes starts\s+(\d+)\s+ok,\s*(\d+)\s+bad", text)
		if pes:
			status["pesBad"] = int(pes.group(2))
		io = search(r"(\d+)\s+write errors", text)
		if io:
			status["writeErrors"] = int(io.group(1))
		writes = search(r"(\d+)\s+writes", service)
		if writes:  # To the decoder, by the running service only.
			status["writes"] = int(writes.group(1))
		line = search(r"\n\s*line\s+(\d+)\s+of\s+(\d+)\s*KB,\s*(\d+)\s+dropped", text)
		if line:
			status["dropped"] = int(line.group(3))
		else:
			line = search(r"(\d+)\s+dropped", text)
			if line:
				status["dropped"] = int(line.group(1))
		# Snapshots only compare when their counters come from the same section.
		status["sections"] = tuple(None if x is None else bool(service and x.start() < len(service)) for x in (packets, pes, io, line))
		found = search(r"\n\s*delay\s+(\d+)\s*ms(?:\s*\(([^)]+)\))?", text)  # A fixed delay has no "(automatic)".
		if found:
			status["delayMs"] = found.group(1)
			status["delay"] = (found.group(2) or "fixed").strip()
		else:
			found = search(r"delay\s+(automatic|off|\d+\s*ms)", text)
			if found:
				status["delay"] = found.group(1).strip()
		found = search(r"\b(CSA-ALT|CSA|AES|DES)\b", text) or search(r"\b(CSA-ALT|CSA|AES|DES)\b", full)
		if found:
			status["algo"] = found.group(1)
		found = search(r"words\s+even\s+(\d+),\s*odd\s+(\d+)", text)
		if found:
			status["keys"] = " ".join(x for x, count in (("even", found.group(1)), ("odd", found.group(2))) if int(count))
		if not status["keys"]:
			found = search(r"CSA[- ]?ALT\s+(even\+odd|even|odd)", full)
			if found:
				status["keys"] = found.group(1).replace("+", " ")
		if not status["source"]:
			found = search(r"filters\s+(demux\d+)", text) or search(r"filters\s+(demux\d+)", full)
			if found:
				status["source"] = found.group(1)
		return status

	def cpuTotal(self):
		try:
			ticks = [int(x) for x in readLine("/proc/stat").split()[1:8]]
			result = (sum(ticks), ticks[3] + ticks[4])
		except (IndexError, ValueError):
			result = (None, None)
		return result

	def ramFree(self):
		result = None
		for line in readLines("/proc/meminfo"):
			if line.startswith("MemAvailable:"):
				result = int(line.split()[1]) * 1024
				break
		return result


dmxcsaStatus = DmxcsaStatus()


class Format(object):
	@staticmethod
	def thousands(number):
		return "{0:,}".format(int(number)).replace(",", ".")

	@staticmethod
	def percent(part, total):
		return 100.0 * part / total if total > 0 else None

	@staticmethod
	def percentText(value):
		if value is None:
			result = "–"
		elif value >= 99.995:
			result = "100,00"
		else:
			result = "{0:.2f}".format(min(value, 99.99)).replace(".", ",")
		return result

	@staticmethod
	def size(count):
		result = "{0} B".format(count)
		for unit, base, digits in (("GB", 1 << 30, 2), ("MB", 1 << 20, 1), ("KB", 1024, 1)):
			if count >= base:
				result = "{0:.{1}f} {2}".format(count / float(base), digits, unit).replace(".", ",")
				break
		return result

	@staticmethod
	def growth(count):
		if count <= 0:
			result = ""
		elif count >= 1 << 20:
			result = "+{0:.1f} MB".format(count / float(1 << 20)).replace(".", ",")
		elif count >= 1024:
			result = "+{0} KB".format(count // 1024)
		else:
			result = "+{0} B".format(count)
		return result


class Evaluation(object):
	RECENT = 10  # Ticks the status pill looks back on.
	HOLD = 2  # Quiet ticks before a service counts as ended.
	BLOCK = 1  # Ticks in one history block.
	SHORT = 0.5  # Seconds, a tick sooner than that after the last one says nothing about a standstill.
	WORSE = "-gar"

	def __init__(self, size):
		self.size = size
		self.previous = None
		self.previousTime = None
		self.interval = None
		self.history = ["-"] * size  # Written from right to left.
		self.cursor = size - 1
		self.last = None  # The block written last, it gets the frame.
		self.blockTicks = 0
		self.recent = []
		self.live = None
		self.delta = {}
		self.hold = 0

	def update(self, status):
		now = time()
		self.interval = now - self.previousTime if self.previousTime else None
		self.previousTime = now
		self.live = None
		self.delta = {}
		state = "-"
		waiting = False
		previous = self.previous
		if status and previous and status["version"] == previous["version"] and status["sections"] == previous["sections"] and status["scrambled"] >= previous["scrambled"] and status["descrambled"] >= previous["descrambled"]:
			self.delta = {x: max(0, status[x] - previous[x]) for x in DmxcsaStatus.COUNTERS}
			events = status.get("events") != previous.get("events")  # A new late or wrong control word.
			if not status["active"] and status["enabled"] and self.delta["descrambled"]:
				status["active"] = True
			if status["active"]:
				self.hold = self.HOLD
			elif status["enabled"] and self.hold > 0:
				self.hold -= 1
				status["active"] = True
			if status["active"] and self.delta["scrambled"]:
				self.live = Format.percent(self.delta["descrambled"], self.delta["scrambled"])
				state = "r" if self.delta["writeErrors"] or self.delta["dropped"] or self.live < 95.0 else "a" if self.delta["noKey"] or events else "g"
			elif status["active"]:  # Nothing for the decoder any more: the module waits for a late CW, a block without data.
				waiting = bool(previous["writes"]) and status["writes"] == previous["writes"] and self.interval > self.SHORT
				state = "a" if events else "-" if waiting else "g"
		else:
			self.hold = 0
		self.previous = status
		if not (status and status["active"]):  # Nothing descrambled: the bar and its frame stand still, from the start on the first block.
			if self.last is None:
				self.last = self.cursor
			self.recent = []
		elif self.interval is not None and (state != "-" or waiting):  # The first tick, and the one of a switch, have nothing to compare with yet.
			self.recent = (self.recent + [state])[-self.RECENT:]
			current = self.history[self.cursor] if self.blockTicks else "-"
			self.history[self.cursor] = max(current, state, key=self.WORSE.index)
			self.blockTicks += 1
			if self.blockTicks == self.BLOCK:
				self.blockTicks = 0
				self.last = self.cursor
				self.cursor = (self.cursor - 1) % self.size

	def state(self, status):
		if status is None:
			result = ("d", _("NOT LOADED"))
		elif not status["enabled"]:
			result = ("d", _("DISABLED"))
		elif not status["active"]:
			result = ("d", _("NOT ACTIVE"))
		elif "r" in self.recent:
			result = ("r", _("DISTURBANCE"))
		elif "a" in self.recent:
			result = ("a", _("WARNING"))
		else:
			result = ("g", _("NO ERRORS"))
		return result


class DmxcsaText(Screen):
	def __init__(self, session, title, text):
		layout = Layout()
		scale = layout.scale
		x, y = layout.window(1000, 560)
		skin = ["""<screen name="DmxcsaText" position="{0},{1}" size="{2},{3}" flags="wfNoBorder" backgroundColor="#000a0a0c">
			<widget name="header" position="{4},{5}" size="{6},{7}" font="Regular;{8}" foregroundColor="#00e11423" backgroundColor="#000a0a0c" />
			<widget name="text" position="{9},{10}" size="{11},{12}" font="Regular;{13}" foregroundColor="#00f5f5f5" backgroundColor="#000a0a0c" />
			<widget name="help" position="{14},{15}" size="{16},{17}" font="Regular;{18}" foregroundColor="#0096969b" backgroundColor="#000a0a0c" halign="right" />""".format(x, y, scale(1000), scale(560), scale(30), scale(20), scale(940), scale(40), scale(28), scale(30), scale(75), scale(940), scale(415), scale(17), scale(490), scale(520), scale(480), scale(28), scale(15))]
		skin.extend(layout.keys(2))
		skin.append("</screen>")
		self.skin = "\n".join(skin)
		Screen.__init__(self, session)
		self.setTitle(title)
		self.texts = (sub(r"\bcw=[0-9A-Fa-f]+", lambda x: "cw={0}".format("*" * (len(x.group(0)) - 3)), text), text)  # Without and with the CWs.
		self.showCws = False
		self.pages = []
		self["header"] = Label(title)
		self["text"] = ScrollLabel(self.texts[0])
		self["help"] = Label("{0}  ·  {1}".format(_("UP/DOWN scroll"), _("OK/EXIT close")))
		self["key_red"] = StaticText(_("Close"))
		self["key_green"] = StaticText(_("Show CWs") if self.texts[0] != text else "")
		self["key_redbox"] = Label("")
		self["key_greenbox"] = Label("")
		self["actions"] = ActionMap(["OkCancelActions", "ColorActions", "DirectionActions"], {
			"ok": self.close,
			"cancel": self.close,
			"red": self.close,
			"green": self.toggleCws,
			"up": lambda: self.turn("pageUp"),
			"down": lambda: self.turn("pageDown"),
			"left": lambda: self.turn("pageUp"),
			"right": lambda: self.turn("pageDown")
		}, -1)
		self.onLayoutFinish.append(self.layoutFinished)

	def layoutFinished(self):
		if not self["key_green"].getText():
			self["key_greenbox"].hide()

	def turn(self, direction):
		self.pages.append(direction)
		getattr(self["text"], direction)()

	def toggleCws(self):
		if self["key_green"].getText():
			self.showCws = not self.showCws
			self["key_green"].setText(_("Hide CWs") if self.showCws else _("Show CWs"))
			self["text"].setText(self.texts[self.showCws])
			for direction in self.pages:  # A new text starts at its top, go back to the same place.
				getattr(self["text"], direction)()


class DmxcsaSettings(Screen):
	ROWS_Y = 80
	ROW_HEIGHT = 48

	def __init__(self, session):
		layout = Layout()
		scale = layout.scale
		self.entries = dmxcsaConfig.setup()
		self.rows = self.entries + [(dmxcsaConfig.test, _("Test: next CW"), _("The next CW arrives late or wrong (BAD) once. Yellow starts the test, the monitor shows the effect."))]
		x, y = layout.window(1000, 560)
		label = '<widget name="%s" position="%d,%d" size="%d,%d" font="Regular;%d" foregroundColor="#00%06x" backgroundColor="#000a0a0c" transparent="1" halign="%s" valign="center" noWrap="1" zPosition="2" />'
		skin = ["<screen name=\"DmxcsaSettings\" position=\"{0},{1}\" size=\"{2},{3}\" flags=\"wfNoBorder\" backgroundColor=\"#000a0a0c\">".format(x, y, scale(1000), scale(560))]
		skin.append("<widget name=\"header\" position=\"{0},{1}\" size=\"{2},{3}\" font=\"Regular;{4}\" foregroundColor=\"#00e11423\" backgroundColor=\"#000a0a0c\" />".format(scale(30), scale(20), scale(940), scale(40), scale(28)))
		skin.append("<widget name=\"cursor\" position=\"{0},{1}\" size=\"{2},{3}\" backgroundColor=\"#00{4:06x}\" zPosition=\"1\" />".format(scale(30), scale(self.ROWS_Y), scale(940), scale(self.ROW_HEIGHT - 6), COLORS["d"]))
		skin.append("<eLabel position=\"{0},{1}\" size=\"{2},{3}\" backgroundColor=\"#00{4:06x}\" zPosition=\"1\" />".format(scale(30), scale(self.rowY(len(self.entries)) - 10), scale(940), max(1, scale(1)), GREY))
		for index in range(len(self.rows)):
			y = self.rowY(index)
			skin.append(label % ("name{0}".format(index), scale(46), scale(y), scale(560), scale(self.ROW_HEIGHT - 6), scale(21), WHITE, "left"))
			skin.append(label % ("value{0}".format(index), scale(614), scale(y), scale(340), scale(self.ROW_HEIGHT - 6), scale(21), WHITE, "right"))
		skin.append("<widget name=\"description\" position=\"{0},{1}\" size=\"{2},{3}\" font=\"Regular;{4}\" foregroundColor=\"#00{5:06x}\" backgroundColor=\"#000a0a0c\" />".format(scale(30), scale(self.rowY(len(self.rows)) + 10), scale(940), scale(150), scale(17), GREY))
		skin.extend(layout.keys(3))
		skin.append("<widget name=\"help\" position=\"{0},{1}\" size=\"{2},{3}\" font=\"Regular;{4}\" foregroundColor=\"#00{5:06x}\" backgroundColor=\"#000a0a0c\" halign=\"right\" />".format(scale(690), scale(520), scale(280), scale(28), scale(15), GREY))
		skin.append("</screen>")
		self.skin = "\n".join(skin)
		Screen.__init__(self, session)
		self.setTitle(_("dmxcsa Settings"))
		self.layout = layout
		self.index = 0
		self["header"] = Label(_("dmxcsa Settings"))
		self["cursor"] = Label("")
		self["description"] = Label("")
		self["help"] = Label("{0}  ·  {1}".format(_("UP/DOWN select"), _("LEFT/RIGHT change")))
		self["key_red"] = StaticText(_("Cancel"))
		self["key_green"] = StaticText(_("Save"))
		self["key_yellow"] = StaticText(_("Start test") if self.testable() else "")
		for name, color, x in Layout.KEYS[:3]:
			self["{0}box".format(name)] = Label("")
		for index, (element, title, description) in enumerate(self.rows):
			self["name{0}".format(index)] = Label(title)
			self["value{0}".format(index)] = Label(self.valueText(element))
		self["actions"] = ActionMap(["OkCancelActions", "ColorActions", "DirectionActions"], {
			"ok": self.keySave,
			"cancel": self.keyCancel,
			"red": self.keyCancel,
			"green": self.keySave,
			"yellow": self.keyTest,
			"up": lambda: self.select(-1),
			"down": lambda: self.select(1),
			"left": lambda: self.change(KEY_LEFT),
			"right": lambda: self.change(KEY_RIGHT)
		}, -1)
		self.onLayoutFinish.append(self.layoutFinished)

	def rowY(self, index):  # The test stands below a line of its own.
		return self.ROWS_Y + index * self.ROW_HEIGHT + (16 if index >= len(self.entries) else 0)

	def layoutFinished(self):
		if not self["key_yellow"].getText():
			self["key_yellowbox"].hide()
		self.select(0)

	def select(self, step):
		self.index = (self.index + step) % len(self.rows)
		self["cursor"].instance.move(ePoint(self.layout.scale(30), self.layout.scale(self.rowY(self.index))))
		for index in range(len(self.rows)):
			self["value{0}".format(index)].instance.setForegroundColor(gRGB(COLORS["g"] if index == self.index else WHITE))
			self["value{0}".format(index)].instance.invalidate()
		self["description"].setText(self.rows[self.index][2])

	def change(self, key):
		element = self.rows[self.index][0]
		element.handleKey(key)
		self["value{0}".format(self.index)].setText(self.valueText(element))

	def valueText(self, element):  # Images spell yes and no differently, some in lower case.
		value = element.value
		return (_("Yes") if value else _("No")) if value is True or value is False else element.getText()

	def keySave(self):
		for element, title, description in self.entries:
			element.save()
		configfile.save()
		self.close()

	def testable(self):  # Without a channel being descrambled the module would keep the test for a later one.
		status = dmxcsaStatus.read()
		return bool(status and status["active"])

	def keyTest(self):
		if self["key_yellow"].getText() and self.testable():
			dmxcsaConfig.write(DmxcsaConfig.TEST, dmxcsaConfig.test.value)
			self.keySave()

	def keyCancel(self):
		for element, title, description in self.entries:
			element.cancel()
		self.close()


class DmxcsaMonitor(Screen):
	IMAGES = join(dirname(__file__), "images")
	VERSION = "1.0.7"
	INTERVAL = 1000

	def __init__(self, session):
		self.layout = Layout()
		self.skin = self.buildSkin()
		Screen.__init__(self, session)
		self.setTitle(_("dmxcsa Monitor"))
		self.evaluation = Evaluation(Layout.HISTORY)
		self.cache = {}
		self.cpuPrevious = None
		for name in ("pill",) + tuple("ring{0}".format(x) for x in range(Layout.RING_DOTS)) + tuple("led{0}".format(x) for x in range(4)):
			self[name] = Pixmap()
		for name in ("subtitle", "historytitle", "pilltext", "boxinfo", "sysinfo", "percent", "packets", "live", "service", "subline", "ecm", "test") + tuple("node{0}".format(x) for x in range(4)) + tuple("value{0}".format(x) for x in range(6)) + tuple("extra{0}".format(x) for x in range(6)) + tuple("history{0}".format(x) for x in range(Layout.HISTORY)) + ("historyframe",):
			self[name] = Label("")
		self["ringtitle"] = Label(_("% descrambled"))
		for index, text in enumerate(Layout.CHAIN_TITLES):
			self["nodetitle{0}".format(index)] = Label(_(text) if index == 3 else text)
		for index, text in enumerate(Layout.ROW_TITLES):
			self["rowtitle{0}".format(index)] = Label(_(text))
		for index, (text, color) in enumerate(Layout.LEGEND):
			self["legend{0}".format(index)] = Label(_(text))
			self["legendbox{0}".format(index)] = Label("")
		self["subtitle"] = Label(_("Live descrambling"))
		self["historytitle"] = Label(_("LAST %d SECONDS") % (Layout.HISTORY * Evaluation.BLOCK * self.INTERVAL // 1000))
		self["author"] = Label("v{0}  ·  {1}".format(self.VERSION, _("by %s") % "keggy6893"))
		self["key_red"] = StaticText(_("Close"))
		self["key_green"] = StaticText(_("Details"))
		self["key_yellow"] = StaticText(_("Events"))
		self["key_blue"] = StaticText(_("Settings"))
		self["actions"] = ActionMap(["OkCancelActions", "ColorActions"], {
			"cancel": self.close,
			"red": self.close,
			"green": self.showProc,
			"yellow": self.showLogs,
			"blue": self.showSettings
		}, -1)
		self.timer = eTimer()
		# OpenATV/OpenPLi: callback, VTI/old images: timeout.get(), DreamOS 2.x: timeout.connect()
		if hasattr(self.timer, "callback"):
			self.timer.callback.append(self.tick)
		elif hasattr(self.timer.timeout, "get"):
			self.timer.timeout.get().append(self.tick)
		else:
			self.timerConnection = self.timer.timeout.connect(self.tick)  # keep reference, otherwise the connection is dropped
		self.onLayoutFinish.append(self.start)
		self.onClose.append(self.timer.stop)

	def buildSkin(self):
		layout = self.layout
		scale = layout.scale
		x, y = layout.window(1280, 720)
		bold = "Bold" if getFontFaces and "Bold" in getFontFaces() else "Regular"
		label = '<widget name="%s" position="%d,%d" size="%d,%d" font="Regular;%d" foregroundColor="#00%06x" backgroundColor="#00080809" transparent="1" halign="%s" valign="center" noWrap="1" zPosition="2" />'
		pixmap = '<widget name="%s" position="%d,%d" size="%d,%d" zPosition="%d" alphatest="blend" />'
		skin = ["<screen name=\"DmxcsaMonitor\" position=\"{0},{1}\" size=\"{2},{3}\" flags=\"wfNoBorder\" backgroundColor=\"#ff000000\">".format(x, y, scale(1280), scale(720))]
		skin.append("<ePixmap pixmap=\"{0}\" position=\"0,0\" size=\"{1},{2}\" zPosition=\"0\" alphatest=\"blend\" />".format(join(self.IMAGES, "bg_{0}.png".format(layout.suffix)), scale(1280), scale(720)))
		x, y, w, h = Layout.SUBTITLE
		skin.append(label % ("subtitle", scale(x), scale(y), scale(w), scale(h), scale(15), GREY, "left"))
		x, y, w, h = Layout.HISTORY_TITLE
		skin.append(label % ("historytitle", scale(x), scale(y), scale(w), scale(h), scale(14), GREY, "left"))
		x, y, w, h = Layout.PILL
		skin.append(pixmap % ("pill", scale(x), scale(y), scale(w), scale(h), 1))
		skin.append(label % ("pilltext", scale(x + 36), scale(y), scale(w - 50), scale(h), scale(20), WHITE, "center"))  # Centered in the room right of the dot.
		for name, (x, y, w, h), size, align in (("boxinfo", Layout.BOXINFO, 14, "right"), ("sysinfo", Layout.SYSINFO, 13, "right")):
			skin.append(label % (name, scale(x), scale(y), scale(w), scale(h), scale(size), GREY, align))
		for index in range(Layout.RING_DOTS):
			x, y = layout.ringXY(index)
			dot = Layout.RING_DOT
			skin.append(pixmap % ("ring{0}".format(index), scale(x - dot / 2.0), scale(y - dot / 2.0), scale(dot), scale(dot), 1))
		for name, (x, y, w, h), size, color in (("percent", Layout.PERCENT, 44, WHITE), ("packets", Layout.PACKETS, 15, COLORS["g"]), ("live", Layout.LIVE, 17, WHITE)):
			skin.append(label % (name, scale(x), scale(y), scale(w), scale(h), scale(size), color, "center"))
		x, y, w, h = Layout.RING_TITLE
		skin.append(label % ("ringtitle", scale(x), scale(y), scale(w), scale(h), scale(17), GREY, "center"))
		for name, (x, y, w, h), size, color in (("service", Layout.SERVICE, 27, WHITE), ("subline", Layout.SUBLINE, 16, GREY), ("ecm", Layout.ECM, 15, COLORS["g"]), ("test", Layout.TEST, 17, COLORS["a"])):
			skin.append(label % (name, scale(x), scale(y), scale(w), scale(h), scale(size), color, "left"))
		for index in range(4):
			x = layout.chainX(index)
			skin.append(label % ("node{0}".format(index), scale(x + 4), scale(Layout.CHAIN_Y + 8), scale(Layout.CHAIN_WIDTH - 8), scale(36), scale(19), WHITE, "center"))
			skin.append(pixmap % ("led{0}".format(index), scale(x + Layout.CHAIN_WIDTH - 18), scale(Layout.CHAIN_Y + 8), scale(10), scale(10), 2))
			skin.append(label % ("nodetitle{0}".format(index), scale(x + 4), scale(Layout.CHAIN_Y + 34), scale(Layout.CHAIN_WIDTH - 8), scale(20), scale(15), GREY, "center"))
		for index in range(6):
			x, y = layout.rowXY(index)
			skin.append(label % ("value{0}".format(index), scale(x + 16), scale(y + 16), scale(250), scale(30), scale(23), WHITE, "left"))
			skin.append(label % ("extra{0}".format(index), scale(x + 200), scale(y + 20), scale(180), scale(24), scale(14), GREY, "right"))
			skin.append((label % ("rowtitle{0}".format(index), scale(x + 17), scale(y), scale(360), scale(17), scale(14), GREY, "left")).replace("Regular;", bold + ";"))
		# The legend is lined up from the right once the widths of its texts are known.
		right = Layout.LEGEND_RIGHT
		for index in range(len(Layout.LEGEND) - 1, -1, -1):
			text, color = Layout.LEGEND[index]
			x = right - len(_(text)) * 9
			skin.append(label % ("legend{0}".format(index), scale(x), scale(Layout.LEGEND_Y), scale(200), scale(22), scale(15), GREY, "left"))
			skin.append("<widget name=\"legendbox{0}\" position=\"{1},{2}\" size=\"{3},{3}\" backgroundColor=\"#00{4:06x}\" zPosition=\"2\" />".format(index, scale(x - 6 - Layout.LEGEND_BOX), scale(Layout.LEGEND_Y + 5), scale(Layout.LEGEND_BOX), color))
			right = x - 6 - Layout.LEGEND_BOX - 14
		frame = max(2, scale(2))
		self.framePositions = []
		for index in range(Layout.HISTORY):
			x, w = layout.historyX(index)
			x, y, w, h = scale(x + 2), scale(Layout.HISTORY_Y + 70 - Layout.HISTORY_HEIGHT), max(2, scale(w - 6)), scale(Layout.HISTORY_HEIGHT)
			skin.append("<widget name=\"history{0}\" position=\"{1},{2}\" size=\"{3},{4}\" backgroundColor=\"#002d2d32\" zPosition=\"2\" />".format(index, x, y, w, h))
			self.framePositions.append((x - frame, y - frame))
		skin.append("<widget name=\"historyframe\" position=\"{0},{1}\" size=\"{2},{3}\" backgroundColor=\"#00ffffff\" zPosition=\"1\" />".format(self.framePositions[0][0], self.framePositions[0][1], w + 2 * frame, h + 2 * frame))
		for name, color, x in Layout.KEYS:
			skin.append("<eLabel position=\"{0},{1}\" size=\"{2},{3}\" backgroundColor=\"#00{4:06x}\" zPosition=\"1\" />".format(scale(x), scale(Layout.KEYS_Y + 4), scale(16), scale(16), color))
			skin.append("<widget source=\"{0}\" render=\"Label\" position=\"{1},{2}\" size=\"{3},{4}\" font=\"Regular;{5}\" foregroundColor=\"#00ffffff\" backgroundColor=\"#00080809\" transparent=\"1\" valign=\"center\" zPosition=\"2\" />".format(name, scale(x + 24), scale(Layout.KEYS_Y - 2), scale(190), scale(28), scale(20)))
		x, y, w, h = Layout.AUTHOR
		skin.append(label % ("author", scale(x), scale(y), scale(w), scale(h), scale(14), GREY, "right"))
		skin.append("</screen>")
		return "\n".join(skin)

	def layoutLegend(self):
		scale = self.layout.scale
		right = scale(Layout.LEGEND_RIGHT)
		for index in range(len(Layout.LEGEND) - 1, -1, -1):
			x = right - self["legend{0}".format(index)].instance.calculateSize().width()
			self["legend{0}".format(index)].instance.move(ePoint(x, scale(Layout.LEGEND_Y)))
			self["legendbox{0}".format(index)].instance.move(ePoint(x - scale(6 + Layout.LEGEND_BOX), scale(Layout.LEGEND_Y + 5)))
			right = x - scale(6 + Layout.LEGEND_BOX + 14)

	def start(self):
		try:
			self.layoutLegend()
		except Exception:  # An image without calculateSize keeps the estimate.
			print_exc()
		self["boxinfo"].setText(imageInfo.text())
		self.tick()
		self.timer.start(self.INTERVAL, False)

	def tick(self):
		try:
			self.update()
		except Exception:  # A changed status format must not take enigma2 down.
			print_exc()

	def setPixmap(self, widget, name):
		if self.cache.get(widget) != name:
			self.cache[widget] = name
			self[widget].instance.setPixmapFromFile(join(self.IMAGES, "{0}_{1}.png".format(name, self.layout.suffix)))

	def setText(self, widget, text):
		if self.cache.get("text{0}".format(widget)) != text:
			self.cache["text{0}".format(widget)] = text
			self[widget].setText(text)

	def setColor(self, widget, color, background=False):
		key = "{0}{1}".format('background' if background else 'foreground', widget)
		if self.cache.get(key) != color:
			self.cache[key] = color
			instance = self[widget].instance
			if background:
				instance.setBackgroundColor(gRGB(color))
			else:
				instance.setForegroundColor(gRGB(color))
			instance.invalidate()

	def serviceName(self):
		service = self.session.nav.getCurrentService()
		info = service and service.info()
		name = info.getName() if info else ""
		# The emphasis marks of DVB names, under Python 2 as their UTF-8 bytes, a lone byte of which breaks the name.
		for mark in ("\xc2\x86", "\xc2\x87", "\x86", "\x87"):
			name = name.replace(mark, "")
		return name.strip()

	def update(self):
		status = dmxcsaStatus.read()
		evaluation = self.evaluation
		evaluation.update(status)
		color, text = evaluation.state(status)
		self.setPixmap("pill", "pill_{0}".format(color))
		self.setText("pilltext", text)
		self.setColor("pilltext", COLORS[color] if color != "d" else 0xb4b4b8)
		self.setText("service", self.serviceName() or "–")
		active = bool(status and status["active"])
		if status is None:
			self.setText("subline", _("dmxcsa is not loaded"))
			for index in range(Layout.RING_DOTS):
				self.setPixmap("ring{0}".format(index), "dot_d")
			for widget, value in (("percent", "–"), ("packets", ""), ("live", "")):
				self.setText(widget, value)
			for index in range(6):
				self.setText("value{0}".format(index), "–")
				self.setText("extra{0}".format(index), "")
			nodes = ("–", _("off"), "–", _("Decoder"))
		else:
			self.updateCounters(status, color, active)
			nodes = (status["source"] or "–", status["algo"] or "CSA", status["target"] or "–", _("Decoder")) if active else ("–", _("ready") if status["enabled"] else _("off"), "–", _("Decoder"))
		for index, node in enumerate(nodes):
			self.setText("node{0}".format(index), node)
			self.setPixmap("led{0}".format(index), "led_{0}".format((color if color != 'd' else 'g') if active else 'd'))
		for index, state in enumerate(evaluation.history):
			self.setColor("history{0}".format(index), COLORS[state], background=True)
		if evaluation.last is None:
			self["historyframe"].hide()
		else:
			self["historyframe"].instance.move(ePoint(*self.framePositions[evaluation.last]))
			self["historyframe"].show()
		self.updateEcm(active)
		self.updateTest()
		self.updateSystem(status)

	def updateTest(self):
		waiting = dmxcsaConfig.testWaiting()
		self.setText("test", "" if not waiting else _("Test: next CW will be wrong ...") if waiting == "bad" else _("Test: next CW comes %s ms late ...") % waiting)

	def updateEcm(self, active):  # Only while dmxcsa descrambles, the file of a channel before can stay behind.
		reader, milliseconds = dmxcsaStatus.readEcm() if active else (None, None)
		parts = []
		if reader:
			parts.append("Reader: {0}".format(reader))
		if milliseconds is not None:
			parts.append("ECM: {0} ms".format(milliseconds))
		self.setText("ecm", "  ·  ".join(parts))
		self.setColor("ecm", COLORS["g" if milliseconds is None or milliseconds < 500 else "a" if milliseconds < 1500 else "r"])

	def updateCounters(self, status, color, active):
		delta = self.evaluation.delta
		hint = ""
		if delta.get("noKey", 0) > 3:
			hint = "   ·   {0}".format(_('packets without CW'))
		elif delta.get("writeErrors", 0):
			hint = "   ·   {0}".format(_('write errors'))
		parts = ["dmxcsa {0}".format(status['version'] or '?'), status["algo"] or "–", "{0}: {1}".format(_('CWs'), ' + '.join(status['keys'].split()) or '–'), _("ACTIVE") if active else _("READY")]
		if active and status["video"]:
			parts.append(status["video"])
		self.setText("subline", "{0}{1}".format('   ·   '.join(parts), hint))
		percent = Format.percent(status["descrambled"], status["scrambled"])
		ringColor = color if color in ("a", "r") else "g" if percent is None or percent >= 99.9 else "a" if percent >= 98.0 else "r"
		lit = 0 if percent is None else max(1 if percent > 0 else 0, int(round(Layout.RING_DOTS * percent / 100.0)))
		for index in range(Layout.RING_DOTS):
			self.setPixmap("ring{0}".format(index), "dot_{0}".format(ringColor if index < lit else 'd'))
		self.setText("percent", Format.percentText(percent))
		self.setText("packets", "{0} / {1}".format(Format.thousands(status['descrambled']), Format.thousands(status['scrambled'])) if status["scrambled"] else _("0 scrambled packets"))
		self.setColor("packets", COLORS[ringColor])
		self.setText("live", "LIVE {0} s:  {1} %".format(self.INTERVAL // 1000, Format.percentText(self.evaluation.live)) if self.evaluation.live is not None else "LIVE {0} s:  –".format(self.INTERVAL // 1000))
		interval = self.evaluation.interval or self.INTERVAL / 1000.0
		if interval < 0.3 or interval > 30:
			interval = self.INTERVAL / 1000.0
		packets = delta.get("descrambled", 0)
		if active and "descrambled" in delta:
			mbit = "{0:.1f}".format(packets * 188 * 8.0 / interval / 1e6).replace(".", ",")
			rate = ("{0} Mbit/s".format(mbit), "")
			perSecond = ("{0} /s".format(Format.thousands(int(round(packets / interval)))), "")
		else:
			rate = perSecond = ("–", "")
		errors = status["writeErrors"] + status["dropped"]
		if delta.get("writeErrors", 0) or delta.get("dropped", 0):
			errorText, errorColor = _("disturbance now"), COLORS["r"]
		else:
			errorText, errorColor = _("none") if errors == 0 else _("in total"), COLORS["g"]
		mode = status["delay"].lower()
		if status["delayMs"]:
			delay = ("{0} ms".format(status['delayMs']), _("automatic") if "auto" in mode else _("fixed"))
		elif "auto" in mode:
			delay = (_("Automatic"), "")
		elif mode in ("off", "0"):
			delay = (_("Off"), "")
		else:
			delay = (status["delay"][:20] or "–", "")
		values = (
			(rate[0], rate[1], COLORS["g"], GREY),
			(perSecond[0], perSecond[1], COLORS["g"], GREY),
			(Format.size(status["descrambled"] * 188), Format.growth(packets * 188), WHITE, COLORS["g"]),
			(Format.thousands(status["descrambled"]), _("descrambled"), COLORS["g"], COLORS["g"]),
			(Format.thousands(errors), errorText, errorColor, errorColor),
			(delay[0], delay[1], WHITE, GREY)
		)
		for index, (value, extra, valueColor, extraColor) in enumerate(values):
			self.setText("value{0}".format(index), value)
			self.setText("extra{0}".format(index), extra)
			self.setColor("value{0}".format(index), valueColor)
			self.setColor("extra{0}".format(index), extraColor)

	def updateSystem(self, status):
		total, idle = dmxcsaStatus.cpuTotal()
		ram = dmxcsaStatus.ramFree()
		cpuText = "–"
		moduleText = "{0:.1f} %".format(status["cpu"]).replace(".", ",") if status and status["cpu"] is not None else "–"
		if self.cpuPrevious and total is not None:
			elapsed = total - self.cpuPrevious[0]
			if elapsed > 0:
				cpuText = "{0} %".format(int(round(100.0 * (elapsed - (idle - self.cpuPrevious[1])) / elapsed)))
		self.cpuPrevious = (total, idle) if total is not None else None
		parts = ["CPU {0}".format(cpuText), "dmxcsa {0}".format(moduleText)]
		if ram is not None:
			parts.append(_("RAM %s free") % Format.size(ram))
		self.setText("sysinfo", "   ·   ".join(parts))

	def showProc(self):
		text = dmxcsaStatus.readFile(DmxcsaStatus.PROC)
		self.session.open(DmxcsaText, "{0}  ·  /proc/dmxcsa".format(_("Details")), text if text is not None else _("dmxcsa is not loaded."))

	def showLogs(self):
		self.session.open(DmxcsaText, "{0}  ·  /sys/module/dmxcsa".format(_("Events")), dmxcsaStatus.readLogs())

	def showSettings(self):
		self.session.open(DmxcsaSettings)
