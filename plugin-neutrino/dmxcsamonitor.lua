-- dmxcsa Monitor for Neutrino: the live state of the dmxcsa module.
-- Port of the Enigma2 plugin by keggy6893 (plugin/monitor.py), same layout,
-- same images, same evaluation. Prototype.

local VERSION = "1.0.7"
local INTERVAL = 1.0 -- seconds between two readings

local PROC = "/proc/dmxcsa"
local MODULE = "/sys/module/dmxcsa"
local PARAMETERS = MODULE .. "/parameters"
local TEST = PARAMETERS .. "/test_cw" -- a test for the next key: "bad" or a number of ms, empty once the module has done it
local CONFIG = "/var/tuxbox/config/dmxcsa.conf" -- the settings, the init script of the NI package loads the module with them
local MODULES_EXTRA = "/var/etc/modules.extra" -- DDT: rcS loads each line with insmod, the fields after the module are its parameters

local HERE = debug.getinfo(1, "S").source:match("^@(.*/)") or "./"
local IMAGES = HERE .. "dmxcsamonitor/"

local COLORS = { g = 0x46d778, a = 0xf0b428, r = 0xe11423, d = 0x2d2d32, ["-"] = 0x2d2d32 }
local WHITE = 0xf5f5f5
local GREY = 0x96969b
local OPAQUE = 0xff000000

-- texts -----------------------------------------------------------------


local n = neutrino(0, 0, SCREEN.X_RES, SCREEN.Y_RES) -- whole screen, so positions are the screen's

-- the texts of the language set in Neutrino, made by locale.py from the
-- Enigma2 plugin's .po files; English is the text itself
local LOCALE = {}
do
	local language = n:GetLanguage() or ""
	local chunk = language:match("^[%w_]+$") and loadfile(IMAGES .. "locale/" .. language .. ".lua")
	local ok, entries = pcall(chunk or function() return {} end)
	if ok and type(entries) == "table" then
		LOCALE = entries
	end
end

local function tr(text)
	return LOCALE[text] or text
end

-- files -----------------------------------------------------------------

local function readFile(path)
	local fd = io.open(path, "r")
	if not fd then
		return nil
	end
	local text = fd:read("*a")
	fd:close()
	return text
end

local function readLines(path)
	local lines = {}
	for line in ((readFile(path) or "") .. "\n"):gmatch("([^\n]*)\n") do
		lines[#lines + 1] = line
	end
	if lines[#lines] == "" then
		lines[#lines] = nil
	end
	return lines
end

local function readLine(path)
	return readLines(path)[1] or ""
end

local function trim(text)
	return (text:gsub("^%s+", ""):gsub("%s+$", ""))
end

local function writeFile(path, text)
	local fd = io.open(path, "w")
	if fd then
		fd:write(text)
		fd:close()
	end
	return fd ~= nil
end

-- the box and its image ---------------------------------------------------

local function keyValues(path) -- lines like key=value, as in /.version
	local result = {}
	for _, line in ipairs(readLines(path)) do
		local key, value = line:match("^%s*([^=<]-)%s*=%s*(.-)%s*$")
		if key and key ~= "" then
			result[key:lower()] = value:gsub('^"', ""):gsub('"$', "")
		end
	end
	return result
end

local function boxName()
	local result = trim(readLine("/proc/stb/info/vumodel"))
	if result ~= "" then
		result = "Vu+ " .. result:gsub("^%l", string.upper)
	else
		result = trim(readLine("/proc/stb/info/model"))
	end
	if result == "" then
		result = trim(readLine("/etc/hostname"))
	end
	return result
end

local function imageName()
	local version = keyValues("/.version")
	local result = version.distro or ""
	if result ~= "" and version.imageversion then
		result = result .. " " .. version.imageversion
	elseif version.imagename then
		result = version.imagename
	end
	if result == "" then -- drop the getty escapes like \n, \l and %h
		result = trim(readLine("/etc/issue"):gsub("\\.", ""):gsub("%%.", ""))
	end
	return result
end

local function imageText()
	local parts = {}
	for _, part in ipairs({ boxName(), imageName() }) do
		if part ~= "" then
			parts[#parts + 1] = part
		end
	end
	return table.concat(parts, "  ·  ")
end

-- the status of the module ------------------------------------------------

local COUNTERS = { "scrambled", "descrambled", "noKey", "pesBad", "writeErrors", "dropped" }

local function findWord(text, word) -- the start of word with a word boundary on both sides
	local init = 1
	while true do
		local first, last = text:find(word, init, true)
		if not first then
			return nil
		end
		local before = first > 1 and text:sub(first - 1, first - 1) or ""
		if not before:match("[%w_]") and not text:sub(last + 1, last + 1):match("[%w_]") then
			return first
		end
		init = first + 1
	end
end

local function algorithm(text)
	local best, name
	for _, word in ipairs({ "CSA-ALT", "CSA", "AES", "DES" }) do
		local first = findWord(text, word)
		if first and (not best or first < best) then
			best, name = first, word
		end
	end
	return name
end

local function flowing(text) -- packets pass a slot: a CSA-ALT slot shows a count above zero
	if text:find("%->%s*descrambled") then
		return true
	end
	local init = 1
	while true do
		local first = findWord(text:sub(init), "CSA-ALT")
		if not first then
			return false
		end
		first = init + first - 1
		local line = text:sub(first + 7):match("^[^\n]*")
		if line:find("[1-9]%d*%s*/%s*%d") then
			return true
		end
		init = first + 7
	end
end

local function serviceBlock(text) -- the "this service:" line and the indented lines below it
	local start = text:find("\nthis service:", 1, true)
	if not start then
		return "", nil
	end
	local lineEnd = text:find("\n", start + 1, true)
	local stop = lineEnd or #text + 1
	while lineEnd do
		local nextEnd = text:find("\n", lineEnd + 1, true)
		local line = text:sub(lineEnd + 1, (nextEnd or #text + 1) - 1)
		if line ~= "" and not line:match("^[ \t]") then
			break
		end
		stop = nextEnd or #text + 1
		lineEnd = nextEnd
	end
	return text:sub(start, stop - 1), start
end

local function lastLine(path)
	local lines = readLines(path)
	for index = #lines, 1, -1 do
		if trim(lines[index]) ~= "" then
			return trim(lines[index])
		end
	end
	return ""
end

local function parse(text)
	local status = { enabled = false, active = false, source = "", target = "", delay = "", delayMs = "", algo = "", keys = "", video = "", cpu = nil }
	for _, counter in ipairs(COUNTERS) do
		status[counter] = 0
	end
	local version = trim(readLine(MODULE .. "/version"))
	if version == "" then
		version = text:match("^%s*dmxcsa%s+(%S+)") or ""
	end
	status.version = version:gsub("%s+", "-")
	local state = trim(text:match("\n%s*state%s+([^\n]+)") or "")
	local active = state:find("^active[%s,]") ~= nil or state == "active"
	status.enabled = active or state:find("enabled", 1, true) ~= nil
	local source, shadow, dvr = state:match("(demux%d+)%s+descrambled%s*%->%s*(demux%d+)%s*%((dvr%d+)%)%s*%->%s*decoder")
	if not source then
		source, shadow = state:match("(demux%d+)%s+descrambled%s*%->%s*(demux%d+)%s*%->%s*decoder")
	end
	if source then
		status.active = true
		status.source = source
		status.target = dvr or shadow
	else
		status.active = active or (status.enabled and (flowing(text) or state:find("descrambled", 1, true) ~= nil or state:find("-> decoder", 1, true) ~= nil))
		status.source = state:match("(demux%d+)") or ""
		status.target = state:match("dvr%d+") or ""
	end
	local full = text
	local service, serviceStart = serviceBlock(text)
	local load = ("\n" .. text):match("\n%s*load%s+(%d+%.?%d*)%s*%%")
	local cpu = (service:match("^\n([^\n]*)") or ""):match("cpu%s+(%d+%.?%d*)%s*%%%s*of a core")
	if load then -- the module's share of all cores in the last second
		status.cpu = tonumber(load)
	elseif cpu then -- up to 2.0.1 only its share of one core over this service
		status.cpu = tonumber(cpu)
	end
	if serviceStart then -- the counters of the running service come first
		text = service .. "\n" .. full:sub(1, serviceStart - 1)
	end
	local height, rest = (service ~= "" and service or full):match("\n%s*video%s+%d+x(%d+)([^\n]*)")
	local fps = rest and rest:match("(%d+)[%.%d]*%s*fps")
	if fps then
		status.video = height .. (rest:match("^%s+interlaced") and "i" or "p") .. fps
	end
	local inService = function(first)
		if first == nil then
			return "none"
		end
		return serviceStart ~= nil and first <= #service
	end
	local sections = {}
	local first, _, scrambled, descrambled, noKey = text:find("(%d+)%s+scrambled,%s*(%d+)%s+descrambled,%s*(%d+)%s+without key")
	sections[1] = inService(first)
	if first then
		status.scrambled, status.descrambled, status.noKey = tonumber(scrambled), tonumber(descrambled), tonumber(noKey)
	end
	local bad
	first, _, _, bad = text:find("pes starts%s+(%d+)%s+ok,%s*(%d+)%s+bad")
	sections[2] = inService(first)
	if first then
		status.pesBad = tonumber(bad)
	end
	local errors
	first, _, errors = text:find("(%d+)%s+write errors")
	sections[3] = inService(first)
	if first then
		status.writeErrors = tonumber(errors)
	end
	status.writes = tonumber(service:match("(%d+)%s+writes") or 0) -- to the decoder, by the running service only
	local dropped
	first, _, _, _, dropped = text:find("\n%s*line%s+(%d+)%s+of%s+(%d+)%s*KB,%s*(%d+)%s+dropped")
	if not first then
		first, _, dropped = text:find("(%d+)%s+dropped")
	end
	sections[4] = inService(first)
	if first then
		status.dropped = tonumber(dropped)
	end
	-- snapshots only compare when their counters come from the same section
	status.sections = table.concat({ tostring(sections[1]), tostring(sections[2]), tostring(sections[3]), tostring(sections[4]) }, ",")
	local delayMs, rest = text:match("\n%s*delay%s+(%d+)%s*ms([^\n]*)")
	if delayMs then -- a fixed delay has no "(automatic)"
		status.delayMs = delayMs
		status.delay = trim(rest:match("^%s*%(([^)]+)%)") or "fixed")
	else
		local best
		for _, pattern in ipairs({ "delay%s+(automatic)", "delay%s+(off)", "delay%s+(%d+%s*ms)" }) do
			local at, _, found = text:find(pattern)
			if at and (not best or at < best) then
				best, status.delay = at, trim(found)
			end
		end
	end
	status.algo = algorithm(text) or algorithm(full) or ""
	local even, odd = text:match("words%s+even%s+(%d+),%s*odd%s+(%d+)")
	if even then
		local keys = {}
		if tonumber(even) > 0 then
			keys[#keys + 1] = "even"
		end
		if tonumber(odd) > 0 then
			keys[#keys + 1] = "odd"
		end
		status.keys = table.concat(keys, " ")
	end
	if status.keys == "" then
		local keys = full:match("CSA[%- ]?ALT%s+([%a%+]+)") or ""
		status.keys = keys:find("^even%+odd") and "even odd" or keys:find("^even") and "even" or keys:find("^odd") and "odd" or ""
	end
	if status.source == "" then
		status.source = text:match("filters%s+(demux%d+)") or full:match("filters%s+(demux%d+)") or ""
	end
	return status
end

local function readStatus()
	local text = readFile(PROC)
	local status = text and parse(text)
	if status then
		status.events = lastLine(MODULE .. "/latecw") .. "|" .. lastLine(MODULE .. "/badcw")
	end
	return status
end

-- reader and ECM time from the ecm.info of the softcam
local function readEcm()
	local text
	for _, path in ipairs({ "/tmp/ecm.info", "/tmp/.oscam/ecm.info", "/var/tmp/.oscam/ecm.info", "/tmp/.ncam/ecm.info", "/var/tmp/.ncam/ecm.info", "/var/tmp/ecm.info" }) do
		text = readFile(path)
		if text then
			break
		end
	end
	if not text then
		return nil, nil
	end
	text = "\n" .. text
	local value = text:match("\n%s*[Ee][Cc][Mm]%s*[Tt][Ii][Mm][Ee]%s*[:=]%s*([%d%.]+)")
	local milliseconds = tonumber(value or "")
	if milliseconds and value:find(".", 1, true) then -- in ms, or in seconds with a decimal point
		milliseconds = milliseconds * 1000
	end
	local reader = text:match("\n%s*reader%s*:%s*([^\n]-)%s*\n") or text:match("\n%s*from%s*:%s*([^\n]-)%s*\n")
	return reader ~= "" and reader or nil, milliseconds and math.floor(milliseconds + 0.5)
end

local function readLogs()
	local parts = {}
	for _, entry in ipairs({ { "latecw", "Late CWs" }, { "badcw", "Wrong CWs" }, { "drops", "Dropouts" } }) do
		local text = readFile(MODULE .. "/" .. entry[1])
		text = text and trim(text) or tr("not available")
		if text == "" then
			text = tr("none")
		end
		parts[#parts + 1] = string.format("%s (%s)\n%s", tr(entry[2]), entry[1], text)
	end
	return table.concat(parts, "\n\n")
end

local function cpuTotal()
	local ticks = {}
	for value in readLine("/proc/stat"):gmatch("%d+") do
		ticks[#ticks + 1] = tonumber(value)
		if #ticks == 7 then
			break
		end
	end
	if #ticks < 7 then
		return nil, nil
	end
	local total = 0
	for _, value in ipairs(ticks) do
		total = total + value
	end
	return total, ticks[4] + ticks[5]
end

local function ramFree()
	local values = {}
	for _, line in ipairs(readLines("/proc/meminfo")) do
		local key, value = line:match("^(%w+):%s+(%d+)")
		if key then
			values[key] = tonumber(value)
		end
	end
	local free = values.MemAvailable -- kernels before 3.14 lack it, like the dm800se's
	if not free and values.MemFree then
		free = values.MemFree + (values.Buffers or 0) + (values.Cached or 0)
	end
	return free and free * 1024 or nil
end

-- numbers ------------------------------------------------------------------

local Format = {}

function Format.thousands(number)
	local text = tostring(math.floor(number))
	local result = text:reverse():gsub("(%d%d%d)", "%1."):reverse()
	return (result:gsub("^%.", ""))
end

function Format.percent(part, total)
	return total > 0 and 100.0 * part / total or nil
end

function Format.percentText(value)
	if value == nil then
		return "–"
	elseif value >= 99.995 then
		return "100,00"
	end
	return (string.format("%.2f", math.min(value, 99.99)):gsub("%.", ","))
end

function Format.size(count)
	for _, unit in ipairs({ { "GB", 2 ^ 30, 2 }, { "MB", 2 ^ 20, 1 }, { "KB", 1024, 1 } }) do
		if count >= unit[2] then
			return (string.format("%." .. unit[3] .. "f %s", count / unit[2], unit[1]):gsub("%.", ","))
		end
	end
	return string.format("%d B", count)
end

function Format.growth(count)
	if count <= 0 then
		return ""
	elseif count >= 2 ^ 20 then
		return (string.format("+%.1f MB", count / 2 ^ 20):gsub("%.", ","))
	elseif count >= 1024 then
		return string.format("+%d KB", math.floor(count / 1024))
	end
	return string.format("+%d B", count)
end

-- evaluation -------------------------------------------------------------

local RECENT = 10 -- ticks the status pill looks back on
local HOLD = 2 -- quiet ticks before a service counts as ended
local SHORT = 0.5 -- seconds, a tick sooner than that after the last one says nothing about a standstill
local WORSE = "-gar"

local function worse(a, b)
	return WORSE:find(b, 1, true) > WORSE:find(a, 1, true) and b or a
end

local Evaluation = {}
Evaluation.__index = Evaluation

function Evaluation.new(size)
	local self = setmetatable({}, Evaluation)
	self.size = size
	self.history = {} -- written from right to left, 0 is the left end
	for index = 0, size - 1 do
		self.history[index] = "-"
	end
	self.cursor = size - 1
	self.last = nil -- the block written last, it gets the frame
	self.recent = {}
	self.delta = {}
	self.hold = 0
	return self
end

function Evaluation:update(status, now)
	self.interval = self.previousTime and now - self.previousTime or nil
	self.previousTime = now
	self.live = nil
	self.delta = {}
	local state = "-"
	local waiting = false
	local previous = self.previous
	if status and previous and status.version == previous.version and status.sections == previous.sections and status.scrambled >= previous.scrambled and status.descrambled >= previous.descrambled then
		for _, counter in ipairs(COUNTERS) do
			self.delta[counter] = math.max(0, status[counter] - previous[counter])
		end
		local events = status.events ~= previous.events -- a new late or wrong control word
		if not status.active and status.enabled and self.delta.descrambled > 0 then
			status.active = true
		end
		if status.active then
			self.hold = HOLD
		elseif status.enabled and self.hold > 0 then
			self.hold = self.hold - 1
			status.active = true
		end
		if status.active and self.delta.scrambled > 0 then
			self.live = Format.percent(self.delta.descrambled, self.delta.scrambled)
			if self.delta.writeErrors > 0 or self.delta.dropped > 0 or self.live < 95.0 then
				state = "r"
			elseif self.delta.noKey > 0 or events then
				state = "a"
			else
				state = "g"
			end
		elseif status.active then -- nothing for the decoder any more: the module waits for a late CW, a block without data
			waiting = previous.writes > 0 and status.writes == previous.writes and self.interval > SHORT
			state = events and "a" or waiting and "-" or "g"
		end
	else
		self.hold = 0
	end
	self.previous = status
	if not (status and status.active) then -- nothing descrambled: the bar and its frame stand still, from the start on the first block
		if self.last == nil then
			self.last = self.cursor
		end
		self.recent = {}
	elseif self.interval and (state ~= "-" or waiting) then -- the first tick, and the one of a switch, have nothing to compare with yet
		table.insert(self.recent, state)
		if #self.recent > RECENT then
			table.remove(self.recent, 1)
		end
		self.history[self.cursor] = state -- one block per tick
		self.last = self.cursor
		self.cursor = (self.cursor - 1) % self.size
	end
end

function Evaluation:state(status)
	local recent = table.concat(self.recent)
	if status == nil then
		return "d", tr("NOT LOADED")
	elseif not status.enabled then
		return "d", tr("DISABLED")
	elseif not status.active then
		return "d", tr("NOT ACTIVE")
	elseif recent:find("r", 1, true) then
		return "r", tr("DISTURBANCE")
	elseif recent:find("a", 1, true) then
		return "a", tr("WARNING")
	end
	return "g", tr("NO ERRORS")
end

-- drawing ------------------------------------------------------------------

-- positions on a 1280x720 canvas, scaled to the screen like the Enigma2 plugin
local Layout = {
	SUBTITLE = { 72, 99, 400, 22 },
	HISTORY_TITLE = { 70, 516, 300, 22 },
	PILL = { 980, 60, 240, 40 },
	BOXINFO = { 760, 108, 460, 22 },
	SYSINFO = { 600, 130, 620, 18 },
	RING_CENTER = { 230, 300 },
	RING_RADIUS = 125,
	RING_DOTS = 48,
	RING_DOT = 15,
	PERCENT = { 115, 245, 230, 60 }, -- the ring's texts 10 higher than in Enigma2
	RING_TITLE = { 115, 307, 230, 22 },
	PACKETS = { 95, 333, 270, 24 },
	LIVE = { 60, 458, 340, 30 },
	SERVICE = { 420, 146, 800, 40 },
	SUBLINE = { 420, 186, 800, 26 },
	ECM = { 420, 302, 800, 20 },
	CHAIN_X = 420,
	CHAIN_Y = 228,
	CHAIN_WIDTH = 165,
	CHAIN_GAP = 40,
	ROWS_X = 420,
	ROWS_Y = 330,
	ROWS_DX = 410,
	ROWS_DY = 56,
	HISTORY_Y = 520,
	HISTORY_X0 = 70,
	HISTORY_X1 = 1220,
	HISTORY = 30,
	HISTORY_HEIGHT = 38,
	TEST = { 72, 600, 1148, 26 },
	LEGEND_RIGHT = 1219,
	LEGEND_Y = 517,
	LEGEND_BOX = 11,
	LEGEND = { { "no data", 0x3d3d42 }, { "ok", 0x46d778 }, { "warning", 0xf0b428 }, { "disturbance", 0xe11423 } },
	CHAIN_TITLES = { "Tuner", "dmxcsa", "Shadow", "Video/Audio" },
	ROW_TITLES = { "BITRATE", "PACKETS/S", "DATA", "TOTAL PACKETS", "ERRORS", "DELAY" },
	KEYS_Y = 642,
	KEYS = { { "red", 0xe11423, 60 }, { "green", 0x46d778, 280 }, { "yellow", 0xf4c400, 500 }, { "blue", 0x3c78f0, 720 } },
	AUTHOR = { 900, 642, 320, 24 },
}

local fhd = SCREEN.X_RES >= 1900
local factor = fhd and 4.0 / 3.0 or 8.0 / 9.0
local suffix = fhd and "fhd" or "hd"

local function scale(value)
	return math.floor(value * factor + 0.5)
end

local function origin(width, height) -- the top left corner of a window of this size in the middle of the screen
	return math.max(0, math.floor((SCREEN.X_RES - scale(width)) / 2)), math.max(0, math.floor((SCREEN.Y_RES - scale(height)) / 2))
end

local OX, OY = origin(1280, 720)

local fonts = {}

local function font(size) -- a font of the size Enigma2 calls Regular;size
	local entry = fonts[size]
	if not entry then
		-- Neutrino picks the largest size that fits dx and dy. The height of its fonts
		-- runs well above their size, so the size is taken from the width of ten
		-- digits, which in a sans font come to about 5.6 times the size; Neutrino
		-- refuses more than the screen's width or 100 pixels of height.
		local pixels = size * factor
		local width = math.min(SCREEN.X_RES, math.floor(pixels * 5.6 + 0.5))
		local id, problem = n:getDynFont(width, math.min(100, math.floor(pixels * 2 + 0.5)), "0123456789")
		if not id then
			print(string.format("[dmxcsamonitor] no font of %d pixels (%s), using the menu font", math.floor(pixels + 0.5), tostring(problem)))
		end
		entry = id and { true, id } or { false, FONT.MENU }
		fonts[size] = entry
	end
	return entry
end

local function textWidth(size, text)
	local entry = font(size)
	if entry[1] then
		return n:getRenderWidth(true, entry[2], text)
	end
	return n:getRenderWidth(entry[2], text)
end

-- the text inside the box x, y, w, h (screen pixels), vertically centred
local function drawText(text, x, y, w, h, size, color, align)
	if text == nil or text == "" then
		return
	end
	if align == "right" then
		local width = textWidth(size, text)
		if width < w then
			x, w = x + w - width, width
		end
	end
	local center = align == "center" and 1 or 0 -- Neutrino centres with the width of the real glyphs
	local entry = font(size)
	if entry[1] then
		n:RenderString(true, entry[2], text, x, y + h, OPAQUE + color, w, h, center)
	else
		n:RenderString(entry[2], text, x, y + h, OPAQUE + color, w, h, center)
	end
end

local function box(x, y, w, h, color)
	n:PaintBox(x, y, w, h, OPAQUE + color)
end

local function icon(name, x, y)
	n:PaintIcon(IMAGES .. name .. "_" .. suffix .. ".png", x, y, 0, 0)
end

-- a label of the 1280x720 canvas: x, y, w, h, size, color, align
local function label(rect, size, color, align)
	return { x = OX + scale(rect[1]), y = OY + scale(rect[2]), w = scale(rect[3]), h = scale(rect[4]), size = size, color = color, align = align or "left" }
end

local function wrap(text, width, size) -- the lines of text that fit into width
	local lines = {}
	for paragraph in (text .. "\n"):gmatch("([^\n]*)\n") do
		local line = ""
		for word in paragraph:gmatch("%S+") do
			local candidate = line == "" and word or line .. " " .. word
			if line ~= "" and textWidth(size, candidate) > width then
				lines[#lines + 1] = line
				line = word
			else
				line = candidate
			end
		end
		lines[#lines + 1] = line
	end
	return lines
end

-- the monitor ----------------------------------------------------------------

local Monitor = {}
Monitor.__index = Monitor

function Monitor.new()
	local self = setmetatable({}, Monitor)
	self.evaluation = Evaluation.new(Layout.HISTORY)
	self.cache = {}
	self.regions = {}
	self.labels = {
		subtitle = label(Layout.SUBTITLE, 15, GREY),
		historytitle = label(Layout.HISTORY_TITLE, 14, GREY),
		boxinfo = label(Layout.BOXINFO, 14, GREY, "right"),
		sysinfo = label(Layout.SYSINFO, 13, GREY, "right"),
		percent = label(Layout.PERCENT, 44, WHITE, "center"),
		packets = label(Layout.PACKETS, 15, COLORS.g, "center"),
		live = label(Layout.LIVE, 17, WHITE, "center"),
		service = label(Layout.SERVICE, 27, WHITE),
		subline = label(Layout.SUBLINE, 16, GREY),
		ecm = label(Layout.ECM, 15, COLORS.g),
		test = label(Layout.TEST, 17, COLORS.a),
		author = label(Layout.AUTHOR, 14, GREY, "right"),
	}
	local pill = Layout.PILL
	self.labels.pilltext = label({ pill[1] + 36, pill[2], pill[3] - 50, pill[4] }, 20, WHITE, "center") -- centered in the room right of the dot
	for index = 0, 3 do
		local x = Layout.CHAIN_X + index * (Layout.CHAIN_WIDTH + Layout.CHAIN_GAP)
		self.labels["node" .. index] = label({ x + 4, Layout.CHAIN_Y + 8, Layout.CHAIN_WIDTH - 8, 36 }, 19, WHITE, "center")
		self:region("led" .. index, OX + scale(x + Layout.CHAIN_WIDTH - 18), OY + scale(Layout.CHAIN_Y + 8), scale(10) + 1, scale(10) + 1)
	end
	for index = 0, 5 do
		local x = Layout.ROWS_X + index % 2 * Layout.ROWS_DX
		local y = Layout.ROWS_Y + math.floor(index / 2) * Layout.ROWS_DY
		self.labels["value" .. index] = label({ x + 16, y + 16, 250, 30 }, 23, WHITE)
		self.labels["extra" .. index] = label({ x + 200, y + 20, 180, 24 }, 14, GREY, "right")
	end
	for name, entry in pairs(self.labels) do
		if name ~= "pilltext" then -- the text of the pill goes with the pill
			self:region(name, entry.x, entry.y, entry.w, entry.h)
		end
	end
	self:region("pill", OX + scale(pill[1]), OY + scale(pill[2]), scale(pill[3]), scale(pill[4]))
	self.dots = {}
	for index = 0, Layout.RING_DOTS - 1 do
		local angle = math.rad(index * 360.0 / Layout.RING_DOTS - 90)
		local x = Layout.RING_CENTER[1] + Layout.RING_RADIUS * math.cos(angle) - Layout.RING_DOT / 2.0
		local y = Layout.RING_CENTER[2] + Layout.RING_RADIUS * math.sin(angle) - Layout.RING_DOT / 2.0
		self:region("ring" .. index, OX + scale(x), OY + scale(y), scale(Layout.RING_DOT) + 1, scale(Layout.RING_DOT) + 1)
	end
	-- the history blocks, the frame of the last one lies behind it
	self.frame = math.max(2, scale(2))
	self.blocks = {}
	local width = (Layout.HISTORY_X1 - Layout.HISTORY_X0) / Layout.HISTORY
	for index = 0, Layout.HISTORY - 1 do
		local x = Layout.HISTORY_X0 + index * width
		self.blocks[index] = { OX + scale(x + 2), OY + scale(Layout.HISTORY_Y + 70 - Layout.HISTORY_HEIGHT), math.max(2, scale(width - 6)), scale(Layout.HISTORY_HEIGHT) }
	end
	local first, last = self.blocks[0], self.blocks[Layout.HISTORY - 1]
	self:region("history", first[1] - self.frame, first[2] - self.frame, last[1] + last[3] - first[1] + 2 * self.frame, first[4] + 2 * self.frame)
	-- the dots of the ring and the leds that reach into a text: in Enigma2 they lie on
	-- top of it, here restoring the text's background would wipe them
	self.overlaps = {}
	for name, region in pairs(self.regions) do
		local list = {}
		for other, area in pairs(self.regions) do
			if other ~= name and (other:find("^ring") or other:find("^led")) and not name:find("^ring") and not name:find("^led")
				and area.x < region.x + region.w and region.x < area.x + area.w and area.y < region.y + region.h and region.y < area.y + area.h then
				list[#list + 1] = other
			end
		end
		self.overlaps[name] = list
	end
	return self
end

function Monitor:region(name, x, y, w, h)
	self.regions[name] = { x = x, y = y, w = w, h = h }
end

function Monitor:paintBackground()
	n:PaintBox(OX, OY, scale(1280), scale(720), 0x00000000) -- the image is translucent, it must not blend with what was there
	icon("bg", OX, OY)
	drawText(tr("Live descrambling"), self.labels.subtitle.x, self.labels.subtitle.y, self.labels.subtitle.w, self.labels.subtitle.h, 15, GREY)
	drawText(string.format(tr("LAST %d SECONDS"), math.floor(Layout.HISTORY * INTERVAL)), self.labels.historytitle.x, self.labels.historytitle.y, self.labels.historytitle.w, self.labels.historytitle.h, 14, GREY)
	local author = self.labels.author
	drawText(string.format("v%s  ·  %s", VERSION, string.format(tr("by %s"), "keggy6893")), author.x, author.y, author.w, author.h, 14, GREY, "right")
	-- the titles in the background, in the language set
	local ring = Layout.RING_TITLE
	drawText(tr("% descrambled"), OX + scale(ring[1]), OY + scale(ring[2]), scale(ring[3]), scale(ring[4]), 17, GREY, "center")
	for index, text in ipairs(Layout.CHAIN_TITLES) do
		local x = Layout.CHAIN_X + (index - 1) * (Layout.CHAIN_WIDTH + Layout.CHAIN_GAP)
		drawText(index == 4 and tr(text) or text, OX + scale(x + 4), OY + scale(Layout.CHAIN_Y + 34), scale(Layout.CHAIN_WIDTH - 8), scale(20), 15, GREY, "center")
	end
	for index, text in ipairs(Layout.ROW_TITLES) do
		local x = Layout.ROWS_X + (index - 1) % 2 * Layout.ROWS_DX
		local y = Layout.ROWS_Y + math.floor((index - 1) / 2) * Layout.ROWS_DY
		drawText(tr(text), OX + scale(x + 17), OY + scale(y), scale(360), scale(17), 14, GREY)
	end
	local right = OX + scale(Layout.LEGEND_RIGHT)
	for index = #Layout.LEGEND, 1, -1 do
		local text = tr(Layout.LEGEND[index][1])
		local x = right - textWidth(15, text)
		drawText(text, x, OY + scale(Layout.LEGEND_Y), textWidth(15, text) + 2, scale(22), 15, GREY)
		box(x - scale(6 + Layout.LEGEND_BOX), OY + scale(Layout.LEGEND_Y + 5), scale(Layout.LEGEND_BOX), scale(Layout.LEGEND_BOX), Layout.LEGEND[index][2])
		right = x - scale(6 + Layout.LEGEND_BOX + 14)
	end
	local keys = { red = tr("Close"), green = tr("Details"), yellow = tr("Events"), blue = tr("Settings") }
	for _, key in ipairs(Layout.KEYS) do
		box(OX + scale(key[3]), OY + scale(Layout.KEYS_Y + 4), scale(16), scale(16), key[2])
		drawText(keys[key[1]], OX + scale(key[3] + 24), OY + scale(Layout.KEYS_Y - 2), scale(190), scale(28), 20, 0xffffff)
	end
end

function Monitor:saveRegions()
	for _, region in pairs(self.regions) do
		if region.id then
			n:deleteSavedScreen(region.id)
		end
		region.id = n:saveScreen(region.x, region.y, region.w, region.h)
	end
end

function Monitor:clear(name)
	local region = self.regions[name]
	n:restoreScreen(region.x, region.y, region.w, region.h, region.id, false)
	for _, other in ipairs(self.overlaps[name] or {}) do
		local image = self.cache[other]
		if image then -- drawn already: paint it again, on its own background
			local area = self.regions[other]
			n:restoreScreen(area.x, area.y, area.w, area.h, area.id, false)
			icon(image, area.x, area.y)
		end
	end
end

function Monitor:paint() -- everything, as after a window of its own was closed
	self:paintBackground()
	if not self.saved then
		self:saveRegions()
		self.saved = true
	end
	self.cache = {}
	self:setText("boxinfo", imageText())
	self:update()
end

function Monitor:hide()
	for _, region in pairs(self.regions) do
		if region.id then
			n:deleteSavedScreen(region.id)
		end
	end
	n:PaintBox(OX, OY, scale(1280), scale(720), 0x00000000)
end

function Monitor:setText(name, text, color)
	local entry = self.labels[name]
	color = color or entry.color
	local key = text .. "\0" .. color
	if self.cache[name] ~= key then
		self.cache[name] = key
		self:clear(name)
		drawText(text, entry.x, entry.y, entry.w, entry.h, entry.size, color, entry.align)
	end
end

function Monitor:setIcon(name, image)
	if self.cache[name] ~= image then
		self.cache[name] = image
		self:clear(name)
		local region = self.regions[name]
		icon(image, region.x, region.y)
	end
end

function Monitor:setPill(color, text)
	local key = color .. text
	if self.cache.pill ~= key then
		self.cache.pill = key
		self:clear("pill")
		local region, entry = self.regions.pill, self.labels.pilltext
		icon("pill_" .. color, region.x, region.y)
		drawText(text, entry.x, entry.y, entry.w, entry.h, entry.size, color ~= "d" and COLORS[color] or 0xb4b4b8, entry.align)
	end
end

function Monitor:serviceName()
	-- Neutrino's web server knows the running channel; asked every few seconds only
	self.serviceTicks = (self.serviceTicks or 0) - 1
	if self.serviceTicks <= 0 then
		self.serviceTicks = 5
		local pipe = io.popen("wget -q -T 1 -O - 'http://127.0.0.1/control/getchannel?format=json' 2>/dev/null")
		local answer = pipe and pipe:read("*a") or ""
		if pipe then
			pipe:close()
		end
		self.service = answer:match('"name"%s*:%s*"([^"]*)"') or ""
	end
	return self.service
end

function Monitor:update()
	local status = readStatus()
	local evaluation = self.evaluation
	evaluation:update(status, self.now or os.time())
	local color, text = evaluation:state(status)
	self:setPill(color, text)
	local service = self:serviceName()
	self:setText("service", service ~= "" and service or "–")
	local active = status ~= nil and status.active
	local nodes
	if status == nil then
		self:setText("subline", tr("dmxcsa is not loaded"))
		for index = 0, Layout.RING_DOTS - 1 do
			self:setIcon("ring" .. index, "dot_d")
		end
		self:setText("percent", "–")
		self:setText("packets", "")
		self:setText("live", "")
		for index = 0, 5 do
			self:setText("value" .. index, "–")
			self:setText("extra" .. index, "")
		end
		nodes = { "–", tr("off"), "–", tr("Decoder") }
	else
		self:updateCounters(status, color, active)
		if active then
			nodes = { status.source ~= "" and status.source or "–", status.algo ~= "" and status.algo or "CSA", status.target ~= "" and status.target or "–", tr("Decoder") }
		else
			nodes = { "–", status.enabled and tr("ready") or tr("off"), "–", tr("Decoder") }
		end
	end
	for index, node in ipairs(nodes) do
		self:setText("node" .. (index - 1), node)
		self:setIcon("led" .. (index - 1), "led_" .. (active and (color ~= "d" and color or "g") or "d"))
	end
	self:updateEcm(active)
	self:updateHistory()
	self:updateTest()
	self:updateSystem(status)
end

function Monitor:updateTest()
	local waiting = trim(readLine(TEST))
	local text = ""
	if waiting == "bad" then
		text = tr("Test: next CW will be wrong ...")
	elseif waiting ~= "" then
		text = string.format(tr("Test: next CW comes %s ms late ..."), waiting)
	end
	self:setText("test", text)
end

-- only while dmxcsa descrambles, the file of a channel before can stay behind
function Monitor:updateEcm(active)
	local reader, milliseconds
	if active then
		reader, milliseconds = readEcm()
	end
	local parts = {}
	if reader then
		parts[#parts + 1] = "Reader: " .. reader
	end
	if milliseconds then
		parts[#parts + 1] = string.format("ECM: %d ms", milliseconds)
	end
	local color = COLORS[(not milliseconds or milliseconds < 500) and "g" or milliseconds < 1500 and "a" or "r"]
	self:setText("ecm", table.concat(parts, "  ·  "), color)
end

function Monitor:updateHistory()
	local evaluation = self.evaluation
	local parts = {}
	for index = 0, Layout.HISTORY - 1 do
		parts[#parts + 1] = evaluation.history[index]
	end
	local key = table.concat(parts) .. tostring(evaluation.last)
	if self.cache.history ~= key then
		self.cache.history = key
		self:clear("history")
		if evaluation.last then
			local block = self.blocks[evaluation.last]
			box(block[1] - self.frame, block[2] - self.frame, block[3] + 2 * self.frame, block[4] + 2 * self.frame, 0xffffff)
		end
		for index = 0, Layout.HISTORY - 1 do
			local block = self.blocks[index]
			box(block[1], block[2], block[3], block[4], COLORS[evaluation.history[index]])
		end
	end
end

function Monitor:updateCounters(status, color, active)
	local evaluation = self.evaluation
	local delta = evaluation.delta
	local hint = ""
	if (delta.noKey or 0) > 3 then
		hint = "   ·   " .. tr("packets without CW")
	elseif (delta.writeErrors or 0) > 0 then
		hint = "   ·   " .. tr("write errors")
	end
	local keys = status.keys:gsub(" ", " + ")
	local parts = { "dmxcsa " .. (status.version ~= "" and status.version or "?"), status.algo ~= "" and status.algo or "–", tr("CWs") .. ": " .. (keys ~= "" and keys or "–"), active and tr("ACTIVE") or tr("READY") }
	if active and status.video ~= "" then
		parts[#parts + 1] = status.video
	end
	self:setText("subline", table.concat(parts, "   ·   ") .. hint)
	local percent = Format.percent(status.descrambled, status.scrambled)
	local ringColor
	if color == "a" or color == "r" then
		ringColor = color
	elseif percent == nil or percent >= 99.9 then
		ringColor = "g"
	elseif percent >= 98.0 then
		ringColor = "a"
	else
		ringColor = "r"
	end
	local lit = 0
	if percent then
		lit = math.max(percent > 0 and 1 or 0, math.floor(Layout.RING_DOTS * percent / 100.0 + 0.5))
	end
	for index = 0, Layout.RING_DOTS - 1 do
		self:setIcon("ring" .. index, "dot_" .. (index < lit and ringColor or "d"))
	end
	self:setText("percent", Format.percentText(percent))
	if status.scrambled > 0 then
		self:setText("packets", Format.thousands(status.descrambled) .. " / " .. Format.thousands(status.scrambled), COLORS[ringColor])
	else
		self:setText("packets", tr("0 scrambled packets"), COLORS[ringColor])
	end
	local seconds = math.floor(INTERVAL)
	self:setText("live", evaluation.live and string.format("LIVE %d s:  %s %%", seconds, Format.percentText(evaluation.live)) or string.format("LIVE %d s:  –", seconds))
	local interval = evaluation.interval or INTERVAL
	if interval < 0.3 or interval > 30 then
		interval = INTERVAL
	end
	local packets = delta.descrambled or 0
	local rate, perSecond = "–", "–"
	if active and delta.descrambled then
		rate = (string.format("%.1f Mbit/s", packets * 188 * 8.0 / interval / 1e6):gsub("%.", ","))
		perSecond = Format.thousands(math.floor(packets / interval + 0.5)) .. " /s"
	end
	local errors = status.writeErrors + status.dropped
	local errorText, errorColor
	if (delta.writeErrors or 0) > 0 or (delta.dropped or 0) > 0 then
		errorText, errorColor = tr("disturbance now"), COLORS.r
	else
		errorText, errorColor = errors == 0 and tr("none") or tr("in total"), COLORS.g
	end
	local mode = status.delay:lower()
	local delay, delayExtra
	if status.delayMs ~= "" then
		delay, delayExtra = status.delayMs .. " ms", mode:find("auto", 1, true) and tr("automatic") or tr("fixed")
	elseif mode:find("auto", 1, true) then
		delay, delayExtra = tr("Automatic"), ""
	elseif mode == "off" or mode == "0" then
		delay, delayExtra = tr("Off"), ""
	else
		delay, delayExtra = status.delay ~= "" and status.delay:sub(1, 20) or "–", ""
	end
	local values = {
		{ rate, "", COLORS.g, GREY },
		{ perSecond, "", COLORS.g, GREY },
		{ Format.size(status.descrambled * 188), Format.growth(packets * 188), WHITE, COLORS.g },
		{ Format.thousands(status.descrambled), tr("descrambled"), COLORS.g, COLORS.g },
		{ Format.thousands(errors), errorText, errorColor, errorColor },
		{ delay, delayExtra, WHITE, GREY },
	}
	for index, value in ipairs(values) do
		self:setText("value" .. (index - 1), value[1], value[3])
		self:setText("extra" .. (index - 1), value[2], value[4])
	end
end

function Monitor:updateSystem(status)
	local total, idle = cpuTotal()
	local ram = ramFree()
	local cpuText = "–"
	local moduleText = status and status.cpu and (string.format("%.1f %%", status.cpu):gsub("%.", ",")) or "–"
	if self.cpuPrevious and total then
		local elapsed = total - self.cpuPrevious[1]
		if elapsed > 0 then
			cpuText = string.format("%d %%", math.floor(100.0 * (elapsed - (idle - self.cpuPrevious[2])) / elapsed + 0.5))
		end
	end
	self.cpuPrevious = total and { total, idle } or nil
	local parts = { "CPU " .. cpuText, "dmxcsa " .. moduleText }
	if ram then
		parts[#parts + 1] = string.format(tr("RAM %s free"), Format.size(ram))
	end
	self:setText("sysinfo", table.concat(parts, "   ·   "))
end

-- windows of their own ---------------------------------------------------------

local function isExit(msg)
	return msg == RC.home or msg == RC.back
end

local function waitKey() -- the next key; other messages went to Neutrino already
	while true do
		local msg = n:GetInput(500)
		if msg ~= RC.timeout and msg >= 0 and msg < RC.MaxRC then
			return msg
		end
	end
end

local function window() -- the frame of a 1000x560 window, as DmxcsaText and DmxcsaSettings
	local x, y = origin(1000, 560)
	box(x, y, scale(1000), scale(560), 0x0a0a0c)
	return x, y
end

local function hideMonitor() -- as in Enigma2, the monitor gives way to a window of its own
	n:PaintBox(OX, OY, scale(1280), scale(720), 0x00000000)
end

local function showText(title, text)
	hideMonitor()
	local x, y = window()
	local size = 17
	local lines = wrap(text, scale(940), size)
	local lineHeight = math.floor(size * factor * 1.35 + 0.5)
	local rows = math.floor(scale(415) / lineHeight)
	local top = 1
	while true do
		window()
		drawText(title, x + scale(30), y + scale(20), scale(940), scale(40), 28, 0xe11423)
		for row = 0, rows - 1 do
			drawText(lines[top + row], x + scale(30), y + scale(75) + row * lineHeight, scale(940), lineHeight, size, WHITE)
		end
		drawText(tr("UP/DOWN scroll") .. "  ·  " .. tr("OK/EXIT close"), x + scale(30), y + scale(520), scale(940), scale(28), 15, GREY, "right")
		local msg = waitKey()
		if isExit(msg) or msg == RC.ok then
			break
		elseif (msg == RC.down or msg == RC.right) and top + rows <= #lines then
			top = top + rows
		elseif (msg == RC.up or msg == RC.left) and top > 1 then
			top = math.max(1, top - rows)
		end
	end
end

local STEPS = {} -- ms, for the delay and for the test
for value = 250, 2000, 250 do
	STEPS[#STEPS + 1] = value
end
for value = 2500, 6000, 500 do
	STEPS[#STEPS + 1] = value
end

local testEntry -- no setting, only kept until the monitor is closed

local function testRow()
	if not testEntry then
		local choices = { { "bad", "BAD" } }
		for _, value in ipairs(STEPS) do
			choices[#choices + 1] = { tostring(value), string.format(tr("%d ms late"), value) }
		end
		testEntry = { index = 1, choices = choices, title = tr("Test: next CW"), description = tr("The next CW arrives late or wrong (BAD) once. Yellow starts the test, the monitor shows the effect.") }
		for index, choice in ipairs(choices) do
			if choice[1] == "1000" then
				testEntry.index = index
			end
		end
	end
	return testEntry
end

local function testable() -- without a channel being descrambled the module would keep the test for a later one
	local status = readStatus()
	return status ~= nil and status.active
end

local function settingsEntries()
	local delays = { { "0", tr("Disabled") }, { "-1", tr("Automatic") } }
	for _, value in ipairs(STEPS) do
		delays[#delays + 1] = { tostring(value), value .. " ms" }
	end
	local buffers = { { "0", tr("Disabled") } }
	for value = 100, 2000, 100 do
		buffers[#buffers + 1] = { tostring(value), value .. " ms" }
	end
	local entries = {
		{ parameter = "enabled", choices = { { "1", tr("Yes") }, { "0", tr("No") } }, title = tr("Enable dmxcsa"), description = tr("Switches the software descrambling of CSA-ALT channels on or off. Takes effect with the next channel switch.") },
		{ parameter = "delay", choices = delays, title = tr("CW delay compensation"), description = tr("Compensates for CWs that arrive too late by delaying playback. 'Automatic' starts at a tenth of a second and raises the delay when a CW came too late, up to six seconds. A fixed value is the starting value instead and is raised in the same way when needed. Takes effect with the next channel switch.") },
		{ parameter = "prebuffer", choices = buffers, title = tr("Decoder start delay"), description = tr("Select the delay to buffer descrambled data before starting playback. This can reduce AC3 audio dropouts by ensuring enough data is available when the decoder starts. Higher values are more stable but increase channel switch time.") },
	}
	for _, entry in ipairs(entries) do
		local value = trim(readLine(PARAMETERS .. "/" .. entry.parameter))
		value = value == "Y" and "1" or value == "N" and "0" or value
		entry.index = 1
		for index, choice in ipairs(entry.choices) do
			if choice[1] == value then
				entry.index = index
			end
		end
	end
	return entries
end

-- The settings for the next load of the module: on DDT in the line of dmxcsa in
-- modules.extra, keeping the module and any other parameter of that line, else
-- in the file the init script of the NI package passes to insmod.
local function keepSettings(values)
	local lines = readLines(MODULES_EXTRA)
	local found = false
	for index, line in ipairs(lines) do
		local module = line:match("^%s*(%S*dmxcsa%S*)")
		if module and not found then
			found = true
			local fields = { module }
			for field in line:gsub("#.*", ""):gmatch("%S+") do
				local key = field:match("^([%w_]+)=")
				if field ~= module and not (key and values[key]) then
					fields[#fields + 1] = field
				end
			end
			for _, key in ipairs({ "enabled", "delay", "prebuffer" }) do
				fields[#fields + 1] = key .. "=" .. values[key]
			end
			lines[index] = table.concat(fields, " ")
		end
	end
	if found then
		writeFile(MODULES_EXTRA, table.concat(lines, "\n") .. "\n")
	else
		writeFile(CONFIG, string.format("enabled=%s\ndelay=%s\nprebuffer=%s\n", values.enabled, values.delay, values.prebuffer))
	end
end

local function saveSettings(entries)
	local values = {}
	for _, entry in ipairs(entries) do
		local value = entry.choices[entry.index][1]
		writeFile(PARAMETERS .. "/" .. entry.parameter, value .. "\n") -- at once, for the next channel switch
		values[entry.parameter] = value
	end
	keepSettings(values)
end

local function showSettings()
	local ROWS_Y, ROW_HEIGHT = 80, 48
	local entries = settingsEntries()
	local rows = { testRow() }
	for index, entry in ipairs(entries) do
		table.insert(rows, index, entry)
	end
	local keys = { { tr("Cancel"), 0xe11423, 60 }, { tr("Save"), 0x46d778, 280 } }
	if testable() then
		keys[3] = { tr("Start test"), 0xf4c400, 500 }
	end
	local function rowY(index) -- the test stands below a line of its own
		return ROWS_Y + (index - 1) * ROW_HEIGHT + (index > #entries and 16 or 0)
	end
	local selected = 1
	hideMonitor()
	local x, y = window()
	while true do
		window()
		drawText(tr("dmxcsa Settings"), x + scale(30), y + scale(20), scale(940), scale(40), 28, 0xe11423)
		box(x + scale(30), y + scale(rowY(selected)), scale(940), scale(ROW_HEIGHT - 6), COLORS.d)
		box(x + scale(30), y + scale(rowY(#entries + 1) - 10), scale(940), math.max(1, scale(1)), GREY)
		for index, entry in ipairs(rows) do
			local top = y + scale(rowY(index))
			drawText(entry.title, x + scale(46), top, scale(560), scale(ROW_HEIGHT - 6), 21, WHITE)
			drawText(entry.choices[entry.index][2], x + scale(614), top, scale(340), scale(ROW_HEIGHT - 6), 21, index == selected and COLORS.g or WHITE, "right")
		end
		local lines = wrap(rows[selected].description, scale(940), 17)
		local lineHeight = math.floor(17 * factor * 1.35 + 0.5)
		for row, line in ipairs(lines) do
			if row * lineHeight > scale(150) then
				break
			end
			drawText(line, x + scale(30), y + scale(rowY(#rows + 1) + 10) + (row - 1) * lineHeight, scale(940), lineHeight, 17, GREY)
		end
		for index, key in ipairs(keys) do
			box(x + scale(key[3] - 30), y + scale(524), scale(16), scale(16), key[2])
			drawText(key[1], x + scale(key[3] - 6), y + scale(518), scale(190), scale(28), 20, 0xffffff)
		end
		drawText(tr("UP/DOWN select") .. "  ·  " .. tr("LEFT/RIGHT change"), x + scale(690), y + scale(520), scale(280), scale(28), 15, GREY, "right")
		local msg = waitKey()
		if isExit(msg) or msg == RC.red then
			break
		elseif msg == RC.ok or msg == RC.green then
			saveSettings(entries)
			break
		elseif msg == RC.yellow and keys[3] and testable() then
			writeFile(TEST, testRow().choices[testRow().index][1] .. "\n")
			saveSettings(entries)
			break
		elseif msg == RC.up then
			selected = (selected - 2) % #rows + 1
		elseif msg == RC.down then
			selected = selected % #rows + 1
		elseif msg == RC.left or msg == RC.right then
			local entry = rows[selected]
			entry.index = (entry.index - 1 + (msg == RC.right and 1 or -1)) % #entry.choices + 1
		end
	end
end

-- main ------------------------------------------------------------------------

local clock = misc and misc.new and misc.new()

local function now()
	return clock and clock:getTimeOfDay() or os.time()
end

local monitor = Monitor.new()
monitor.now = now()
monitor:paint()
local nextTick = now() + INTERVAL
while true do
	local wait = math.max(10, math.floor((nextTick - now()) * 1000))
	local msg = n:GetInput(wait)
	local reopened = false
	if isExit(msg) or msg == RC.red then
		break
	elseif msg == RC.green then
		local text = readFile(PROC)
		showText(tr("Details") .. "  ·  /proc/dmxcsa", text or tr("dmxcsa is not loaded."))
		reopened = true
	elseif msg == RC.yellow then
		showText(tr("Events") .. "  ·  /sys/module/dmxcsa", readLogs())
		reopened = true
	elseif msg == RC.blue then
		showSettings()
		reopened = true
	end
	if reopened then
		monitor.now = now()
		monitor:paint()
		nextTick = now() + INTERVAL
	elseif now() >= nextTick then
		monitor.now = now()
		local ok, problem = pcall(monitor.update, monitor) -- a changed status format must not end the plugin
		if not ok then
			print("[dmxcsamonitor] " .. tostring(problem))
		end
		nextTick = math.max(nextTick + INTERVAL, now() + 0.1)
	end
end
monitor:hide()
