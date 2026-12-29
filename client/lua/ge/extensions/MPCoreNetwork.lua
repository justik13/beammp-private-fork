-- Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
-- Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
-- SPDX-License-Identifier: AGPL-3.0-or-later

--- MPCoreNetwork API. Handles Main Launcher <-> Game Network. Version Check, Server list transfer, login, connect to X server, quiting a server etc.
--- Author of this documentation is Titch
--- @module MPCoreNetwork
--- @usage connectToLauncher() -- internal access
--- @usage MPCoreNetwork.connectToLauncher() -- external access


local M = {}

local ffi = require("ffi")


-- VV============= VARIABLES =============VV
-- launcher
local TCPLauncherSocket = nop -- Launcher socket
local socket = require('socket')
local stringBuffer = require("string.buffer")
local sendStringBuff = stringBuffer.new()
local headerBuf = ffi.new("uint32_t[1]")
local launcherConnected = false
local isConnecting = false
local connectElapsed = 0
local CONNECT_TIMEOUT_SEC = 2.0
local socketPartialData
local launcherVersion = "" -- used only for the server list
local modVersion = "4.23.2" -- the mod version
local MAX_OUTBOX_BYTES = 4 * 1024 * 1024
local outbox = {}
local outboxHead = 1
local outboxTail = 0
local outboxBytes = 0
local recvState = {
	-- 'ready': ready to receive a new packet, data is contained within `data` if any
	-- 'partial_header': `data` contains 1-3 header bytes, we're missing `missing` bytes
	-- 'partial': `data` contains partial body data, we're missing `missing` bytes
	-- 'error': erroneous state
	state = 'ready',
	data = "",
	missing = 0,
}
-- server

local serverList -- server list JSON
local currentServer = nil -- Table containing the current server IP, port and name
local isMpSession = false
local isGoingMpSession = false
local status = "" -- "", "waitingForResources", "LoadingResources", "LoadingMap", "LoadingMapNow", "Playing"

-- auth

local loggedIn = false
local authResult = {}

-- event functions

local onLauncherConnected = nop
local runPostJoin = nop
local originalFreeroamOnPlayerCameraReady

local loadMods = false -- gets set to true when mods should get loaded
--[[
Z  -> The client asks the launcher its version
B  -> The client asks the launcher for the servers list
QG -> The client tells the launcher that it's is leaving
C  -> The client asks for the server's mods
--]]

-- timer variables
local pingTimer = 0
local onUpdateTimer = 0
local updateUiTimer = 0
local heartbeatTimer = 0
local reconnectTimer = 0
local reconnectAttempt = 0
local pendingAutoJoin = nil
local autoJoinDelay = 0

-- AA============= VARIABLES =============AA


-- VV============= LAUNCHER RELATED =============VV


local function clearOutbox()
	outbox = {}
	outboxHead = 1
	outboxTail = 0
	outboxBytes = 0
end

local function resetRecvState()
	recvState = { state = 'ready', data = "", missing = 0 }
end

local function enqueueOutbox(chunk)
	if not chunk or #chunk == 0 then return true end
	if outboxBytes + #chunk > MAX_OUTBOX_BYTES then
		log('E', 'send', 'Outbox exceeded ' .. tostring(MAX_OUTBOX_BYTES) .. ' bytes; disconnecting launcher socket')
		return false
	end
	outboxTail = outboxTail + 1
	outbox[outboxTail] = chunk
	outboxBytes = outboxBytes + #chunk
	return true
end

local function handleConnectionClosed(notifyLost)
	local wasConnected = launcherConnected
	if TCPLauncherSocket ~= nop then
		TCPLauncherSocket:close()
		TCPLauncherSocket = nop
	end
	launcherConnected = false
	isConnecting = false
	isMpSession = false
	isGoingMpSession = false
	status = ""
	loadMods = false
	socketPartialData = nil
	pendingAutoJoin = nil
	clearOutbox()
	resetRecvState()
	if notifyLost and wasConnected then
		guihooks.trigger('onBeamMPLauncherConnectionLost')
		authResult = {}
		guihooks.trigger("onBeamMPAuthReceived", authResult)
		loggedIn = false
	end
end

local function flushOutbox()
	local justConnected = false
	while outboxHead <= outboxTail do
		if TCPLauncherSocket == nop then return 'closed', 'closed' end
		local chunk = outbox[outboxHead]
		local bytes, err, index = TCPLauncherSocket:send(chunk)
		if err then
			if err == 'timeout' then
				local sent = index or 0
				if sent > 0 then
					outbox[outboxHead] = string.sub(chunk, sent + 1)
					outboxBytes = outboxBytes - sent
				end
				return 'timeout', nil
			elseif err == 'Socket is not connected' then
				return 'not_connected', nil
			end
			return 'error', err
		end
		outbox[outboxHead] = nil
		outboxHead = outboxHead + 1
		outboxBytes = outboxBytes - #chunk
		if not launcherConnected then
			launcherConnected = true
			isConnecting = false
			justConnected = true
		end
	end
	clearOutbox()
	if justConnected then
		onLauncherConnected()
	end
	return 'ok', nil
end

--- Sends data through a TCP socket
-- @param s string containing the data to send to the launcher
local function send(data)
	if TCPLauncherSocket == nop then return end

	headerBuf[0] = #data
	local header = ffi.string(headerBuf, 4)
	sendStringBuff:reset():put(header,data)
	local packet = sendStringBuff:tostring()

	if outboxHead <= outboxTail then
		local statusFlush, flushErr = flushOutbox()
		if statusFlush == 'timeout' then
			if not enqueueOutbox(packet) then
				handleConnectionClosed(true)
			end
			return
		elseif statusFlush == 'not_connected' then
			return
		elseif statusFlush ~= 'ok' then
			log('E', 'send', 'Socket flush error: ' .. tostring(flushErr))
			if flushErr == "closed" and launcherConnected then
				log('W', 'send', 'Lost launcher connection!')
			end
			handleConnectionClosed(flushErr == "closed")
			return
		end
		if TCPLauncherSocket == nop then return end
		if outboxHead <= outboxTail then
			if not enqueueOutbox(packet) then
				handleConnectionClosed(true)
			end
			return
		end
	end

	local bytes, error, index = TCPLauncherSocket:send(packet)

	if error then
		if error == "Socket is not connected" then
			-- tcp handshake still in progress; keep isConnecting=true and let onUpdate retry
			return
		end
		if error == "timeout" then
			local sent = index or 0
			local tail = string.sub(packet, sent + 1)
			log('W', 'send', 'Partial send, stopped at index: '..tostring(index)..' while trying to send '..#packet..' bytes; queuing '..#tail..' bytes')
			if not enqueueOutbox(tail) then
				handleConnectionClosed(true)
			end
			return
		end
		log('E', 'send', 'Socket error: '..tostring(error))
		if error == "closed" and launcherConnected then
			log('W', 'send', 'Lost launcher connection!')
			handleConnectionClosed(true)
		elseif error == "closed" then
			-- socket died before we finished connecting, force new socket next attempt
			handleConnectionClosed(false)
		else
			log('E', 'send', 'Stopped at index: '..tostring(index)..' while trying to send '..#data..' bytes of data.')
			handleConnectionClosed(true)
		end
	else
		if not launcherConnected then launcherConnected = true isConnecting = false onLauncherConnected() end

		if not settings.getValue("showDebugOutput") then return end
		log('M', 'send', 'Sending Data ('..tostring(bytes)..'): '..tostring(data))
	end
end

--- Connects to the Launcher.
-- @param silent boolean determines if the connection request should be done silently
local function connectToLauncher(silent)
	--log('M', 'connectToLauncher', debug.traceback())

	isConnecting = true
	if not silent then log('W', 'connectToLauncher', "connectToLauncher called! Current connection status: "..tostring(launcherConnected)) end
	if not launcherConnected then
		if TCPLauncherSocket == nop then
			clearOutbox()
			resetRecvState()
			TCPLauncherSocket = socket.tcp()
			TCPLauncherSocket:setoption("keepalive", true) -- keepalive to avoid connection closing too quickly
			TCPLauncherSocket:settimeout(0) -- set timeout to 0 to avoid freezing
		end
		TCPLauncherSocket:connect(settings.getValue("launcherIp", '127.0.0.1'), settings.getValue("launcherPort", 4444))
		send('A') -- will succeed once handshake completes, triggering onLauncherConnected
	else
		log('W', 'connectToLauncher', 'Launcher already connected!')
		guihooks.trigger('onBeamMPLauncherConnected')
	end
end

--- Disconnect from the Launcher --unused, for debug purposes
-- @param reconnect boolean Should Lua reconnect to the launcher after disconnecting?
-- @usage MPCoreNetwork.disconnectLauncher(true)
-- @return nil
local function disconnectLauncher(reconnect) 
	log('W', 'disconnectLauncher', 'Launcher disconnect called! reconnect: '..tostring(reconnect))
	if launcherConnected or TCPLauncherSocket ~= nop then
		log('W', 'disconnectLauncher', "Disconnecting from launcher")
		handleConnectionClosed(false)
	else
		resetRecvState()
		clearOutbox()
	end
	if reconnect then connectToLauncher() end
end


-- AA============= LAUNCHER RELATED =============AA

--- Request the launcher opens the url in the users web browser
-- @usage `MPCoreNetwork.openURL("<url>")`
local function openURL(url)
	send("O"..url)
	log('M', 'openURL', 'Requesting the BeamMP Launcher to open url: '..url)
	-- Remove this when the url opening is in the public launcher release
	guihooks.trigger('ConfirmationDialogOpen', "Link opened", "Please open  "..url.." in your browser if nothing happens.", "OK", "guihooks.trigger('ConfirmationDialogClose', 'Link opened')")
end

-- ================ UI ================
--- Called from multiplayer.js UI
-- Returns the version of the launcher.
-- @return string version The version of the launcher.
local function getLauncherVersion()
	return launcherVersion
end

--- Returns true or false if the user is logged in.
-- @return boolean loggedIn True if the user is logged in, false otherwise.
local function isLoggedIn()
	guihooks.trigger('onBeamMPLoginState', loggedIn)
	return loggedIn
end

--- Returns true or false if the launcher is connected.
-- @return boolean launcherConnected True if the launcher is connected, false otherwise.
local function isLauncherConnected()
	return launcherConnected
end

--- Logs in the user with the given identifiers by sending the request to the launcher
-- @param identifiers table The identifiers used for login.
local function login(identifiers)
	log('M', 'login', 'Attempting login...')
	identifiers = identifiers and jsonEncode(identifiers) or ""
	send('N:'..identifiers)
end

--- Automatically logs in the user.
-- @usage autoLogin() -- Tells the launcher to attempt to auto authenticate with BeamMP Services
local function autoLogin()
	send('Nc')
end

--- Gets the current login data.
-- @usage getLoginState() -- Triggers a return of the login data
local function getLoginState()
	guihooks.trigger("onBeamMPAuthReceived", authResult)
end

--- Tells the launcher to log out the user.
-- @usage logout() -- Tells the launcher to logout from BeamMP Services
local function logout()
	log('M', 'logout', 'Attempting logout')
	send('N:LO')
	loggedIn = false
	authResult = {}
	guihooks.trigger("onBeamMPAuthReceived", authResult)
end

--- Sends the current player and server count plus the mod and launcher version to the CEF UI.
-- @usage MPCoreNetwork.sendBeamMPInfo()
local function sendBeamMPInfo()
	local servers = jsonDecode(serverList)
	if not servers then return log('M', 'No server list.') end
	guihooks.trigger('onBeamMPServerListReceived', servers) -- server list
	local p, s = 0, 0
	for _,server in pairs(servers) do
		p = p + server.players
		s = s + 1
	end
	-- send player and server values to front end.
	guihooks.trigger('onBeamMPInfo', { -- <players> count on the bottom of the screen
		players = ''..p,
		servers = ''..s,
		beammpGameVer = ''..modVersion,
		beammpLauncherVer = ''..launcherVersion
	})
end

--- Request the server list data from the launcher.
-- @usage MPCoreNetwork.requestServerList()
local function requestServerList()
	if not launcherConnected then return end
	if (isMpSession or status ~= "") and not settings.getValue("refreshIngame") then
		log('W', 'requestServerList', 'Currently in MP Session! Using cached server list.') --TODO: add UI warning when cached server list is being displayed
		sendBeamMPInfo()
		return
	end
	send('B') -- Request server list
end

--- Request the UI counts and other metrics by calling `sendBeamMPInfo()`
-- @usage `MPCoreNetwork.requestPlayers()`
-- @see sendBeamMPInfo
local function requestPlayers()
	--log('M', 'requestPlayers', 'Requesting players.')
	sendBeamMPInfo()
end
-- AA================ UI ================AA



-- ============= SERVER RELATED =============
--- Set the mods for the server you are joining
-- @param receivedMods string The mods from the server in string form.
-- @usage setMods(`<modsstring>`)
local function setMods(receivedMods) -- receiving mods means that the client authenticated with the server successfully
	isMpSession = true
	isGoingMpSession = true
	MPModManager.setServerMods(receivedMods)
end

--- Returns the current server information
-- @return currentServer table
-- @usage MPCoreNetwork.getCurrentServer()
local function getCurrentServer()
	--dump(currentServer)
  return currentServer
end

--- Set the current server information for later use
-- @param ip string The IP/URL of the server
-- @param port number The Port of the server
-- @param name string The Name of the server (Used at the top of the screen when in session)
-- @param skipModWarning boolean If the mod security warning should be skipped
-- @usage MPCoreNetwork.setCurrentServer('localhost', 30814, 'Test Server', false)
local function setCurrentServer(ip, port, name, skipModWarning)
	-- If the server is different then lets also clear the existing chat data as this does not always done on leaving
	if currentServer ~= nil then
		if currentServer.port ~= port and currentServer.ip ~= ip then
			print('Clearing Chat!')
			be:executeJS('localStorage.removeItem("chatMessages");')
		end
	else
		-- otherwise lets clear it again anyway for good measure as the server we are joining may not be the same server.
		be:executeJS('localStorage.removeItem("chatMessages");')
	end
	currentServer = {
		ip             = ip,
		port	       = port,
		name	       = name,
		skipModWarning = skipModWarning or false
	}
end

-- Tell the launcher to open the connection to the server so the MPGameNetwork can connect to the launcher once ready. This starts the setup and download of mods and other session related data.
-- @param ip string The IP/URL of the server
-- @param port number The Port of the server
-- @param name string The Name of the server (Used at the top of the screen when in session)
-- @param skipModWarning boolean If the mod security warning should be skipped
-- @usage MPCoreNetwork.connectToServer('localhost', 30814, 'Test Server', false)
local function connectToServer(ip, port, name, skipModWarning)
	if isMpSession then log('W', 'connectToServer', 'Already in an MP Session! Leaving server!') M.leaveServer() end

	if ip and port then -- Direct connect
		currentServer = nil
		setCurrentServer(ip, port, name, skipModWarning)
	else
		log('E', 'connectToServer', 'IP and PORT are required for connecting to a server.')
		return
	end

	local ipString = currentServer.ip..':'..currentServer.port
	send('C'..ipString..'')

	log('M', 'connectToServer', "Connecting to server "..ipString)
	status = "waitingForResources"
	
	guihooks.trigger('onBeamMPClearChatHistory')
end

--- Load the desired map/level by name.
-- @param map string The Map String
-- @usage MPCoreNetwork.loadLevel('/levels/gridmap_v2/info.json')
local function loadLevel(map)
	if getMissionFilename() ~= "" then log("W","loadLevel", "REMOVING ALL VEHICLES") core_vehicles.removeAll() end -- remove old vehicles if joining a server with the same map

	log("W","loadLevel", "loading map " ..map)
	log('W', 'loadLevel', 'Loading level from MPCoreNetwork -> freeroam_freeroam.startFreeroam')

	spawn.preventPlayerSpawning = true -- don't spawn default vehicle when joining server

	if currentServer then
		currentServer.map = map
	end

	if freeroam_freeroam.onPlayerCameraReady ~= nop then -- temp fix for traffic spawning in MP
		originalFreeroamOnPlayerCameraReady = freeroam_freeroam.onPlayerCameraReady
		freeroam_freeroam.onPlayerCameraReady = nop
	end

	if getMissionFilename() == map then --or string.match(getMissionFilename(), parsedMapName) then
		log('W', 'loadLevel', 'Requested map matches current map, rejoining')
		runPostJoin()
		return
	end
	if not core_levels.expandMissionFileName(map) then --and not parsedMapName then
		UI.updateLoading("lMap "..map.." not found. Check your server config.")
		log('E', 'loadLevel', "Map "..map.." not found. Check your server config.")
		status = ""
		M.leaveServer()
		return
	else
		log('W', 'loadLevel', 'not core_levels.expandMissionFileName')
		--map = parsedMapName
	end

	freeroam_freeroam.startFreeroam(map)
	status = "LoadingMapNow"
end

-- VV============= OTHERS =============VV

--- Handles the login result received from the launcher.
-- @param params string The JSON-encoded login results.
local function loginReceived(params)
	--log('M', 'loginReceived', 'Logging result received')
	local result = jsonDecode(params)
	if type(result) ~= "table" then
		result = { success = false, message = "" }
	end
	if (result.success == true or result.Auth == 1) then
		log('M', 'loginReceived', 'Login successful.')
		loggedIn = true
		guihooks.trigger('onBeamMPLoggedIn', result.message or '')
	else
		log('M', 'loginReceived', 'Login failed.')
		loggedIn = false
		guihooks.trigger('onBeamMPLoginError', result.message or '')
	end

	authResult = result
	authResult.role = authResult.role or "USER"
	if authResult.username and authResult.role and authResult.role ~= "USER" then
		local roleInfoTable = MPVehicleGE.getRoleInfoTable()
		local roleInfo = roleInfoTable[authResult.role]
		authResult.roleInfo = roleInfo
		local roleColor = (roleInfo or roleInfoTable["USER"]).backcolor
		authResult.color = "rgba(" .. roleColor.r .. "," .. roleColor.g .. "," .. roleColor.b .. "," .. (roleColor.a or 127)/255 .. ")"
	end
	
	guihooks.trigger('onBeamMPAuthReceived', authResult)
end

--- Returns the result from authentication, which includes the user's name, beammp id and role
local function getAuthResult()
	return authResult
end

--- Leaves the server and performs necessary cleanup.
-- @param goBack boolean Whether to go back to the previous screen after leaving the server.
-- @usage MPCoreNetwork.leaveServer(true)
local function leaveServer(goBack)
	log('W', 'leaveServer', 'Reset Session Called! goBack: ' .. tostring(goBack))
	send('QS') -- Quit session, disconnecting MPCoreNetwork socket is not necessary
	extensions.hook('onBeamMPServerLeave')
	isMpSession = false
	isGoingMpSession = false
	loadMods = false
	currentServer = nil
	status = "" -- Reset status
	updateUiTimer = 0
	pendingAutoJoin = nil
	UI.updateLoading("")
	UI.clearPauseMenuModButtons()
	if ui_topBar then
		ui_topBar.removeEntry("multiplayerPause")
		ui_topBar.requestEntries()
	end
	MPGameNetwork.disconnectLauncher()
	MPVehicleGE.onDisconnect()
	local callback = nop
	--if not settings.getValue("disableLuaReload") then callback = function() MPModManager.reloadLuaReloadWithDelay() end end
	callback = function() MPModManager.reloadLuaReloadWithDelay() end -- force lua reload every time until a proper fix is introduced
	if goBack then endActiveGameMode(callback) end
end

--- Informs the Launcher that we do not want to download the mods from this server.
-- @usage MPCoreNetwork.rejectModDownload()
local function rejectModDownload()
	if status == "waitingForResources" then
		send('WN') -- Inform the Launcher that we decline
		isMpSession = false
		isGoingMpSession = false
		loadMods = false
		currentServer = nil
		status = "" -- Reset status
		updateUiTimer = 0
		UI.updateLoading("")
	end
end

--- Informs the Launcher that we do not want to download the mods from this server.
-- @usage MPCoreNetwork.approveModDownload()
local function approveModDownload()
	if status == "waitingForResources" then
		send('WY') -- Inform the Launcher that we accept the risk
	end
end


--- Returns if the current session is a multiplayer session / if we expect to be in one.
-- @return boolean isMpSession True if it is a multiplayer session, false otherwise.
-- @usage if MPCoreNetwork.isMPSession() then `code` end
local function isMPSession()
	return isMpSession
end

--- Returns if the game is currently transitioning to a multiplayer session.
-- @return boolean isGoingMpSession True if transitioning to a multiplayer session, false otherwise.
-- @usage if MPCoreNetwork.isGoingMPSession() then `code` end
local function isGoingMPSession()
	return isGoingMpSession
end

-- AA============= OTHERS =============AA

--- Requests the map from the launcher
-- @usage MPCoreNetwork.requestMap()
local function requestMap()
	log('M', 'requestMap', 'Requesting map!')
	send('M') -- request map string from launcher 
	status = "LoadingMap"
	loadMods = false
end

--- Handles the update of the loading UI and performs necessary actions based on the received parameters.
-- @param params string The parameters received for updating the loading UI.
-- @usage MPCoreNetwork.handleU('lstart')
local function handleU(params)
	UI.updateLoading(params)
	local code = string.sub(params, 1, 1)
	local data = string.sub(params, 2)
	if code == "l" then
		if data == "start" then
		end
		if string.match(data, 'Loading') then send('R'..math.random()) end --get the launcher to copy all the mods without loading them one by one
		if data == "done" and status == "LoadingResources" and not loadMods then --load all the mods once they have been copied over
			loadMods = true
			MPModManager.loadServerMods()
		end
		--if string.sub(data, 1, 17) == "Connection Failed" then
		--	leaveServer(false) -- reset session variables
		--end
	elseif code == "p" and isMpSession then
		UI.setPing(data.."")
		positionGE.setPing(data)
	end
end

--- Prompts the user for auto join confirmation.
-- @param params string The parameters received for auto join confirmation.
-- @usage MPCoreNetwork.promptAutoJoin(`...`)
local function promptAutoJoin(params)
	local info = jsonDecode(params)
	local portNum = info and tonumber(info.port) or nil
	if info and info.ip and portNum and portNum >= 1 and portNum <= 65535 then
		pendingAutoJoin = {
			ip = tostring(info.ip),
			port = math.floor(portNum)
		}
		-- Wait briefly on cold boot so UI/levels finish initializing; connect almost immediately if already in session
		autoJoinDelay = isMpSession and 0.1 or 1.0
		log('I', 'promptAutoJoin', 'Scheduled auto-join to ' .. pendingAutoJoin.ip .. ':' .. tostring(pendingAutoJoin.port))
		return
	end
	UI.promptAutoJoinConfirmation(params)
end

local function handleModWarning(params)
	if params == 'MODS_FOUND' and settings.getValue("skipModSecurityWarning", false) == false and not (currentServer and currentServer.skipModWarning) then
		guihooks.trigger('onBeamMPDownloadSecurityPrompt', params)
	else 
		send('WY') 
	end
end

local function requestServerInfo(ip_port)
	log('I', 'requestServerInfo', 'Requesting server info for: '..ip_port)
	send('I' .. ip_port)
end

-- VV============= EVENTS =============VV

--- Handle network message events.
--- @param code string The network message code
--- @param params string The network message content/parameters
--- @usage `HandleNetwork[<code>]('<params>')`
local HandleNetwork = {
	['A'] = nop, -- Launcher heartbeat
	['B'] = function(params) serverList = params; sendBeamMPInfo() end, -- Server list received
	['J'] = function(params) promptAutoJoin(params) end, -- Automatic Server Joining
	['L'] = function(params) setMods(params) status = "LoadingResources" end, --received after sending 'C' packet
	['M'] = function(params) log('W', 'HandleNetwork', 'Received Map! '..params) loadLevel(params) end,
	['N'] = function(params) loginReceived(params) end,
	['P'] = nop,
	['U'] = function(params) handleU(params) end, -- Loading into server UI, handles loading mods, pre-join kick messages and ping
	['W'] = function(params) handleModWarning(params) end,
	['Z'] = function(params) launcherVersion = params; end,
	['I'] = function(params) log('I', 'HandleNetwork', 'Received server info: '..params) guihooks.trigger('onBeamMPServerInfo', params) end,
}

--- onUpdate is a game eventloop function. It is called each frame by the game engine.
-- This is the main processing thread of BeamMP in the game
-- @param dt float
local function onUpdate(dt)
	pingTimer = pingTimer + dt
	reconnectTimer = reconnectTimer + dt
	if status == "LoadingResources" then
		updateUiTimer = updateUiTimer + dt
	end
	heartbeatTimer = heartbeatTimer + dt
	--====================================================== DATA RECEIVE ======================================================
	if launcherConnected then
		if TCPLauncherSocket ~= nop then
			if outboxHead <= outboxTail then
				local statusFlush, flushErr = flushOutbox()
				if statusFlush == 'error' then
					log('E', 'onUpdate', 'Socket flush error: ' .. tostring(flushErr))
					handleConnectionClosed(true)
					return
				end
			end
			while TCPLauncherSocket ~= nop and launcherConnected do
				recvState = MPNetworkHelpers.receive(TCPLauncherSocket, recvState)
				if recvState.state == 'error' then
					log('E', 'onUpdate', 'Receive error, disconnecting launcher socket')
					handleConnectionClosed(true)
					break
				end
				if recvState.state ~= 'ready' then
					-- full packet NOT received, retry
					break
				end
				if recvState.data == "" then
					break
				end

				local received = recvState.data

				-- break it up into code + data
				local code = string.sub(received, 1, 1)
				local data = string.sub(received, 2)
				
				if settings.getValue("showDebugOutput") then -- TODO: add option to filter out heartbeat packets
					log('M', 'onUpdate', 'Receiving Data ([' .. code .. '] ' .. #received .. '): ' .. received)
				end
				
				if not HandleNetwork[code] then
					log('E', 'onUpdate', 'Received corrupted packet fragment ([' .. code .. '] ' .. #received .. '): ' .. received)
				else
					HandleNetwork[code](data)
				end
			end
		end
		if pendingAutoJoin and loggedIn and not isGoingMpSession then
			autoJoinDelay = autoJoinDelay - dt
			if autoJoinDelay <= 0 then
				local target = pendingAutoJoin
				pendingAutoJoin = nil
				connectToServer(target.ip, target.port, target.ip .. ':' .. tostring(target.port), true)
			end
		end
		--================================ SECONDS TIMER ================================
		if heartbeatTimer >= 1 then
			heartbeatTimer = 0
			send('A') -- Launcher heartbeat
		end
		if updateUiTimer >= 0.016 and status == "LoadingResources" then
			updateUiTimer = 0
			send('Ul') -- Ask the launcher for a loading screen update
		end
		if MPGameNetwork and MPGameNetwork.launcherConnected() and pingTimer >= 1 and isMPSession() then
			pingTimer = 0
			send('Up')
		end
	else
		if isConnecting then
			-- socket exists but handshake is still completing; time out refused sockets so reconnect can recreate
			connectElapsed = connectElapsed + dt
			if connectElapsed >= CONNECT_TIMEOUT_SEC then
				log('W', 'onUpdate', 'Core socket connect timed out; resetting socket')
				connectElapsed = 0
				handleConnectionClosed(true)
			elseif reconnectTimer >= 0.25 then
				reconnectTimer = 0
				send('A') -- succeeds once connected, fires onLauncherConnected
			end
		elseif reconnectAttempt < 10 and reconnectTimer >= 2 then
			-- no socket or socket died; create a fresh one
			reconnectAttempt = reconnectAttempt + 1
			reconnectTimer = 0
			connectElapsed = 0
			connectToLauncher(true)
		end
	end
end

-- EVENTS

--- onLauncherConnected is an event which is called by internal scripts. This one is called when connection to the launcher is established
--- @usage INTERNAL ONLY / GAME SPECIFIC
onLauncherConnected = function()
	loggedIn = false
	reconnectAttempt = 0
	connectElapsed = 0
	log('W', 'onLauncherConnected', 'onLauncherConnected')
	send('Z') -- request launcher version
	send('P') -- request launcher proxy port
	requestServerList()
	extensions.hook('onBeamMPLauncherConnected')
	guihooks.trigger('onBeamMPLauncherConnected')
	autoLogin()
	if isMpSession and currentServer then
		connectToServer(currentServer.ip, currentServer.port, currentServer.name)
	end
end

--- runPostJoin is an event which is called by internal scripts. This one is called when the game has finishing loading into a map as part of loading into a session
--- @usage INTERNAL ONLY / GAME SPECIFIC
runPostJoin = function() -- gets called once loaded into a map
	log('W', 'runPostJoin', 'isGoingMpSession: '..tostring(isGoingMpSession))
	log('W', 'runPostJoin', 'isMpSession: '..tostring(isMpSession))
	if freeroam_freeroam.onPlayerCameraReady == nop and originalFreeroamOnPlayerCameraReady then -- restore function to original once already loaded in so it works if user switches to freeroam
		freeroam_freeroam.onPlayerCameraReady = originalFreeroamOnPlayerCameraReady
	end
	if isMpSession and isGoingMpSession then
		extensions.hook('onBeamMPPostJoin')
		spawn.preventPlayerSpawning = false -- re-enable spawning of default vehicle so it gets spawned if the user switches to freeroam
		MPGameNetwork.connectToLauncher()
		log('W', 'runPostJoin', 'isGoingMpSession = false')
		isGoingMpSession = false
		core_gamestate.setGameState('multiplayer', 'beammp', 'multiplayer')
		status = "Playing"
		if ui_topBar then
			ui_topBar.getEntries()["multiplayerPause"] = {
				id = "multiplayerPause",
				label = "ui.playmodes.multiplayer",
				icon = "globeSimplified",
				targetState = "menu.multiplayerPause",
				flags = {'inGameOnly'},
				order = 1.5
			}
			ui_topBar.requestEntries()
		end
		guihooks.trigger('onBeamMPServerJoined')
	end
end

--- This event is called as part of the games level loading process. It also works as the start event which can be paired with the end event onClientEndMission
--- @usage `extensions.hook('onClientStartMission')`
local function onClientStartMission()
	if isMpSession and isGoingMpSession then runPostJoin() end
end

--- BeamNG 0.39 resolves its final loading-screen route after onClientStartMission.
-- Keep an established multiplayer session in gameplay instead of allowing the
-- loading screen's compatibility transition to leave the native main menu open.
local function onWorldReadyState(readyState)
	if readyState == 2 and isMpSession and not isGoingMpSession and extensions.ui_router then
		extensions.ui_router.navigate("play")
	end
end

--- Executes when the user or mod ends a mission/session (map) .
-- @param mission table The mission object.
local function onClientEndMission(mission)
	log('W', 'onClientEndMission', 'isGoingMpSession: '..tostring(isGoingMpSession))
	log('W', 'onClientEndMission', 'isMpSession: '..tostring(isMpSession))
	if not isGoingMpSession then -- leaves server when loading into another freeroam map from an MP sesison
		leaveServer(false)
	end
end

--- Serializes data for saving to be loaded on lua reload. Allows for lua state memory persistence between reloads
-- @return table The serialized data.
local function onSerialize()
	return {currentServer = currentServer,
			isMpSession = isMpSession}
end

--- Deserializes data after loading lua state. Allows for lua state memory persistence between reloads
-- @param data table The deserialized data.
local function onDeserialized(data)
	log('M', 'onDeserialized', dumps(data))

	currentServer = data and data.currentServer or nil
	isMpSession = data and data.isMpSession

	if isMpSession and currentServer then
		log('I', 'onDeserialized', 'reconnecting')
	end
end

--- Triggered by BeamNG when the lua mod is loaded by the modmanager system.
-- We use this to load our UI info and connect to the launcher
local function onExtensionLoaded()
	connectToLauncher(true)
	reloadUI() -- required to show modified mainmenu
end

-- TODO: remove functions that shouldnt be public
-- launcher
M.connectToLauncher    = connectToLauncher
M.disconnectLauncher   = disconnectLauncher
M.isLauncherConnected  = isLauncherConnected
M.getLauncherVersion   = getLauncherVersion
M.requestServerInfo    = requestServerInfo
-- security
M.rejectModDownload    = rejectModDownload
M.approveModDownload   = approveModDownload
-- auth
M.login                = login
M.autoLogin            = autoLogin
M.getLoginState        = getLoginState
M.logout               = logout
M.isLoggedIn           = isLoggedIn
M.getAuthResult        = getAuthResult
-- events
M.onExtensionLoaded    = onExtensionLoaded
M.onUpdate             = onUpdate
M.onClientEndMission   = onClientEndMission
M.onClientStartMission = onClientStartMission
M.onWorldReadyState    = onWorldReadyState
-- UI
M.openURL              = openURL
M.sendBeamMPInfo       = sendBeamMPInfo
M.requestPlayers       = requestPlayers
M.requestServerList    = requestServerList
-- server
M.connectToServer      = connectToServer
M.leaveServer          = leaveServer
M.getCurrentServer     = getCurrentServer
M.isMPSession          = isMPSession
M.isGoingMPSession     = isGoingMPSession

M.onSerialize          = onSerialize
M.onDeserialized       = onDeserialized

M.requestMap           = requestMap
M.send                 = send
M.onInit = function() setExtensionUnloadMode(M, "manual") end

-- TODO: finish all this

return M
