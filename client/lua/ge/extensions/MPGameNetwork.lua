-- Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
-- Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
-- SPDX-License-Identifier: AGPL-3.0-or-later

--- MPGameNetwork API. Handles Proxy Launcher <-> Game Network. Vehicle Spawns, edits, chat, position updates etc. Everything session related.
--- Author of this documentation is Titch2000
--- @module MPGameNetwork
--- @usage connectToLauncher() -- internal access
--- @usage MPGameNetwork.connectToLauncher() -- external access

local M = {}

local ffi = require("ffi")


-- ============= VARIABLES =============

local socket = require('socket')
local stringBuffer = require("string.buffer")
local sendStringBuff = stringBuffer.new()
local headerBuf = ffi.new("uint32_t[1]")
local TCPLauncherSocket
local launcherConnected = false
local isConnecting = false
local socketPartialData
local connectRetryTimer = 0
local connectElapsed = 0
local CONNECT_TIMEOUT_SEC = 2.5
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
		log('E', 'sendData', 'Outbox exceeded ' .. tostring(MAX_OUTBOX_BYTES) .. ' bytes; disconnecting game socket')
		return false
	end
	outboxTail = outboxTail + 1
	outbox[outboxTail] = chunk
	outboxBytes = outboxBytes + #chunk
	return true
end

--[[ Format
	["eventname"] = table
		[1..n] = table
			[source] = path to source
			[func] = function
]]
local eventTriggers = {}

-- ============= VARIABLES =============

setmetatable(_G,{}) -- temporarily disable global notifications


--- Attempt to establish a connection to the Launcher, Note that this connection is only used for when in-session.
-- @usage MPGameNetwork.connectToLauncher(true)
local function connectToLauncher()
	log('M', 'connectToLauncher', "Connecting MPGameNetwork!")
	if not launcherConnected then
		isConnecting = true
		socketPartialData = nil
		if not TCPLauncherSocket then
			clearOutbox()
			resetRecvState()
			TCPLauncherSocket = socket.tcp()
			TCPLauncherSocket:setoption("keepalive", true)
			TCPLauncherSocket:settimeout(0) -- Set timeout to 0 to avoid freezing
		end
		TCPLauncherSocket:connect((settings.getValue("launcherIp") or '127.0.0.1'), (settings.getValue("launcherPort") or 4444)+1)
		M.send('A') -- will succeed once handshake completes, setting launcherConnected=true
	else
		log('W', 'connectToLauncher', 'Launcher already connected!')
	end
end


--- Disconnect from the Launcher by closing the TCP connection, Note that this connection is only used for when in-session.
-- @usage MPGameNetwork.disconnectLauncher(true)
local function disconnectLauncher()
	if TCPLauncherSocket then
		TCPLauncherSocket:close()
		TCPLauncherSocket = nil
	end
	launcherConnected = false
	isConnecting = false
	socketPartialData = nil
	connectRetryTimer = 0
	clearOutbox()
	resetRecvState()
end

local function flushOutbox()
	while outboxHead <= outboxTail do
		if not TCPLauncherSocket then return 'closed', 'closed' end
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
		end
		if MPDebug then MPDebug.packetSent(bytes) end
	end
	clearOutbox()
	return 'ok', nil
end

--- Send given packet to the Server, over the Launcher.
-- @tparam string s The packet to be sent to the Launcher/server.
-- @usage MPGameNetwork.sendData(`<data>`)
local function sendData(data)
	-- if not connected return
	if not TCPLauncherSocket then return end
	headerBuf[0] = #data
	local header = ffi.string(headerBuf, 4)
	sendStringBuff:reset():put(header,data)
	local packet = sendStringBuff:tostring()

	if outboxHead <= outboxTail then
		local statusFlush, flushErr = flushOutbox()
		if statusFlush == 'timeout' then
			if not enqueueOutbox(packet) then
				disconnectLauncher()
			end
			return
		elseif statusFlush == 'not_connected' then
			return
		elseif statusFlush ~= 'ok' then
			log('E', 'sendData', 'Socket flush error: '..tostring(flushErr))
			if flushErr == "closed" and launcherConnected then
				log('W', 'sendData', 'Lost launcher connection!')
			end
			disconnectLauncher()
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
			log('W', 'sendData', 'Partial send, stopped at index: '..tostring(index)..' while trying to send '..#packet..' bytes; queuing '..#tail..' bytes')
			if not enqueueOutbox(tail) then
				disconnectLauncher()
			end
			return
		end
		log('E', 'sendData', 'Socket error: '..tostring(error))
		if error == "closed" and launcherConnected then
			log('W', 'sendData', 'Lost launcher connection!')
		elseif error ~= "closed" then
			log('W', 'sendData', 'Stopped at index: '..tostring(index)..' while trying to send '..#packet..' bytes of data.')
		end
		disconnectLauncher()
		return
	else
		if not launcherConnected then launcherConnected = true isConnecting = false end
		if settings.getValue("showDebugOutput") then
			log('M', 'sendData', 'Sending Data ('..tostring(bytes)..'): '..tostring(data))
		end
		if MPDebug then MPDebug.packetSent(bytes) end
	end
end

--- Process session data received from the Launcher.
-- @tparam string data The session data received.
-- @usage MPGameNetwork.sessionData(`<data>`)
local function sessionData(data)
	local code = string.sub(data, 1, 1)
	local data = string.sub(data, 2)
	if code == "s" then
		local playerCount, playerList = string.match(data, "^(%d+%/%d+)%:(.*)") -- 1/10:player1,player2
		UI.setPlayerCount(playerCount)
		UI.updatePlayersList(playerList)
	elseif code == "n" then
		UI.setNickname(data)
		MPConfig.setNickname(data)
	end
end

--- Display given disconnect reason to the Player
-- @tparam string reason The reason for quitting the session.
-- @usage MPGameNetwork.quitMP(`<reason>`)
local function quitMP(reason)
	local text = reason~="" and ("Reason: ".. reason) or ""
	log('M','quitMP',"Quit MP Called! reason: "..tostring(reason))

	UI.showMdDialog({
		dialogtype="alert", title="You have been disconnected from the server", text=text, okText="Return to menu",
		okLua="MPCoreNetwork.leaveServer(true)" -- return to main menu when clicking OK
	})
end

local function playerLeft(params)
	local leftName = string.match(params, "^(.+) left the server!$") 
	if leftName then 
		MPVehicleGE.onPlayerLeft(leftName) 
		UI.showNotification(params, nil, "exit_to_app")
	end 
end

--[[
	Format
	[title] = String (Optional. The Title of the Dialog)
	[body] = String (Optional. The text [question] displayed to the user)
	[buttons] = table (Optional)
		[1..n] = table
			[label] = String (Ok, Cancel..)
			[default] = bool (When the user presses the ENTER key this button will be executed)
			[isCancel] = bool (When the user presses the ESC key this button will be executed)
			[key] = String (Optional. The "event" that will be broadcasted to the server and/or the extensions)
	[class] = String (Optional)
		experimental = Draws hazard lines around the dialog
	[interactionID] = String (Optional. The name of the interaction)
	[reportToServer] = bool (Optional. If true will report the button "key" together with the "interactionID" to the server)
	[reportToExtensions] = bool (Optional. If true will report the button "key" together with the "interactionID" to the local extensions)
	
	Example
	
	MPGameNetwork.spawnUiDialog({
		title = "Awesome Title",
		body = "Hey do you rather like Pepsi or Cola?",
		buttons = {
			{
				label = "Pepsi",
				key = "favoriteDrinkPepsi"
			},
			{
				label = "Cola",
				key = "favoriteDrinkCola"
			}
		},
		interactionID = "favoriteDrink",
		reportToServer = true,
		reportToExtensions = true
	})
	
	-- Server side
	function favoriteDrinkPepsi(player_id, interactionID)
		print(MP.GetPlayerName(player_id) .. ' likes Pepsi!")
	end
	
	function favoriteDrinkCola(player_id, interactionID)
		print(MP.GetPlayerName(player_id) .. ' likes Cola!")
	end
	
	MP.RegisterEvent("favoriteDrinkPepsi", "favoriteDrinkPepsi")
	MP.RegisterEvent("favoriteDrinkCola", "favoriteDrinkCola")
	
	-- Locally
	M.favoriteDrinkPepsi = function()
		print("I Like Pepsi!")
	end
	
	M.favoriteDrinkCola = function()
		print("I like Cola!")
	end
]]
local function spawnUiDialog(dialogInfo)
	if type(dialogInfo) ~= "table" then return end
	local buttons = next(dialogInfo.buttons or {}) and dialogInfo.buttons or {
		{
			label = "OK",
			key = nil,
			default = true,
			isCancel = true
		}
	}
	
	if dialogInfo.reportToServer == nil then dialogInfo.reportToServer = false end
	if dialogInfo.reportToExtensions == nil then dialogInfo.reportToExtensions = false end
	
	if dialogInfo.class ~= "experimental" then
		dialogInfo.class = ""
	end

	be:queueJS(string.format([[
			bngVue.popup.openConfirmation(
				DOMPurify.sanitize(JSON.parse(atob(`%s`))),
				DOMPurify.sanitize(JSON.parse(atob(`%s`))),
				JSON.parse(atob(`%s`)).map(b => ({ label: b.label, value: b.key, extras: { default: !!b.default, cancel: !!b.isCancel } })),
				atob(`%s`)
			).then(res => {
				if (res) {
					if (%s) {
						bngApi.engineLua(`TriggerServerEvent(MPHelpers.b64decode("` + btoa(res) + `"), MPHelpers.b64decode("%s"))`)
					}
					if (%s) {
						bngApi.engineLua(`extensions.hook(MPHelpers.b64decode("` + btoa(res) + `"), MPHelpers.b64decode("%s"))`)
					}
				}
			});
		]],
		MPHelpers.b64encode(jsonEncode(dialogInfo.title or "Dialog")),
		MPHelpers.b64encode(jsonEncode(dialogInfo.body or "")),
		MPHelpers.b64encode(jsonEncode(buttons)),
		MPHelpers.b64encode(dialogInfo.class or ""),
		type(dialogInfo.reportToServer) == "boolean" and dialogInfo.reportToServer,
		MPHelpers.b64encode(dialogInfo.interactionID or ""),
		type(dialogInfo.reportToExtensions) == "boolean" and dialogInfo.reportToExtensions,
		MPHelpers.b64encode(dialogInfo.interactionID or "")
	))
end

-- -----------------------------------------------------------------------------
-- Events System
-- -----------------------------------------------------------------------------

--- Handles events triggered by MP.TriggerClientEvent send from the Server or localy with TriggerClientEvent.
-- @tparam string p The event data to be parsed and handled. Should be in the format ":<NAME>:<DATA>"
-- @usage MPGameNetwork.CallEvent(`<event data string>`)
local function handleEvents(p)
	local name, data = string.match(p,"^%:([^%:]+)%:(.*)")
	if not name then log('W', 'Attempted to call event with malformed data: '..tostring(p)) return end
	for _, calls in ipairs(eventTriggers[name] or {}) do
		local ok, err = pcall(calls.func, data)
		if not ok then
			log('E', 'BeamMP - handleEvents', err)
		end
	end
end

--- Triggers a server event with the specified name and data.
-- @tparam string name - The name of the event
-- @tparam string data - The data to be sent with the event
-- @usage TriggerServerEvent(`<name>`, `<data>`)
function TriggerServerEvent(name, data)
	M.send(MPNetworkHelpers.generatePacketBuffer('E',name,data))
end

--- Triggers an unreliable UDP server event (falls back to TCP if payload > 1200 bytes).
-- @tparam string name - The name of the event
-- @tparam string data - The data to be sent with the event
-- @usage TriggerServerEventUnreliable(`<name>`, `<data>`)
function TriggerServerEventUnreliable(name, data)
	M.send(MPNetworkHelpers.generatePacketBuffer('u',name,data))
end

--- Triggers a local client event with the specified name and data.
-- @tparam string name - The name of the event
-- @tparam string data - The data to be sent with the event
-- @usage `TriggerClientEvent(`<name>`, `<data>`)
function TriggerClientEvent(name, data)
	handleEvents(':'..name..':'..data) --TODO: make a string.match bypass
end

--- Adds an event handler for the specified event name and function.
-- @tparam string event_name - The name of the event
-- @tparam function func - The event handler function
-- @tparam string name - The internal name (optional)
-- @usage AddEventHandler(`<name>`, `<function>`)
-- @usage if AddEventHandler then AddEventHandler(`<name>`, `<function>`) end -- if your mod is also singleplayer available
function AddEventHandler(event_name, func, name)
	if event_name == nil or type(event_name) ~= "string" or (type(event_name) == "string" and event_name:len() == 0) then
		log('E', 'BeamMP - AddEventHandler', 'Error, given event_name is not a valid string name')
		return
	end
	if (func == nil or func == nop) or type(func) ~= "function" then
		log('E', 'BeamMP - AddEventHandler', 'Error, given function is not a valid function')
		return
	end
	
	local source = name or debug.getinfo(2).source
	if source == nil or source:len() == 0 then
		log('E', 'BeamMP - AddEventHandler', 'Error, invalid source of event')
		return
	end
	
	local calls = eventTriggers[event_name]
	if not calls then
		calls = {}
		eventTriggers[event_name] = calls
	end
	
	local patch = false
	for index, call in ipairs(calls) do
		if call.source == source then
			patch = true
			local max = #calls
			calls[index] = calls[max]
			if max > 1 then
				calls[max] = nil
			end
			break
		end
	end
	
	if not patch then
		log('M', 'BeamMP - AddEventHandler', 'Adding new Event Handler to "' .. event_name .. '" from source "' .. source .. '"')
	else
		log('M', 'BeamMP - AddEventHandler', 'Patching Event Handler from "' .. event_name .. '" from source "' .. source .. '"')
	end
	
	table.insert(calls, {
		source = source,
		func = func
	})
end

--- Removes an event handler for the specified event name
-- @tparam string event_name - The name of the event
-- @tparam string name - The internal name (optional)
-- @usage RemoveEventHandler(`<name>`, `<function>`)
function RemoveEventHandler(event_name, name)
	if event_name == nil or type(event_name) ~= "string" or (type(event_name) == "string" and event_name:len() == 0) then
		log('E', 'BeamMP - RemoveEventHandler', 'Error, given event_name is not a valid string name')
		return
	end
	local source = name or debug.getinfo(2).source
	if source == nil or source:len() == 0 then
		log('E', 'BeamMP - RemoveEventHandler', 'Error, invalid source of event')
		return
	end
	
	local calls = eventTriggers[event_name]
	if not calls then
		log('E', 'BeamMP - RemoveEventHandler', '"' .. event_name .. '" is unknown')
		return
	end
	
	for index, call in ipairs(calls) do
		if call.source == source then
			local max = #calls
			calls[index] = calls[max]
			calls[max] = nil
			log('I', 'BeamMP - RemoveEventHandler', '"' .. event_name .. '" has been removed from source "' .. source .. '"')
			return
		end
	end
	log('E', 'BeamMP - RemoveEventHandler', '"' .. event_name .. '" is unknown from source "' .. source .. '"')
end

-- -----------------------------------------------------------------------------
-- Keypress handling
-- -----------------------------------------------------------------------------

--- Sets a function to be called when the specified key is pressed.
-- @tparam string keyname - The name of the key
-- @tparam function f - The function to be called when the key is pressed
-- @usage onKeyPressed("NUMPAD1", `<function>`)
function onKeyPressed(keyname, f)
	addKeyEventListener(keyname, f, 'down')
end

--- Sets a function to be called when the specified key is released.
-- @tparam string keyname - The name of the key
-- @tparam function f - The function to be called when the key is released
-- @usage onKeyPressed("NUMPAD1", `<function>`)
function onKeyReleased(keyname, f)
	addKeyEventListener(keyname, f, 'up')
end

--- Adds a key event listener for the specified key and function.
--- The key shows up in Options > Controls > BeamMP with this as the default, so players can change it. See MPKeybindsGE.
-- @tparam string keyname - The name of the key
-- @tparam function f - The function to be called when the key event is triggered
-- @tparam string type - The type of key event ('down', 'up', or 'both')
-- @usage addKeyEventListener("NUMPAD1", `<function>`, "up")
function addKeyEventListener(keyname, f, type)
	MPKeybindsGE.addKeyListener(keyname, f, type)
end

--- Returns the state of the specified key.
-- @tparam string key - The name of the key
-- @return boolean - The state of the key ('true' for pressed, 'false' for released)
-- @usage local state = getKeyState('NUMPAD1')
function getKeyState(key)
	return MPKeybindsGE.getKeyState(key)
end

-------------------------------------------------------------------------------

local HandleNetwork = {
	['V'] = function(params) MPInputsGE.handle(params) end, -- inputs and gears
	['W'] = function(params) MPElectricsGE.handle(params) end,
	['X'] = function(params) nodesGE.handle(params) end, -- currently disabled
	['Y'] = function(params) MPPowertrainGE.handle(params) end, -- powertrain related things like diff locks and transfercases
	['Z'] = function(params) positionGE.handle(params) end, -- position and velocity
	['O'] = function(params) MPVehicleGE.handle(params) end, -- all vehicle spawn, modification and delete events, couplers
	['P'] = function(params) MPConfig.setPlayerServerID(params) end,
	['J'] = function(params) MPUpdatesGE.onPlayerConnect() UI.showNotification(params,nil,"person_add") end, -- A player joined
	['L'] = function(params) playerLeft(params) end, -- A player left
	['S'] = function(params) sessionData(params) end, -- Update Session Data
	['E'] = function(params) handleEvents(params) end, -- Event For another Resource
	['u'] = function(params) handleEvents(params) end, -- Unreliable UDP plugin event
	['t'] = function(params) if positionGE and positionGE.handleTimeSync then positionGE.handleTimeSync(params) end end, -- Server clock sync reply
	['T'] = function(params) quitMP(params) end, -- Player Kicked Event (old, doesn't contain reason)
	['K'] = function(params) quitMP(params) end, -- Player Kicked Event (new, contains reason)
	['C'] = function(params) UI.chatMessage(params) end, -- Chat Message Event
	['R'] = function(params) MPControllerGE.handle(params) end, -- Controller data
	['n'] = function(params)
		local category, icon, message = params:match("([^:]+):?(.-):(.+)")
		if message then
			UI.showNotification(message, category, icon)
		else
			log('W', 'MPGameNetwork', 'Malformed notification packet: ' .. tostring(params))
		end
	end, -- Custom UI notification
	['D'] = function(params)
		local dialogInfo = jsonDecode(params)
		if type(dialogInfo) == "table" then
			spawnUiDialog(dialogInfo)
		else
			log('W', 'MPGameNetwork', 'Malformed UI dialog packet: ' .. tostring(params))
		end
	end, -- Custom UI Dialog
}


--- Tries to receive data from the Launcher every tick from the gameengine and handles the launcher <-> game heartbeat.
-- @tparam integer dt delta time
-- @usage INTERNAL ONLY / GAME SPECIFIC
local function onUpdate(dt)
	--====================================================== DATA RECEIVE ======================================================
	if launcherConnected then
		if TCPLauncherSocket then
			if outboxHead <= outboxTail then
				local statusFlush, flushErr = flushOutbox()
				if statusFlush == 'error' then
					log('E', 'onUpdate', 'Socket flush error: ' .. tostring(flushErr))
					disconnectLauncher()
					return
				end
			end
			while TCPLauncherSocket and launcherConnected do
				recvState = MPNetworkHelpers.receive(TCPLauncherSocket, recvState)
				if recvState.state == 'error' then
					log('E', 'onUpdate', 'Receive error, disconnecting game socket')
					disconnectLauncher()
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

				if settings.getValue("showDebugOutput") == true then
					log('M', 'onUpdate', 'Receiving Data ('..#received..'): '..received)
				end

				-- break it up into code + data
				local code = string.sub(received, 1, 1)
				local data = string.sub(received, 2)
				if HandleNetwork[code] then
					HandleNetwork[code](data)
				else
					log('W', 'MPGameNetwork', 'Unknown packet code: ' .. tostring(code))
				end

				if MPDebug then MPDebug.packetReceived(#received) end
			end
		end
	end
	-- retry proxy connection while handshake is still completing
	if isConnecting and not launcherConnected and TCPLauncherSocket then
		connectElapsed = connectElapsed + dt
		if connectElapsed >= CONNECT_TIMEOUT_SEC then
			log('W', 'MPGameNetwork', 'Proxy socket connect timed out; resetting socket')
			connectElapsed = 0
			disconnectLauncher()
		else
			connectRetryTimer = connectRetryTimer + dt
			if connectRetryTimer >= 0.25 then
				connectRetryTimer = 0
				M.send('A')
			end
		end
	else
		connectElapsed = 0
	end
end


--- Return whether the launcher is connected to the game or not.
-- @treturn[1] boolean Return the connection state of TCP with the launcher
-- @usage local connected = MPGameNetwork.isLauncherConnected()
local function isLauncherConnected()
	return launcherConnected
end

--- Return the launcher connection status.
-- @treturn[1] boolean Return the connection state of TCP with the launcher
-- @usage local status = MPGameNetwork.connectionStatus()
local function connectionStatus() --legacy, here because some mods use it
	return launcherConnected and 1 or 0
end


detectGlobalWrites() -- reenable global write notifications

local simTimeAuthority_set = simTimeAuthority.set
simTimeAuthority.set = function(...)
	local info = debug.getinfo(2, "Sl")
	if (not info or info.source ~= "lua/ge/extensions/core/quickAccess.lua") or not MPCoreNetwork.isMPSession() then
		simTimeAuthority_set(...)
	end
end

local simTimeAuthority_pushPauseRequest = simTimeAuthority.pushPauseRequest
simTimeAuthority.pushPauseRequest = function(id)
	if MPCoreNetwork.isMPSession() and id ~= "menu.photomode" then
		return
	end
	simTimeAuthority_pushPauseRequest(id)
end

local simTimeAuthority_popPauseRequest = simTimeAuthority.popPauseRequest
simTimeAuthority.popPauseRequest = function(id)
	if MPCoreNetwork.isMPSession() and id ~= "menu.photomode" then
		return
	end
	simTimeAuthority_popPauseRequest(id)
end

--events
M.onUpdate = onUpdate

--functions
M.launcherConnected   = isLauncherConnected
M.connectionStatus    = connectionStatus --legacy
M.connectToLauncher   = connectToLauncher
M.disconnectLauncher  = disconnectLauncher
M.send                = sendData
M.CallEvent           = handleEvents
M.quitMP              = quitMP
M.spawnUiDialog       = spawnUiDialog

M.addKeyEventListener = addKeyEventListener -- takes: string keyName, function listenerFunction
M.getKeyState         = getKeyState         -- takes: string keyName
M.onInit = function() setExtensionUnloadMode(M, "manual") end

return M
