-- dmxcsa Monitor for Neutrino: the live state of the dmxcsa module.
-- Port of the Enigma2 plugin by keggy6893 (plugin/monitor.py), same layout,
-- same images, same evaluation. Prototype.

local VERSION = "1.3.0"
local INTERVAL = 1.0 -- seconds between two readings
local LEAD_SHORT = 100 -- milliseconds, a word with less lead is shown in yellow
local ECM_INTERVAL = 0.1 -- the softcam rewrites the ecm.info for each service it serves, often a few 100 ms apart

local PROC = "/proc/dmxcsa"
local MODULE = "/sys/module/dmxcsa"
local PATHS = MODULE .. "/outputs" -- a line for each path the module runs, missing in modules before 2.1
local PARAMETERS = MODULE .. "/parameters"
local TEST = PARAMETERS .. "/test_cw" -- a test for the next key: "bad" or a number of ms, empty once the module has done it
local CONFIG = "/var/tuxbox/config/dmxcsa.conf" -- the settings, the init script of the NI package loads the module with them
local MODULES_EXTRA = "/var/etc/modules.extra" -- DDT: rcS loads each line with insmod, the fields after the module are its parameters

local HERE = debug.getinfo(1, "S").source:match("^@(.*/)") or "./"
local IMAGES = HERE .. "dmxcsamonitor/"

local COLORS = { g = 0x46d778, a = 0xf0b428, r = 0xe11423, d = 0x2d2d32, ["-"] = 0x2d2d32 }
local WHITE = 0xf5f5f5
local GREY = 0x96969b
local CORNER = 0xb4b4b9 -- the type in the corner of a box: plain and lighter, bold blurs at this size
local SECOND_COLORS = { g = 0x12502a, a = 0x5a420a, r = 0xffd2d2, d = 0x6e6e74, ["-"] = 0x6e6e74 } -- the second in a block of the bar, readable on its colour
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
	return table.concat(parts, " · ")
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
	status.shadows = {}
	for source, shadow in (service:match("^\n([^\n]*)") or ""):gmatch("(demux%d+)%s*%->%s*(demux%d+)") do
		status.shadows[source] = shadow
	end
	local load = ("\n" .. text):match("\n%s*load%s+(%d+%.?%d*)%s*%%")
	local cpu = (service:match("^\n([^\n]*)") or ""):match("cpu%s+(%d+%.?%d*)%s*%%%s*of a core")
	if load then -- the module's share of all cores in the last second
		status.cpu = tonumber(load)
	elseif cpu then -- up to 2.0.1 only its share of one core over this service
		status.cpu = tonumber(cpu)
	end
	-- "cpu0 1398 of 1800 MHz, cpu2 500 of 1704 MHz limited to 1500 (schedutil)", "540 MHz (no scaling)" or nothing known
	local clockLine = ("\n" .. text):match("\n%s*clock%s+([^\n]*)") or ""
	status.clocks = {}
	for group in clockLine:gmatch("[^,]+") do -- first core of each group, its clock now and at most, as far as the image lets it
		local first, mhz, most = group:match("cpu(%d+)%s+(%d+)%s+of%s+(%d+)%s*MHz")
		if first then
			status.clocks[#status.clocks + 1] = { tonumber(first), tonumber(mhz), tonumber(group:match("limited%s+to%s+(%d+)") or most) }
		end
	end
	if #status.clocks == 0 and clockLine:match("%d+%s*MHz") then
		local mhz = tonumber(clockLine:match("(%d+)%s*MHz"))
		status.clocks[1] = { 0, mhz, mhz }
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
	-- with more than one node each has a line of its own, "delay  demux1: 100 ms (automatic)"
	local delayMs, rest
	for node, ms, tail in text:gmatch("\n%s*delay%s+(demux%d+):%s*(%d+)%s*ms([^\n]*)") do
		if not delayMs or node == status.source then
			delayMs, rest = ms, tail
		end
	end
	if not delayMs then
		delayMs, rest = text:match("\n%s*delay%s+(%d+)%s*ms([^\n]*)")
	end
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
	-- the time the descrambler took, its batches and the packets it did, for all paths since the module came up
	local csaMs, csaBatches, csaPackets = full:match("csa%s+(%d+),%s*written%s+%d+%s*ms,%s*(%d+)%s+batches,%s*(%d+)%s+packets")
	status.csaMs, status.csaBatches, status.csaPackets = tonumber(csaMs), tonumber(csaBatches), tonumber(csaPackets)
	status.batchSize = tonumber(full:match("(%d+)/batch") or "") -- a batch costs the same however few packets it carries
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
		status.eventLines = {}
		for index, name in ipairs({ "latecw", "badcw" }) do
			local lines = {}
			for _, line in ipairs(readLines(MODULE .. "/" .. name)) do
				if trim(line) ~= "" then
					lines[#lines + 1] = trim(line)
				end
			end
			status.eventLines[index] = lines
		end
		status.events = (status.eventLines[1][#status.eventLines[1]] or "") .. "|" .. (status.eventLines[2][#status.eventLines[2]] or "")
	end
	return status
end

-- a table for each path the module runs, nil for a module without the file
local function readPaths()
	local text = readFile(PATHS)
	if not text then
		return nil
	end
	local paths = {}
	for line in text:gmatch("[^\n]+") do
		local node, rest = line:match("^(demux%d+)%s*(.*)$")
		if node then
			local path = { node = node }
			for key, value in rest:gmatch("(%w+)=(%S+)") do
				path[key] = value
			end
			paths[#paths + 1] = path
		end
	end
	return paths
end

local function number(path, key)
	return tonumber(path[key] or "0") or 0
end

local function copy(status)
	local result = {}
	for key, value in pairs(status) do
		result[key] = value
	end
	return result
end

-- the last late and wrong CW of this path, of any path when the module does not tell the path
local function pathEvents(status, path)
	local node, sid = path.node:sub(6), number(path, "sid")
	local result = {}
	for index, lines in ipairs(status.eventLines) do
		local told, last = false, ""
		for _, line in ipairs(lines) do
			if line:find(" demux=", 1, true) then
				told = true
			end
		end
		for _, line in ipairs(lines) do
			if not told or (line:match("demux=(%d+)") == node and (tonumber(line:match("sid=(%S+)") or "0") or 0) == sid) then
				last = line
			end
		end
		result[index] = last
	end
	return table.concat(result, "|")
end

-- the shadow of each decoder of the path; a reader gets the packets directly on reading its dvr; before shadow= only the one of the main service is known
local function pathShadows(path, shadows)
	if not path.shadow then
		return shadows[path.node] or ""
	end
	local list, seen = {}, {}
	for shadow in path.shadow:gmatch("demux%d+") do
		if not seen[shadow] then
			seen[shadow] = true
			list[#list + 1] = shadow
		end
	end
	return #list > 0 and table.concat(list, " + ") or tr("direct")
end

-- the status of the module with the numbers of one path, which run since it came up
local function pathStatus(status, path, shadows)
	local result = copy(status)
	result.active = true
	result.source = path.node
	result.target = pathShadows(path, shadows)
	result.scrambled = number(path, "scrambled")
	result.descrambled = number(path, "descrambled")
	result.noKey = number(path, "nokey")
	result.pesBad = number(path, "pesbad")
	result.writeErrors = number(path, "werrs")
	result.dropped = number(path, "dropped")
	result.writes = number(path, "bytes") -- stands still while the module holds the path for a late CW
	local keys = {}
	if number(path, "even") > 0 then
		keys[#keys + 1] = "even"
	end
	if number(path, "odd") > 0 then
		keys[#keys + 1] = "odd"
	end
	result.keys = table.concat(keys, " ")
	result.sections = "path"
	result.events = pathEvents(status, path)
	result.frontend = path.fe
	result.parity = path.key
	result.raised = path.raised and number(path, "raised") or nil
	result.ahead = path.ahead and number(path, "ahead") or nil -- the delay a start on a key frame of the fast channel change came with
	result.lead = path.lead and path.lead:match("^%-?%d+$") and tonumber(path.lead) or nil -- how long before its period the word came, negative when late
	result.decoders = path.dec or ""
	local delay = number(path, "delay")
	result.delayMs = delay > 0 and tostring(delay) or ""
	result.delay = delay == 0 and "off" or path.auto == "1" and "automatic" or "fixed"
	local height, scan = (path.video or ""):match("^%d+x(%d+)([ip])")
	result.video = height and height .. scan .. (number(path, "fps") > 0 and tostring(number(path, "fps")) or "") or ""
	if path.ecm then -- the CAID and ECM PID pairs of each decoder, nil for a module that does not tell them
		result.ecms = {}
		for group in (path.ecm .. ","):gmatch("([^,]*),") do
			local list = {}
			for caid, pid in group:gmatch("(%x+):(%x+)") do
				list[#list + 1] = string.format("%04X:%04X", tonumber(caid, 16), tonumber(pid, 16))
			end
			result.ecms[#result.ecms + 1] = list
		end
	end
	return result
end

-- the status for a service that does not run through the module
local function idleStatus(status)
	local result = copy(status)
	result.active, result.source, result.target, result.algo, result.keys, result.video, result.delay, result.delayMs, result.writes, result.sections = false, "", "", "", "", "", "", "", 0, "path"
	for _, counter in ipairs(COUNTERS) do
		result[counter] = 0
	end
	return result
end

-- reader, ECM time and the CAID:ECM PID pair from the ecm.info of the softcam
local function readEcmText()
	for _, path in ipairs({ "/tmp/ecm.info", "/tmp/.oscam/ecm.info", "/var/tmp/.oscam/ecm.info", "/tmp/.ncam/ecm.info", "/var/tmp/.ncam/ecm.info", "/var/tmp/ecm.info" }) do
		local text = readFile(path)
		if text then
			return text
		end
	end
	return nil
end

local function readEcm(text)
	if not text then
		return nil, nil
	end
	text = "\n" .. text
	local value = text:match("\n%s*[Ee][Cc][Mm]%s*[Tt][Ii][Mm][Ee]%s*[:=]%s*(%d+[.,]?%d*)")
	value = value and value:gsub(",", ".") -- OSCam writes a decimal comma when its httplocale has one
	local milliseconds = tonumber(value or "")
	if milliseconds and value:find(".", 1, true) then -- in ms, or in seconds with a decimal point
		milliseconds = milliseconds * 1000
	end
	local lower = text:lower()
	milliseconds = milliseconds or tonumber(lower:match("\n%s*(%d+)%s*msec") or "") -- wicardd and mgcamd
	local reader = text:match("\n%s*reader%s*:%s*([^\n]-)%s*\n") or text:match("\n%s*[Ff][Rr][Oo][Mm]%s*:%s*([^\n]-)%s*\n")
		or text:match("\n%s*source%s*:%s*([^\n]-)%s*\n")
	reader = reader and reader:gsub("%s*%(.*$", "") -- the source line of wicardd and mgcamd adds protocol and address in brackets
	local caid = tonumber(lower:match("\n%s*caid%s*[:=]%s*0x(%x+)") or lower:match("\n%s*caid%s*[:=]%s*(%x+)") or lower:match("caid%s*[:=]?%s*0x(%x+)") or "", 16)
	local pid = tonumber(lower:match("\n%s*pid%s*[:=]%s*0x(%x+)") or lower:match("\n%s*pid%s*[:=]%s*(%x+)") or lower:match("[^%a]pid%s*[:=]?%s*0x(%x+)") or "", 16)
	return reader ~= "" and reader or nil, milliseconds and math.floor(milliseconds + 0.5), caid and pid and string.format("%04X:%04X", caid, pid)
end

-- the softcam that writes the ecm.info, as far as its files tell
local function softcamName()
	for _, entry in ipairs({ { "/tmp/.oscam/oscam.version", "OSCam" }, { "/var/tmp/.oscam/oscam.version", "OSCam" }, { "/tmp/.ncam/ncam.version", "NCam" }, { "/var/tmp/.ncam/ncam.version", "NCam" } }) do
		local file = io.open(entry[1], "r")
		if file then
			file:close()
			return entry[2]
		end
	end
	return tr("Softcam")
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

local workers, workersTime = {}, 0 -- the descrambling threads of the module, to find the cores they run on

local function workerCpu() -- the core a descrambling thread of the module ran on last, nil without one
	for retry = 1, 2 do
		for _, pid in ipairs(workers) do
			local rest = (readFile("/proc/" .. pid .. "/stat") or ""):match("^%d+ %(dmxcsa%d*%) (.*)$")
			local values = {}
			for value in (rest or ""):gmatch("%S+") do
				values[#values + 1] = value
			end
			if values[37] and values[37]:match("^%d+$") then
				return tonumber(values[37])
			end
		end
		if retry == 2 or os.time() - workersTime < 10 then -- a box without them asks no more than every 10 seconds
			break
		end
		workersTime, workers = os.time(), {}
		local pipe = io.popen("ls /proc 2>/dev/null")
		for name in (pipe and pipe:lines() or function() return nil end) do
			if name:match("^%d+$") and trim(readLine("/proc/" .. name .. "/comm")):match("^dmxcsa%d*$") then
				workers[#workers + 1] = name
			end
		end
		if pipe then
			pipe:close()
		end
	end
	return nil
end

local function cpuClock(clocks) -- the clock of the cores the module descrambles on, now and at most, in MHz
	if #clocks < 2 then
		return clocks[1] and clocks[1][2], clocks[1] and clocks[1][3]
	end
	local cpu, result = workerCpu(), clocks[#clocks] -- without a thread the last group, on ARM the big cores
	if cpu then
		for _, clock in ipairs(clocks) do
			if clock[1] <= cpu then
				result = clock
			end
		end
	end
	return result[2], result[3]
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

function Format.short(number) -- 166k, 1,2M, 12M: for a line too narrow for the whole number
	number = math.floor(number)
	if number < 1000 then
		return tostring(number)
	elseif number < 999500 then
		return string.format("%dk", math.floor(number / 1000 + 0.5))
	elseif number < 9950000 then
		return (string.format("%.1fM", number / 1e6):gsub("%.", ","))
	end
	return string.format("%dM", math.floor(number / 1e6 + 0.5))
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
local MARK = 10 -- seconds a box keeps the colour of a problem, so that it does not flicker
local GAP = 60 -- seconds without a change of the key in force, after that the period is measured anew

local function worse(a, b)
	return WORSE:find(b, 1, true) > WORSE:find(a, 1, true) and b or a
end

local clock = misc and misc.new and misc.new()

local function now()
	return clock and clock:getTimeOfDay() or os.time()
end

local function cpuSelf(file) -- seconds Neutrino or its thread ran, the monitor runs in it; os.clock() wraps after about 36 minutes on a 32-bit box
	local fields = {}
	for field in ((readFile(file or "/proc/self/stat") or ""):match("%) (.*)$") or ""):gmatch("%S+") do
		fields[#fields + 1] = field
	end
	return fields[12] and (tonumber(fields[12]) + tonumber(fields[13])) / 100.0 -- utime and stime in ticks of 1/100 s
end

local function cpuCores()
	local cores = 0
	for first, last in (readFile("/sys/devices/system/cpu/online") or ""):gmatch("(%d+)%-?(%d*)") do
		cores = cores + (tonumber(last) or tonumber(first)) - tonumber(first) + 1
	end
	return math.max(1, cores)
end

-- reading is cheap, drawing is not: a slow box draws less often, so that the
-- monitor leaves the CPU to the descrambler
local Pace = { SHARE = 0.1, LIMIT = 5, OPENING = 2 } -- what drawing may take of each core, ticks between two drawings at most, the first ticks draw the whole screen
Pace.__index = Pace

function Pace.new()
	local self = setmetatable({}, Pace)
	self.ticks = 1 -- from one drawing to the next
	self.left = 0
	self.skip = Pace.OPENING
	self.cost = nil -- CPU seconds of a drawing
	self.quiet = 0.0 -- what Neutrino takes of a core without one
	self.previous = nil
	self.cores = cpuCores()
	if self.cores > 1 and cpuSelf("/proc/thread-self/stat") then -- with more cores only the drawing thread is in the descrambler's way, not Neutrino's others
		self.stat = "/proc/thread-self/stat"
	end
	return self
end

function Pace:due() -- asked once a tick, whether this one draws
	local time, cpu = now(), cpuSelf(self.stat)
	if not cpu then
		return true
	end
	if self.skip > 0 then
		self.skip = self.skip - 1
	elseif self.previous then
		local elapsed, used, drawn = time - self.previous[1], cpu - self.previous[2], self.previous[3]
		if elapsed >= 0.3 and elapsed <= 30 then
			if drawn then
				local cost = math.max(0.0, used - self.quiet * elapsed)
				self.cost = self.cost and (3 * self.cost + cost) / 4 or cost
				self.ticks = math.min(Pace.LIMIT, math.max(1, math.floor(self.cost / (Pace.SHARE * self.cores) / INTERVAL + 0.5)))
			else
				self.quiet = (self.quiet + used / elapsed) / 2
			end
		end
	end
	self.left = math.min(self.left, self.ticks) - 1
	local drawn = self.left <= 0
	if drawn then
		self.left = self.ticks
	end
	self.previous = { time, cpu, drawn }
	return drawn
end

local Evaluation = {}
Evaluation.__index = Evaluation

function Evaluation.new(size)
	local self = setmetatable({}, Evaluation)
	self.size = size
	self.history = {} -- written from left to right, 0 is the left end
	for index = 0, size - 1 do
		self.history[index] = "-"
	end
	self.seconds = {} -- the second of the service each block stands for
	self.periods = {} -- the key that came into force in a block and its colour
	self.count = 0
	self.flipped = nil
	self.lead = nil
	self.late = false -- a word came too late for the delay, the next period is the one it opened
	self.noKey = nil
	self.bad = false -- packets without a key in the period that began last: its word was wrong
	self.marked = nil -- the block of the period that began last
	self.cursor = 0
	self.last = nil -- the block written last, it gets the frame
	self.recent = {}
	self.delta = {}
	self.deltas = {} -- interval and numbers of the last ticks, for a page that is not drawn every tick
	self.hold = 0
	self.marks = {} -- the colour of a problem of each box and until when it stays
	self.empty = 0 -- ticks in a row without packets from the tuner
	self.parity = nil
	self.flips = nil -- first and last change of the key in force and how many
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
			state = (self.delta.writeErrors > 0 or self.delta.dropped > 0) and "r" or events and "a" or waiting and "-" or "g"
		end
		table.insert(self.deltas, { self.interval, self.delta })
		if #self.deltas > Pace.LIMIT then
			table.remove(self.deltas, 1)
		end
	else
		self.hold = 0
		self.deltas = {}
	end
	self.previous = status
	self:updateMarks(status, now)
	self:updatePeriod(status, now)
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
		if self.count > 0 and self.cursor == 0 then -- a new round of the bar starts empty, its seconds count on
			local old = self.marked and self.periods[self.marked]
			self.seconds, self.periods, self.marked = {}, {}, nil
			if self.parity and not self.flipped then -- its first block names the key still in force, so that one sees where one is
				self.periods[0] = { self.parity, old and old[2] or "g", true }
				self.marked = 0
			end
		end
		self.count = self.count + 1
		self.seconds[self.cursor] = tostring(self.count)
		self.periods[self.cursor] = self.flipped or self.periods[self.cursor]
		if self.flipped then
			self.marked = self.cursor
			self.flipped = nil
		end
		if self.bad and self.marked and self.periods[self.marked] then -- red before yellow
			self.periods[self.marked] = { self.periods[self.marked][1], "r", self.periods[self.marked][3] }
		end
		self.history[self.cursor] = state -- one block per tick
		self.last = self.cursor
		self.cursor = (self.cursor + 1) % self.size
	end
end

-- the crypto period from the changes of the key in force, the same for every provider
function Evaluation:window(ticks) -- seconds and numbers of the last ticks together, those since the drawing before
	local interval, delta = 0, {}
	for index = math.max(1, #self.deltas - ticks + 1), #self.deltas do
		local part = self.deltas[index]
		interval = interval + part[1]
		for _, counter in ipairs(COUNTERS) do
			delta[counter] = (delta[counter] or 0) + part[2][counter]
		end
	end
	return interval, delta
end

function Evaluation:updatePeriod(status, now)
	local parity = status and status.parity
	local lead = status and status.lead
	if lead ~= self.lead then -- negative only while the delay did not cover the word, set before its period begins
		self.lead = lead
		self.late = self.late or (lead ~= nil and lead < 0)
	end
	local flipped = false
	if parity == "even" or parity == "odd" then
		if self.parity and parity ~= self.parity then
			if self.flips and now - self.flips[2] > GAP then
				self.flips = nil
			end
			self.flips = self.flips and { self.flips[1], now, self.flips[3] + 1 } or { now, now, 1 }
			self.flipped = { parity, self.late and "a" or "g" }
			self.late, self.bad = false, false
			flipped = true
		end
		self.parity = parity
	end
	local noKey = status and status.noKey
	if not flipped and noKey and self.noKey and noKey > self.noKey then -- not in the tick of the change: those can be the last of the period before
		self.bad = true
	end
	self.noKey = noKey
end

-- seconds, once a whole period lay between two changes
function Evaluation:period()
	return self.flips and self.flips[3] > 1 and (self.flips[2] - self.flips[1]) / (self.flips[3] - 1) or nil
end

-- tuner without packets, the delay raised or packets dropped, noise or write errors for the decoder
function Evaluation:updateMarks(status, now)
	local raised = status and status.raised
	local delta = self.delta
	if status and status.active and delta.scrambled then
		local events = {}
		self.empty = delta.scrambled > 0 and 0 or self.empty + 1
		if self.empty > 2 then
			events[0] = "r"
		end
		if delta.dropped > 0 then
			events[2] = "r"
		elseif raised and self.raised and raised > self.raised then
			events[2] = "a"
		end
		if delta.writeErrors > 0 then
			events[3] = "r"
		elseif delta.noKey > 0 then
			events[3] = "a"
		end
		for index, color in pairs(events) do
			local mark = self.marks[index]
			if mark and mark[2] > now then
				color = worse(color, mark[1])
			end
			self.marks[index] = { color, now + MARK }
		end
	end
	self.raised = raised
end

function Evaluation:boxColor(index, active, now)
	local mark = self.marks[index]
	if not active then
		return "d"
	end
	return mark and mark[2] > now and mark[1] or "g"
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
	HISTORY_TITLE = { 70, 528, 300, 22 },
	PILL = { 980, 60, 240, 40 },
	BOXINFO = { 760, 114, 460, 22 },
	SYSINFO = { 600, 136, 620, 18 },
	RING_CENTER = { 230, 300 },
	RING_RADIUS = 125,
	RING_DOTS = 48,
	RING_DOT = 15,
	PERCENT = { 115, 245, 230, 60 }, -- the ring's texts 10 higher than in Enigma2
	RING_TITLE = { 115, 307, 230, 22 },
	PACKETS = { 95, 333, 270, 24 },
	LIVE = { 60, 458, 340, 30 },
	SERVICE = { 420, 139, 530, 40 }, -- left of the system line
	PAGE = { 450, 60, 510, 40 }, -- between the title and the status pill
	PAGE_ARROWS = { 860, 646, 23, 16 }, -- right of the colour keys, which keys the page takes, as a picture as not every font has the arrows
	PAGE_HELP = { 891, 640, 164, 28 },
	SUBLINE = { 420, 179, 800, 26 },
	CHAIN_X = 420,
	CHAIN_Y = 217,
	CHAIN_HEIGHT = 70.5,
	SOFTCAM_Y = 287.5, -- the box of the softcam under the dmxcsa box, as high as the chain, its picture starts with the arrow up
	SOFTCAM_ARROW = 30.5,
	CHAIN_WIDTH = 165,
	CHAIN_GAP = 40,
	CHAIN_ARROW = 18, -- the height of the arrows between the boxes, in the colour of the box they come from
	ROWS_X = 420,
	ROWS_Y = 405,
	ROWS_DX = 410,
	ROWS_DY = 58,
	HISTORY_Y = 532,
	HISTORY_X0 = 70,
	HISTORY_X1 = 1220,
	HISTORY = 30,
	HISTORY_HEIGHT = 38,
	TEST = { 395, 528, 500, 22 }, -- in the middle of the title line of the bar
	LEGEND_RIGHT = 1219,
	LEGEND_Y = 527.7, -- its larger text on the baseline of the title of the bar
	LEGEND_BOX = 11,
	LEGEND = { { "no data", 0x3d3d42 }, { "ok", 0x46d778 }, { "warning", 0xf0b428 }, { "disturbance", 0xe11423 } },
	CHAIN_TITLES = { "Tuner", "dmxcsa", "Shadow", "Video/Audio" },
	ROLES = { main = "Main picture", pip = "PiP", dvr = "Stream/Recording" },
	ROW_TITLES = { "BITRATE", "PACKETS/S", "DATA", "TOTAL PACKETS" },
	FRAMES = { [0] = true, [2] = true, [3] = true }, -- the boxes with a frame of their own colour, the one of dmxcsa stays red
	KEYS_Y = 642,
	KEYS = { { "red", 0xe11423, 60 }, { "green", 0x46d778, 260 }, { "yellow", 0xf4c400, 460 }, { "blue", 0x3c78f0, 660 } },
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

local function font(size, bold) -- a font of the size Enigma2 calls Regular;size, or Bold;size
	local entry = fonts[size .. (bold and "b" or "")]
	if not entry then
		-- Neutrino picks the largest size that fits dx and dy. The height of its fonts
		-- runs well above their size, so the size is taken from the width of ten
		-- digits, which in a sans font come to about 5.6 times the size; Neutrino
		-- refuses more than the screen's width or 100 pixels of height. The height
		-- keeps a narrow font from growing far past it.
		local pixels = size * factor
		local width = math.min(SCREEN.X_RES, math.floor(pixels * 5.6 + 0.5))
		local id, problem = n:getDynFont(width, math.min(100, math.floor(pixels * 1.4 + 0.5)), "0123456789", bold and 1 or 0)
		if not id then
			print(string.format("[dmxcsamonitor] no font of %d pixels (%s), using the menu font", math.floor(pixels + 0.5), tostring(problem)))
		end
		entry = id and { true, id } or { false, FONT.MENU }
		fonts[size .. (bold and "b" or "")] = entry
	end
	return entry
end

local function textWidth(size, text, bold)
	local entry = font(size, bold)
	if entry[1] then
		return n:getRenderWidth(true, entry[2], text)
	end
	return n:getRenderWidth(entry[2], text)
end

-- the text inside the box x, y, w, h (screen pixels), vertically centred
local function drawText(text, x, y, w, h, size, color, align, bold)
	if text == nil or text == "" then
		return
	end
	if align == "right" then
		local width = textWidth(size, text, bold)
		if width < w then
			x, w = x + w - width, width
		end
	end
	local center = align == "center" and 1 or 0 -- Neutrino centres with the width of the real glyphs
	local entry = font(size, bold)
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
	self.evaluations = {} -- for each page, so that its history runs on while another one is shown
	self.pages = {}
	self.page = "main"
	self.ecm = {} -- the last reader, ECM time and CAID of the softcam, of whichever service
	self.ecms = {} -- the last reader, ECM time and CAID of each CAID:ECM PID pair the pages descramble
	self.cache = {}
	self.pace = Pace.new()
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
		page = label(Layout.PAGE, 20, WHITE, "center"),
		pagehelp = label(Layout.PAGE_HELP, 20, WHITE),
		subline = label(Layout.SUBLINE, 16, GREY),
		test = label(Layout.TEST, 15, COLORS.a, "center"),
		author = label(Layout.AUTHOR, 14, GREY, "right"),
	}
	local info = self.labels.boxinfo -- the line of the box ends where the time begins, white it stands out of the line
	local clock = textWidth(14, "00:00:00") + 1
	self.labels.clock = { x = info.x + info.w - clock, y = info.y, w = clock, h = info.h, size = 14, color = WHITE, align = "right" }
	info.w = info.w - clock - scale(8)
	local pill = Layout.PILL
	self.labels.pilltext = label({ pill[1] + 36, pill[2], pill[3] - 50, pill[4] }, 20, WHITE, "center") -- centered in the room right of the dot
	local softcamX = Layout.CHAIN_X + Layout.CHAIN_WIDTH + Layout.CHAIN_GAP
	local softcamY = Layout.SOFTCAM_Y + Layout.SOFTCAM_ARROW -- inside the same as the boxes of the chain
	self.labels.softcamname = label({ softcamX + 13, softcamY + 7, 80, 16 }, 12, CORNER, "left")
	self.labels.softcamvalue = label({ softcamX + 4, softcamY + 21, Layout.CHAIN_WIDTH - 8, 26 }, 19, WHITE, "center")
	self.labels.softcamtitle = label({ softcamX + 4, softcamY + 44, Layout.CHAIN_WIDTH - 8, 18 }, 12, GREY, "center")
	self.labels.lead = label({ softcamX + Layout.CHAIN_WIDTH / 2 + 12, Layout.SOFTCAM_Y + (Layout.SOFTCAM_ARROW - 18) / 2, Layout.CHAIN_WIDTH / 2 + 20, 18 }, 12, COLORS.g, "left") -- beside the arrow
	for index = 0, 3 do -- the type small in the corner, the node large, what it does below; drawn with the box
		local x = Layout.CHAIN_X + index * (Layout.CHAIN_WIDTH + Layout.CHAIN_GAP)
		self.labels["chaintitle" .. index] = label({ x + 13, Layout.CHAIN_Y + 7, Layout.CHAIN_WIDTH - 36, 16 }, 12, index == 1 and 0xd0a0a4 or CORNER, "left")
		self.labels["chainnode" .. index] = label({ x + 4, Layout.CHAIN_Y + 21, Layout.CHAIN_WIDTH - 8, 26 }, 19, WHITE, "center")
		self.labels["chaininfo" .. index] = label({ x + 4, Layout.CHAIN_Y + 44, Layout.CHAIN_WIDTH - 8, 18 }, 12, index == 1 and 0xaa787d or GREY, "center")
		self:region("chain" .. index, OX + scale(x), OY + scale(Layout.CHAIN_Y), scale(165.5) + 1, scale(Layout.CHAIN_HEIGHT) + 1)
		if index < 3 then -- from the frame to the next one
			self:region("arrow" .. index, OX + scale(x + 165.5), OY + scale(Layout.CHAIN_Y + (Layout.CHAIN_HEIGHT - Layout.CHAIN_ARROW) / 2), scale(Layout.CHAIN_GAP - 0.5), scale(Layout.CHAIN_ARROW))
		end
	end
	for index = 0, #Layout.ROW_TITLES - 1 do
		local x = Layout.ROWS_X + index % 2 * Layout.ROWS_DX
		local y = Layout.ROWS_Y + math.floor(index / 2) * Layout.ROWS_DY
		self.labels["value" .. index] = label({ x + 16, y + 16, 250, 30 }, 23, WHITE)
		self.labels["extra" .. index] = label({ x + 200, y + 20, 180, 24 }, 14, GREY, "right")
	end
	for name, entry in pairs(self.labels) do
		if name ~= "pilltext" and not name:find("^softcam") and not name:find("^chain") then -- the texts of the pill and the boxes go with their picture
			self:region(name, entry.x, entry.y, entry.w, entry.h)
		end
	end
	self:region("pill", OX + scale(pill[1]), OY + scale(pill[2]), scale(pill[3]), scale(pill[4]))
	local arrows = Layout.PAGE_ARROWS
	self:region("pagearrows", OX + scale(arrows[1]), OY + scale(arrows[2]), scale(arrows[3]) + 1, scale(arrows[4]) + 1)
	self:region("softcam", OX + scale(softcamX), OY + scale(Layout.SOFTCAM_Y), scale(165.5) + 1, scale(Layout.SOFTCAM_ARROW + Layout.CHAIN_HEIGHT) + 1)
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
	self.line = math.max(2, scale(1.3)) -- in the gap to the older block on its left, where the new period begins
	local left, top = first[1] - scale(6), first[2] - scale(3) - 1
	self:region("history", left, top, last[1] + last[3] + scale(6) - left, first[2] + first[4] + scale(16) - top)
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
	drawText(string.format(tr("Last %d seconds"), math.floor(Layout.HISTORY * INTERVAL)), self.labels.historytitle.x, self.labels.historytitle.y, self.labels.historytitle.w, self.labels.historytitle.h, 14, GREY)
	local author = self.labels.author
	drawText(string.format("v%s  ·  original by keggy6893", VERSION), author.x, author.y, author.w, author.h, 14, GREY, "right")
	-- the titles in the background, in the language set
	local ring = Layout.RING_TITLE
	drawText(tr("% descrambled"), OX + scale(ring[1]), OY + scale(ring[2]), scale(ring[3]), scale(ring[4]), 17, GREY, "center")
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
	self:setText("boxinfo", imageText() .. " ·")
	if #self.pages == 0 then
		self:refresh()
	end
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

-- the boxes of these texts overlap, Neutrino clears a whole box before it draws in it
local TEXT_OVERLAPS = { sysinfo = "service", service = "sysinfo" }

function Monitor:setText(name, text, color)
	local entry = self.labels[name]
	color = color or entry.color
	local key = text .. "\0" .. color
	if self.cache[name] ~= key then
		self.cache[name] = key
		self:clear(name)
		drawText(text, entry.x, entry.y, entry.w, entry.h, entry.size, color, entry.align)
		local other = TEXT_OVERLAPS[name] -- its box cut into this one: draw it again on top
		local cached = other and self.cache[other]
		if cached then
			local area = self.labels[other]
			local otherText, otherColor = cached:match("^(.*)\0(%d+)$")
			drawText(otherText, area.x, area.y, area.w, area.h, area.size, tonumber(otherColor), area.align)
		end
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

-- a box of the chain with its frame, led and texts; the node and the line below in the colour of a problem
function Monitor:setChain(index, color, title, node, info)
	local problem = color == "a" or color == "r"
	local key = color .. "\0" .. title .. "\0" .. node .. "\0" .. info
	if self.cache["chain" .. index] ~= key then
		self.cache["chain" .. index] = key
		self:clear("chain" .. index)
		local region = self.regions["chain" .. index]
		if Layout.FRAMES[index] then
			icon("box_" .. color, region.x, region.y)
		end
		local entryTitle, entryNode, entryInfo = self.labels["chaintitle" .. index], self.labels["chainnode" .. index], self.labels["chaininfo" .. index]
		drawText(title, entryTitle.x, entryTitle.y, entryTitle.w, entryTitle.h, entryTitle.size, entryTitle.color, "left")
		drawText(node, entryNode.x, entryNode.y, entryNode.w, entryNode.h, entryNode.size, problem and COLORS[color] or WHITE, "center")
		drawText(info, entryInfo.x, entryInfo.y, entryInfo.w, entryInfo.h, entryInfo.size, problem and COLORS[color] or entryInfo.color, "center")
		local x = Layout.CHAIN_X + index * (Layout.CHAIN_WIDTH + Layout.CHAIN_GAP)
		icon("led_" .. color, OX + scale(x + Layout.CHAIN_WIDTH - 18), OY + scale(Layout.CHAIN_Y + 8))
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

local function ask(path) -- an answer of Neutrino's web server
	local pipe = io.popen("wget -q -T 1 -O - 'http://127.0.0.1" .. path .. "' 2>/dev/null")
	local answer = pipe and pipe:read("*a") or ""
	if pipe then
		pipe:close()
	end
	return answer
end

function Monitor:serviceName()
	-- Neutrino's web server knows the running channel; asked every few seconds only
	self.serviceTicks = (self.serviceTicks or 0) - 1
	if self.serviceTicks <= 0 then
		self.serviceTicks = 5
		local answer = ask("/control/getchannel?format=json")
		self.service = answer:match('"name"%s*:%s*"([^"]*)"') or ""
		local id = answer:match('"id"%s*:%s*"?(%x+)"?')
		self.serviceSid = id and tonumber(id:sub(-4), 16) or 0 -- the program number is the lowest 16 bits of the channel id
	end
	return self.service
end

function Monitor:channelName(sid, tsid, onid) -- the name of a program number from the channel list, asked once a minute only
	if not self.channels or os.time() - self.channelsTime > 60 then
		self.channels, self.sids, self.channelsTime = {}, {}, os.time()
		for id, name in ask("/control/channellist"):gmatch("(%x+) ([^\n]+)") do
			-- the channel id holds transport stream id, original network id and program number in its lowest 48 bits
			local key = string.format("%d:%d:%d", tonumber(id:sub(-4), 16) or 0, tonumber(id:sub(-12, -9), 16) or 0, tonumber(id:sub(-8, -5), 16) or 0)
			local program = tonumber(id:sub(-4), 16)
			if program and not self.channels[key] then
				self.channels[key] = name
				local names = self.sids[program] or {}
				names[name] = true
				self.sids[program] = names
			end
		end
	end
	local name = self.channels[string.format("%d:%d:%d", sid, tsid or 0, onid or 0)]
	if not name then -- without the transponder only a program number the list has once tells the name
		local count, only = 0, nil
		for candidate in pairs(self.sids[sid] or {}) do
			count, only = count + 1, candidate
		end
		name = count == 1 and only or nil
	end
	return name
end

-- reads the ecm.info only when it changed, so that no entry of a service is missed between two readings
function Monitor:pollEcm()
	local text = readEcmText()
	if text == self.ecmText then
		return
	end
	self.ecmText = text
	local reader, milliseconds, pair = readEcm(text)
	if text and not pair and not milliseconds then -- a file the softcam is just writing
		return
	end
	self.ecm = { reader = reader, milliseconds = milliseconds, caid = pair and pair:sub(1, 4) }
	if pair then
		self.ecms[pair] = self.ecm
	end
end

-- a page for each path of the module, the one of the main picture always first
-- from the time the descrambler took over the last ticks, what it could do on one core, in Mbit/s
function Monitor:updateCapacity(status) -- from the time the descrambler took over the last ticks, what it could do on one core at its highest clock
	local now, most = cpuClock(status and status.clocks or {})
	local share = now and most and most > 0 and now / most or 1.0 -- a governor that lowers the clock makes each packet take longer
	local ms, packets = status and status.csaMs, status and status.csaPackets
	if status and status.batchSize and status.csaBatches then -- as full batches, what a load that fills them would get
		packets = status.csaBatches * status.batchSize
	end
	local last = self.csa and self.csa[#self.csa]
	if not ms or not self.csa or (last and (ms < last[1] or packets < last[2])) then
		self.csa = {}
	end
	if ms then
		self.csa[#self.csa + 1] = { ms, packets, share }
		if #self.csa > 6 then
			table.remove(self.csa, 1)
		end
		local first, newest = self.csa[1], self.csa[#self.csa]
		local spent, done, full = newest[1] - first[1], newest[2] - first[2], 0
		for index = 2, #self.csa do -- each second at the clock of its two ends
			full = full + (self.csa[index][1] - self.csa[index - 1][1]) * (self.csa[index][3] + self.csa[index - 1][3]) / 2
		end
		if spent >= 20 and done > 0 and full > 0 then -- below that a millisecond more or less moves it too much
			self.capacity = done * 188 * 8 / (full / 1000.0) / 1e6
		end
	end
end

function Monitor:refresh()
	local status = readStatus()
	local paths = status and readPaths()
	self:updateCapacity(status)
	local current = self:serviceName()
	local pages = {}
	if paths then -- the sound of the main picture on a path of its own (DreamNextGen) is no service of its own
		local services = {}
		for _, path in ipairs(paths) do
			if path.role ~= "audio" then
				services[#services + 1] = path
			end
		end
		paths = services
	end
	self.paths = paths and #paths -- how many the module runs, nil for a module that does not tell
	if not paths then -- without the paths of the module the page shows its numbers as one
		pages[1] = { key = "main", status = status, name = current, role = "" }
	else
		local main
		local keys = {}
		for _, path in ipairs(paths) do
			local sid = number(path, "sid")
			local role = path.role == "pip" and "pip" or path.role == "main" and "main" or "dvr"
			local tsid, onid = number(path, "tsid"), number(path, "onid") -- the same for all paths of a demux
			local name = sid == self.serviceSid and current ~= "" and current or self:channelName(sid, tsid, onid)
			local names, seen = {}, {}
			for hex in (path.decsid or ""):gmatch("0x(%x+)") do -- the service of each decoder, all on the transponder of the path
				local decSid = tonumber(hex, 16)
				local decName = decSid == self.serviceSid and current ~= "" and current or decSid > 0 and self:channelName(decSid, tsid, onid)
				if decName and not seen[decName] then
					names[#names + 1], seen[decName] = decName, true
				end
			end
			if #names > 0 then
				name = table.concat(names, " + ")
			end
			if role == "main" and not main then
				main = path.node .. ":" .. sid
				-- the PiP on the same transponder: one path feeds both decoders
				pages[#pages + 1] = { key = "main", status = pathStatus(status, path, status.shadows), name = name or current, role = (path.dec or ""):find(",", 1, true) and "main+pip" or "main" }
			else
				local key = path.node .. ":" .. sid
				keys[key] = (keys[key] or 0) + 1
				if keys[key] > 1 then -- several readers of one service, each a page of its own
					key = key .. "#" .. keys[key]
				end
				pages[#pages + 1] = { key = key, status = pathStatus(status, path, status.shadows), name = name or string.format("%s  ·  SID 0x%04x", path.node, sid), role = role }
			end
		end
		if not main then -- the main picture without the module, e.g. a free channel
			main = ":" .. current
			pages[#pages + 1] = { key = "main", status = idleStatus(status), name = current, role = "main" }
		end
		if main ~= self.main then -- a new service starts its history anew
			self.main = main
			self.evaluations.main = nil
		end
		local order = { main = 0, pip = 1, dvr = 2 }
		for index, page in ipairs(pages) do
			page.order = (page.key == "main" and 0 or order[page.role]) * 100 + index
		end
		table.sort(pages, function(a, b) return a.order < b.order end)
	end
	local evaluations = {}
	for _, page in ipairs(pages) do
		evaluations[page.key] = self.evaluations[page.key] or Evaluation.new(Layout.HISTORY)
		evaluations[page.key]:update(page.status, self.now or os.time())
	end
	self.evaluations = evaluations
	self.pages = pages
	local ecms = {} -- not those of a service before or of a fast channel change
	for _, page in ipairs(pages) do
		for _, group in ipairs(page.status and page.status.ecms or {}) do
			for _, pair in ipairs(group) do
				ecms[pair] = self.ecms[pair]
			end
		end
	end
	self.ecms = ecms
	if not evaluations[self.page] then
		self.page = "main"
	end
end

function Monitor:testTarget() -- the demux of the page shown, nil for a module without its paths
	for _, page in ipairs(self.pages) do
		if page.key == self.page and self.paths and page.status and page.status.source ~= "" then
			return page.status.source
		end
	end
	return nil
end

function Monitor:turn(step) -- goes through the paths of the module, shown right away and not only at the next tick
	if #self.pages > 1 then
		local at = 1
		for index, page in ipairs(self.pages) do
			if page.key == self.page then
				at = index
			end
		end
		self.page = self.pages[(at - 1 + step) % #self.pages + 1].key
		self.pace.skip = 1 -- drawn between two ticks
		self:update()
	end
end

function Monitor:update()
	local page, number = self.pages[1], 1
	for index, entry in ipairs(self.pages) do
		if entry.key == self.page then
			page, number = entry, index
		end
	end
	local status, role = page.status, page.role
	local evaluation = self.evaluations[page.key]
	self.evaluation = evaluation
	local color, text = evaluation:state(status)
	self:setPill(color, text)
	self:setText("service", page.name ~= "" and page.name or "–")
	local roles = {}
	for part in role:gmatch("[^+]+") do
		roles[#roles + 1] = tr(Layout.ROLES[part])
	end
	local pageText = table.concat(roles, " + ")
	if #self.pages > 1 then
		pageText = pageText .. string.format("  ·  %d / %d", number, #self.pages)
	end
	self:setText("page", pageText)
	if #self.pages > 1 then
		self:setIcon("pagearrows", "arrows")
	elseif self.cache.pagearrows then
		self.cache.pagearrows = nil
		self:clear("pagearrows")
	end
	self:setText("pagehelp", #self.pages > 1 and tr("Scroll") or "")
	local subtitle = tr("Live descrambling")
	if self.paths and self.paths > 0 then
		subtitle = subtitle .. "  ·  " .. (self.paths == 1 and tr("1 service") or string.format(tr("%d services"), self.paths))
	end
	self:setText("subtitle", subtitle)
	local sink = role == "dvr" and tr("Reader") or tr("Decoder")
	if role ~= "dvr" and status and status.decoders and status.decoders ~= "" then -- the decoders of the path, from fields older modules do not have
		local numbers = {}
		for number in status.decoders:gmatch("%d+") do
			numbers[#numbers + 1] = number
		end
		sink = sink .. " " .. table.concat(numbers, " + ")
	end
	local titles = { tr("Tuner"), "dmxcsa", tr("Shadow"), role == "dvr" and tr(Layout.ROLES.dvr) or tr("Video/Audio") }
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
		for index = 0, #Layout.ROW_TITLES - 1 do
			self:setText("value" .. index, "–")
			self:setText("extra" .. index, "")
		end
		nodes = { "–", tr("off"), "–", sink }
	else
		self:updateCounters(status, color, active)
		if active then
			nodes = { status.source ~= "" and status.source or "–", status.algo ~= "" and status.algo or "CSA", status.target ~= "" and status.target or "–", sink }
		else
			nodes = { "–", status.enabled and tr("ready") or tr("off"), "–", sink }
		end
	end
	local infos = active and self:nodeInfos(status, evaluation) or { "", "", "", "" }
	local now = self.now or os.time()
	for index, node in ipairs(nodes) do
		local boxColor = Layout.FRAMES[index - 1] and evaluation:boxColor(index - 1, active, now) or (active and (color ~= "d" and color or "g") or "d")
		self:setChain(index - 1, boxColor, titles[index], node, infos[index])
		if index < 4 then -- what a box hands on, in its colour
			self:setIcon("arrow" .. (index - 1), "arrow_" .. boxColor)
		end
	end
	self:updateEcm(status, active, page.key)
	self:updateHistory()
	self:updateTest(status)
	self:updateSystem(status)
end

-- what each box of the chain adds below its node, from fields older modules do not have
function Monitor:nodeInfos(status, evaluation)
	local frontend = tonumber(status.frontend or "")
	local tuner = frontend and "Tuner " .. string.char(65 + frontend) or ""
	local parts = {}
	local interval, delta = evaluation:window(self.pace.ticks)
	if self.capacity and interval >= 0.3 and interval <= 30 then -- this service of what the box can descramble
		parts[#parts + 1] = string.format(tr("%d%% capacity"), math.floor(100 * delta.descrambled * 188 * 8 / interval / 1e6 / self.capacity + 0.5))
	end
	local period = evaluation:period()
	if period then
		parts[#parts + 1] = string.format(tr("period %ds"), math.floor(period + 0.5))
	end
	local shadow = ""
	if status.delayMs ~= "" then
		shadow = "+" .. status.delayMs .. " ms"
		if status.delay == "automatic" and status.raised and status.raised > 0 then
			shadow = shadow .. "  ·  " .. string.format(tr("%d× raised"), status.raised)
		elseif status.ahead and status.ahead > 0 then -- raised it says more, both do not fit
			shadow = shadow .. "  ·  FCC"
		end
	end
	local decoder = {}
	if status.video ~= "" then
		decoder[#decoder + 1] = status.video
	end
	local text = table.concat(decoder, "  ·  ")
	if status.noKey > 0 then -- once there were some, they stay for this service
		decoder[#decoder + 1] = string.format(tr("%s without CW"), Format.thousands(status.noKey))
		text = table.concat(decoder, "  ·  ")
		local entry = self.labels["chaininfo3"]
		if entry and textWidth(entry.size, text) > entry.w then -- the short number only where the whole one does not fit
			decoder[#decoder] = string.format(tr("%s without CW"), Format.short(status.noKey))
			text = table.concat(decoder, "  ·  ")
		end
	end
	return { tuner, table.concat(parts, "·"), shadow, text } -- the dot alone in the tight line of dmxcsa, a narrow font keeps its space wide
end

local testStarted, testSince = nil, 0 -- the test started last and when: the module often takes it before the next tick
local TEST_SHOWN = 5

function Monitor:updateTest(status)
	local waiting = trim(readLine(TEST))
	if waiting == "" and testStarted and os.time() - testSince < TEST_SHOWN then
		waiting = testStarted
	end
	local target = waiting:match("@(.+)$")
	waiting = waiting:gsub("@.*$", "")
	if target and target ~= (status and status.source) then -- a test for the service of another page
		waiting = ""
	end
	local text = ""
	if waiting == "bad" then
		text = tr("Test: next CW will be wrong ...")
	elseif waiting ~= "" then
		text = string.format(tr("Test: next CW comes %s ms late ..."), waiting)
	end
	self:setText("test", text)
end

-- only while dmxcsa descrambles, the file of a channel before can stay behind
function Monitor:updateEcm(status, active, key)
	local entry = {}
	if active and status.ecms then -- the entry of the service of this page, the one of its first decoder first
		for _, group in ipairs(status.ecms) do
			for _, pair in ipairs(group) do
				entry = next(entry) == nil and self.ecms[pair] or entry
			end
		end
	elseif active and key == "main" then -- without the CA systems of the module the last entry, of the main picture or not
		entry = self.ecm
	end
	local milliseconds = entry.milliseconds
	local lead = active and status.lead
	local color
	if not milliseconds then
		color = "d"
	elseif lead then -- whether the word was in time for the delay, a slow ECM time does not matter with lead enough
		color = lead >= LEAD_SHORT and "g" or lead >= 0 and "a" or "r"
	else -- a module without the lead
		color = milliseconds < 500 and "g" or milliseconds < 1500 and "a" or "r"
	end
	local problem = color == "a" or color == "r" -- coloured only on a problem, like the boxes of the chain
	local name = softcamName() or ""
	local function join(reader) -- reader and CAID, either may be missing
		local parts = {}
		parts[#parts + 1] = reader
		parts[#parts + 1] = entry.caid
		return table.concat(parts, "  ·  ")
	end
	local value = not milliseconds and "–" or string.format("%d ms", milliseconds)
	local title = join(entry.reader)
	local seconds = lead and (string.format("%.1f", math.abs(lead) / 1000)):gsub("%.", ",")
	local leadText = not lead and "" or lead >= 0 and string.format(tr("lead %s s"), seconds) or string.format(tr("%s s late"), seconds)
	local leadColor = (not lead or lead >= LEAD_SHORT) and COLORS.g or lead >= 0 and COLORS.a or COLORS.r
	local key = color .. name .. value .. title .. leadText .. tostring(leadColor)
	if self.cache.softcam ~= key then
		self.cache.softcam = key
		self:clear("softcam")
		local region = self.regions.softcam
		icon("softcam_" .. color, region.x, region.y)
		icon("led_" .. color, OX + scale(Layout.CHAIN_X + Layout.CHAIN_WIDTH + Layout.CHAIN_GAP + Layout.CHAIN_WIDTH - 18), OY + scale(Layout.SOFTCAM_Y + Layout.SOFTCAM_ARROW + 8))
		local entryName, entryValue, entryTitle = self.labels.softcamname, self.labels.softcamvalue, self.labels.softcamtitle
		local reader = entry.reader
		while reader and reader ~= "" and textWidth(entryTitle.size, title) > entryTitle.w do -- a long reader shortened so that the CAID stays whole
			reader = reader:sub(1, -2):gsub("%s+$", "")
			title = join(reader .. "…")
		end
		drawText(name, entryName.x, entryName.y, entryName.w, entryName.h, entryName.size, CORNER, "left")
		drawText(value, entryValue.x, entryValue.y, entryValue.w, entryValue.h, entryValue.size, problem and COLORS[color] or color == "g" and WHITE or GREY, "center")
		drawText(title, entryTitle.x, entryTitle.y, entryTitle.w, entryTitle.h, entryTitle.size, problem and COLORS[color] or GREY, "center")
		local entryLead = self.labels.lead
		drawText(leadText, entryLead.x, entryLead.y, entryLead.w, entryLead.h, entryLead.size, leadColor, "left")
	end
end

function Monitor:updateHistory()
	local evaluation = self.evaluation
	local parts = {}
	for index = 0, Layout.HISTORY - 1 do
		local period = evaluation.periods[index]
		parts[#parts + 1] = evaluation.history[index] .. (evaluation.seconds[index] or "") .. (period and period[1] .. period[2] .. tostring(period[3]) or "")
	end
	local key = table.concat(parts, ",") .. tostring(evaluation.last)
	if self.cache.history ~= key then
		self.cache.history = key
		self:clear("history")
		if evaluation.last then
			local block = self.blocks[evaluation.last]
			box(block[1] - self.frame, block[2] - self.frame, block[3] + 2 * self.frame, block[4] + 2 * self.frame, 0xffffff)
		end
		for index = 0, Layout.HISTORY - 1 do
			local block = self.blocks[index]
			local state = evaluation.history[index]
			box(block[1], block[2], block[3], block[4], COLORS[state])
			drawText(evaluation.seconds[index], block[1], block[2], block[3], block[4], 11, SECOND_COLORS[state], "center")
			local period = evaluation.periods[index]
			if period then -- yellow when the word came too late for the delay, red when it was wrong
				local color = (period[2] == "a" or period[2] == "r") and COLORS[period[2]] or WHITE
				if not period[3] then -- only where a period began, not where it goes on
					box(block[1] - scale(3) - math.floor(self.line / 2), block[2] - scale(3), self.line, block[4] + scale(9), color)
				end
				drawText(period[1], block[1] - scale(6), block[2] + block[4] + scale(2), block[3] + scale(12), scale(14), 11, color, "center")
			end
		end
	end
end

function Monitor:updateCounters(status, color, active)
	local evaluation = self.evaluation
	local interval, delta = evaluation:window(self.pace.ticks)
	local hint = ""
	if (delta.writeErrors or 0) > 0 then
		hint = "   ·   " .. tr("write errors")
	elseif (delta.dropped or 0) > 0 then
		hint = "   ·   " .. tr("packets dropped")
	elseif (delta.noKey or 0) > 3 then
		hint = "   ·   " .. tr("packets without CW")
	end
	-- algorithm, CWs and picture stand in the boxes
	self:setText("subline", "dmxcsa " .. (status.version ~= "" and status.version or "?") .. "   ·   " .. (active and tr("ACTIVE") or tr("READY")) .. hint)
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
	local live = active and delta.scrambled and Format.percent(delta.descrambled, delta.scrambled)
	self:setText("live", string.format("Live %ds:  %s", math.max(1, math.floor(interval + 0.5)), live and Format.percentText(live) .. " %" or "–"))
	if interval < 0.3 or interval > 30 then
		interval = INTERVAL
	end
	local packets = delta.descrambled or 0
	local rate, perSecond = "–", "–"
	if active and delta.descrambled then
		rate = (string.format("%.1f Mbit/s", packets * 188 * 8.0 / interval / 1e6):gsub("%.", ","))
		perSecond = Format.thousands(math.floor(packets / interval + 0.5)) .. " /s"
	end
	local values = {
		{ rate, "", COLORS.g, GREY },
		{ perSecond, "", COLORS.g, GREY },
		{ Format.size(status.descrambled * 188), Format.growth(packets * 188), WHITE, COLORS.g },
		{ Format.thousands(status.descrambled), tr("descrambled"), COLORS.g, COLORS.g },
	}
	for index, value in ipairs(values) do
		self:setText("value" .. (index - 1), value[1], value[3])
		self:setText("extra" .. (index - 1), value[2], value[4])
	end
end

function Monitor:updateSystem(status)
	self:setText("clock", os.date("%H:%M:%S")) -- the time of the box, so that a picture of the screen goes with its logs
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
	if self.capacity then -- of the whole box, the same on every page
		parts[#parts + 1] = string.format(tr("Capacity %s Mbit/s"), Format.thousands(math.floor(self.capacity + 0.5)))
	end
	if ram then
		parts[#parts + 1] = string.format(tr("RAM %s free"), Format.size(ram))
	end
	self:setText("sysinfo", table.concat(parts, " · "))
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

local function drawKeys(x, y, keys) -- the colour keys of a window, { text, color, position }
	for _, key in ipairs(keys) do
		box(x + scale(key[3] - 30), y + scale(524), scale(16), scale(16), key[2])
		drawText(key[1], x + scale(key[3] - 6), y + scale(518), scale(190), scale(28), 20, 0xffffff)
	end
end

local function showText(title, text)
	hideMonitor()
	local x, y = window()
	local size = 17
	local masked, cws = text:gsub("%f[%w]cw=(%x+)", function(cw) return "cw=" .. string.rep("*", #cw) end)
	local showCws = false
	local lines = wrap(masked, scale(940), size)
	local lineHeight = math.floor(size * factor * 1.35 + 0.5)
	local rows = math.floor(scale(415) / lineHeight)
	local top = 1
	while true do
		window()
		drawText(title, x + scale(30), y + scale(20), scale(940), scale(40), 28, 0xe11423)
		for row = 0, rows - 1 do
			drawText(lines[top + row], x + scale(30), y + scale(75) + row * lineHeight, scale(940), lineHeight, size, WHITE)
		end
		local keys = { { tr("Close"), 0xe11423, 60 } }
		if cws > 0 then
			keys[2] = { showCws and tr("Hide CWs") or tr("Show CWs"), 0x46d778, 280 }
		end
		drawKeys(x, y, keys)
		local help = tr("Scroll") .. "  ·  " .. tr("OK/EXIT close")
		drawText(help, x + scale(490), y + scale(520), scale(480), scale(28), 15, GREY, "right")
		icon("arrowsgrey", x + scale(490 + 480) - textWidth(15, help) - scale(17 + 6), y + scale(523)) -- a picture, as not every font has the arrows
		local msg = waitKey()
		if isExit(msg) or msg == RC.ok or msg == RC.red then
			break
		elseif msg == RC.green and cws > 0 then
			showCws = not showCws
			lines = wrap(showCws and text or masked, scale(940), size)
			while top > #lines do
				top = math.max(1, top - rows)
			end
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

local function writeTest(value) -- false when the module refuses it, a module before 2.2 knows no target
	local fd = io.open(TEST, "w")
	if not fd then
		return false
	end
	fd:write(value .. "\n")
	return fd:close() ~= nil
end

local function showSettings(target) -- target: the demux of the page the monitor shows, for the test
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
		drawKeys(x, y, keys)
		drawText(tr("UP/DOWN select") .. " · " .. tr("LEFT/RIGHT change"), x + scale(650), y + scale(520), scale(320), scale(28), 15, GREY, "right") -- room up to the yellow key, a wide font cut its end
		local msg = waitKey()
		if isExit(msg) or msg == RC.red then
			break
		elseif msg == RC.ok or msg == RC.green then
			saveSettings(entries)
			break
		elseif msg == RC.yellow and keys[3] and testable() then
			local value = testRow().choices[testRow().index][1]
			testStarted, testSince = target and value .. "@" .. target or value, os.time()
			if not (target and writeTest(testStarted)) then -- only the service of the page shown, a module without that tests the next one
				testStarted = value
				writeTest(value)
			end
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

local monitor = Monitor.new()
monitor:pollEcm()
monitor.now = now()
monitor:paint()
local nextTick = now() + INTERVAL
local nextEcm = now() + ECM_INTERVAL
while true do
	local wait = math.max(10, math.floor((math.min(nextTick, nextEcm) - now()) * 1000))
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
		showSettings(monitor:testTarget())
		reopened = true
	elseif msg == RC.up or msg == RC.down then
		local ok, problem = pcall(monitor.turn, monitor, msg == RC.up and -1 or 1)
		if not ok then
			print("[dmxcsamonitor] " .. tostring(problem))
		end
	end
	if now() >= nextEcm then
		local ok, problem = pcall(monitor.pollEcm, monitor)
		if not ok then
			print("[dmxcsamonitor] " .. tostring(problem))
		end
		nextEcm = now() + ECM_INTERVAL
	end
	if reopened then
		monitor.now = now()
		monitor.pace.skip = 1 -- the whole screen drawn between two ticks
		monitor:paint()
		nextTick = now() + INTERVAL
	elseif now() >= nextTick then
		monitor.now = now()
		local ok, problem = pcall(function() -- a changed status format must not end the plugin
			monitor:refresh()
			if monitor.pace:due() then
				monitor:update()
			end
		end)
		if not ok then
			print("[dmxcsamonitor] " .. tostring(problem))
		end
		nextTick = math.max(nextTick + INTERVAL, now() + 0.1)
	end
end
monitor:hide()
