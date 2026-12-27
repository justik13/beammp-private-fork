// BeamMP, the BeamNG.drive multiplayer mod.
// Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
//
// BeamMP Ltd. can be contacted by electronic mail via contact@beammp.com.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published
// by the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "BinaryPosPacket.h"
#include "BoostAliases.h"
#include "Common.h"
#include "Compat.h"
#include "VehicleData.h"

class TServer;

#ifdef BEAMMP_WINDOWS
// for socklen_t
#include <WS2tcpip.h>
#endif // WINDOWS

struct TConnection final {
    ip::tcp::socket Socket;
    ip::tcp::endpoint SockAddr;
};

class TClient final {
public:
    using TSetOfVehicleData = std::vector<TVehicleData>;

    struct TVehicleDataLockPair {
        TSetOfVehicleData* VehicleData;
        std::unique_lock<std::mutex> Lock;
    };

    TClient(TServer& Server, ip::tcp::socket&& Socket);
    TClient(const TClient&) = delete;
    ~TClient();
    TClient& operator=(const TClient&) = delete;

    void AddNewCar(int Ident, const nlohmann::json& Data);
    void SetCarData(int Ident, const nlohmann::json& Data);
    bool SetCarMeta(int Ident, const TVehicleMeta& Meta);
    std::optional<TVehicleMeta> GetCarMeta(int Ident);
    void SetCarPosition(int Ident, const std::string& Data);
    void SetCarPositionBinary(int Ident, const BinaryPosPacket& Data);
    bool AcceptPositionSeq(int Ident, uint32_t Seq, bool ForceAccept = false);
    TVehicleDataLockPair GetAllCars();
    void SetName(const std::string& Name) { mName = Name; }
    void SetRoles(const std::string& Role) { mRole = Role; }
    void SetIdentifier(const std::string& key, const std::string& value) { mIdentifiers[key] = value; }
    nlohmann::json GetCarData(int Ident);
    std::string GetCarPositionRaw(int Ident);
    void SetUDPAddr(const ip::udp::endpoint& Addr);
    void SetTCPSock(ip::tcp::socket&& CSock) { mSocket = std::move(CSock); }
    // Returns true only for the thread that actually performs socket shutdown.
    [[nodiscard]] bool Disconnect(std::string_view Reason);
    bool IsDisconnected() const {
        return mDisconnectState.load(std::memory_order_acquire) != EDisconnectState::Connected;
    }
    // locks
    void DeleteCar(int Ident);
    [[nodiscard]] const std::unordered_map<std::string, std::string>& GetIdentifiers() const { return mIdentifiers; }
    [[nodiscard]] ip::udp::endpoint GetUDPAddr() const;
    [[nodiscard]] ip::tcp::socket& GetTCPSock() { return mSocket; }
    [[nodiscard]] const ip::tcp::socket& GetTCPSock() const { return mSocket; }
    [[nodiscard]] std::mutex& TCPSendMutex() const { return mTCPSendMutex; }
    [[nodiscard]] std::string GetRoles() const { return mRole; }
    [[nodiscard]] std::string GetName() const { return mName; }
    void SetUnicycleID(int ID) { mUnicycleID.store(ID, std::memory_order_release); }
    void SetID(int ID) { mID.store(ID, std::memory_order_release); }
    void SetSelfPing(uint16_t ping) { mSelfPing.store(ping, std::memory_order_relaxed); }
    [[nodiscard]] int GetOpenCarID() const;
    [[nodiscard]] int GetCarCount() const;
    [[nodiscard]] bool HasCar(int Ident) const;
    void ClearCars();
    [[nodiscard]] int GetID() const { return mID.load(std::memory_order_acquire); }
    [[nodiscard]] uint16_t GetSelfPing() const { return mSelfPing.load(std::memory_order_relaxed); }
    [[nodiscard]] int GetUnicycleID() const { return mUnicycleID.load(std::memory_order_acquire); }
    static constexpr size_t MAX_MISSED_PACKET_QUEUE = 512;
    static constexpr size_t MAX_TRACKED_VEHICLE_POSITIONS = 64;

    [[nodiscard]] bool IsAuthenticated() const { return mIsAuthenticated.load(std::memory_order_acquire); }
    void SetAuthenticated(bool Authenticated) { mIsAuthenticated.store(Authenticated, std::memory_order_release); }
    [[nodiscard]] bool IsUDPConnected() const { return mIsUDPConnected.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsSynced() const { return mIsSynced.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsSyncing() const { return mIsSyncing.load(std::memory_order_acquire); }
    [[nodiscard]] bool IsGuest() const { return mIsGuest; }
    void SetIsGuest(bool NewIsGuest) { mIsGuest = NewIsGuest; }
    void SetIsSynced(bool NewIsSynced);
    void SetIsSyncing(bool NewIsSyncing);
    void EnqueuePacket(const std::vector<uint8_t>& Packet);
    void NotifyMissedPacketQueue();
    [[nodiscard]] std::queue<std::vector<uint8_t>>& MissedPacketQueue() { return mPacketsSync; }
    [[nodiscard]] const std::queue<std::vector<uint8_t>>& MissedPacketQueue() const { return mPacketsSync; }
    [[nodiscard]] size_t MissedPacketQueueSize() const;
    [[nodiscard]] std::mutex& MissedPacketQueueMutex() const { return mMissedPacketsMutex; }
    [[nodiscard]] std::condition_variable& MissedPacketQueueCV() const { return mMissedPacketsCv; }
    void SetIsUDPConnected(bool NewIsConnected) { mIsUDPConnected.store(NewIsConnected, std::memory_order_release); }
    [[nodiscard]] TServer& Server() const;
    void UpdatePingTime();
    int SecondsSinceLastPing();
    void SetMagic(std::vector<uint8_t> magic);
    [[nodiscard]] std::vector<uint8_t> GetMagic() const;

private:
    enum class EDisconnectState {
        Connected,
        Disconnecting,
        Disconnected
    };

    void InsertVehicle(int ID, const std::string& Data);

    TServer& mServer;
    std::atomic<bool> mIsAuthenticated { false };
    std::atomic<bool> mIsUDPConnected { false };
    std::atomic<bool> mIsSynced { false };
    std::atomic<bool> mIsSyncing { false };
    mutable std::mutex mMissedPacketsMutex;
    mutable std::condition_variable mMissedPacketsCv;
    std::queue<std::vector<uint8_t>> mPacketsSync;
    std::atomic<size_t> mDroppedQueuedPackets { 0 };
    std::unordered_map<std::string, std::string> mIdentifiers;
    bool mIsGuest = false;
    mutable std::mutex mVehicleDataMutex;
    mutable std::mutex mVehiclePositionMutex;
    TSetOfVehicleData mVehicleData;
    SparseArray<std::string> mVehiclePosition;
    SparseArray<BinaryPosPacket> mVehicleBinaryPosition;
    std::unordered_map<int, uint32_t> mVehicleLastSeq;
    std::string mName = "Unknown Client";
    // Once disconnect starts, this client is terminal and its socket must be treated as dead.
    std::atomic<EDisconnectState> mDisconnectState { EDisconnectState::Connected };
    mutable std::mutex mTCPSendMutex;
    mutable std::mutex mUDPMetaMutex;
    ip::tcp::socket mSocket;
    ip::udp::endpoint mUDPAddress {};
    std::atomic<int> mUnicycleID { -1 };
    std::string mRole;
    std::string mDID;
    std::atomic<int> mID { -1 };
    std::atomic<uint16_t> mSelfPing { 0 };
    std::atomic<int64_t> mLastPingTime { 0 };
    std::vector<uint8_t> mMagic;
};

std::optional<std::weak_ptr<TClient>> GetClient(class TServer& Server, int ID);
