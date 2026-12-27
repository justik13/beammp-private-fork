local M = {}

local stringBuffer = require("string.buffer")
local sendStringBuff = stringBuffer.new()

local ffi = require("ffi")
local lenBuf = ffi.new("uint32_t[1]")
local MAX_PACKET_LEN = 100 * 1024 * 1024
local MAX_ZERO_SKIPS = 1024

--- Receives a packet from the launcher, prefixed with a 4-byte binary header. Handles errors and partial receives.
-- Expects `recvState` to be a table of the format:
-- {
--	state = 'ready',
--	data = "",
--	missing = 0,
-- }
-- where state is:
--	'ready': ready to receive a new packet, data is contained within `data` if any
--	'partial_header': `data` contains 1-3 header bytes, we're missing `missing` header bytes
--	'partial': `data` contains partial body data, we're missing `missing` bytes
--	'error': erroneous state
M.receive = function(launcherSocket, recvState)
	local zeroSkips = 0
	while true do
		if recvState.state == 'ready' then
			local header, headerRecvStatus, partialHeader = launcherSocket:receive(4)
			if header == "" or (headerRecvStatus == 'timeout' and (partialHeader == nil or partialHeader == "")) then
				recvState.data = ""
				recvState.missing = 0
				return recvState
			end
			if not header then
				if headerRecvStatus == 'timeout' and partialHeader and #partialHeader > 0 then
					recvState.state = 'partial_header'
					recvState.data = partialHeader
					recvState.missing = 4 - #partialHeader
					return recvState
				end
				log('E', 'receive', 'Error: Failed to receive data: ' .. tostring(headerRecvStatus) .. ', partial: "' .. (partialHeader or "") .. '"')
				recvState.state = 'error'
				recvState.data = ""
				recvState.missing = 0
				recvState.error = headerRecvStatus
				return recvState
			end

			ffi.copy(lenBuf, header, 4)
			local len = tonumber(lenBuf[0])
			if not len or len > MAX_PACKET_LEN then
				log('E', 'receive', 'Error: Invalid packet length: ' .. tostring(len))
				recvState.state = 'error'
				recvState.data = ""
				recvState.missing = 0
				recvState.error = 'invalid_length'
				return recvState
			end
			if len == 0 then
				recvState.state = 'ready'
				recvState.data = ""
				recvState.missing = 0
				zeroSkips = zeroSkips + 1
				if zeroSkips >= MAX_ZERO_SKIPS then
					return recvState
				end
			else
				local fullBody, recvStatus, partialBody = launcherSocket:receive(len)
				if not fullBody then
					if recvStatus == 'timeout' then
						local partialLen = partialBody and #partialBody or 0
						recvState.data = partialBody or ""
						recvState.state = 'partial'
						recvState.missing = len - partialLen
						log('W', 'receive', 'Partial receive, missing ' .. tostring(recvState.missing) .. ' bytes')
						return recvState
					end

					log('E', 'receive', 'Error: Failed to receive: ' .. tostring(recvStatus))
					recvState.state = 'error'
					recvState.data = ""
					recvState.missing = 0
					recvState.error = recvStatus
					return recvState
				end
				recvState.state = 'ready'
				recvState.data = fullBody
				recvState.missing = 0
				recvState.error = nil
				return recvState
			end
		elseif recvState.state == 'partial_header' then
			local rest, headerRecvStatus, partialHeader = launcherSocket:receive(recvState.missing)
			if not rest then
				if headerRecvStatus == 'timeout' then
					local partialLen = partialHeader and #partialHeader or 0
					if partialLen > 0 then
						recvState.data = recvState.data .. partialHeader
						recvState.missing = recvState.missing - partialLen
					end
					return recvState
				end

				log('E', 'receive', 'Error: Failed to receive partial header: ' .. tostring(headerRecvStatus))
				recvState.state = 'error'
				recvState.data = ""
				recvState.missing = 0
				recvState.error = headerRecvStatus
				return recvState
			end

			local header = recvState.data .. rest
			ffi.copy(lenBuf, header, 4)
			local len = tonumber(lenBuf[0])
			if not len or len > MAX_PACKET_LEN then
				log('E', 'receive', 'Error: Invalid packet length: ' .. tostring(len))
				recvState.state = 'error'
				recvState.data = ""
				recvState.missing = 0
				recvState.error = 'invalid_length'
				return recvState
			end
			if len == 0 then
				recvState.state = 'ready'
				recvState.data = ""
				recvState.missing = 0
				zeroSkips = zeroSkips + 1
				if zeroSkips >= MAX_ZERO_SKIPS then
					return recvState
				end
			else
				local fullBody, recvStatus, partialBody = launcherSocket:receive(len)
				if not fullBody then
					if recvStatus == 'timeout' then
						local partialLen = partialBody and #partialBody or 0
						recvState.data = partialBody or ""
						recvState.state = 'partial'
						recvState.missing = len - partialLen
						log('W', 'receive', 'Partial receive, missing ' .. tostring(recvState.missing) .. ' bytes')
						return recvState
					end

					log('E', 'receive', 'Error: Failed to receive: ' .. tostring(recvStatus))
					recvState.state = 'error'
					recvState.data = ""
					recvState.missing = 0
					recvState.error = recvStatus
					return recvState
				end
				recvState.state = 'ready'
				recvState.data = fullBody
				recvState.missing = 0
				recvState.error = nil
				return recvState
			end
		elseif recvState.state == 'partial' then
			-- in case of a partial receive previously, the state holds the previously received data.
			-- it also contains the expected number of bytes to read
			local fullBody, recvStatus, partialBody = launcherSocket:receive(recvState.missing)
			-- AGAIN partial, or just an error
			if not fullBody then
				if recvStatus == 'timeout' then
					local partialLen = partialBody and #partialBody or 0
					recvState.data = recvState.data .. (partialBody or "")
					recvState.state = 'partial'
					recvState.missing = recvState.missing - partialLen
					log('W', 'receive', 'Partial receive AGAIN, missing ' .. tostring(recvState.missing) .. ' bytes')
					return recvState
				end

				log('E', 'receive', 'Error: Failed to receive: ' .. tostring(recvStatus))
				recvState.state = 'error'
				recvState.data = ""
				recvState.missing = 0
				recvState.error = recvStatus
				return recvState
			end
			-- finally received everything
			recvState.data = recvState.data .. (fullBody or "")
			recvState.missing = 0
			recvState.state = 'ready'
			recvState.error = nil
			return recvState
		else
			return recvState
		end
	end
end

local function generatePacketBuffer(packetType,serverVehicleID,data)
	sendStringBuff:reset()
	sendStringBuff:put(packetType)
	if serverVehicleID then
		sendStringBuff:put(":",serverVehicleID)
	end
	if data then
		sendStringBuff:put(":",data) -- delete packets doesn't include data
	end
	return sendStringBuff
end

M.generatePacketBuffer = generatePacketBuffer

return M
