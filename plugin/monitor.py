# -*- coding: utf-8 -*-
# Python 2.7 compatible (VTI) and Python 3.
from math import cos, radians, sin
from os import listdir, stat, sysconf, times, uname
from os.path import dirname, exists, join
from re import findall, match, search, sub
from time import strftime, time
from traceback import print_exc

from enigma import ePoint, eServiceCenter, eServiceReference, eSize, eTimer, getDesktop, gRGB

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
try:  # The streams of the box, not in every image.
	from enigma import eStreamServer
except ImportError:
	eStreamServer = None

from . import _

COLORS = {"g": 0x46d778, "a": 0xf0b428, "r": 0xe11423, "d": 0x2d2d32, "-": 0x2d2d32}
WHITE = 0xf5f5f5
GREY = 0x96969b
SECOND_COLORS = {"g": 0x12502a, "a": 0x5a420a, "r": 0xffd2d2, "d": 0x6e6e74, "-": 0x6e6e74}  # The second in a block of the bar, readable on its colour.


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
	TEST_SHOWN = 5  # Seconds the monitor shows a test started, the module often takes it before the next tick.

	def __init__(self):
		self.entries = []
		self.parameters = []
		self.test = None
		self.module = None
		self.timer = None
		self.started = (None, 0)  # The test started last and when.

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
			if hasattr(config.softcsa, "notifications"):  # Of the image or of notify.py, missing where neither can show them.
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
			return True
		except (IOError, OSError):  # Module not loaded, without this parameter or refusing the value.
			return False

	def startTest(self, target=None):  # Only the service of the page shown, a module without that tests the next one.
		value = "{0}@{1}".format(self.test.value, target) if target else self.test.value
		if not (target and self.write(self.TEST, value)):
			self.write(self.TEST, self.test.value)
			value = self.test.value
		self.started = (value, time())

	def testWaiting(self):  # The test the module still has to do as "bad" or ms and the demux it is for, a test just started for a few seconds anyway.
		waiting = readLine(join(self.PARAMETERS, self.TEST)).strip()
		value, since = self.started
		waiting = waiting or (value if value and time() - since < self.TEST_SHOWN else "")
		test, target = (waiting.split("@", 1) + [None])[:2]
		return test, target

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
	HISTORY_TITLE = (70, 528, 300, 22)
	PILL = (980, 60, 240, 40)
	BOXINFO = (760, 114, 460, 22)
	CLOCK = 62  # Its width at the right of the line of the box, until the real one is known.
	SYSINFO = (600, 136, 620, 18)
	RING_CENTER = (230, 300)
	RING_RADIUS = 125
	RING_DOTS = 48
	RING_DOT = 15
	PERCENT = (115, 255, 230, 60)
	RING_TITLE = (115, 316, 230, 22)
	PACKETS = (95, 343, 270, 24)
	LIVE = (60, 458, 340, 30)
	SERVICE = (420, 139, 530, 40)  # Left of the system line.
	PAGE = (450, 60, 510, 40)  # Between the title and the status pill.
	PAGE_ARROWS = (860, 646, 23, 16)  # Right of the colour keys, which keys the page takes, as a picture as not every skin font has the arrows.
	PAGE_HELP = (891, 640, 164, 28)
	SUBLINE = (420, 179, 800, 26)
	CHAIN_X = 420
	CHAIN_Y = 217
	CHAIN_HEIGHT = 70.5
	SOFTCAM_Y = 287.5  # The box of the softcam under the dmxcsa box, as high as the chain, its picture starts with the arrow up.
	SOFTCAM_ARROW = 30.5
	CHAIN_WIDTH = 165
	CHAIN_GAP = 40
	CHAIN_ARROW = 18  # The height of the arrows between the boxes, in the colour of the box they come from.
	ROWS_X = 420
	ROWS_Y = 405
	ROWS_DX = 410
	ROWS_DY = 58
	HISTORY_Y = 532
	HISTORY_X0 = 70
	HISTORY_X1 = 1220
	HISTORY = 30
	HISTORY_HEIGHT = 38
	TEST = (395, 528, 500, 22)  # In the middle of the title line of the bar.
	LEGEND_RIGHT = 1219
	LEGEND_Y = 527.7  # Its larger text on the baseline of the title of the bar.
	LEGEND_BOX = 11
	LEGEND = (("no data", 0x3d3d42), ("ok", COLORS["g"]), ("warning", COLORS["a"]), ("disturbance", COLORS["r"]))
	CHAIN_TITLES = ("Tuner", "dmxcsa", "Shadow", "Video/Audio")
	ROLES = {"main": "Main picture", "pip": "PiP", "recording": "Recording", "stream": "Stream", "timeshift": "Timeshift", "dvr": "Stream/Recording"}
	ROW_TITLES = ("BITRATE", "PACKETS/S", "DATA", "TOTAL PACKETS")
	FRAMES = (0, 2, 3)  # The boxes with a frame of their own colour, the one of dmxcsa stays red.
	KEYS_Y = 642
	KEYS = (("key_red", 0xe11423, 60), ("key_green", 0x46d778, 260), ("key_yellow", 0xf4c400, 460), ("key_blue", 0x3c78f0, 660))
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
	PATHS = "/sys/module/dmxcsa/outputs"
	COUNTERS = ("scrambled", "descrambled", "noKey", "pesBad", "writeErrors", "dropped")

	def __init__(self):
		self.workers = []  # The descrambling threads of the module, to find the cores they run on.
		self.workersTime = 0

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
			status["eventLines"] = tuple((self.readFile(join(self.MODULE, x)) or "").strip().splitlines() for x in ("latecw", "badcw"))
			status["events"] = tuple(x[-1] if x else "" for x in status["eventLines"])
		return status

	def readPaths(self):  # A dict for each path the module runs, None for a module without the file.
		text = self.readFile(self.PATHS)
		paths = None
		if text is not None:
			paths = []
			for line in text.splitlines():
				parts = line.split()
				if parts and parts[0].startswith("demux"):
					path = dict(x.split("=", 1) for x in parts[1:] if "=" in x)
					path["node"] = parts[0]
					paths.append(path)
		return paths

	@staticmethod
	def number(path, key):
		try:
			return int(path.get(key, "0"), 0)
		except ValueError:
			return 0

	@staticmethod
	def shadows(status, path):  # The shadow of each decoder of the path. A reader gets the packets directly on reading its dvr. Before shadow= only the one of the main service is known.
		if "shadow" not in path:
			return status["shadows"].get(path["node"], "")
		shadows = []
		for shadow in path["shadow"].split(","):
			if shadow.startswith("demux") and shadow not in shadows:
				shadows.append(shadow)
		return " + ".join(shadows) or _("direct")

	def pathStatus(self, status, path):  # The status of the module with the numbers of one path, which run since it came up.
		result = dict(status)
		number = self.number
		result.update({
			"active": True,
			"source": path["node"],
			"target": self.shadows(status, path),
			"scrambled": number(path, "scrambled"),
			"descrambled": number(path, "descrambled"),
			"noKey": number(path, "nokey"),
			"pesBad": number(path, "pesbad"),
			"writeErrors": number(path, "werrs"),
			"dropped": number(path, "dropped"),
			"writes": number(path, "bytes"),  # Stands still while the module holds the path for a late CW.
			"keys": " ".join(x for x in ("even", "odd") if number(path, x)),
			"sections": ("path",),
			"events": self.pathEvents(status, path),
			"frontend": path.get("fe"),
			"parity": path.get("key"),
			"raised": number(path, "raised") if "raised" in path else None,
			"ahead": number(path, "ahead") if "ahead" in path else None,  # The delay a start on a key frame of the fast channel change came with.
			"lead": int(path["lead"]) if match(r"-?\d+$", path.get("lead", "")) else None,  # How long before its period the word came, negative when late.
			"decoders": path.get("dec", "")
		})
		delay = number(path, "delay")
		result["delayMs"] = str(delay) if delay else ""
		result["delay"] = "off" if not delay else "automatic" if path.get("auto") == "1" else "fixed"
		found = match(r"(\d+)x(\d+)([ip])", path.get("video", ""))
		fps = number(path, "fps")
		result["video"] = "{0}{1}{2}".format(found.group(2), found.group(3), fps or "") if found else ""
		# The CAID and ECM PID pairs of each decoder, None for a module that does not tell them.
		result["ecms"] = None if "ecm" not in path else [[(int(x, 16), int(y, 16)) for x, y in findall(r"([0-9A-Fa-f]+):([0-9A-Fa-f]+)", group)] for group in path["ecm"].split(",")]
		return result

	def pathEvents(self, status, path):  # The last late and wrong CW of this path, of any path when the module does not tell the path.
		node = path["node"][5:]
		sid = self.number(path, "sid")
		result = []
		for lines in status["eventLines"]:
			if any(" demux=" in x for x in lines):
				lines = [x for x in lines if search(r"\bdemux={0}\b".format(node), x) and self.lineSid(x) == sid]
			result.append(lines[-1] if lines else "")
		return tuple(result)

	@staticmethod
	def lineSid(line):
		found = search(r"\bsid=(0x[0-9A-Fa-f]+|\d+)", line)
		return int(found.group(1), 0) if found else 0

	def idleStatus(self, status):  # The status for a service that does not run through the module.
		result = dict(status)
		result.update({"active": False, "source": "", "target": "", "algo": "", "keys": "", "video": "", "delay": "", "delayMs": "", "writes": 0, "sections": ("path",)})
		for counter in self.COUNTERS:
			result[counter] = 0
		return result

	@staticmethod
	def softcamName():  # The softcam that writes the ecm.info, as far as its files tell.
		for path, name in (("/tmp/.oscam/oscam.version", "OSCam"), ("/var/tmp/.oscam/oscam.version", "OSCam"), ("/tmp/.ncam/ncam.version", "NCam"), ("/var/tmp/.ncam/ncam.version", "NCam")):
			if exists(path):
				return name
		return _("Softcam")

	ECM_FILES = ("/tmp/ecm.info", "/tmp/.oscam/ecm.info", "/var/tmp/.oscam/ecm.info", "/tmp/.ncam/ecm.info", "/var/tmp/.ncam/ecm.info", "/var/tmp/ecm.info")

	def ecmStamp(self):  # Changes with every write of the ecm.info, None without one.
		for path in self.ECM_FILES:
			try:
				info = stat(path)
			except OSError:
				continue
			return path, info.st_mtime, info.st_size, info.st_ino
		return None

	def readEcm(self):  # Reader, ECM time, CAID and ECM PID from the ecm.info of the softcam, all None without one.
		for path in self.ECM_FILES:
			text = self.readFile(path)
			if text is not None:
				break
		else:
			return None, None, None, None
		# OSCam writes it in the format of ecminfo_type: oscam, oscam ms, wicardd, mgcamd, cccam, camd3 or gbox.
		found = search(r"(?im)^\s*ecm\s*time\s*[:=]\s*([0-9]+(?:[.,][0-9]+)?)", text)
		milliseconds = None
		if found:
			number = found.group(1).replace(",", ".")  # OSCam writes a decimal comma when its httplocale has one.
			value = float(number)
			milliseconds = int(round(value * 1000 if "." in number else value))  # In ms, or in seconds with a decimal point.
		else:
			found = search(r"(?im)^\s*([0-9]+)\s*msec\b", text)  # wicardd and mgcamd.
			milliseconds = int(found.group(1)) if found else None
		found = search(r"(?im)^\s*(?:reader|from|source)\s*:\s*(\S.*?)\s*$", text)
		reader = sub(r"\s*\(.*$", "", found.group(1)) if found else None  # The source line of wicardd and mgcamd adds protocol and address in brackets.
		caid, pid = (search(r"(?im)^\s*{0}\s*[:=]\s*(?:0x)?([0-9A-F]+)\s*$".format(x), text) or search(r"(?i)(?<![a-z]){0}\s*[:=]?\s*0x([0-9A-F]+)".format(x), text) for x in ("caid", "pid"))
		return reader or None, milliseconds, caid and int(caid.group(1), 16), pid and int(pid.group(1), 16)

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
		found = search(r"(?m)^\s*clock\s+(.*)$", text)
		line = found.group(1) if found else ""  # "cpu0 1398 of 1800 MHz, cpu2 500 of 1704 MHz (schedutil)", "540 MHz (no scaling)" or nothing known.
		status["clocks"] = [(int(x), int(y), int(w or z)) for x, y, z, w in findall(r"cpu(\d+)\s+(\d+)\s+of\s+(\d+)\s*MHz(?:\s+limited\s+to\s+(\d+))?", line)]  # First core of each group, its clock now and at most, as far as the image lets it.
		if not status["clocks"]:
			found = search(r"(\d+)\s*MHz", line)
			status["clocks"] = [(0, int(found.group(1)), int(found.group(1)))] if found else []
		found = search(r"\nthis service:[^\n]*(?:\n(?:[ \t][^\n]*)?)*", text)
		service = found.group(0) if found else ""
		status["shadows"] = dict(findall(r"(demux\d+)\s*->\s*(demux\d+)", service.split("\n", 2)[1] if service else ""))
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
		# A fixed delay has no "(automatic)", with more than one node each has a line of its own.
		delays = findall(r"\n\s*delay\s+(?:(demux\d+):\s*)?(\d+)\s*ms(?:\s*\(([^)]+)\))?", text)
		if delays:
			node, status["delayMs"], mode = ([x for x in delays if x[0] == status["source"]] or delays)[0]
			status["delay"] = (mode or "fixed").strip()
		else:
			found = search(r"delay\s+(automatic|off|\d+\s*ms)", text)
			if found:
				status["delay"] = found.group(1).strip()
		found = search(r"\bcsa\s+(\d+),\s*written\s+\d+\s*ms,\s*(\d+)\s+batches,\s*(\d+)\s+packets", full)
		if found:  # The time the descrambler took, its batches and the packets it did, for all paths since the module came up.
			status["csaMs"], status["csaBatches"], status["csaPackets"] = int(found.group(1)), int(found.group(2)), int(found.group(3))
		found = search(r"\b(\d+)/batch\b", full)
		if found:  # A batch costs the same however few packets it carries.
			status["batchSize"] = int(found.group(1))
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

	def workerCpu(self):  # The core a descrambling thread of the module ran on last, None without one.
		result = None
		for retry in (False, True):
			for pid in self.workers:
				fields = (self.readFile("/proc/{0}/stat".format(pid)) or "").split(") ", 1)
				if len(fields) == 2 and match(r"\d+ \(dmxcsa\d*$", fields[0]):
					values = fields[1].split()
					if len(values) > 36 and values[36].isdigit():
						result = int(values[36])
						break
			if result is not None or retry or time() - self.workersTime < 10:  # A box without them asks no more than every 10 seconds.
				break
			self.workersTime = time()
			self.workers = [x for x in listdir("/proc") if x.isdigit() and match(r"dmxcsa\d*$", (self.readFile("/proc/{0}/comm".format(x)) or "").strip())]
		return result

	def cpuClock(self, clocks):  # The clock of the cores the module descrambles on, now and at most, in MHz.
		result = (None, None)
		if len(clocks) == 1:
			result = clocks[0][1:]
		elif clocks:
			cpu = self.workerCpu()
			result = ([x[1:] for x in clocks if cpu is not None and x[0] <= cpu] or [clocks[-1][1:]])[-1]  # Without a thread the last group, on ARM the big cores.
		return result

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
	def short(number):  # 166k, 1,2M, 12M: for a line too narrow for the whole number.
		number = int(number)
		if number < 1000:
			result = str(number)
		elif number < 999500:
			result = "{0}k".format(int(round(number / 1000.0)))
		elif number < 9950000:
			result = "{0:.1f}M".format(number / 1e6).replace(".", ",")
		else:
			result = "{0}M".format(int(round(number / 1e6)))
		return result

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


class Services(object):  # What enigma2 runs itself, by program number: main picture, PiP, recordings and streams.
	ALL = "1:7:1:0:0:0:0:0:0:0:(type == 1) || (type == 17) || (type == 22) || (type == 25) || (type == 31) || (type == 134) || (type == 195)"
	LIST_AGE = 60  # Seconds the names of the service list are kept.

	def __init__(self):
		self.names = {}
		self.sids = {}
		self.namesTime = 0

	def listName(self, sid, tsid=0, onid=0):  # The name of a program number from the service list, for what enigma2 does not run as a service of its own, like QuadPiP.
		if time() - self.namesTime > self.LIST_AGE:
			self.names, self.sids, self.namesTime = {}, {}, time()
			try:
				for reference, name in eServiceCenter.getInstance().list(eServiceReference(self.ALL)).getContent("SN", True) or []:
					fields = reference.split(":")
					try:
						key = tuple(int(fields[x], 16) for x in (3, 4, 5))
					except (IndexError, ValueError):
						continue
					if key[0] and key not in self.names:
						self.names[key] = name
						self.sids.setdefault(key[0], set()).add(name)
			except Exception:
				print_exc()
		name = self.names.get((sid, tsid, onid), "")
		if not name:  # Without the transponder only a program number the list has once tells the name.
			candidates = self.sids.get(sid, ())
			name = next(iter(candidates)) if len(candidates) == 1 else ""
		return self.clean(name)

	@staticmethod
	def clean(name):  # Without the emphasis marks of DVB names, under Python 2 as their UTF-8 bytes, a lone byte of which breaks the name.
		for mark in ("\xc2\x86", "\xc2\x87", "\x86", "\x87"):
			name = name.replace(mark, "")
		return name.strip()

	@staticmethod
	def sid(reference):
		try:
			result = reference.getUnsignedData(1)
		except AttributeError:  # Older images only have the signed one.
			result = reference.getData(1) & 0xffff
		return result

	def name(self, reference):
		info = eServiceCenter.getInstance().info(reference)
		return self.clean(info.getName(reference) if info else "")

	def references(self, session):  # Pairs of reference and role, each source on its own as not every image has all of them.
		result = []
		try:
			result.append((session.nav.getCurrentlyPlayingServiceReference(), "main"))
		except Exception:
			pass
		try:
			if getattr(session, "pipshown", False):
				pip = session.pip
				result.append((pip.getCurrentServiceReference() if hasattr(pip, "getCurrentServiceReference") else pip.getCurrentService(), "pip"))
		except Exception:
			pass
		try:
			for timer in session.nav.RecordTimer.timer_list:
				if timer.isRunning() and not getattr(timer, "justplay", False):
					result.append((timer.service_ref.ref, "recording"))
		except Exception:
			pass
		try:
			for client in eStreamServer.getInstance().getConnectedClients():
				result.append((eServiceReference(client[1]), "stream"))
		except Exception:
			pass
		try:  # DreamOS streams through streamproxy and the web interface, whose list keeps ended streams without their service.
			from Plugins.Extensions.WebInterface.WebScreens import streamingScreens  # Only images with this web interface have it.
			for screen in streamingScreens:
				if screen.getRecordService() is not None:
					result.append((screen.getRecordServiceRef(), "stream"))
		except Exception:
			pass
		return [x for x in result if x[0] and x[0].valid()]

	def known(self, session):  # The name and the roles enigma2 knows for each program number.
		result = {}
		for reference, role in self.references(session):
			sid = self.sid(reference)
			if sid:
				name, roles = result.get(sid, ("", []))
				result[sid] = (name or self.name(reference), roles + [role])
		return result


services = Services()


class Evaluation(object):
	RECENT = 10  # Ticks the status pill looks back on.
	HOLD = 2  # Quiet ticks before a service counts as ended.
	BLOCK = 1  # Ticks in one history block.
	SHORT = 0.5  # Seconds, a tick sooner than that after the last one says nothing about a standstill.
	WORSE = "-gar"
	MARK = 10  # Seconds a box keeps the colour of a problem, so that it does not flicker.
	GAP = 60  # Seconds without a change of the key in force, after that the period is measured anew.

	def __init__(self, size):
		self.size = size
		self.previous = None
		self.previousTime = None
		self.interval = None
		self.history = ["-"] * size  # Written from left to right.
		self.seconds = [""] * size  # The second of the service each block stands for.
		self.count = 0
		self.periods = [None] * size  # The key that came into force in a block and its colour, with True for the one still in force at the start of a round.
		self.flipped = None
		self.lead = None
		self.late = False  # A word came too late for the delay, the next period is the one it opened.
		self.noKey = None
		self.bad = False  # Packets without a key in the period that began last: its word was wrong.
		self.marked = None  # The block of the period that began last.
		self.cursor = 0
		self.last = None  # The block written last, it gets the frame.
		self.blockTicks = 0
		self.recent = []
		self.live = None
		self.delta = {}
		self.deltas = []  # Interval and numbers of the last ticks, for a page that is not drawn every tick.
		self.hold = 0
		self.marks = {}  # The colour of a problem of each box and until when it stays.
		self.raised = None
		self.empty = 0  # Ticks in a row without packets from the tuner.
		self.parity = None
		self.flips = None  # First and last change of the key in force and how many.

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
				state = "r" if self.delta["writeErrors"] or self.delta["dropped"] else "a" if events else "-" if waiting else "g"
			self.deltas = (self.deltas + [(self.interval, self.delta)])[-Pace.LIMIT:]
		else:
			self.hold = 0
			self.deltas = []
		self.previous = status
		self.updateMarks(status, now)
		self.updatePeriod(status, now)
		if not (status and status["active"]):  # Nothing descrambled: the bar and its frame stand still, from the start on the first block.
			if self.last is None:
				self.last = self.cursor
			self.recent = []
		elif self.interval is not None and (state != "-" or waiting):  # The first tick, and the one of a switch, have nothing to compare with yet.
			self.recent = (self.recent + [state])[-self.RECENT:]
			current = self.history[self.cursor] if self.blockTicks else "-"
			if not self.blockTicks:
				if self.count and self.cursor == 0:  # A new round of the bar starts empty, its seconds count on.
					old = self.periods[self.marked] if self.marked is not None else None
					self.seconds = [""] * self.size
					self.periods = [None] * self.size
					self.marked = None
					if self.parity and not self.flipped:  # Its first block names the key still in force, so that one sees where one is.
						self.periods[0] = (self.parity, old[1] if old else "g", True)
						self.marked = 0
				self.count += 1
				self.seconds[self.cursor] = str(self.count)
				self.periods[self.cursor] = self.flipped or self.periods[self.cursor]
				if self.flipped:
					self.marked = self.cursor
					self.flipped = None
			if self.bad and self.marked is not None and self.periods[self.marked]:  # Red before yellow.
				self.periods[self.marked] = (self.periods[self.marked][0], "r") + self.periods[self.marked][2:]
			self.history[self.cursor] = max(current, state, key=self.WORSE.index)
			self.blockTicks += 1
			if self.blockTicks == self.BLOCK:
				self.blockTicks = 0
				self.last = self.cursor
				self.cursor = (self.cursor + 1) % self.size

	def window(self, ticks):  # Seconds and numbers of the last ticks together, those since the drawing before.
		parts = self.deltas[-ticks:]
		return sum(x[0] for x in parts), {x: sum(y[1][x] for y in parts) for x in DmxcsaStatus.COUNTERS} if parts else {}

	def updatePeriod(self, status, now):  # The crypto period from the changes of the key in force, the same for every provider.
		parity = status.get("parity") if status else None
		lead = status.get("lead") if status else None
		if lead != self.lead:  # Negative only while the delay did not cover the word, set before its period begins.
			self.lead = lead
			self.late = self.late or (lead is not None and lead < 0)
		flipped = False
		if parity in ("even", "odd"):
			if self.parity and parity != self.parity:
				if self.flips and now - self.flips[1] > self.GAP:
					self.flips = None
				self.flips = (self.flips[0], now, self.flips[2] + 1) if self.flips else (now, now, 1)
				self.flipped = (parity, "a" if self.late else "g")
				self.late = self.bad = False
				flipped = True
			self.parity = parity
		noKey = status.get("noKey") if status else None
		if not flipped and noKey is not None and self.noKey is not None and noKey > self.noKey:  # Not in the tick of the change: those can be the last of the period before.
			self.bad = True
		self.noKey = noKey

	def period(self):  # Seconds, once a whole period lay between two changes.
		return (self.flips[1] - self.flips[0]) / (self.flips[2] - 1) if self.flips and self.flips[2] > 1 else None

	def updateMarks(self, status, now):  # Tuner without packets, the delay raised or packets dropped, noise or write errors for the decoder.
		raised = status.get("raised") if status else None
		if status and status["active"] and self.delta:
			delta = self.delta
			events = {}
			self.empty = 0 if delta["scrambled"] else self.empty + 1
			if self.empty > 2:
				events[0] = "r"
			if delta["dropped"]:
				events[2] = "r"
			elif raised is not None and self.raised is not None and raised > self.raised:
				events[2] = "a"
			if delta["writeErrors"]:
				events[3] = "r"
			elif delta["noKey"]:
				events[3] = "a"
			for index, color in events.items():
				mark = self.marks.get(index)
				if mark and mark[1] > now:
					color = max(color, mark[0], key=self.WORSE.index)
				self.marks[index] = (color, now + self.MARK)
		self.raised = raised

	def boxColor(self, index, active):
		mark = self.marks.get(index)
		return "d" if not active else mark[0] if mark and mark[1] > time() else "g"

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
		skin.append("<widget name=\"arrows\" position=\"{0},{1}\" size=\"{2},{3}\" alphatest=\"blend\" zPosition=\"1\" />".format(scale(490), scale(523), scale(17), scale(12)))
		skin.extend(layout.keys(2))
		skin.append("</screen>")
		self.skin = "\n".join(skin)
		Screen.__init__(self, session)
		self.layout = layout
		self.setTitle(title)
		self.texts = (sub(r"\bcw=[0-9A-Fa-f]+", lambda x: "cw={0}".format("*" * (len(x.group(0)) - 3)), text), text)  # Without and with the CWs.
		self.showCws = False
		self.pages = []
		self["header"] = Label(title)
		self["text"] = ScrollLabel(self.texts[0])
		self["help"] = Label("{0}  ·  {1}".format(_("Scroll"), _("OK/EXIT close")))
		self["arrows"] = Pixmap()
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
		try:  # The arrows in front of the right-aligned help, as a picture as not every skin font has them.
			scale = self.layout.scale
			x = scale(490 + 480) - self["help"].instance.calculateSize().width() - scale(17 + 6)
			self["arrows"].instance.setPixmapFromFile(join(dirname(__file__), "images", "arrowsgrey_{0}.png".format(self.layout.suffix)))
			self["arrows"].instance.move(ePoint(x, scale(523)))
		except Exception:  # An image without calculateSize shows the text alone.
			print_exc()
			self["arrows"].hide()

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

	def __init__(self, session, target=None):
		layout = Layout()
		scale = layout.scale
		self.target = target  # The demux of the page the monitor shows, for the test.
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
		skin.append("<widget name=\"help\" position=\"{0},{1}\" size=\"{2},{3}\" font=\"Regular;{4}\" foregroundColor=\"#00{5:06x}\" backgroundColor=\"#000a0a0c\" halign=\"right\" />".format(scale(650), scale(520), scale(320), scale(28), scale(15), GREY))  # Room up to the yellow key, a wide font wrapped its end away.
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
			dmxcsaConfig.startTest(self.target)
			self.keySave()

	def keyCancel(self):
		for element, title, description in self.entries:
			element.cancel()
		self.close()


class Pace(object):  # Reading is cheap, drawing is not: a slow box draws less often, so that the monitor leaves the CPU to the descrambler.
	SHARE = 0.1  # What drawing may take of each core.
	LIMIT = 5  # Ticks between two drawings at most.
	OPENING = 2  # The first ticks draw the whole screen, they say nothing about the later ones.

	def __init__(self):
		self.ticks = 1  # From one drawing to the next.
		self.left = 0
		self.skip = self.OPENING
		self.cost = None  # CPU seconds of a drawing.
		self.quiet = 0.0  # What enigma2 takes of a core without one.
		self.previous = None
		try:
			self.cores = max(1, sysconf("SC_NPROCESSORS_ONLN"))
			self.hertz = float(sysconf("SC_CLK_TCK"))
		except (OSError, ValueError):
			self.cores, self.hertz = 1, 100.0
		self.thread = self.cores > 1 and exists("/proc/thread-self/stat")  # With more cores only the main thread draws in the descrambler's way, not enigma2's others (they also carry dmxcsa's descrambling when they read its tap).

	def cpu(self):
		if self.thread:
			try:
				with open("/proc/thread-self/stat") as fd:
					fields = fd.read().rsplit(") ", 1)[1].split()
				return (int(fields[11]) + int(fields[12])) / self.hertz
			except (IOError, OSError, IndexError, ValueError):
				self.thread = False
		return sum(times()[:2])

	def due(self):  # Asked once a tick, whether this one draws.
		now, cpu = time(), self.cpu()
		if self.skip:
			self.skip -= 1
		elif self.previous:
			elapsed, used, drawn = now - self.previous[0], cpu - self.previous[1], self.previous[2]
			if 0.3 <= elapsed <= 30:
				if drawn:
					cost = max(0.0, used - self.quiet * elapsed)
					self.cost = cost if self.cost is None else (3 * self.cost + cost) / 4
					self.ticks = min(self.LIMIT, max(1, int(round(self.cost / (self.SHARE * self.cores) * 1000 / DmxcsaMonitor.INTERVAL))))
				else:
					self.quiet = (self.quiet + used / elapsed) / 2
		self.left = min(self.left, self.ticks) - 1
		drawn = self.left <= 0
		if drawn:
			self.left = self.ticks
		self.previous = (now, cpu, drawn)
		return drawn


class DmxcsaMonitor(Screen):
	IMAGES = join(dirname(__file__), "images")
	VERSION = "1.3.0"
	INTERVAL = 1000
	LEAD_SHORT = 100  # Milliseconds, a word with less lead is shown in yellow.
	ECM_INTERVAL = 100  # The softcam rewrites the ecm.info for each service it serves, often a few 100 ms apart.

	def __init__(self, session):
		self.layout = Layout()
		self.skin = self.buildSkin()
		Screen.__init__(self, session)
		self.setTitle(_("dmxcsa Monitor"))
		self.evaluations = {}  # For each page, so that its history runs on while another one is shown.
		self.pages = []
		self.page = "main"
		self.pace = Pace()
		self.blocks = [None] * Layout.HISTORY  # What each block of the bar shows.
		self.main = None  # What the main page shows, a new service starts its history anew.
		self.paths = None  # How many the module runs, None for a module that does not tell.
		self.ecm = (None, None, None)  # The last reader, ECM time and CAID of the softcam, of whichever service.
		self.ecms = {}  # The last reader, ECM time and CAID of each CAID and ECM PID the pages descramble.
		self.ecmStamp = None
		self.cache = {}
		self.cpuPrevious = None
		self.csa = []  # The time of the descrambler, the packets of its batches when full and the clock of the last ticks.
		self.capacity = None  # What the descrambler could do on one core at its highest clock, in Mbit/s.
		for name in ("pill", "softcam", "softcamled", "pagearrows") + tuple("ring{0}".format(x) for x in range(Layout.RING_DOTS)) + tuple("led{0}".format(x) for x in range(4)) + tuple("frame{0}".format(x) for x in Layout.FRAMES) + tuple("arrow{0}".format(x) for x in range(3)):
			self[name] = Pixmap()
		for name in ("subtitle", "historytitle", "pilltext", "boxinfo", "clock", "sysinfo", "percent", "packets", "live", "service", "page", "subline", "softcamname", "softcamvalue", "softcamtitle", "lead", "test") + tuple("node{0}".format(x) for x in range(4)) + tuple("nodeinfo{0}".format(x) for x in range(4)) + tuple("value{0}".format(x) for x in range(4)) + tuple("extra{0}".format(x) for x in range(4)) + tuple("history{0}".format(x) for x in range(Layout.HISTORY)) + tuple("historyline{0}".format(x) for x in range(Layout.HISTORY)) + tuple("historyperiod{0}".format(x) for x in range(Layout.HISTORY)) + ("historyframe",):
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
		self["pagehelp"] = Label("")
		self["historytitle"] = Label(_("Last %d seconds") % (Layout.HISTORY * Evaluation.BLOCK * self.INTERVAL // 1000))
		self["author"] = Label("v{0}  ·  original by keggy6893".format(self.VERSION))
		self["key_red"] = StaticText(_("Close"))
		self["key_green"] = StaticText(_("Details"))
		self["key_yellow"] = StaticText(_("Events"))
		self["key_blue"] = StaticText(_("Settings"))
		self["actions"] = ActionMap(["OkCancelActions", "ColorActions", "DirectionActions"], {
			"cancel": self.close,
			"red": self.close,
			"green": self.showProc,
			"yellow": self.showLogs,
			"blue": self.showSettings,
			"up": lambda: self.turn(-1),
			"down": lambda: self.turn(1)
		}, -1)
		self.connections = []
		self.timer = self.createTimer(self.tick)
		self.ecmTimer = self.createTimer(self.pollEcm)
		self.onLayoutFinish.append(self.start)
		self.onClose.append(self.timer.stop)
		self.onClose.append(self.ecmTimer.stop)

	def createTimer(self, callback):  # OpenATV/OpenPLi: callback, VTI/old images: timeout.get(), DreamOS 2.x: timeout.connect()
		timer = eTimer()
		if hasattr(timer, "callback"):
			timer.callback.append(callback)
		elif hasattr(timer.timeout, "get"):
			timer.timeout.get().append(callback)
		else:
			self.connections.append(timer.timeout.connect(callback))  # keep reference, otherwise the connection is dropped
		return timer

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
			skin.append(label % (name, scale(x), scale(y), scale(w - (Layout.CLOCK + 8 if name == "boxinfo" else 0)), scale(h), scale(size), GREY, align))
		x, y, w, h = Layout.BOXINFO
		skin.append(label % ("clock", scale(x), scale(y), scale(w), scale(h), scale(14), WHITE, "right"))  # White, it stands out of the line.
		for index in range(Layout.RING_DOTS):
			x, y = layout.ringXY(index)
			dot = Layout.RING_DOT
			skin.append(pixmap % ("ring{0}".format(index), scale(x - dot / 2.0), scale(y - dot / 2.0), scale(dot), scale(dot), 1))
		for name, (x, y, w, h), size, color in (("percent", Layout.PERCENT, 44, WHITE), ("packets", Layout.PACKETS, 15, COLORS["g"]), ("live", Layout.LIVE, 17, WHITE)):
			skin.append(label % (name, scale(x), scale(y), scale(w), scale(h), scale(size), color, "center"))
		x, y, w, h = Layout.RING_TITLE
		skin.append(label % ("ringtitle", scale(x), scale(y), scale(w), scale(h), scale(17), GREY, "center"))
		for name, (x, y, w, h), size, color, align in (("service", Layout.SERVICE, 27, WHITE, "left"), ("subline", Layout.SUBLINE, 16, GREY, "left"), ("test", Layout.TEST, 15, COLORS["a"], "center")):
			skin.append(label % (name, scale(x), scale(y), scale(w), scale(h), scale(size), color, align))
		x, y = layout.chainX(1), Layout.SOFTCAM_Y
		skin.append(pixmap % ("softcam", scale(x), scale(y), scale(165.5), scale(Layout.SOFTCAM_ARROW + Layout.CHAIN_HEIGHT), 1))
		skin.append(label % ("lead", scale(x + Layout.CHAIN_WIDTH / 2 + 12), scale(y + (Layout.SOFTCAM_ARROW - 18) / 2.0), scale(Layout.CHAIN_WIDTH / 2 + 20), scale(18), scale(12), COLORS["g"], "left"))  # Beside the arrow.
		y += Layout.SOFTCAM_ARROW  # Inside the same as the boxes of the chain.
		skin.append(pixmap % ("softcamled", scale(x + Layout.CHAIN_WIDTH - 18), scale(y + 8), scale(10), scale(10), 2))
		skin.append((label % ("softcamname", scale(x + 13), scale(y + 7), scale(80), scale(16), scale(11), GREY, "left")).replace("Regular;", bold + ";"))
		skin.append(label % ("softcamvalue", scale(x + 4), scale(y + 21), scale(Layout.CHAIN_WIDTH - 8), scale(26), scale(19), WHITE, "center"))
		skin.append(label % ("softcamtitle", scale(x + 4), scale(y + 44), scale(Layout.CHAIN_WIDTH - 8), scale(18), scale(12), GREY, "center"))
		x, y, w, h = Layout.PAGE
		skin.append(label % ("page", scale(x), scale(y), scale(w), scale(h), scale(20), WHITE, "center"))
		x, y, w, h = Layout.PAGE_ARROWS
		skin.append(pixmap % ("pagearrows", scale(x), scale(y), scale(w), scale(h), 2))
		x, y, w, h = Layout.PAGE_HELP
		skin.append(label % ("pagehelp", scale(x), scale(y), scale(w), scale(h), scale(20), WHITE, "left"))
		for index in range(4):  # The type small in the corner, the node large, what it does below.
			x = layout.chainX(index)
			if index in Layout.FRAMES:
				skin.append(pixmap % ("frame{0}".format(index), scale(x), scale(Layout.CHAIN_Y), scale(165.5), scale(Layout.CHAIN_HEIGHT), 1))
			if index < 3:  # From the frame to the next one.
				skin.append(pixmap % ("arrow{0}".format(index), scale(x + 165.5), scale(Layout.CHAIN_Y + (Layout.CHAIN_HEIGHT - Layout.CHAIN_ARROW) / 2.0), scale(Layout.CHAIN_GAP - 0.5), scale(Layout.CHAIN_ARROW), 1))
			skin.append((label % ("nodetitle{0}".format(index), scale(x + 13), scale(Layout.CHAIN_Y + 7), scale(Layout.CHAIN_WIDTH - 36), scale(16), scale(11), 0xaa787d if index == 1 else GREY, "left")).replace("Regular;", bold + ";"))
			skin.append(label % ("node{0}".format(index), scale(x + 4), scale(Layout.CHAIN_Y + 21), scale(Layout.CHAIN_WIDTH - 8), scale(26), scale(19), WHITE, "center"))
			skin.append(label % ("nodeinfo{0}".format(index), scale(x + 4), scale(Layout.CHAIN_Y + 44), scale(Layout.CHAIN_WIDTH - 8), scale(18), scale(12), 0xaa787d if index == 1 else GREY, "center"))
			skin.append(pixmap % ("led{0}".format(index), scale(x + Layout.CHAIN_WIDTH - 18), scale(Layout.CHAIN_Y + 8), scale(10), scale(10), 2))
		for index in range(len(Layout.ROW_TITLES)):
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
			skin.append("<widget name=\"history{0}\" position=\"{1},{2}\" size=\"{3},{4}\" font=\"Regular;{5}\" foregroundColor=\"#006e6e74\" backgroundColor=\"#002d2d32\" halign=\"center\" valign=\"center\" zPosition=\"2\" />".format(index, x, y, w, h, scale(11)))
			line = max(2, scale(1.3))  # In the gap to the older block on its left, where the new period begins.
			skin.append("<widget name=\"historyline{0}\" position=\"{1},{2}\" size=\"{3},{4}\" backgroundColor=\"#00ffffff\" zPosition=\"2\" />".format(index, x - scale(3) - line // 2, y - scale(3), line, h + scale(9)))
			skin.append(label % ("historyperiod{0}".format(index), x - scale(6), y + h + scale(2), w + scale(12), scale(14), scale(11), WHITE, "center"))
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
		self["boxinfo"].setText("{0}  ·".format(imageInfo.text()))
		self["clock"].setText(strftime("%H:%M:%S"))
		try:  # The line of the box ends where the time begins.
			x, y, w, h = Layout.BOXINFO
			self["boxinfo"].instance.resize(eSize(self.layout.scale(w - 8) - self["clock"].instance.calculateSize().width(), self.layout.scale(h)))
		except Exception:  # An image without calculateSize keeps the estimate.
			print_exc()
		self.pollEcm()
		self.tick()
		self.timer.start(self.INTERVAL, False)
		self.ecmTimer.start(self.ECM_INTERVAL, False)

	def pollEcm(self):  # Reads the ecm.info only when it changed, so that no entry of a service is missed between two ticks.
		try:
			stamp = dmxcsaStatus.ecmStamp()
			if stamp != self.ecmStamp:
				self.ecmStamp = stamp
				reader, milliseconds, caid, pid = dmxcsaStatus.readEcm()
				if stamp is None or caid is not None or milliseconds is not None:  # Not a file the softcam is just writing.
					self.ecm = (reader, milliseconds, caid)
				if caid is not None and pid is not None:
					self.ecms[(caid, pid)] = self.ecm
		except Exception:
			print_exc()

	def tick(self):
		try:
			self.refresh()
			if self.pace.due():
				self.update()
		except Exception:  # A changed status format must not take enigma2 down.
			print_exc()

	def turn(self, step):  # Goes through the paths of the module, shown right away and not only at the next tick.
		keys = [x[0] for x in self.pages]
		if len(keys) > 1:
			self.page = keys[(keys.index(self.page) + step) % len(keys) if self.page in keys else 0]
			self.pace.skip = 1  # Drawn between two ticks.
			try:
				self.update()
			except Exception:
				print_exc()

	def refresh(self):  # A page for each path of the module, the one of the main picture always first.
		status = dmxcsaStatus.read()
		paths = dmxcsaStatus.readPaths() if status else None
		self.updateCapacity(status)
		if paths is not None:  # The sound of the main picture on a path of its own (DreamNextGen) is no service of its own.
			paths = [x for x in paths if x.get("role") != "audio"]
		self.paths = None if paths is None else len(paths)
		if paths is None:  # Without the paths of the module the page shows its numbers as one.
			pages = [("main", status, self.serviceName(), "")]
		else:
			known = services.known(self.session)
			main = None
			current = [sid for sid, (name, roles) in known.items() if "main" in roles]
			pages = []
			seen = {}
			for path in paths:
				sid = DmxcsaStatus.number(path, "sid")
				name, roles = known.get(sid, ("", []))
				transponder = (DmxcsaStatus.number(path, "tsid"), DmxcsaStatus.number(path, "onid"))  # The same for all paths of a demux.
				name = name or (services.listName(sid, *transponder) if sid else "")
				decs = path.get("dec", "").split(",")
				names = []
				for decSid in [int(x, 16) for x in path.get("decsid", "").split(",") if x.startswith("0x")]:  # The service of each decoder, all on the transponder of the path.
					decName = known.get(decSid, ("", []))[0] or (services.listName(decSid, *transponder) if decSid else "")
					if decName and decName not in names:
						names.append(decName)
				name = " + ".join(names) or name
				if path.get("role") == "main" and not any(x[0] == "main" for x in pages):
					role = "main+pip" if "1" in decs else "main"  # The PiP on the same transponder, one path feeds both decoders.
					pages.append(("main", dmxcsaStatus.pathStatus(status, path), name or self.serviceName(), role))
					main = (path["node"], sid)
					continue
				if path.get("role") == "pip":
					role = "pip"
				elif path.get("role") == "main":
					role = "main"
				else:  # A reader: what enigma2 does with it, as far as it tells.
					role = "stream" if "stream" in roles else "recording" if "recording" in roles else "timeshift" if sid in current else "dvr"
				key = "{0}:{1}".format(path["node"], sid)
				seen[key] = seen.get(key, 0) + 1
				if seen[key] > 1:  # Several readers of one service, each a page of its own.
					key = "{0}#{1}".format(key, seen[key])
				pages.append((key, dmxcsaStatus.pathStatus(status, path), name or "{0}  ·  SID 0x{1:04X}".format(path["node"], sid), role))
			if not any(x[0] == "main" for x in pages):  # The main picture without the module, e.g. a free channel.
				pages.append(("main", dmxcsaStatus.idleStatus(status), self.serviceName(), "main"))
				main = ("", self.serviceName())
			if main != self.main:
				self.main = main
				self.evaluations.pop("main", None)
			pages.sort(key=lambda x: 0 if x[0] == "main" else 1 if x[3] == "pip" else 2)
		evaluations = {}
		for key, pageStatus, name, role in pages:
			evaluations[key] = self.evaluations.get(key) or Evaluation(Layout.HISTORY)
			evaluations[key].update(pageStatus)
		self.evaluations = evaluations
		self.pages = pages
		wanted = set(x for page in pages for group in (page[1] or {}).get("ecms") or [] for x in group)
		self.ecms = {x: y for x, y in self.ecms.items() if x in wanted}  # Not those of a service before or of a fast channel change.
		if self.page not in evaluations:
			self.page = "main"

	def updateCapacity(self, status):  # From the time the descrambler took over the last ticks, what it could do on one core at its highest clock.
		now, most = dmxcsaStatus.cpuClock(status.get("clocks", [])) if status else (None, None)
		share = float(now) / most if now and most else 1.0  # A governor that lowers the clock makes each packet take longer.
		sample = (None, None, share)
		if status:
			size = status.get("batchSize")
			lanes = status["csaBatches"] * size if size and "csaBatches" in status else status.get("csaPackets")  # As full batches, what a load that fills them would get.
			sample = (status.get("csaMs"), lanes, share)
		if sample[0] is None or (self.csa and (sample[0] < self.csa[-1][0] or sample[1] < self.csa[-1][1])):
			self.csa = []
		if sample[0] is not None:
			self.csa = (self.csa + [sample])[-6:]
			milliseconds, packets = self.csa[-1][0] - self.csa[0][0], self.csa[-1][1] - self.csa[0][1]
			full = sum((y[0] - x[0]) * (x[2] + y[2]) / 2 for x, y in zip(self.csa, self.csa[1:]))  # Each second at the clock of its two ends.
			if milliseconds >= 20 and packets and full > 0:  # Below that a millisecond more or less moves it too much.
				self.capacity = packets * 188 * 8 / (full / 1000.0) / 1e6

	def setPixmap(self, widget, name):
		if self.cache.get(widget) != name:
			self.cache[widget] = name
			self[widget].instance.setPixmapFromFile(join(self.IMAGES, "{0}_{1}.png".format(name, self.layout.suffix)))

	def setRing(self, color, lit):
		if self.cache.get("ring") != (color, lit):
			self.cache["ring"] = (color, lit)
			for index in range(Layout.RING_DOTS):
				self.setPixmap("ring{0}".format(index), "dot_{0}".format(color if index < lit else "d"))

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
		return services.clean(info.getName() if info else "")

	def update(self):
		keys = [x[0] for x in self.pages]
		key, status, name, role = self.pages[keys.index(self.page)]
		evaluation = self.evaluations[key]
		color, text = evaluation.state(status)
		self.setPixmap("pill", "pill_{0}".format(color))
		self.setText("pilltext", text)
		self.setColor("pilltext", COLORS[color] if color != "d" else 0xb4b4b8)
		self.setText("service", name or "–")
		self.setText("page", "  ·  ".join(x for x in (" + ".join(_(Layout.ROLES[x]) for x in role.split("+")) if role else "", "{0} / {1}".format(keys.index(key) + 1, len(keys)) if len(keys) > 1 else "") if x))
		paging = len(keys) > 1
		if self.cache.get("paging") != paging:
			self.cache["paging"] = paging
			if paging:
				self.setPixmap("pagearrows", "arrows")
				self["pagearrows"].show()
			else:
				self["pagearrows"].hide()
		self.setText("pagehelp", _("Scroll") if paging else "")
		count = self.paths
		self.setText("subtitle", _("Live descrambling") if not count else "{0}  ·  {1}".format(_("Live descrambling"), _("1 service") if count == 1 else _("%d services") % count))
		decoder = role.split("+")[0] in ("", "main", "pip")
		self.setText("nodetitle3", _("Video/Audio") if decoder else _(Layout.ROLES[role]))
		active = bool(status and status["active"])
		if status is None:
			self.setText("subline", _("dmxcsa is not loaded"))
			self.setRing("d", 0)
			for widget, value in (("percent", "–"), ("packets", ""), ("live", "")):
				self.setText(widget, value)
			for index in range(len(Layout.ROW_TITLES)):
				self.setText("value{0}".format(index), "–")
				self.setText("extra{0}".format(index), "")
			nodes = ("–", _("off"), "–", _("Decoder"))
		else:
			self.updateCounters(status, evaluation, color, active)
			numbers = [x for x in status.get("decoders", "").split(",") if x.isdigit()]
			sink = ("{0} {1}".format(_("Decoder"), " + ".join(numbers)) if numbers else _("Decoder")) if decoder else _("Reader")
			nodes = (status["source"] or "–", status["algo"] or "CSA", status["target"] or "–", sink) if active else ("–", _("ready") if status["enabled"] else _("off"), "–", sink)
		infos = self.nodeInfos(status, evaluation) if active else ("", "", "", "", "")
		for index, node in enumerate(nodes):
			self.setText("node{0}".format(index), node)
			if index == 3:
				self.setFitted("nodeinfo3", infos[3], infos[4])
			else:
				self.setText("nodeinfo{0}".format(index), infos[index])
			if index in Layout.FRAMES:
				boxColor = evaluation.boxColor(index, active)
				self.setPixmap("frame{0}".format(index), "box_{0}".format(boxColor))
				problem = boxColor in ("a", "r")  # The node and the line below in the colour of the frame, the corner stays.
				self.setColor("node{0}".format(index), COLORS[boxColor] if problem else WHITE)
				self.setColor("nodeinfo{0}".format(index), COLORS[boxColor] if problem else GREY)
			else:  # The frame of dmxcsa stays red, its led tells.
				boxColor = (color if color != "d" else "g") if active else "d"
			self.setPixmap("led{0}".format(index), "led_{0}".format(boxColor))
			if index < 3:  # What a box hands on, in its colour.
				self.setPixmap("arrow{0}".format(index), "arrow_{0}".format(boxColor))
		for index, block in enumerate(zip(evaluation.history, evaluation.seconds, evaluation.periods)):
			if self.blocks[index] == block:
				continue
			self.blocks[index] = block
			state = block[0]
			self.setColor("history{0}".format(index), COLORS[state], background=True)
			self.setColor("history{0}".format(index), SECOND_COLORS[state])
			self.setText("history{0}".format(index), evaluation.seconds[index])
			period, periodColor = (evaluation.periods[index] or ("", "d"))[:2]
			began = bool(period) and len(evaluation.periods[index]) == 2  # Only where a period began, not where it goes on.
			self.setText("historyperiod{0}".format(index), period)
			periodColor = COLORS[periodColor] if periodColor in ("a", "r") else WHITE  # Yellow when the word came too late for the delay, red when it was wrong.
			self.setColor("historyperiod{0}".format(index), periodColor)
			self.setColor("historyline{0}".format(index), periodColor, background=True)
			if self.cache.get("historyline{0}".format(index)) != began:
				self.cache["historyline{0}".format(index)] = began
				if began:
					self["historyline{0}".format(index)].show()
				else:
					self["historyline{0}".format(index)].hide()
		if self.cache.get("historyframe", -1) != evaluation.last:
			self.cache["historyframe"] = evaluation.last
			if evaluation.last is None:
				self["historyframe"].hide()
			else:
				self["historyframe"].instance.move(ePoint(*self.framePositions[evaluation.last]))
				self["historyframe"].show()
		self.updateEcm(status, active, key)
		self.updateTest(status)
		self.updateSystem(status)

	def nodeInfos(self, status, evaluation):  # What each box of the chain adds below its node, from fields older modules do not have.
		frontend = status.get("frontend") or ""
		tuner = "Tuner {0}".format(chr(65 + int(frontend))) if frontend.isdigit() else ""
		parts = []
		interval, delta = evaluation.window(self.pace.ticks)
		if self.capacity and 0.3 <= interval <= 30:  # This service of what the box can descramble.
			parts.append(_("%d%% capacity") % int(round(100 * delta["descrambled"] * 188 * 8 / interval / 1e6 / self.capacity)))
		period = evaluation.period()
		if period:
			parts.append(_("period %ds") % int(round(period)))
		descrambler = " · ".join(parts)  # Single spaces, the line is tight.
		shadow = ""
		if status["delayMs"]:
			shadow = "+{0} ms".format(status["delayMs"])
			if status["delay"] == "automatic" and status.get("raised"):
				shadow = "{0}  ·  {1}".format(shadow, _("%d× raised") % status["raised"])
			elif status.get("ahead"):  # Raised it says more, both do not fit.
				shadow = "{0}  ·  FCC".format(shadow)
		noises = (_("%s without CW") % Format.thousands(status["noKey"]), _("%s without CW") % Format.short(status["noKey"])) if status["noKey"] else ("", "")  # Once there were some, they stay for this service.
		decoder, short = ("  ·  ".join(x for x in (status["video"], noise) if x) for noise in noises)
		return tuner, descrambler, shadow, decoder, short

	def updateTest(self, status):
		waiting, target = dmxcsaConfig.testWaiting()
		if target and target != status.get("source"):  # A test for the service of another page.
			waiting = ""
		self.setText("test", "" if not waiting else _("Test: next CW will be wrong ...") if waiting == "bad" else _("Test: next CW comes %s ms late ...") % waiting)

	def updateEcm(self, status, active, key):  # Only while dmxcsa descrambles, the file of a channel before can stay behind.
		reader = milliseconds = caid = None
		if active and status.get("ecms") is not None:  # The entry of the service of this page, the one of its first decoder first.
			reader, milliseconds, caid = next((self.ecms[x] for group in status["ecms"] for x in group if x in self.ecms), (None, None, None))
		elif active and key == "main":  # Without the CA systems of the module the last entry, of the main picture or not.
			reader, milliseconds, caid = self.ecm
		lead = status.get("lead") if active else None
		if milliseconds is None:
			color = "d"
		elif lead is not None:  # Whether the word was in time for the delay, a slow ECM time does not matter with lead enough.
			color = "g" if lead >= self.LEAD_SHORT else "a" if lead >= 0 else "r"
		else:  # A module without the lead.
			color = "g" if milliseconds < 500 else "a" if milliseconds < 1500 else "r"
		self.setPixmap("softcam", "softcam_{0}".format(color))
		self.setPixmap("softcamled", "led_{0}".format(color))
		self.setText("softcamvalue", "–" if milliseconds is None else "{0} ms".format(milliseconds))
		problem = color in ("a", "r")  # Coloured only on a problem, like the boxes of the chain.
		self.setColor("softcamvalue", COLORS[color] if problem else WHITE if color == "g" else GREY)
		self.setColor("softcamtitle", COLORS[color] if problem else GREY)
		self.setText("softcamname", dmxcsaStatus.softcamName() or "")
		seconds = "" if lead is None else "{0:.1f}".format(abs(lead) / 1000.0).replace(".", ",")
		self.setText("lead", "" if lead is None else _("lead %s s") % seconds if lead >= 0 else _("%s s late") % seconds)
		self.setColor("lead", COLORS["g"] if lead is None or lead >= self.LEAD_SHORT else COLORS["a"] if lead >= 0 else COLORS["r"])
		self.updateEcmTitle(reader, None if caid is None else "{0:04X}".format(caid))

	def setFitted(self, widget, text, short):  # The short text only where the whole one does not fit.
		if self.cache.get("text{0}".format(widget)) != (text, short):
			self.cache["text{0}".format(widget)] = (text, short)
			self[widget].setText(text)
			try:
				if text != short and self[widget].instance.calculateSize().width() > self[widget].instance.size().width():
					self[widget].setText(short)
			except Exception:  # An image without calculateSize shows the text as it is.
				pass

	def updateEcmTitle(self, reader, caid):  # Reader and CAID under the time, a long reader shortened so that the CAID stays whole.
		text = "  ·  ".join(x for x in (reader, caid) if x)
		if self.cache.get("softcamtitle") != text:
			self.cache["softcamtitle"] = text
			widget = self["softcamtitle"]
			widget.setText(text)
			try:
				width = widget.instance.size().width()
				while reader and widget.instance.calculateSize().width() > width:
					reader = reader[:-1].rstrip()
					widget.setText("  ·  ".join(x for x in ("{0}…".format(reader), caid) if x))
			except Exception:  # An image without calculateSize shows the text as it is.
				pass

	def updateCounters(self, status, evaluation, color, active):
		interval, delta = evaluation.window(self.pace.ticks)
		hint = ""
		if delta.get("writeErrors", 0):
			hint = "   ·   {0}".format(_('write errors'))
		elif delta.get("dropped", 0):
			hint = "   ·   {0}".format(_('packets dropped'))
		elif delta.get("noKey", 0) > 3:
			hint = "   ·   {0}".format(_('packets without CW'))
		parts = ["dmxcsa {0}".format(status['version'] or '?'), _("ACTIVE") if active else _("READY")]  # Algorithm, CWs and picture stand in the boxes.
		self.setText("subline", "{0}{1}".format('   ·   '.join(parts), hint))
		percent = Format.percent(status["descrambled"], status["scrambled"])
		ringColor = color if color in ("a", "r") else "g" if percent is None or percent >= 99.9 else "a" if percent >= 98.0 else "r"
		lit = 0 if percent is None else max(1 if percent > 0 else 0, int(round(Layout.RING_DOTS * percent / 100.0)))
		self.setRing(ringColor, lit)
		self.setText("percent", Format.percentText(percent))
		self.setText("packets", "{0} / {1}".format(Format.thousands(status['descrambled']), Format.thousands(status['scrambled'])) if status["scrambled"] else _("0 scrambled packets"))
		self.setColor("packets", COLORS[ringColor])
		live = Format.percent(delta["descrambled"], delta["scrambled"]) if active and delta else None
		self.setText("live", "Live {0}s:  {1}".format(max(1, int(round(interval))), "–" if live is None else "{0} %".format(Format.percentText(live))))
		if interval < 0.3 or interval > 30:
			interval = self.INTERVAL / 1000.0
		packets = delta.get("descrambled", 0)
		if active and "descrambled" in delta:
			mbit = "{0:.1f}".format(packets * 188 * 8.0 / interval / 1e6).replace(".", ",")
			rate = ("{0} Mbit/s".format(mbit), "")
			perSecond = ("{0} /s".format(Format.thousands(int(round(packets / interval)))), "")
		else:
			rate = perSecond = ("–", "")
		values = (
			(rate[0], rate[1], COLORS["g"], GREY),
			(perSecond[0], perSecond[1], COLORS["g"], GREY),
			(Format.size(status["descrambled"] * 188), Format.growth(packets * 188), WHITE, COLORS["g"]),
			(Format.thousands(status["descrambled"]), _("descrambled"), COLORS["g"], COLORS["g"])
		)
		for index, (value, extra, valueColor, extraColor) in enumerate(values):
			self.setText("value{0}".format(index), value)
			self.setText("extra{0}".format(index), extra)
			self.setColor("value{0}".format(index), valueColor)
			self.setColor("extra{0}".format(index), extraColor)

	def updateSystem(self, status):
		self.setText("clock", strftime("%H:%M:%S"))  # The time of the box, so that a picture of the screen goes with its logs.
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
		if self.capacity:  # Of the whole box, the same on every page.
			parts.append(_("Capacity %s Mbit/s") % Format.thousands(int(round(self.capacity))))
		if ram is not None:
			parts.append(_("RAM %s free") % Format.size(ram))
		self.setText("sysinfo", "   ·   ".join(parts))

	def showProc(self):
		text = dmxcsaStatus.readFile(DmxcsaStatus.PROC)
		self.session.open(DmxcsaText, "{0}  ·  /proc/dmxcsa".format(_("Details")), text if text is not None else _("dmxcsa is not loaded."))

	def showLogs(self):
		self.session.open(DmxcsaText, "{0}  ·  /sys/module/dmxcsa".format(_("Events")), dmxcsaStatus.readLogs())

	def showSettings(self):
		keys = [x[0] for x in self.pages]
		status = self.pages[keys.index(self.page)][1] if self.page in keys else {}
		self.session.open(DmxcsaSettings, status.get("source") if dmxcsaStatus.readFile(DmxcsaStatus.PATHS) is not None else None)
