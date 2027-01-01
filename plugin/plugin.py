from Plugins.Plugin import PluginDescriptor

from . import _
from .monitor import DmxcsaMonitor, dmxcsaConfig

try:
	from .notify import dmxcsaNotify
except ImportError:  # An image without what the messages need has the monitor without them.
	dmxcsaNotify = None


def main(session, **kwargs):
	session.open(DmxcsaMonitor)


def sessionstart(reason, session=None, **kwargs):
	if session and dmxcsaNotify:
		dmxcsaNotify.start(session)  # Before the settings, which then have its switch.
	dmxcsaConfig.setup()
	dmxcsaConfig.start()


def Plugins(**kwargs):
	return [
		PluginDescriptor(name=_("dmxcsa Monitor"), description=_("Live status of the dmxcsa module"), where=[PluginDescriptor.WHERE_PLUGINMENU, PluginDescriptor.WHERE_EXTENSIONSMENU], icon="plugin.png", fnc=main),
		PluginDescriptor(where=PluginDescriptor.WHERE_SESSIONSTART, fnc=sessionstart)
	]
