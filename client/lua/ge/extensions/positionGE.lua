-- Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
-- Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
-- SPDX-License-Identifier: AGPL-3.0-or-later

--- positionGE API (Private Fork: NTP clock sync, 84-byte binary 'Zb' UDP, adaptive jitter buffer, telemetry).
--- @module positionGE

local M = {}

local ffi = require("ffi")
local bit = require("bit")

ffi.cdef[[
#pragma pack(push, 1)
typedef struct {
    char code[2];
    uint16_t pid;
    uint16_t vid;
    uint16_t ownerId;
    double sendMs;
    uint32_t seq;
    uint8_t kind;
    uint8_t generation;
    uint8_t flags;
    uint8_t simSpeedQ;
    float pos[3];
    float vel[3];
    float rot[4];
    float rvel[3];
    int16_t steerQ;
    uint8_t throttleQ;
    uint8_t brakeQ;
    uint8_t clutchQ;
    uint8_t reserved;
    uint16_t senderRttMs;
} BinaryPosPacket;
#pragma pack(pop)
]]

assert(ffi.sizeof("BinaryPosPacket") == 84, "BinaryPosPacket size mismatch")

local PKT_SIZE = 84
local sendPkt = ffi.new("BinaryPosPacket")
local recvPkt = ffi.new("BinaryPosPacket")
local recvPktBytes = ffi.cast("uint8_t*", recvPkt)
local timeReqBuf = ffi.new("uint8_t[11]")
local timeRespBuf = ffi.new("uint64_t[2]")
local timeReqTsBuf = ffi.new("uint64_t[1]")
local timeReqRttBuf = ffi.new("uint16_t[1]")

local targetGameSpeed = 1
local actualSimSpeed = 1
local PING_UPDATE_INTERVAL = 0.5
local pingTimer = 0

local TIMER = (HighPerfTimer or hptimer)
local clockTimer = TIMER()

-- NTP-style clock sync state ('t' packet)
local clockOffsetMs = 0
local clockSynced = false
local clockRttMs = 0
local clockSyncTimer = 0
local clockSyncSamples = 0
local rttHistory = {}
local rttHistIdx = 1
local RTT_HIST_SIZE = 8
local wasConnected = false

-- Per-vehicle outbound state
local sendSeq = {}
local tpBurstLeft = {}
local localMeta = {} -- [serverVehicleID] = { kind=0, ownerId=0xFFFF, generation=0 }

-- Per-vehicle inbound adaptive jitter buffer & telemetry
local jbuf = {} -- [serverVehicleID] = { ring={}, head=0, tail=0, count=0, lastSeq=nil, lastGen=nil, jitterMs=0, lastTransit=nil, rxCount=0, lostCount=0, hzCount=0, hzTimer=0, rxHz=0, lastBufMs=0, senderRttMs=0, kind=0, gen=0, lastPos={0,0,0}, lastRot={0,0,0,1}, lastSendMs=0, lastArrMs=0 }

local function nowMs()
	return clockTimer:stop()
end

local function clamp(x, lo, hi)
	if x < lo then return lo end
	if x > hi then return hi end
	return x
end

local function getServerTimeMs()
	return nowMs() + clockOffsetMs
end

local function getRTTMs()
	return clockRttMs
end

local function isClockSynced()
	return clockSynced
end

local function getClockStats()
	return {
		synced = clockSynced,
		rttMs = clockRttMs,
		offsetMs = clockOffsetMs,
		samples = clockSyncSamples,
		sendHz = tonumber(settings.getValue("positionSyncHz")) or 60
	}
end

local function sendTimeSyncRequest()
	if not MPGameNetwork or not MPGameNetwork.launcherConnected() then return end
	local tMs = math.floor(nowMs())
	timeReqBuf[0] = 116 -- 't'
	timeReqTsBuf[0] = tMs
	ffi.copy(timeReqBuf + 1, timeReqTsBuf, 8)
	timeReqRttBuf[0] = math.floor(clamp(clockRttMs, 0, 65535))
	ffi.copy(timeReqBuf + 9, timeReqRttBuf, 2)
	MPGameNetwork.send(ffi.string(timeReqBuf, 11))
end

local function handleTimeSync(data)
	if not data or #data ~= 16 then return end
	ffi.copy(timeRespBuf, data, 16)
	local clientMs = tonumber(timeRespBuf[0])
	local serverMs = tonumber(timeRespBuf[1])
	local recvMs = nowMs()
	local rtt = recvMs - clientMs
	if rtt < 0 or rtt > 5000 then return end

	local offset = serverMs + rtt * 0.5 - recvMs
	rttHistory[rttHistIdx] = { rtt = rtt, offset = offset }
	rttHistIdx = (rttHistIdx % RTT_HIST_SIZE) + 1

	local best = rttHistory[1]
	for i = 2, #rttHistory do
		if rttHistory[i].rtt < best.rtt then
			best = rttHistory[i]
		end
	end

	clockRttMs = best.rtt
	clockSyncSamples = clockSyncSamples + 1
	if not clockSynced or math.abs(best.offset - clockOffsetMs) > 150 then
		clockOffsetMs = best.offset
		clockSynced = true
	else
		clockOffsetMs = clockOffsetMs + (best.offset - clockOffsetMs) * 0.25
	end
end

local function setVehicleMeta(serverVehicleID, kind, ownerId, generation)
	localMeta[serverVehicleID] = {
		kind = kind or 0,
		ownerId = ownerId or 0xFFFF,
		generation = generation or 0
	}
	tpBurstLeft[serverVehicleID] = 2
end

local function tick()
	for _, v in pairs(MPVehicleGE.getPlayerVehicleObjects(MPConfig.getPlayerServerID())) do
		if v then
			v:queueLuaCommand("positionVE.getVehicleRotation()")
		end
	end
end

local function sendVehiclePosRot(data, gameVehicleID)
	if not MPGameNetwork.launcherConnected() then return end
	local serverVehicleID = MPVehicleGE.getServerVehicleID(gameVehicleID)
	if not (serverVehicleID and MPVehicleGE.isOwn(gameVehicleID)) then return end

	local useBin = settings.getValue("useBinaryPos")
	if useBin == nil then useBin = true end

	if useBin and type(data) == "string" and string.sub(data, 1, 2) == "F|" then
		local px, py, pz, vx, vy, vz, qx, qy, qz, qw, rvx, rvy, rvz, s, t, b, c, flagsMask, simSpeed = string.match(
			data,
			"^F|([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+),([^,]+)$"
		)
		if px then
			local pidStr, vidStr = string.match(serverVehicleID, "^(%d+)%-(%d+)$")
			local pid = tonumber(pidStr) or 0
			local vid = tonumber(vidStr) or 0
			local seq = ((sendSeq[serverVehicleID] or 0) + 1) % 4294967296
			sendSeq[serverVehicleID] = seq

			local flags = tonumber(flagsMask) or 0
			if clockSynced then
				flags = bit.bor(flags, 0x02)
			end
			local tpLeft = tpBurstLeft[serverVehicleID] or 0
			if tpLeft > 0 then
				flags = bit.bor(flags, 0x01)
				tpBurstLeft[serverVehicleID] = tpLeft - 1
			end

			local meta = localMeta[serverVehicleID]
			sendPkt.code[0] = 90 -- 'Z'
			sendPkt.code[1] = 98 -- 'b'
			sendPkt.pid = pid
			sendPkt.vid = vid
			sendPkt.ownerId = meta and meta.ownerId or 0xFFFF
			sendPkt.sendMs = clockSynced and getServerTimeMs() or nowMs()
			sendPkt.seq = seq
			sendPkt.kind = meta and meta.kind or 0
			sendPkt.generation = meta and meta.generation or 0
			sendPkt.flags = flags
			sendPkt.simSpeedQ = math.floor(clamp((tonumber(simSpeed) or 1) * 100, 1, 255))
			sendPkt.pos[0] = tonumber(px) or 0
			sendPkt.pos[1] = tonumber(py) or 0
			sendPkt.pos[2] = tonumber(pz) or 0
			sendPkt.vel[0] = tonumber(vx) or 0
			sendPkt.vel[1] = tonumber(vy) or 0
			sendPkt.vel[2] = tonumber(vz) or 0
			sendPkt.rot[0] = tonumber(qx) or 0
			sendPkt.rot[1] = tonumber(qy) or 0
			sendPkt.rot[2] = tonumber(qz) or 0
			sendPkt.rot[3] = tonumber(qw) or 1
			sendPkt.rvel[0] = tonumber(rvx) or 0
			sendPkt.rvel[1] = tonumber(rvy) or 0
			sendPkt.rvel[2] = tonumber(rvz) or 0
			sendPkt.steerQ = math.floor(clamp((tonumber(s) or 0) * 32767, -32767, 32767))
			sendPkt.throttleQ = math.floor(clamp((tonumber(t) or 0) * 255, 0, 255))
			sendPkt.brakeQ = math.floor(clamp((tonumber(b) or 0) * 255, 0, 255))
			sendPkt.clutchQ = math.floor(clamp((tonumber(c) or 0) * 255, 0, 255))
			sendPkt.reserved = 0
			sendPkt.senderRttMs = math.floor(clamp(clockRttMs, 0, 65535))

			MPGameNetwork.send(ffi.string(sendPkt, PKT_SIZE))
			return
		end
	end

	MPGameNetwork.send(MPNetworkHelpers.generatePacketBuffer('Zp', serverVehicleID, data))
end

local function deliverBinaryToVE(serverVehicleID, item, tpFlag)
	local vehicle = MPVehicleGE.getVehicleByServerID(serverVehicleID)
	if not vehicle then return end

	local veh = getObjectByID(vehicle.gameVehicleID)
	if veh then
		if veh.mpVehicleType == nil then
			veh:queueLuaCommand("MPVehicleVE.setVehicleType('R')")
			veh.mpVehicleType = 'R'
		end
		local effFlags = item.flags
		if not clockSynced then
			effFlags = bit.band(effFlags, bit.bnot(0x02))
		end
		local flat = string.format(
			"B|%.3f|%d|%.2f|%.4f,%.4f,%.4f|%.4f,%.4f,%.4f|%.5f,%.5f,%.5f,%.5f|%.4f,%.4f,%.4f|%.4f,%.3f,%.3f,%.3f|%d|%d|%d|%.3f",
			item.sendMs, effFlags, item.simSpeed,
			item.px, item.py, item.pz,
			item.vx, item.vy, item.vz,
			item.qx, item.qy, item.qz, item.qw,
			item.rvx, item.rvy, item.rvz,
			item.steer, item.throttle, item.brake, item.clutch,
			item.senderRttMs, item.gen, tpFlag, getServerTimeMs()
		)
		be:sendToMailbox("vehPosPckt" .. serverVehicleID, flat)
	end

	vehicle.position:set(item.px, item.py, item.pz)
	vehicle.rotation:set(item.qx, item.qy, item.qz, item.qw)
	vehicle.posPackets = (vehicle.posPackets or 0) + 1

	local owner = vehicle:getOwner()
	if owner and (not owner.hasUpdatedPing or not veh) then
		local ping = math.floor(item.senderRttMs)
		UI.setPlayerPing(owner.name, ping)
		owner.ping = ping
		local st = jbuf[serverVehicleID]
		owner.fps = st and st.rxHz or 0
		owner.hasUpdatedPing = true
		vehicle.posPackets = 0
	end
end

local function applyPos(data, serverVehicleID)
	local vehicle = MPVehicleGE.getVehicleByServerID(serverVehicleID)
	if not vehicle then log('E', 'applyPos', 'Could not find vehicle by ID '..serverVehicleID) return end

	local veh = getObjectByID(vehicle.gameVehicleID)
	if veh then
		if veh.mpVehicleType == nil then
			veh:queueLuaCommand("MPVehicleVE.setVehicleType('R')")
			veh.mpVehicleType = 'R'
		end
		be:sendToMailbox("vehPosPckt" .. serverVehicleID, data)
	end

	vehicle.posPackets = (vehicle.posPackets or 0) + 1
	local owner = vehicle:getOwner()
	if owner and not owner.hasUpdatedPing or not veh then
		local decoded = jsonDecode(data)
		if decoded and decoded.pos and decoded.rot then
			local deltaDt = math.max((decoded.tim or 0) - (vehicle.lastDt or 0), 0.001)
			vehicle.lastDt = decoded.tim
			vehicle.position:set(decoded.pos[1], decoded.pos[2], decoded.pos[3])
			vehicle.rotation:set(decoded.rot[1], decoded.rot[2], decoded.rot[3], decoded.rot[4])
			if owner and not owner.hasUpdatedPing then
				local ping = math.floor((decoded.ping or 0) * 1000)
				UI.setPlayerPing(owner.name, ping)
				owner.ping = ping
				owner.fps = vehicle.posPackets / deltaDt
				owner.hasUpdatedPing = true
			end
		end
		vehicle.posPackets = 0
	end
end

local function getOrCreateBuf(serverVehicleID)
	local st = jbuf[serverVehicleID]
	if not st then
		st = {
			ring = {},
			head = 1,
			tail = 1,
			count = 0,
			lastSeq = nil,
			lastGen = nil,
			jitterMs = 0,
			lastTransit = nil,
			rxCount = 0,
			lostCount = 0,
			hzCount = 0,
			hzTimer = 0,
			rxHz = 0,
			lastBufMs = 0,
			senderRttMs = 0,
			kind = 0,
			gen = 0,
			lastArrMs = nil,
		}
		jbuf[serverVehicleID] = st
	end
	return st
end

local function handleBinaryPos(rawData)
	if #rawData ~= (PKT_SIZE - 1) then return end
	recvPktBytes[0] = 90 -- 'Z'
	ffi.copy(recvPktBytes + 1, rawData, PKT_SIZE - 1)

	local pid = tonumber(recvPkt.pid)
	local vid = tonumber(recvPkt.vid)
	local serverVehicleID = tostring(pid) .. "-" .. tostring(vid)
	local veh = MPVehicleGE.getVehicles()[serverVehicleID]
	if not veh or veh.isLocal then return end

	local seq = tonumber(recvPkt.seq)
	local gen = tonumber(recvPkt.generation)
	local flags = tonumber(recvPkt.flags)
	local isTeleport = bit.band(flags, 0x01) ~= 0
	local arrMs = nowMs()
	local sendMs = tonumber(recvPkt.sendMs)
	local px = tonumber(recvPkt.pos[0])
	local py = tonumber(recvPkt.pos[1])
	local pz = tonumber(recvPkt.pos[2])
	local vx = tonumber(recvPkt.vel[0])
	local vy = tonumber(recvPkt.vel[1])
	local vz = tonumber(recvPkt.vel[2])
	local qx = tonumber(recvPkt.rot[0])
	local qy = tonumber(recvPkt.rot[1])
	local qz = tonumber(recvPkt.rot[2])
	local qw = tonumber(recvPkt.rot[3])
	local rvx = tonumber(recvPkt.rvel[0])
	local rvy = tonumber(recvPkt.rvel[1])
	local rvz = tonumber(recvPkt.rvel[2])
	if not (sendMs == sendMs and math.abs(sendMs) ~= math.huge
		and px == px and math.abs(px) ~= math.huge
		and py == py and math.abs(py) ~= math.huge
		and pz == pz and math.abs(pz) ~= math.huge
		and vx == vx and math.abs(vx) ~= math.huge
		and vy == vy and math.abs(vy) ~= math.huge
		and vz == vz and math.abs(vz) ~= math.huge
		and qx == qx and math.abs(qx) ~= math.huge
		and qy == qy and math.abs(qy) ~= math.huge
		and qz == qz and math.abs(qz) ~= math.huge
		and qw == qw and math.abs(qw) ~= math.huge
		and rvx == rvx and math.abs(rvx) ~= math.huge
		and rvy == rvy and math.abs(rvy) ~= math.huge
		and rvz == rvz and math.abs(rvz) ~= math.huge) then
		return
	end

	local st = getOrCreateBuf(serverVehicleID)
	local genChanged = (st.lastGen ~= nil and st.lastGen ~= gen)
	local streamReset = (st.lastArrMs ~= nil and (arrMs - st.lastArrMs) > 2000)
		or (st.lastSeq ~= nil and seq <= 5 and st.lastSeq > 100)

	if st.lastSeq ~= nil and not isTeleport and not genChanged and not streamReset then
		local diff = (seq - st.lastSeq)
		if diff <= 0 then
			if diff > -2147483648 then
				return -- duplicate or out-of-order stale packet
			end
		elseif diff > 1 and diff < 1000 then
			st.lostCount = st.lostCount + (diff - 1)
		end
	end

	st.lastSeq = seq
	st.lastGen = gen
	st.gen = gen
	st.kind = tonumber(recvPkt.kind)
	st.senderRttMs = tonumber(recvPkt.senderRttMs)
	st.rxCount = st.rxCount + 1
	st.hzCount = st.hzCount + 1
	st.lastArrMs = arrMs

	local transit = arrMs - sendMs
	if st.lastTransit ~= nil and not isTeleport and not genChanged and not streamReset then
		local d = math.abs(transit - st.lastTransit)
		if d < 500 then
			st.jitterMs = st.jitterMs + (d - st.jitterMs) / 16.0
		end
	end
	st.lastTransit = transit

	local item = {
		arrMs = arrMs,
		sendMs = sendMs,
		flags = flags,
		simSpeed = math.max(tonumber(recvPkt.simSpeedQ) / 100.0, 0.01),
		px = px,
		py = py,
		pz = pz,
		vx = vx,
		vy = vy,
		vz = vz,
		qx = qx,
		qy = qy,
		qz = qz,
		qw = qw,
		rvx = rvx,
		rvy = rvy,
		rvz = rvz,
		steer = tonumber(recvPkt.steerQ) / 32767.0,
		throttle = tonumber(recvPkt.throttleQ) / 255.0,
		brake = tonumber(recvPkt.brakeQ) / 255.0,
		clutch = tonumber(recvPkt.clutchQ) / 255.0,
		senderRttMs = st.senderRttMs,
		gen = gen,
	}

	if isTeleport or genChanged or streamReset then
		st.ring = {}
		st.head = 1
		st.tail = 1
		st.count = 0
		st.lastBufMs = 0
		deliverBinaryToVE(serverVehicleID, item, 1)
		return
	end

	local targetBufMs = clamp(st.jitterMs * 1.5, 0, 45)
	st.lastBufMs = targetBufMs
	if targetBufMs <= 1.5 then
		if st.count > 0 then
			st.ring = {}
			st.head = 1
			st.tail = 1
			st.count = 0
		end
		deliverBinaryToVE(serverVehicleID, item, 0)
		return
	end

	-- 4-slot adaptive jitter ring buffer (zero JSON, no packet drop on <15 ms spacing)
	if st.count >= 4 then
		local oldest = st.ring[st.head]
		st.ring[st.head] = nil
		st.head = (st.head % 4) + 1
		st.count = st.count - 1
		if oldest then
			deliverBinaryToVE(serverVehicleID, oldest, 0)
		end
	end
	st.ring[st.tail] = item
	st.tail = (st.tail % 4) + 1
	st.count = st.count + 1
end

local function handle(rawData)
	local first = string.sub(rawData, 1, 1)
	if first == 'b' then
		handleBinaryPos(rawData)
		return
	end

	local code, serverVehicleID, data = string.match(rawData, "^(%a)%:(%d+%-%d+)%:({.*})")
	local veh = MPVehicleGE.getVehicles()[serverVehicleID]
	if not veh or veh.isLocal then return end

	if code == 'p' then
		applyPos(data, serverVehicleID)
	else
		log('W', 'handle', "Received unknown packet '"..tostring(code).."'! ".. rawData)
	end
end

local function setPing(ping)
	local p = ping / 1000
	be:queueAllObjectLua("if positionVE then positionVE.setPing("..p..") end")
end

local function setPosition(gameVehicleID, x, y, z)
	local veh = getObjectByID(gameVehicleID)
	veh:setPositionNoPhysicsReset(Point3F(x, y, z))
end

local function setPositionRotationVelocity(gameVehicleID, positionData)
	local pos = positionData.pos
	local newRot = positionData.rot
	local vel = positionData.vel
	local rvel = positionData.rvel
	local veh = getObjectByID(gameVehicleID)
	if not veh then return end

	local localVel = veh:getVelocity()
	local vehVel = positionData.vehVel

	if not positionData.forceTp then
		if math.abs(localVel.x) + math.abs(localVel.y) + math.abs(localVel.z) > (math.abs(vehVel.x) + math.abs(vehVel.y) + math.abs(vehVel.z))*5 then
			return
		end
	end

	local refNodeID = veh:getRefNodeId()
	local vehRot = quatFromDir(-veh:getDirectionVector(), veh:getDirectionVectorUp())
	local rot = vehRot:inversed() * newRot
	veh:setClusterPosRelRot(refNodeID, pos.x, pos.y, pos.z, rot.x, rot.y, rot.z, rot.w)

	vel = vel - localVel:rotated(rot)
	veh:applyClusterVelocityScaleAdd(refNodeID, 1, vel.x, vel.y, vel.z)

	local noCounterVelocity = positionData.noCounter or 0
	local onlyAngularVelocity = 1
	veh:queueLuaCommand("if velocityVE then velocityVE.setAngularVelocity("..vel.x..", "..vel.y..", "..vel.z..", "..rvel.x..", "..rvel.y..", "..rvel.z..","..onlyAngularVelocity..","..noCounterVelocity..") end")
end

local function setActualSimSpeed(speed)
	actualSimSpeed = speed * (1 / simTimeAuthority.getReal())
end

local function getActualSimSpeed()
	return actualSimSpeed
end

local function onPreRender(dt)
	local tNow = nowMs()
	for serverVehicleID, st in pairs(jbuf) do
		local targetBufMs = st.lastBufMs
		while st.count > 0 do
			local item = st.ring[st.head]
			if item and (tNow - item.arrMs) >= targetBufMs then
				st.ring[st.head] = nil
				st.head = (st.head % 4) + 1
				st.count = st.count - 1
				deliverBinaryToVE(serverVehicleID, item, 0)
			else
				break
			end
		end
		if st.lastArrMs ~= nil and (tNow - st.lastArrMs) > 60000 then
			jbuf[serverVehicleID] = nil
		end
	end
end

local function syncBinaryModeToVE()
	local useBin = settings.getValue("useBinaryPos")
	if useBin == nil then useBin = true end
	be:queueAllObjectLua("if MPInputsVE and MPInputsVE.setBinaryMode then MPInputsVE.setBinaryMode(" .. (useBin and "true" or "false") .. ") end")
end

local function resetSessionState()
	jbuf = {}
	sendSeq = {}
	tpBurstLeft = {}
	localMeta = {}
	rttHistory = {}
	rttHistIdx = 1
	clockOffsetMs = 0
	clockRttMs = 0
	clockSynced = false
	clockSyncSamples = 0
	clockSyncTimer = 0
	M.posSmoother = jbuf
end

local function onVehicleDestroyed(gameVehicleID)
	if MPVehicleGE and MPVehicleGE.getServerVehicleID then
		local svid = MPVehicleGE.getServerVehicleID(gameVehicleID)
		if svid then
			jbuf[svid] = nil
			sendSeq[svid] = nil
			tpBurstLeft[svid] = nil
			localMeta[svid] = nil
		end
	end
end

local function onUpdate(dtReal, dtSim, dtRaw)
	if MPGameNetwork and MPGameNetwork.launcherConnected() then
		if not wasConnected then
			wasConnected = true
			syncBinaryModeToVE()
		end
		setActualSimSpeed(dtSim / dtRaw)
		local simSpeed = simTimeAuthority.getReal() * (simTimeAuthority.getPause() and 0 or 1)
		if targetGameSpeed ~= simSpeed then
			be:queueAllObjectLua("if positionVE then positionVE.setGameSpeed("..simSpeed..") end")
		end
		targetGameSpeed = simSpeed

		-- Clock sync ('t' packet): fast burst for first 5 samples, then 1 Hz
		clockSyncTimer = clockSyncTimer + dtReal
		local interval = clockSyncSamples < 5 and 0.25 or 1.0
		if clockSyncTimer >= interval then
			clockSyncTimer = 0
			sendTimeSyncRequest()
		end

		-- Update per-vehicle Hz counters
		for _, st in pairs(jbuf) do
			st.hzTimer = st.hzTimer + dtReal
			if st.hzTimer >= 1.0 then
				st.rxHz = st.hzCount / st.hzTimer
				st.hzCount = 0
				st.hzTimer = 0
			end
		end

		pingTimer = pingTimer + dtReal
		if pingTimer >= PING_UPDATE_INTERVAL then
			pingTimer = 0
			local players = getPlayers()
			for _, player in pairs(players) do
				player.hasUpdatedPing = false
			end
		end
	else
		if wasConnected then
			wasConnected = false
			resetSessionState()
		else
			clockSynced = false
			clockSyncSamples = 0
		end
	end
end

local function getTelemetry()
	local out = {}
	for svid, st in pairs(jbuf) do
		local total = st.rxCount + st.lostCount
		local lossPct = total > 0 and (st.lostCount * 100.0 / total) or 0
		table.insert(out, {
			svid = svid,
			rxHz = st.rxHz,
			jitterMs = st.jitterMs,
			lossPct = lossPct,
			bufMs = st.lastBufMs,
			rttMs = st.senderRttMs,
			kind = st.kind,
			gen = st.gen,
		})
	end
	table.sort(out, function(a, b) return a.svid < b.svid end)
	return out
end

local function onSettingsChanged()
	syncBinaryModeToVE()
end

M.applyPos                    = applyPos
M.tick                        = tick
M.handle                      = handle
M.handleTimeSync              = handleTimeSync
M.sendVehiclePosRot           = sendVehiclePosRot
M.setPosition                 = setPosition
M.setPositionRotationVelocity = setPositionRotationVelocity
M.setPing                     = setPing
M.setActualSimSpeed           = setActualSimSpeed
M.getActualSimSpeed           = getActualSimSpeed
M.setVehicleMeta              = setVehicleMeta
M.getServerTimeMs             = getServerTimeMs
M.getRTTMs                    = getRTTMs
M.isClockSynced               = isClockSynced
M.getClockStats               = getClockStats
M.getTelemetry                = getTelemetry
M.onPreRender                 = onPreRender
M.onUpdate                    = onUpdate
M.onSettingsChanged           = onSettingsChanged
M.onBeamMPServerLeave         = resetSessionState
M.onVehicleDestroyed          = onVehicleDestroyed
M.posSmoother                 = jbuf
M.onInit = function() setExtensionUnloadMode(M, "manual") end

return M
