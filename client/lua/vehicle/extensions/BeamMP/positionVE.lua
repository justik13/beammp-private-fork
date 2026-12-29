-- Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
-- Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
-- SPDX-License-Identifier: AGPL-3.0-or-later

local M = {}

local abs = math.abs
local min = math.min
local max = math.max
local sqrt = math.sqrt
local huge = math.huge

local function isFiniteNumber(x)
  return type(x) == "number" and x == x and x ~= huge and x ~= -huge
end

local function isFiniteVec3(x, y, z)
  return isFiniteNumber(x) and isFiniteNumber(y) and isFiniteNumber(z)
end

local function isFiniteQuat(x, y, z, w)
  return isFiniteNumber(x) and isFiniteNumber(y) and isFiniteNumber(z) and isFiniteNumber(w)
end

local vectorSmoothing = {}
vectorSmoothing.__index = vectorSmoothing

local function newVectorSmoothing(rate)
  local data = {rate = rate or 10, state = vec3(0,0,0)}
  setmetatable(data, vectorSmoothing)
  return data
end

function vectorSmoothing:get(sample, dt)
  local st = self.state
  local rate = min(self.rate * dt, 1)
  st.x = st.x + (sample.x - st.x)*rate
  st.y = st.y + (sample.y - st.y)*rate
  st.z = st.z + (sample.z - st.z)*rate
  return st
end

function vectorSmoothing:set(sample)
  self.state:set(sample)
end

function vectorSmoothing:reset()
  self.state = vec3(0,0,0)
end

-- ============= VARIABLES =============
-- Position
local posCorrectMul = 5.5      -- How much velocity to use for correcting position error (m/s per m)
local posForceMul = 5.5        -- How much acceleration is used to correct velocity
local minPosForce = 0.04
local maxPosForce = 100
local maxAcc = 80
local maxAccError = 2.0        -- Gentler conflict damping during tandem door rubs

-- Rotation
local rotCorrectMul = 7.5
local rotForceMul = 7.5
local minRotForce = 0.02
local maxRotForce = 50
local maxRacc = 40
local maxRaccError = 2.0

-- Teleport
local tpDelayAdd = 1
local tpDistAdd = 1
local tpDistMul1 = 0.1
local tpDistMul2 = 0.5
local tpRotAdd = 0.5
local tpRotMul1 = 0.2
local tpRotMul2 = 0.5
local tpVelSmoother = newTemporalSmoothingNonLinear(2,1000)
local tpRvelSmoother = newTemporalSmoothingNonLinear(2,1000)

-- Prediction (tightened for tandem drift; quadratic term damped by angular rate)
local maxPredictAhead = 0.18
local maxPredictBack = -0.10
local packetTimeout = 0.35

-- Smoothing
local localVelSmoother = newVectorSmoothing(50)
local localRvelSmoother = newVectorSmoothing(50)
local remoteVelSmoother = newVectorSmoothing(3)
local remoteRvelSmoother = newVectorSmoothing(3)
local remoteAccSmoother = newVectorSmoothing(1.2)
local remoteRaccSmoother = newVectorSmoothing(1.2)
local accErrorSmoother = newVectorSmoothing(50)
local raccErrorSmoother = newVectorSmoothing(50)
local timeOffsetSmoother = newTemporalSmoothingNonLinear(2)

-- Persistent data
local lastMailboxVersion = 0
local lastMailboxName = nil
local framesSinceReset = 0
local timeSinceReset = 0
local didResetTeleport = false
local timer = 0
local ownPing = 0
local lastDT = 0

local lastVehVel = nil
local lastVehRvel = nil
local lastAcc = nil
local lastRacc = nil
local tpTimer = 0
local forceTpPending = false

local remoteData = {
	pos = vec3(0,0,0),
	vel = vec3(0,0,0),
	rawVel = vec3(0,0,0),
	acc = vec3(0,0,0),
	rot = quat(0,0,0,0),
	rvel = vec3(0,0,0),
	rawRvel = vec3(0,0,0),
	racc = vec3(0,0,0),
	timer = -1,
	timeOffset = 0,
	recTime = 0,
	localSimspeed = 1,
	clockSynced = false,
	directPredict = 0,
}

local currentVel = vec3(0,0,0)
local currentRvel = vec3(0,0,0)
local smoothVel = vec3(0,0,0)
local smoothRvel = vec3(0,0,0)
local simSpeedReal = 1

local stringBuffer = require("string.buffer")
local posSendBuffer = stringBuffer.new()

-- Cached variables for calculations
local dir = vec3()
local dirUp = vec3()
local rot = quat()
local cog = vec3()
local rvel = vec3()
local pos = vec3()
local vel = vec3()

local vehRot = quat()
local vehRvel = vec3()
local vehRacc = vec3()
local vehPos = vec3()
local vehVel = vec3()
local vehAcc = vec3()
-- ============= VARIABLES =============

local function setPing(p)
	if p < 0.99 or p > 1.01 then
		ownPing = p
	end
end

local function limitVecLength(vec, length)
	local sqLength = vec:squaredLength()
	if sqLength > length*length then
		vec:setScaled(length/sqrt(sqLength))
	end
	return vec
end

local function onReset()
	localVelSmoother:reset()
	localRvelSmoother:reset()
	tpVelSmoother:reset()
	tpRvelSmoother:reset()
	remoteVelSmoother:reset()
	remoteRvelSmoother:reset()
	remoteAccSmoother:reset()
	remoteRaccSmoother:reset()
	accErrorSmoother:reset()
	raccErrorSmoother:reset()

	lastVehVel = nil
	lastVehRvel = nil
	lastAcc = nil
	lastRacc = nil

	smoothVel:set(0,0,0)
	smoothRvel:set(0,0,0)
	remoteData.acc:set(0,0,0)
	remoteData.racc:set(0,0,0)
	remoteData.timer = -1
	remoteData.localSimspeed = 1
	remoteData.clockSynced = false
	remoteData.directPredict = 0
	framesSinceReset = 0
	timeSinceReset = 0
	didResetTeleport = false
	tpTimer = 0
	forceTpPending = false
end

local function update(dtSim)
	currentVel.x, currentVel.y, currentVel.z = obj:getVelocityXYZ()
	currentRvel.y, currentRvel.x, currentRvel.z = obj:getRollPitchYawAngularVelocity()
	smoothVel = localVelSmoother:get(currentVel, dtSim)
	smoothRvel = localRvelSmoother:get(currentRvel, dtSim)
end

local function applyRemoteState(tim, ping, px, py, pz, vx, vy, vz, qx, qy, qz, qw, rvx, rvy, rvz, isClockSynced, localServerMs, isTp)
	if not simSpeedReal or simSpeedReal <= 0 then return end
	local simspeedfraction = 1 / simSpeedReal
	if not isFiniteNumber(tim) then return end
	if not isFiniteVec3(px, py, pz) or not isFiniteVec3(vx, vy, vz) or not isFiniteQuat(qx, qy, qz, qw) or not isFiniteVec3(rvx, rvy, rvz) then
		log('W', 'applyRemoteState', 'skipped invalid non-finite remote state values')
		return
	end
	if (qx*qx + qy*qy + qz*qz + qw*qw) < 1e-6 then
		log('W', 'applyRemoteState', 'skipped degenerate quaternion')
		return
	end
	if not isFiniteNumber(ping) then ping = 0 end
	local wantClockSynced = (isClockSynced and localServerMs ~= nil)
	local syncChanged = (remoteData.timer >= 0) and (remoteData.clockSynced ~= wantClockSynced)
	if not isTp and not syncChanged and remoteData.timer > tim and (remoteData.timer - tim) < 3 then return end

	local isDiscontinuity = isTp or syncChanged or remoteData.timer < 0 or (remoteData.timer - tim) > 3
	local remoteDT = max(tim - remoteData.timer, 0.001)
	if isDiscontinuity then
		remoteDT = 0.016
	end

	vel:set(vx, vy, vz)
	rvel:set(rvx, rvy, rvz)

	remoteData.pos:set(px, py, pz)
	remoteData.rot:set(qx, qy, qz, qw)
	remoteData.rot:normalize()
	if isDiscontinuity then
		remoteData.acc:set(0, 0, 0)
		remoteData.racc:set(0, 0, 0)
		remoteVelSmoother:set(vel)
		remoteRvelSmoother:set(rvel)
		remoteAccSmoother:reset()
		remoteRaccSmoother:reset()
		if isTp then
			forceTpPending = true
		end
	else
		remoteData.acc:set(vel)
		remoteData.acc:setSub(remoteData.rawVel)
		remoteData.acc:setScaled(1 / remoteDT)
		limitVecLength(remoteData.acc, maxAcc)
		remoteData.racc:set(rvel)
		remoteData.racc:setSub(remoteData.rawRvel)
		remoteData.racc:setScaled(1 / remoteDT)
		limitVecLength(remoteData.racc, maxRacc)
	end
	remoteData.rawVel:set(vel)
	remoteData.rawRvel:set(rvel)
	remoteData.vel:set(vel)
	remoteData.vel:setScaled(simspeedfraction)
	remoteData.rvel:set(rvel)
	remoteData.rvel:setScaled(simspeedfraction)
	remoteData.timer = tim
	remoteData.recTime = timer
	remoteData.localSimspeed = min(simspeedfraction, 25)
	if isClockSynced and localServerMs then
		remoteData.clockSynced = true
		remoteData.directPredict = (localServerMs / 1000.0) - tim
	else
		remoteData.clockSynced = false
		remoteData.timeOffset = timer - tim - ownPing / 2 - ping / 2 - lastDT
	end
end

local function updateRemoteData()
	if not v.mpServerID or v.mpServerID == "" then return end
	local mailBoxName = "vehPosPckt" .. v.mpServerID
	local currentMailBoxVersion = obj:getLastMailboxVersion(mailBoxName)
	if mailBoxName ~= lastMailboxName then
		lastMailboxName = mailBoxName
		lastMailboxVersion = currentMailBoxVersion
		return
	end
	if lastMailboxVersion ~= currentMailBoxVersion then
		local raw = obj:getLastMailbox(mailBoxName)
		if type(raw) == "string" and string.sub(raw, 1, 2) == "B|" then
			local sendMs, flags, simSpd, px, py, pz, vx, vy, vz, qx, qy, qz, qw, rvx, rvy, rvz, st, th, br, cl, rttMs, gen, tpFlag, localSrvMs = string.match(
				raw,
				"^B|([^|]+)|([^|]+)|([^|]+)|([^,]+),([^,]+),([^|]+)|([^,]+),([^,]+),([^|]+)|([^,]+),([^,]+),([^,]+),([^|]+)|([^,]+),([^,]+),([^|]+)|([^,]+),([^,]+),([^,]+),([^|]+)|([^|]+)|([^|]+)|([^|]+)|([^|]+)$"
			)
			if sendMs then
				local flagsNum = tonumber(flags) or 0
				local isClockSynced = (math.floor(flagsNum / 2) % 2) == 1
				local isHandbrake = (math.floor(flagsNum / 128) % 2) == 1
				local isTp = (tonumber(tpFlag) or 0) == 1
				local timSec = (tonumber(sendMs) or 0) / 1000.0
				local pingSec = (tonumber(rttMs) or 0) / 1000.0
				applyRemoteState(
					timSec, pingSec,
					tonumber(px) or 0, tonumber(py) or 0, tonumber(pz) or 0,
					tonumber(vx) or 0, tonumber(vy) or 0, tonumber(vz) or 0,
					tonumber(qx) or 0, tonumber(qy) or 0, tonumber(qz) or 0, tonumber(qw) or 1,
					tonumber(rvx) or 0, tonumber(rvy) or 0, tonumber(rvz) or 0,
					isClockSynced, tonumber(localSrvMs), isTp
				)
				if MPInputsVE and MPInputsVE.applyUdpInputs then
					MPInputsVE.applyUdpInputs(tonumber(st), tonumber(th), tonumber(br), isHandbrake and 1 or 0, tonumber(cl))
				end
				if MPElectricsVE and MPElectricsVE.applyUdpLights then
					MPElectricsVE.applyUdpLights(flagsNum)
				end
			end
		elseif type(raw) == "string" then
			local pr = jsonDecode(raw)
			if pr and pr.tim and pr.pos and pr.vel and pr.rot and pr.rvel then
				applyRemoteState(
					pr.tim, pr.ping or 0,
					pr.pos[1], pr.pos[2], pr.pos[3],
					pr.vel[1], pr.vel[2], pr.vel[3],
					pr.rot[1], pr.rot[2], pr.rot[3], pr.rot[4],
					pr.rvel[1], pr.rvel[2], pr.rvel[3],
					false, nil, false
				)
			end
		end
	end
	lastMailboxVersion = currentMailBoxVersion
end

local function updateGFX(dt)
	updateRemoteData()
	dt = dt * (remoteData.localSimspeed or 1)
	timer = timer + dt
	lastDT = dt
	framesSinceReset = framesSinceReset + 1
	timeSinceReset = timeSinceReset + dt

	if v.mpVehicleType == "L" or remoteData.timer < 0 or (timer - remoteData.recTime) > packetTimeout then return end

	dir:set(obj:getDirectionVectorXYZ())
	dir:setScaled(-1)
	dirUp:set(obj:getDirectionVectorUpXYZ())
	vehRot:setFromDir(dir, dirUp)
	vehRvel:set(smoothRvel)
	vehRvel:setRotate(vehRot)
	if lastVehRvel then
		vehRacc:set(vehRvel)
		vehRacc:setSub(lastVehRvel)
		lastVehRvel:set(vehRvel)
	else
		vehRacc:set(0,0,0)
		lastVehRvel = vehRvel:copy()
	end

	cog:set(velocityVE.cogRel)
	cog:setRotate(vehRot)
	vehPos:set(obj:getPositionXYZ())
	vehPos:setAdd(cog)
	vehVel:set(smoothVel)
	cog:setCross(cog, vehRvel)
	vehVel:setAdd(cog)
	if lastVehVel then
		vehAcc:set(vehVel)
		vehAcc:setSub(lastVehVel)
		lastVehVel:set(vehVel)
	else
		vehAcc:set(0,0,0)
		lastVehVel = vehVel:copy()
	end

	local predictTime
	if remoteData.clockSynced then
		local elapsed = timer - remoteData.recTime
		predictTime = min(max(remoteData.directPredict + elapsed, maxPredictBack), maxPredictAhead)
	else
		local timeOffset = timeOffsetSmoother:get(remoteData.timeOffset, dt)
		if abs(timeOffset - remoteData.timeOffset) > 1 then
			timeOffsetSmoother:set(remoteData.timeOffset)
			timeOffset = remoteData.timeOffset
		end
		local calcLocalTime = remoteData.timer + timeOffset
		predictTime = min(max(timer - calcLocalTime, maxPredictBack), maxPredictAhead)
	end

	local smootherDT = dt / guardZero(abs(predictTime))
	local remoteVel = remoteVelSmoother:get(remoteData.vel, smootherDT)
	local remoteRvel = remoteRvelSmoother:get(remoteData.rvel, smootherDT)
	local remoteAcc = remoteAccSmoother:get(remoteData.acc, smootherDT)
	local remoteRacc = remoteRaccSmoother:get(remoteData.racc, smootherDT)

	-- Drift-aware quadratic damping: reduces snap-whip overshoot during rapid drift transitions
	local rvelLen = remoteRvel:length()
	local quadScale = 1.0 / (1.0 + rvelLen * 1.5)
	local predictTimeAcc = 0.5 * predictTime * predictTime * quadScale

	pos:set(push3(remoteData.pos) + push3(remoteVel)*predictTime + push3(remoteAcc)*predictTimeAcc)
	vel:set(push3(remoteVel) + push3(remoteAcc)*predictTime*quadScale)
	local rotAdd = push3(remoteRvel)*predictTime + push3(remoteRacc)*predictTimeAcc
	rot:set(remoteData.rot * quatFromEuler(rotAdd:xyz()))
	rvel:set(push3(remoteRvel) + push3(remoteRacc)*predictTime*quadScale)

	local posError = pos - vehPos
	local rotErrorQuat = vehRot:inversed() * rot
	local rotError = rotErrorQuat:toEulerYXZ()
	local x = rotError.x
	rotError.x = rotError.y
	rotError.y = rotError.z
	rotError.z = x

	local maxVel = tpVelSmoother:get(max(vel:length(), vehVel:length()), dt)
	local tpDist1 = tpDistAdd + maxVel * tpDistMul1
	local tpDist2 = tpDistAdd + maxVel * tpDistMul2
	local maxRvel = tpRvelSmoother:get(max(rvel:length(), vehRvel:length()), dt)
	local tpRot1 = tpRotAdd + maxRvel * tpRotMul1
	local tpRot2 = tpRotAdd + maxRvel * tpRotMul2

	local posErrorLenSq = posError:squaredLength()
	local rotErrorLenSq = rotError:squaredLength()

	if posErrorLenSq > tpDist1*tpDist1 or rotErrorLenSq > tpRot1*tpRot1 then
		tpTimer = tpTimer + dt
	else
		tpTimer = 0
	end

	-- Time-based reset settle (0.12s) behaves consistently across 20 FPS and 144 FPS.
	local forceResetTp = (not didResetTeleport and timeSinceReset >= 0.12)
	if timeSinceReset >= 0.12 and framesSinceReset >= 2 then
		if forceTpPending or forceResetTp or tpTimer > (tpDelayAdd + abs(predictTime)) or posErrorLenSq > tpDist2*tpDist2 or rotErrorLenSq > tpRot2*tpRot2 then
			local wasForced = forceTpPending
			forceTpPending = false
			local tpPredict = predictTime + dt
			local tpAcc = 0.5 * tpPredict * tpPredict * quadScale
			pos:set(push3(remoteData.pos) + push3(remoteVel)*tpPredict + push3(remoteAcc)*tpAcc)
			vel:set(push3(remoteVel) + push3(remoteAcc)*tpPredict*quadScale)
			local rotAddTp = push3(remoteRvel)*tpPredict + push3(remoteRacc)*tpAcc
			rot:set(remoteData.rot * quatFromEuler(rotAddTp:xyz()))
			rvel:set(push3(remoteRvel) + push3(remoteRacc)*tpPredict*quadScale)
			local tpPos = pos - velocityVE.cogRel:rotated(rot)

			local noCounterVelocity = (forceResetTp or not didResetTeleport or wasForced) and 1 or 0
			local forceTp = wasForced or forceResetTp
			didResetTeleport = true
			local posData = {pos = tpPos, vel = vel, vehVel = vehVel, rot = rot, rvel = rvel, noCounter = noCounterVelocity, forceTp = forceTp}
			obj:queueGameEngineLua("positionGE.setPositionRotationVelocity("..obj:getID()..","..serialize(posData)..")")

			remoteVelSmoother:set(remoteData.vel)
			remoteRvelSmoother:set(remoteData.rvel)
			remoteData.acc:set(0,0,0)
			remoteData.racc:set(0,0,0)
			remoteAccSmoother:reset()
			remoteRaccSmoother:reset()
			lastAcc = nil
			lastRacc = nil
			accErrorSmoother:reset()
			raccErrorSmoother:reset()
			return
		end
	end

	local velError = vel
	velError:setSub(vehVel)
	local accError = accErrorSmoother:get((lastAcc or vehAcc) - vehAcc, dt)

	local rvelError = rvel
	rvelError:setSub(vehRvel)
	local raccError = raccErrorSmoother:get((lastRacc or vehRacc) - vehRacc, dt)

	local targetAcc = ((push3(velError) + push3(posError)*posCorrectMul)*min(posForceMul*dt,1)):copy()
	limitVecLength(targetAcc, maxPosForce*dt)
	local targetRacc = ((push3(rvelError) + push3(rotError)*rotCorrectMul)*min(rotForceMul*dt,1)):copy()
	limitVecLength(targetRacc, maxRotForce*dt)

	local targetAccMul = 1 - min(max(push3(targetAcc):dot(accError)/(targetAcc:squaredLength()+maxAccError*maxAccError*dt),0),1)
	targetAcc:setScaled(targetAccMul)

	local targetRaccMul = 1 - min(max(push3(targetRacc):dot(raccError)/(targetRacc:squaredLength()+maxRaccError*maxRaccError*dt),0),1)
	targetRacc:setScaled(targetRaccMul)

	if timeSinceReset >= 0.12 and framesSinceReset >= 2 then
		if targetRacc:squaredLength() > minRotForce*minRotForce or vehVel:squaredLength() > 1 then
			velocityVE.addAngularVelocity(targetAcc.x, targetAcc.y, targetAcc.z, targetRacc.x, targetRacc.y, targetRacc.z)
		elseif targetAcc:squaredLength() > minPosForce*minPosForce then
			velocityVE.addVelocity(targetAcc.x, targetAcc.y, targetAcc.z)
		end
	end

	lastAcc = targetAcc
	lastRacc = targetRacc
end

local function getVehicleRotation()
	dir:set(obj:getDirectionVectorXYZ())
	dir:setScaled(-1)
	dirUp:set(obj:getDirectionVectorUpXYZ())
	rot:setFromDir(dir, dirUp)
	rvel:set(smoothRvel)
	rvel:setRotate(rot)

	cog:set(velocityVE.cogRel)
	cog:setRotate(rot)
	pos:set(obj:getPositionXYZ())
	pos:setAdd(cog)
	vel:set(smoothVel)
	cog:setCross(cog, rvel)
	vel:setAdd(cog)
	if not isFiniteVec3(pos.x, pos.y, pos.z) or not isFiniteVec3(vel.x, vel.y, vel.z) or not isFiniteQuat(rot.x, rot.y, rot.z, rot.w) or not isFiniteVec3(rvel.x, rvel.y, rvel.z) then
		log('E', 'getVehicleRotation', 'skipped invalid non-finite state values')
		return
	end

	if not isFiniteNumber(simSpeedReal) then
		log('E', 'getVehicleRotation', 'skipped invalid non-finite simSpeedReal')
		return
	end

	vel:setScaled(simSpeedReal)
	rvel:setScaled(simSpeedReal)

	local ev = electrics and electrics.values or {}
	local steer = 0
	if ev.steering ~= nil then
		local lock = (v.data and v.data.input and v.data.input.steeringWheelLock) or 0
		if lock ~= 0 then
			steer = -ev.steering / lock
		else
			steer = ev.steering_input or 0
		end
	else
		steer = ev.steering_input or 0
	end
	local thr = ev.throttle or ev.throttle_input or 0
	local brk = ev.brake or ev.brake_input or 0
	local clt = ev.clutch or ev.clutch_input or 0
	if not isFiniteNumber(steer) then steer = 0 end
	if not isFiniteNumber(thr) then thr = 0 end
	if not isFiniteNumber(brk) then brk = 0 end
	if not isFiniteNumber(clt) then clt = 0 end
	local flags = 0
	if (ev.brakelights or 0) > 0.5 or brk > 0.05 then flags = flags + 4 end
	if (ev.signal_left_input or 0) > 0.5 then flags = flags + 8 end
	if (ev.signal_right_input or 0) > 0.5 then flags = flags + 16 end
	if (ev.lights_state or ev.lights or 0) == 1 then flags = flags + 32 end
	if (ev.lights_state or ev.lights or 0) >= 2 then flags = flags + 64 end
	if (ev.parkingbrake or ev.parkingbrake_input or 0) > 0.5 then flags = flags + 128 end

	posSendBuffer:reset()
	posSendBuffer:put(string.format(
		"positionGE.sendVehiclePosRot('F|%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.5f,%.5f,%.5f,%.5f,%.4f,%.4f,%.4f,%.4f,%.3f,%.3f,%.3f,%d,%.2f',%d)",
		pos.x, pos.y, pos.z, vel.x, vel.y, vel.z, rot.x, rot.y, rot.z, rot.w, rvel.x, rvel.y, rvel.z,
		steer, thr, brk, clt, flags, simSpeedReal, obj:getID()
	))
	obj:queueGameEngineLua(posSendBuffer)
end

local function onInit()
	enablePhysicsStepHook()
end

local function setGameSpeed(speed)
	simSpeedReal = speed
end

M.onReset            = onReset
M.onInit             = onInit
M.onExtensionLoaded  = onInit
M.onPhysicsStep      = update
M.updateGFX          = updateGFX
M.getVehicleRotation = getVehicleRotation
M.setPing            = setPing
M.setGameSpeed       = setGameSpeed

return M
