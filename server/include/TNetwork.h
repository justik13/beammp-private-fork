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

#include "BoostAliases.h"
#include "Compat.h"
#include "TConnectionLimiter.h"
#include "TResourceManager.h"
#include "TServer.h"
#include <atomic>
#include <boost/asio/ip/udp.hpp>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <span>
#include <string_view>
#include <unordered_set>
#include <vector>

struct TConnection;

class AuthRateLimiter {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit AuthRateLimiter(
        size_t maxFailures = 5,
        std::chrono::seconds window = std::chrono::seconds(60),
        std::chrono::seconds cooldown = std::chrono::seconds(60),
        size_t maxEntries = 4096);

    [[nodiscard]] std::optional<std::chrono::seconds> CheckBlocked(
        const std::string& ip,
        TimePoint now = Clock::now());

    [[nodiscard]] std::optional<std::chrono::seconds> RecordFailure(
        const std::string& ip,
        TimePoint now = Clock::now());

    void Reset(const std::string& ip);
    [[nodiscard]] size_t EntryCount() const;

private:
    struct Entry {
        size_t failures = 0;
        TimePoint windowStart {};
        TimePoint blockedUntil {};
    };

    void PruneLocked(TimePoint now);
    static std::chrono::seconds RemainingSeconds(TimePoint until, TimePoint now);

    const size_t mMaxFailures;
    const std::chrono::seconds mWindow;
    const std::chrono::seconds mCooldown;
    const size_t mMaxEntries;

    mutable std::mutex mMutex;
    std::unordered_map<std::string, Entry> mEntries;
};

class TNetwork {
public:
    TNetwork(TServer& Server, TPPSMonitor& PPSMonitor, TResourceManager& ResourceManager);
    ~TNetwork();

    [[nodiscard]] bool TCPSend(TClient& c, const std::vector<uint8_t>& Data, bool IsSync = false);
    [[nodiscard]] bool SendLarge(TClient& c, std::vector<uint8_t> Data, bool isSync = false);
    [[nodiscard]] bool Respond(TClient& c, const std::vector<uint8_t>& MSG, bool Rel, bool isSync = false);
    std::shared_ptr<TClient> CreateClient(boost::asio::ip::tcp::socket&& TCPSock);
    std::vector<uint8_t> TCPRcv(TClient& c, bool WithTimeout = false);
    void ClientKick(TClient& c, const std::string& R);
    void DisconnectClient(const std::weak_ptr<TClient>& c, const std::string& R);
    void DisconnectClient(TClient& c, const std::string& R);
    [[nodiscard]] bool SyncClient(const std::weak_ptr<TClient>& c);
    void Identify(TConnection&& client, TConnectionLimiter::TGuard&&);
    std::shared_ptr<TClient> Authentication(TConnection&& ClientConnection);
    void SyncResources(TClient& c);
    [[nodiscard]] bool UDPSend(TClient& Client, const std::vector<uint8_t>& Data);
    void SendToAll(TClient* c, const std::vector<uint8_t>& Data, bool Self, bool Rel);
    void UpdatePlayer(TClient& Client);
    boost::system::error_code ReadWithTimeout(boost::asio::ip::tcp::socket& Socket, void* Buf, size_t Len, std::chrono::steady_clock::duration Timeout);
    boost::system::error_code ReadWithTimeout(TConnection& Connection, void* Buf, size_t Len, std::chrono::steady_clock::duration Timeout);
    [[nodiscard]] TConnectionLimiter::TStats GetConnectionLimiterStats() { return mConnectionLimiter.GetStats(); }

    TResourceManager& ResourceManager() const { return mResourceManager; }

private:
    void UDPServerMain();
    void TCPServerMain();
    void ShutdownUDP();
    void ShutdownTCP();

    TServer& mServer;
    TPPSMonitor& mPPSMonitor;
    boost::asio::ip::udp::socket mUDPSock;
    boost::asio::ip::tcp::acceptor mTCPAcceptor;
    TResourceManager& mResourceManager;
    std::thread mUDPThread;
    std::thread mTCPThread;
    std::mutex mOpenIDMutex;
    std::mutex mUDPSendMutex;
    std::mutex mTCPAcceptorMutex;
    std::atomic<int> mActiveIdentifyThreads { 0 };
    std::mutex mIdentifyDoneMutex;
    std::condition_variable mIdentifyDoneCv;
    std::mutex mPreAuthMutex;
    std::unordered_set<boost::asio::ip::tcp::socket*> mPreAuthSockets;
    std::vector<std::weak_ptr<TClient>> mPreAuthClients;
    std::atomic<int64_t> mLastUdpWarnMs { 0 };
    std::atomic<uint64_t> mSuppressedUdpWarns { 0 };
    std::atomic<int64_t> mLastUdpRcvWarnMs { 0 };
    std::atomic<uint64_t> mSuppressedUdpRcvWarns { 0 };
    mutable std::mutex mClientsByIdMutex;
    std::unordered_map<int, std::weak_ptr<TClient>> mClientsById;
    TConnectionLimiter mConnectionLimiter;
    AuthRateLimiter mAuthRateLimiter;

    void RegisterClientId(int id, const std::shared_ptr<TClient>& client);
    void UnregisterClientId(int id, const TClient* expected);
    [[nodiscard]] std::shared_ptr<TClient> FindClientById(int id);
    std::vector<uint8_t> UDPRcvFromClient(boost::asio::ip::udp::endpoint& ClientEndpoint);
    void OnConnect(const std::weak_ptr<TClient>& c);
    void TCPClient(const std::weak_ptr<TClient>& c);
    void Looper(const std::weak_ptr<TClient>& c);
    int OpenID(const std::shared_ptr<TClient>& Client);
    void OnDisconnect(const std::weak_ptr<TClient>& ClientPtr);
    void Parse(TClient& c, const std::vector<uint8_t>& Packet);
    void SendFile(TClient& c, const std::string& Name);
    static bool TCPSendRaw(TClient& C, boost::asio::ip::tcp::socket& socket, const uint8_t* Data, size_t Size);
    void SendFileToClient(TClient& c, size_t Size, const std::string& Name);
    static const uint8_t* SendSplit(TClient& c, boost::asio::ip::tcp::socket& Socket, const uint8_t* DataPtr, size_t Size);
};

std::string BytesToLowerHex(std::span<const uint8_t> bytes);
bool IsLowerHex64(std::string_view s);
std::string ComputeChallengeResponseHex(std::string_view nonceHex, std::string_view password);
bool VerifyChallengeResponse(std::string_view nonceHex, std::string_view expectedPassword, std::string_view providedHex);
std::vector<uint8_t> StringToVector(const std::string& Str);
