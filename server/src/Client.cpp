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

#include "Client.h"

#include "CustomAssert.h"
#include "TServer.h"
#include <cmath>
#include <memory>
#include <optional>

static int64_t NowSteadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static bool IsFiniteBinaryPos(const BinaryPosPacket& pkt) {
    if (!std::isfinite(pkt.sendMs)) {
        return false;
    }
    for (float v : pkt.pos) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    for (float v : pkt.vel) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    for (float v : pkt.rot) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    for (float v : pkt.rvel) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return true;
}

void TClient::DeleteCar(int Ident) {
    // TODO: Send delete packets
    {
        std::unique_lock lock(mVehicleDataMutex);
        auto iter = std::find_if(mVehicleData.begin(), mVehicleData.end(), [&](auto& elem) {
            return Ident == elem.ID();
        });
        if (iter != mVehicleData.end()) {
            mVehicleData.erase(iter);
        } else {
            beammp_debug("tried to erase a vehicle that doesn't exist (not an error)");
        }
    }
    std::unique_lock posLock(mVehiclePositionMutex);
    mVehicleLastSeq.erase(Ident);
    mVehiclePosition.erase(size_t(Ident));
    mVehicleBinaryPosition.erase(size_t(Ident));
}

void TClient::ClearCars() {
    {
        std::unique_lock lock(mVehicleDataMutex);
        mVehicleData.clear();
    }
    std::unique_lock posLock(mVehiclePositionMutex);
    mVehicleLastSeq.clear();
    mVehiclePosition.clear();
    mVehicleBinaryPosition.clear();
}

int TClient::GetOpenCarID() const {
    int OpenID = 0;
    bool found;
    std::unique_lock lock(mVehicleDataMutex);
    do {
        found = true;
        for (auto& v : mVehicleData) {
            if (v.ID() == OpenID) {
                OpenID++;
                found = false;
            }
        }
    } while (!found);
    return OpenID;
}

void TClient::AddNewCar(int Ident, const nlohmann::json& Data) {
    std::unique_lock lock(mVehicleDataMutex);
    mVehicleData.emplace_back(Ident, Data);
}

TClient::TVehicleDataLockPair TClient::GetAllCars() {
    return { &mVehicleData, std::unique_lock(mVehicleDataMutex) };
}

std::string TClient::GetCarPositionRaw(int Ident) {
    BinaryPosPacket pkt {};
    bool hasBinary = false;
    {
        std::unique_lock lock(mVehiclePositionMutex);
        auto binIt = mVehicleBinaryPosition.find(size_t(Ident));
        if (binIt != mVehicleBinaryPosition.end()) {
            pkt = binIt->second;
            hasBinary = true;
        } else {
            auto it = mVehiclePosition.find(size_t(Ident));
            if (it != mVehiclePosition.end()) {
                return it->second;
            }
        }
    }
    if (hasBinary) {
        if (!IsFiniteBinaryPos(pkt)) {
            beammp_debugf("Failed to format vehicle position for {}: non-finite binary values", Ident);
            return "";
        }
        const double timSec = pkt.sendMs / 1000.0;
        const double pingSec = static_cast<double>(pkt.senderRttMs) / 1000.0;
        return fmt::format(
            "{{\"pos\":[{:.4f},{:.4f},{:.4f}],\"vel\":[{:.4f},{:.4f},{:.4f}],\"rot\":[{:.5f},{:.5f},{:.5f},{:.5f}],\"rvel\":[{:.4f},{:.4f},{:.4f}],\"tim\":{:.4f},\"ping\":{:.4f}}}",
            pkt.pos[0], pkt.pos[1], pkt.pos[2],
            pkt.vel[0], pkt.vel[1], pkt.vel[2],
            pkt.rot[0], pkt.rot[1], pkt.rot[2], pkt.rot[3],
            pkt.rvel[0], pkt.rvel[1], pkt.rvel[2],
            timSec, pingSec);
    }
    beammp_debugf("Failed to get vehicle position for {}: not found", Ident);
    return "";
}

bool TClient::Disconnect(std::string_view Reason) {
    // Do not remove this guard: concurrent close() on the same socket can crash in Asio internals.
    EDisconnectState Expected = EDisconnectState::Connected;
    if (!mDisconnectState.compare_exchange_strong(Expected, EDisconnectState::Disconnecting, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return false;
    }

    beammp_debugf("Disconnecting client {} for reason: {}", GetID(), Reason);
    boost::system::error_code ec;
    if (mSocket.is_open()) {
        // Never lock mTCPSendMutex here (avoids lock-order cycles with ClientKick).
        // Never close() here while another thread may still be inside send/sendfile;
        // ~TClient() performs final socket close once all references are gone.
        mSocket.cancel(ec);
        if (ec) {
            beammp_debugf("Failed to cancel client socket operations: {}", ec.message());
        }
        mSocket.shutdown(socket_base::shutdown_both, ec);
        if (ec) {
            beammp_debugf("Failed to shutdown client socket: {}", ec.message());
        }
    } else {
        beammp_debug("Socket is already closed.");
    }
    // Terminal state: this client must not perform TCP IO after this point.
    mDisconnectState.store(EDisconnectState::Disconnected, std::memory_order_release);
    NotifyMissedPacketQueue();
    return true;
}

void TClient::SetCarPosition(int Ident, const std::string& Data) {
    if (Ident < 0) {
        return;
    }
    const bool hasCar = HasCar(Ident);
    std::unique_lock lock(mVehiclePositionMutex);
    const size_t key = static_cast<size_t>(Ident);
    if (!hasCar && mVehiclePosition.find(key) == mVehiclePosition.end()
        && mVehicleBinaryPosition.find(key) == mVehicleBinaryPosition.end()
        && (mVehiclePosition.size() + mVehicleBinaryPosition.size()) >= MAX_TRACKED_VEHICLE_POSITIONS) {
        return;
    }
    mVehiclePosition[key] = Data;
    mVehicleBinaryPosition.erase(key);
}

void TClient::SetCarPositionBinary(int Ident, const BinaryPosPacket& Data) {
    if (Ident < 0 || !IsFiniteBinaryPos(Data)) {
        return;
    }
    const bool hasCar = HasCar(Ident);
    std::unique_lock lock(mVehiclePositionMutex);
    const size_t key = static_cast<size_t>(Ident);
    if (!hasCar && mVehiclePosition.find(key) == mVehiclePosition.end()
        && mVehicleBinaryPosition.find(key) == mVehicleBinaryPosition.end()
        && (mVehiclePosition.size() + mVehicleBinaryPosition.size()) >= MAX_TRACKED_VEHICLE_POSITIONS) {
        return;
    }
    mVehicleBinaryPosition[key] = Data;
    mVehiclePosition.erase(key);
}

bool TClient::AcceptPositionSeq(int Ident, uint32_t Seq, bool ForceAccept) {
    if (Ident < 0) {
        return false;
    }
    const bool hasCar = HasCar(Ident);
    std::unique_lock lock(mVehiclePositionMutex);
    auto it = mVehicleLastSeq.find(Ident);
    if (it == mVehicleLastSeq.end()) {
        if (!hasCar && mVehicleLastSeq.size() >= MAX_TRACKED_VEHICLE_POSITIONS) {
            return false;
        }
        mVehicleLastSeq[Ident] = Seq;
        return true;
    }
    if (ForceAccept || Seq == 0) {
        it->second = Seq;
        return true;
    }
    const int32_t diff = static_cast<int32_t>(Seq - it->second);
    if (diff > 0) {
        it->second = Seq;
        return true;
    }
    return false;
}

bool TClient::HasCar(int Ident) const {
    std::unique_lock lock(mVehicleDataMutex);
    for (const auto& v : mVehicleData) {
        if (v.ID() == Ident) {
            return true;
        }
    }
    return false;
}

bool TClient::SetCarMeta(int Ident, const TVehicleMeta& Meta) {
    std::unique_lock lock(mVehicleDataMutex);
    for (auto& v : mVehicleData) {
        if (v.ID() == Ident) {
            v.SetMeta(Meta);
            return true;
        }
    }
    return false;
}

std::optional<TVehicleMeta> TClient::GetCarMeta(int Ident) {
    std::unique_lock lock(mVehicleDataMutex);
    for (const auto& v : mVehicleData) {
        if (v.ID() == Ident) {
            return v.Meta();
        }
    }
    return std::nullopt;
}

nlohmann::json TClient::GetCarData(int Ident) {
    { // lock
        std::unique_lock lock(mVehicleDataMutex);
        for (auto& v : mVehicleData) {
            if (v.ID() == Ident) {
                return v.Data();
            }
        }
    } // unlock
    DeleteCar(Ident);
    return nlohmann::detail::value_t::null;
}

void TClient::SetCarData(int Ident, const nlohmann::json& Data) {
    { // lock
        std::unique_lock lock(mVehicleDataMutex);
        for (auto& v : mVehicleData) {
            if (v.ID() == Ident) {
                v.SetData(Data);
                return;
            }
        }
    } // unlock
    DeleteCar(Ident);
}

int TClient::GetCarCount() const {
    // mVechileData holds both unicycle and cars which both count towards the maximum car count
    // spawning a unicycle meant reaching the max, hence being unable to spawn car. this dirty fixes the problem for now.
    const int unicycleId = mUnicycleID.load(std::memory_order_acquire);
    std::unique_lock lock(mVehicleDataMutex);
    for (auto& v : mVehicleData) {
        if (v.ID() == unicycleId) {
            return int(mVehicleData.size() - 1);
        }
    }
    return int(mVehicleData.size());
}

TServer& TClient::Server() const {
    return mServer;
}

void TClient::SetIsSynced(bool NewIsSynced) {
    mIsSynced.store(NewIsSynced, std::memory_order_release);
    if (NewIsSynced) {
        NotifyMissedPacketQueue();
    }
}

void TClient::SetIsSyncing(bool NewIsSyncing) {
    mIsSyncing.store(NewIsSyncing, std::memory_order_release);
    if (!NewIsSyncing) {
        NotifyMissedPacketQueue();
    }
}

void TClient::NotifyMissedPacketQueue() {
    {
        // Synchronize with CV waiter predicate check to prevent lost wakeups.
        std::lock_guard<std::mutex> Lock(mMissedPacketsMutex);
    }
    mMissedPacketsCv.notify_all();
}

size_t TClient::MissedPacketQueueSize() const {
    std::lock_guard<std::mutex> Lock(mMissedPacketsMutex);
    return mPacketsSync.size();
}

void TClient::EnqueuePacket(const std::vector<uint8_t>& Packet) {
    {
        std::unique_lock Lock(mMissedPacketsMutex);
        if (mPacketsSync.size() >= MAX_MISSED_PACKET_QUEUE) {
            mPacketsSync.pop();
            const size_t dropped = mDroppedQueuedPackets.fetch_add(1, std::memory_order_relaxed) + 1;
            if (dropped == 1 || (dropped % 100) == 0) {
                beammp_warnf("MissedPacketQueue overflow for client {} (limit {}), dropped {} oldest packet(s)", mID.load(std::memory_order_relaxed), MAX_MISSED_PACKET_QUEUE, dropped);
            }
        }
        mPacketsSync.push(Packet);
    }
    mMissedPacketsCv.notify_one();
}

TClient::TClient(TServer& Server, ip::tcp::socket&& Socket)
    : mServer(Server)
    , mSocket(std::move(Socket))
    , mLastPingTime(NowSteadyNs()) {
}

TClient::~TClient() {
    boost::system::error_code ec;
    if (mSocket.is_open()) {
        mSocket.cancel(ec);
        mSocket.close(ec);
    }
    beammp_debugf("client destroyed: {} ('{}')", this->GetID(), this->GetName());
}

void TClient::SetUDPAddr(const ip::udp::endpoint& Addr) {
    std::lock_guard<std::mutex> lock(mUDPMetaMutex);
    mUDPAddress = Addr;
}

ip::udp::endpoint TClient::GetUDPAddr() const {
    std::lock_guard<std::mutex> lock(mUDPMetaMutex);
    return mUDPAddress;
}

void TClient::SetMagic(std::vector<uint8_t> magic) {
    std::lock_guard<std::mutex> lock(mUDPMetaMutex);
    mMagic = std::move(magic);
}

std::vector<uint8_t> TClient::GetMagic() const {
    std::lock_guard<std::mutex> lock(mUDPMetaMutex);
    return mMagic;
}

void TClient::UpdatePingTime() {
    mLastPingTime.store(NowSteadyNs(), std::memory_order_relaxed);
}
int TClient::SecondsSinceLastPing() {
    const int64_t diffNs = NowSteadyNs() - mLastPingTime.load(std::memory_order_relaxed);
    if (diffNs <= 0) {
        return 0;
    }
    return int(diffNs / 1000000000LL);
}

std::optional<std::weak_ptr<TClient>> GetClient(TServer& Server, int ID) {
    std::optional<std::weak_ptr<TClient>> MaybeClient { std::nullopt };
    Server.ForEachClient([&](std::weak_ptr<TClient> CPtr) -> bool {
        ReadLock Lock(Server.GetClientMutex());
        if (auto C = CPtr.lock()) {
            if (C->GetID() == ID) {
                MaybeClient = CPtr;
                return false;
            }
        } else {
            beammp_debugf("Found an expired client while looking for id {}", ID);
        }
        return true;
    });
    return MaybeClient;
}

TEST_CASE("TClient::IsAuthenticated defaults to false") {
    TServer Server({});
    ip::tcp::socket Socket(Server.IoCtx());
    TClient Client(Server, std::move(Socket));
    CHECK_FALSE(Client.IsAuthenticated());
    Client.SetAuthenticated(true);
    CHECK(Client.IsAuthenticated());
    Client.SetAuthenticated(false);
    CHECK_FALSE(Client.IsAuthenticated());
}

TEST_CASE("TClient::EnqueuePacket bounds MissedPacketQueue") {
    TServer Server({});
    ip::tcp::socket Socket(Server.IoCtx());
    TClient Client(Server, std::move(Socket));
    for (size_t i = 0; i < TClient::MAX_MISSED_PACKET_QUEUE + 10; ++i) {
        std::vector<uint8_t> pkt(1, static_cast<uint8_t>(i & 0xFFu));
        Client.EnqueuePacket(pkt);
    }
    CHECK_EQ(Client.MissedPacketQueueSize(), TClient::MAX_MISSED_PACKET_QUEUE);
    std::unique_lock Lock(Client.MissedPacketQueueMutex());
    REQUIRE(!Client.MissedPacketQueue().empty());
    // Oldest 10 (0..9) should have been dropped, so front is 10
    CHECK_EQ(Client.MissedPacketQueue().front().at(0), static_cast<uint8_t>(10));
}

TEST_CASE("TClient::SetCarPositionBinary formats JSON lazily") {
    TServer Server({});
    ip::tcp::socket Socket(Server.IoCtx());
    TClient Client(Server, std::move(Socket));
    BinaryPosPacket pkt {};
    pkt.pos[0] = 1.0f;
    pkt.pos[1] = 2.0f;
    pkt.pos[2] = 3.0f;
    pkt.rot[3] = 1.0f;
    pkt.sendMs = 1500.0;
    pkt.senderRttMs = 42u;
    Client.SetCarPositionBinary(0, pkt);
    const std::string raw = Client.GetCarPositionRaw(0);
    auto parsed = nlohmann::json::parse(raw, nullptr, false);
    REQUIRE(!parsed.is_discarded());
    CHECK_EQ(parsed["pos"][0].get<double>(), doctest::Approx(1.0));
    CHECK_EQ(parsed["pos"][1].get<double>(), doctest::Approx(2.0));
    CHECK_EQ(parsed["pos"][2].get<double>(), doctest::Approx(3.0));
    CHECK_EQ(parsed["tim"].get<double>(), doctest::Approx(1.5));
    CHECK_EQ(parsed["ping"].get<double>(), doctest::Approx(0.042));
}
