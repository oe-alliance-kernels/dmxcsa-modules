# -*- coding: utf-8 -*-
# The messages on late and wrong CWs for images without their own, Python 2.7 and 3.
from fcntl import FD_CLOEXEC, F_SETFD, fcntl
from select import POLLIN
from socket import AF_NETLINK, SOCK_DGRAM, socket
from traceback import print_exc

from enigma import ePoint, eSize, eSocketNotifier, eTimer, getDesktop, iPlayableService

from Components.config import ConfigSubsection, ConfigYesNo, config
from Components.Label import Label
from Screens import Standby
from Screens.Screen import Screen

from . import _
from .monitor import Layout, dmxcsaStatus


def connect(source, signal, callback):  # OpenATV/OpenPLi: callback, VTI/old images: get(), DreamOS 2.x: connect(), whose result has to be kept.
	connection = None
	if hasattr(source, "callback"):
		source.callback.append(callback)
	elif hasattr(getattr(source, signal), "get"):
		getattr(source, signal).get().append(callback)
	else:
		connection = getattr(source, signal).connect(callback)
	return connection


class DmxcsaNotice(Screen):  # A line at the bottom of the picture that takes no keys, as wide as its text.
	COLORS = {"info": (0x000000, 0xffffff), "warning": (0xffaf00, 0x000000), "error": (0xff0000, 0xffffff)}  # Background and text, as the messages of openATV.
	WIDTH = 1100
	HEIGHT = 46
	BOTTOM = 62

	def __init__(self, session, text, kind):
		layout = Layout()
		scale = layout.scale
		self.boxSize = scale(self.WIDTH), scale(self.HEIGHT)
		self.border = max(1, scale(2))
		self.padding = scale(18)
		desktop = getDesktop(0).size()
		self.center = desktop.width() // 2
		self.y = desktop.height() - scale(self.BOTTOM) - self.boxSize[1]
		back, front = self.COLORS[kind]
		self.skin = """<screen name="DmxcsaNotice" position="{0},{1}" size="{2},{3}" flags="wfNoBorder" backgroundColor="#00{4:06x}" zPosition="101">
			<widget name="text" position="{5},{5}" size="{6},{7}" font="Regular;{8}" foregroundColor="#00{4:06x}" backgroundColor="#00{9:06x}" halign="center" valign="center" noWrap="1" />
		</screen>""".format(self.center - self.boxSize[0] // 2, self.y, self.boxSize[0], self.boxSize[1], front, self.border, self.boxSize[0] - 2 * self.border, self.boxSize[1] - 2 * self.border, scale(22), back)
		Screen.__init__(self, session)
		self["text"] = Label(text)
		self.onLayoutFinish.append(self.fit)

	def fit(self):
		try:
			width = min(self.boxSize[0], self["text"].instance.calculateSize().width() + 2 * (self.padding + self.border))
			self["text"].instance.resize(eSize(width - 2 * self.border, self.boxSize[1] - 2 * self.border))
			self.instance.resize(eSize(width, self.boxSize[1]))
			self.instance.move(ePoint(self.center - width // 2, self.y))
		except Exception:  # An image without calculateSize shows the full width.
			print_exc()


class DmxcsaNotify(object):
	UEVENT = 15  # NETLINK_KOBJECT_UEVENT
	KERNEL = 1  # The group of the events the kernel sends itself.
	SECONDS = 5

	def __init__(self):
		self.session = None
		self.socket = None
		self.notifier = None
		self.connections = []
		self.timer = None
		self.dialog = None
		self.limitShown = False

	def start(self, session):  # Only where the image has no such messages of its own.
		if not hasattr(config, "softcsa"):
			config.softcsa = ConfigSubsection()
		if self.socket is None and not hasattr(config.softcsa, "notifications"):
			try:
				self.listen()
			except Exception:  # Without the events there are no messages and no setting for them.
				print_exc()
				self.stop()
			else:
				config.softcsa.notifications = ConfigYesNo(default=True)
				self.session = session
				self.timer = eTimer()
				self.connections.append(connect(self.timer, "timeout", self.hide))
				session.nav.event.append(self.serviceEvent)

	def listen(self):  # The module tells its events as uevents, so nothing has to be polled.
		self.socket = socket(AF_NETLINK, SOCK_DGRAM, self.UEVENT)
		fcntl(self.socket.fileno(), F_SETFD, FD_CLOEXEC)
		self.socket.setblocking(False)
		self.socket.bind((0, self.KERNEL))
		self.notifier = eSocketNotifier(self.socket.fileno(), POLLIN)
		self.connections.append(connect(self.notifier, "activated", self.received))

	def stop(self):
		if self.notifier is not None:
			self.notifier.stop()
			self.notifier = None
		if self.socket is not None:
			self.socket.close()
			self.socket = None

	def serviceEvent(self, event):
		if event == iPlayableService.evStart:  # Another service, so its state has still to be learnt.
			self.limitShown = False

	def received(self, what):
		try:
			while True:
				try:
					data = self.socket.recv(4096)
				except (IOError, OSError):  # Nothing left to read.
					break
				if b"DEVPATH=/module/dmxcsa\0" in data:  # Every uevent of the box arrives here.
					values = dict(x.split("=", 1) for x in data.decode("utf-8", "ignore").split("\0") if "=" in x)
					if "DMXCSA_EVENT" in values:
						self.event(values["DMXCSA_EVENT"], values.get("DMXCSA_DEMUX"))
		except Exception:  # Never a crash of enigma2 for a message.
			print_exc()

	@staticmethod
	def isMain(demux):  # Only what the viewer sees, no recording or stream. A module that does not tell the paths has one only.
		paths = dmxcsaStatus.readPaths()
		return paths is None or any(x["node"] == "demux{0}".format(demux) and x.get("role", "main") == "main" for x in paths)

	def event(self, name, demux):
		print("[DmxcsaMonitor] demux{0}: {1}".format(demux, name))
		if config.softcsa.notifications.value and not Standby.inStandby and self.isMain(demux):
			if name == "raised":
				self.show(_("The CW arrived too late. The channel is played with a slight delay."), "info")
			elif name == "limit" and not self.limitShown:  # Saying it again changes nothing, the delay stays where it is.
				self.limitShown = True
				self.show(_("The CW arrived too late. The maximum delay for this channel is reached."), "warning")
			elif name == "badcw":
				self.show(_("The CW is wrong. The channel cannot be descrambled at the moment."), "error")

	def show(self, text, kind):
		self.hide()
		self.dialog = self.session.instantiateDialog(DmxcsaNotice, text, kind)
		self.dialog.show()
		self.timer.start(self.SECONDS * 1000, True)

	def hide(self):
		self.timer.stop()
		if self.dialog is not None:
			dialog, self.dialog = self.dialog, None
			self.session.deleteDialog(dialog)


dmxcsaNotify = DmxcsaNotify()
