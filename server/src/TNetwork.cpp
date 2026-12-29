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

#include "TNetwork.h"
#include "Client.h"
#include "Common.h"
#include "Env.h"
#include "LuaAPI.h"
#include "ReleaseTag.h"
#include "SignalHandling.h"
#include "TConnectionLimiter.h"
#include "TLuaEngine.h"
#include "TScopedTimer.h"
#include "nlohmann/json.hpp"
#include <CustomAssert.h>
#include <Http.h>
#include <array>
#include <cerrno>
#include <boost/asio/bind_executor.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/address_v6.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/asio/socket_base.hpp>
#include <boost/asio/steady_timer.hpp>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <variant>
#include <zlib.h>
#ifdef BEAMMP_WINDOWS
#include <mstcpip.h>
#elif defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
#include <sys/socket.h>
#include <sys/time.h>
#endif

typedef boost::asio::detail::socket_option::integer<SOL_SOCKET, SO_RCVTIMEO> rcv_timeout_option;

static constexpr uint8_t MAX_GLOBAL_CONNECTIONS = 128;
static const uint8_t MAX_CONCURRENT_CONNECTIONS = []() -> uint8_t {
    if (auto EnvVar = Env::Get(Env::Key::MAX_CONCURRENT_CONNECTIONS)) {
        try {
            beammp_debugf("BEAMMP_MAX_CONCURRENT_CONNECTIONS: {}", EnvVar.value());
            if (const int value = std::stoi(std::string(EnvVar.value())); value > 0 && value <= MAX_GLOBAL_CONNECTIONS) {
                beammp_debugf("BEAMMP_MAX_CONCURRENT_CONNECTIONS Parsed: {}", value);
                return static_cast<uint8_t>(value);
            }

            beammp_warn("Env variable BEAMMP_MAX_CONCURRENT_CONNECTIONS is out of range, using default value.");
        } catch (const std::exception&) {
            beammp_warn("Error parsing Env variable BEAMMP_MAX_CONCURRENT_CONNECTIONS, using default value.");
        }
    }

    return 10;
}();
static constexpr uint8_t READ_TIMEOUT_S = 10; // seconds

AuthRateLimiter::AuthRateLimiter(
    size_t maxFailures,
    std::chrono::seconds window,
    std::chrono::seconds cooldown,
    size_t maxEntries)
    : mMaxFailures(std::max<size_t>(1, maxFailures))
    , mWindow(window)
    , mCooldown(cooldown)
    , mMaxEntries(std::max<size_t>(1, maxEntries)) { }

std::chrono::seconds AuthRateLimiter::RemainingSeconds(TimePoint until, TimePoint now) {
    if (until <= now) {
        return std::chrono::seconds(0);
    }
    const auto remMs = std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count();
    return std::chrono::seconds(std::max<int64_t>(1, (remMs + 999) / 1000));
}

void AuthRateLimiter::PruneLocked(TimePoint now) {
    for (auto it = mEntries.begin(); it != mEntries.end();) {
        const bool blockExpired = it->second.blockedUntil <= now;
        const bool windowExpired = (now - it->second.windowStart) >= mWindow;
        if (blockExpired && (it->second.failures == 0 || windowExpired)) {
            it = mEntries.erase(it);
        } else {
            ++it;
        }
    }
    while (mEntries.size() >= mMaxEntries) {
        auto oldest = mEntries.begin();
        for (auto it = std::next(mEntries.begin()); it != mEntries.end(); ++it) {
            const TimePoint oldestTs = (oldest->second.blockedUntil > oldest->second.windowStart)
                ? oldest->second.blockedUntil
                : oldest->second.windowStart;
            const TimePoint curTs = (it->second.blockedUntil > it->second.windowStart)
                ? it->second.blockedUntil
                : it->second.windowStart;
            if (curTs < oldestTs) {
                oldest = it;
            }
        }
        mEntries.erase(oldest);
    }
}

std::optional<std::chrono::seconds> AuthRateLimiter::CheckBlocked(const std::string& ip, TimePoint now) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto it = mEntries.find(ip);
    if (it == mEntries.end()) {
        return std::nullopt;
    }
    if (it->second.blockedUntil > now) {
        return RemainingSeconds(it->second.blockedUntil, now);
    }
    if (it->second.failures == 0 || (now - it->second.windowStart) >= mWindow) {
        mEntries.erase(it);
    }
    return std::nullopt;
}

std::optional<std::chrono::seconds> AuthRateLimiter::RecordFailure(const std::string& ip, TimePoint now) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mEntries.find(ip) == mEntries.end() && mEntries.size() >= mMaxEntries) {
        PruneLocked(now);
    }
    auto [it, inserted] = mEntries.try_emplace(ip);
    auto& entry = it->second;
    if (inserted) {
        entry.failures = 1;
        entry.windowStart = now;
        entry.blockedUntil = TimePoint {};
    } else if (entry.blockedUntil > now) {
        return RemainingSeconds(entry.blockedUntil, now);
    } else if (entry.failures == 0 || (now - entry.windowStart) >= mWindow) {
        entry.failures = 1;
        entry.windowStart = now;
        entry.blockedUntil = TimePoint {};
    } else {
        ++entry.failures;
    }

    if (entry.failures >= mMaxFailures) {
        entry.failures = 0;
        entry.windowStart = now;
        entry.blockedUntil = now + mCooldown;
        return RemainingSeconds(entry.blockedUntil, now);
    }
    return std::nullopt;
}

void AuthRateLimiter::Reset(const std::string& ip) {
    std::lock_guard<std::mutex> lock(mMutex);
    mEntries.erase(ip);
}

size_t AuthRateLimiter::EntryCount() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mEntries.size();
}

std::string BytesToLowerHex(std::span<const uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

bool IsLowerHex64(std::string_view s) {
    if (s.size() != 64) {
        return false;
    }
    for (char ch : s) {
        const bool isDigit = (ch >= '0' && ch <= '9');
        const bool isLowerHex = (ch >= 'a' && ch <= 'f');
        if (!isDigit && !isLowerHex) {
            return false;
        }
    }
    return true;
}

std::string ComputeChallengeResponseHex(std::string_view nonceHex, std::string_view password) {
    std::string input;
    input.reserve(nonceHex.size() + 1 + password.size());
    input.append(nonceHex);
    input.push_back(':');
    input.append(password);

    std::array<uint8_t, 32> digest {};
    unsigned int digestLen = 0;
    if (EVP_Digest(input.data(), input.size(), digest.data(), &digestLen, EVP_sha256(), nullptr) != 1 || digestLen != digest.size()) {
        return {};
    }
    return BytesToLowerHex(digest);
}

bool VerifyChallengeResponse(std::string_view nonceHex, std::string_view expectedPassword, std::string_view providedHex) {
    if (!IsLowerHex64(nonceHex) || !IsLowerHex64(providedHex)) {
        return false;
    }
    const std::string expectedHex = ComputeChallengeResponseHex(nonceHex, expectedPassword);
    if (expectedHex.size() != 64) {
        return false;
    }
    return CRYPTO_memcmp(expectedHex.data(), providedHex.data(), 64) == 0;
}

void TNetwork::RegisterClientId(int id, const std::shared_ptr<TClient>& client) {
    if (id < 0 || !client) {
        return;
    }
    std::lock_guard<std::mutex> lock(mClientsByIdMutex);
    mClientsById[id] = client;
}

void TNetwork::UnregisterClientId(int id, const TClient* expected) {
    if (id < 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mClientsByIdMutex);
    auto it = mClientsById.find(id);
    if (it == mClientsById.end()) {
        return;
    }
    auto locked = it->second.lock();
    if (!locked || locked.get() == expected) {
        mClientsById.erase(it);
    }
}

std::shared_ptr<TClient> TNetwork::FindClientById(int id) {
    std::lock_guard<std::mutex> lock(mClientsByIdMutex);
    auto it = mClientsById.find(id);
    if (it == mClientsById.end()) {
        return nullptr;
    }
    auto locked = it->second.lock();
    if (!locked) {
        mClientsById.erase(it);
    }
    return locked;
}

static bool IsTransientUdpSendError(const boost::system::error_code& ec) {
    if (ec == boost::asio::error::would_block
        || ec == boost::asio::error::connection_reset
        || ec == boost::asio::error::connection_refused
        || ec == boost::asio::error::host_unreachable
        || ec == boost::asio::error::network_unreachable) {
        return true;
    }
    const int val = ec.value();
#ifdef BEAMMP_WINDOWS
    return val == WSAEWOULDBLOCK || val == WSAECONNRESET || val == WSAECONNREFUSED || val == WSAEHOSTUNREACH || val == WSAENETUNREACH;
#else
    return val == EAGAIN
#if defined(EWOULDBLOCK) && (EWOULDBLOCK != EAGAIN)
        || val == EWOULDBLOCK
#endif
        || val == ECONNREFUSED || val == EHOSTUNREACH || val == ENETUNREACH;
#endif
}

std::vector<uint8_t> StringToVector(const std::string& Str) {
    return std::vector<uint8_t>(Str.data(), Str.data() + Str.size());
}

static void CompressProperly(std::vector<uint8_t>& Data) {
    constexpr std::string_view ABG = "ABG:";
    auto CombinedData = std::vector<uint8_t>(ABG.begin(), ABG.end());
    auto CompData = Comp(Data);
    CombinedData.resize(ABG.size() + CompData.size());
    std::copy(CompData.begin(), CompData.end(), CombinedData.begin() + ABG.size());
    Data = CombinedData;
}

// for unit-tests, otherwise unused
static bool OpenLoopbackSocketPair(io_context& IoCtx, ip::tcp::socket& ClientSocket, ip::tcp::socket& ServerSocket, boost::system::error_code& Ec) {
    ip::tcp::acceptor Acceptor(IoCtx);
    Acceptor.open(ip::tcp::v4(), Ec);
    if (Ec) {
        return true;
    }
    Acceptor.bind(ip::tcp::endpoint(ip::address_v4::loopback(), 0), Ec);
    if (Ec) {
        return true;
    }
    Acceptor.listen(socket_base::max_listen_connections, Ec);
    if (Ec) {
        return true;
    }

    const auto Port = Acceptor.local_endpoint(Ec).port();
    if (Ec) {
        return true;
    }
    ClientSocket.connect(ip::tcp::endpoint(ip::address_v4::loopback(), Port), Ec);
    if (Ec) {
        return true;
    }
    Acceptor.accept(ServerSocket, Ec);
    return true;
}

TNetwork::TNetwork(TServer& Server, TPPSMonitor& PPSMonitor, TResourceManager& ResourceManager)
    : mServer(Server)
    , mPPSMonitor(PPSMonitor)
    , mUDPSock(Server.IoCtx())
    , mTCPAcceptor(Server.IoCtx())
    , mResourceManager(ResourceManager)
    , mConnectionLimiter(MAX_CONCURRENT_CONNECTIONS, MAX_GLOBAL_CONNECTIONS) {
    Application::SetSubsystemStatus("TCPNetwork", Application::Status::Starting);
    Application::SetSubsystemStatus("UDPNetwork", Application::Status::Starting);
    Application::RegisterShutdownHandler([&] {
        ShutdownUDP();
    });
    Application::RegisterShutdownHandler([&] {
        ShutdownTCP();
    });
    mTCPThread = std::thread(&TNetwork::TCPServerMain, this);
    mUDPThread = std::thread(&TNetwork::UDPServerMain, this);
}

TNetwork::~TNetwork() {
    ShutdownUDP();
    ShutdownTCP();
}

void TNetwork::ShutdownUDP() {
    Application::SetSubsystemStatus("UDPNetwork", Application::Status::ShuttingDown);
#ifdef BEAMMP_WINDOWS
    {
        std::lock_guard<std::mutex> SendLock(mUDPSendMutex);
        boost::system::error_code ec;
        if (mUDPSock.is_open()) {
            mUDPSock.cancel(ec);
            mUDPSock.close(ec);
        }
    }
#endif
    if (mUDPThread.joinable()) {
        if (mUDPThread.get_id() == std::this_thread::get_id()) {
            mUDPThread.detach();
        } else {
            mUDPThread.join();
        }
    }
    {
        std::lock_guard<std::mutex> SendLock(mUDPSendMutex);
        boost::system::error_code ec;
        if (mUDPSock.is_open()) {
            mUDPSock.cancel(ec);
            mUDPSock.close(ec);
        }
    }
    Application::SetSubsystemStatus("UDPNetwork", Application::Status::Shutdown);
}

void TNetwork::ShutdownTCP() {
    Application::SetSubsystemStatus("TCPNetwork", Application::Status::ShuttingDown);
    {
        std::lock_guard<std::mutex> AcceptorLock(mTCPAcceptorMutex);
        boost::system::error_code ec;
        if (mTCPAcceptor.is_open()) {
#if defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
            // Wake blocking accept() on POSIX without closing the Boost.Asio acceptor concurrently.
            ::shutdown(mTCPAcceptor.native_handle(), SHUT_RDWR);
#else
            mTCPAcceptor.cancel(ec);
            mTCPAcceptor.close(ec);
#endif
        }
    }
    if (mTCPThread.joinable()) {
        if (mTCPThread.get_id() == std::this_thread::get_id()) {
            mTCPThread.detach();
        } else {
            mTCPThread.join();
        }
    }
    {
        std::lock_guard<std::mutex> AcceptorLock(mTCPAcceptorMutex);
        boost::system::error_code ec;
        if (mTCPAcceptor.is_open()) {
            mTCPAcceptor.cancel(ec);
            mTCPAcceptor.close(ec);
        }
    }
    // Cancel all in-flight pre-auth sockets and clients so detached Identify threads exit promptly.
    std::vector<std::shared_ptr<TClient>> preAuthClients;
    {
        std::lock_guard<std::mutex> preLock(mPreAuthMutex);
        for (auto* sock : mPreAuthSockets) {
            if (sock != nullptr && sock->is_open()) {
                boost::system::error_code ec;
                sock->cancel(ec);
                sock->shutdown(socket_base::shutdown_both, ec);
            }
        }
        for (auto& wp : mPreAuthClients) {
            if (auto sp = wp.lock()) {
                preAuthClients.push_back(std::move(sp));
            }
        }
        mPreAuthClients.clear();
    }
    for (auto& client : preAuthClients) {
        DisconnectClient(*client, "Server shutting down");
    }
    {
        std::unique_lock<std::mutex> Lock(mIdentifyDoneMutex);
        mIdentifyDoneCv.wait_for(Lock, std::chrono::seconds(3), [this] {
            return mActiveIdentifyThreads.load(std::memory_order_acquire) == 0;
        });
    }
    Application::SetSubsystemStatus("TCPNetwork", Application::Status::Shutdown);
}

void TNetwork::UDPServerMain() {
    RegisterThread("UDPServer");

    boost::system::error_code ec;
    auto address = boost::asio::ip::make_address(Application::Settings.getAsString(Settings::Key::General_IP), ec);

    if (ec) {
        beammp_errorf("Failed to parse IP: {}", ec.message());
        Application::RequestGracefulShutdown();
        return;
    }

    boost::asio::ip::udp::endpoint UdpListenEndpoint(address, uint16_t(Application::Settings.getAsInt(Settings::Key::General_Port)));

    {
        std::lock_guard<std::mutex> SendLock(mUDPSendMutex);
        if (Application::IsShuttingDown()) {
            return;
        }
        mUDPSock.open(UdpListenEndpoint.protocol(), ec);
    }
    if (ec) {
        beammp_error("open() failed: " + ec.message());
        std::this_thread::sleep_for(std::chrono::seconds(5));
        Application::RequestGracefulShutdown();
        return;
    }
    {
        std::lock_guard<std::mutex> SendLock(mUDPSendMutex);
        if (Application::IsShuttingDown() || !mUDPSock.is_open()) {
            return;
        }
        if (UdpListenEndpoint.address().is_v6()) {
            // set IP_V6ONLY to false to allow both v4 and v6
            boost::asio::ip::v6_only option(false);
            mUDPSock.set_option(option, ec);
            if (ec) {
                beammp_warnf("Failed to unset IP_V6ONLY on UDP, only IPv6 will work: {}", ec.message());
            }
        }
#ifdef BEAMMP_WINDOWS
        {
            DWORD bytesReturned = 0;
            BOOL newBehavior = FALSE;
            if (WSAIoctl(mUDPSock.native_handle(), SIO_UDP_CONNRESET,
                    &newBehavior, sizeof(newBehavior),
                    nullptr, 0, &bytesReturned, nullptr, nullptr) == SOCKET_ERROR) {
                beammp_warnf("Failed to disable SIO_UDP_CONNRESET on UDP socket: {}", WSAGetLastError());
            }
        }
#elif defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
        {
            // Ensure blocking receive_from() wakes promptly on shutdown so mUDPThread.join() cannot hang.
            timeval rcvTimeout {};
            rcvTimeout.tv_sec = 0;
            rcvTimeout.tv_usec = 250000;
            if (::setsockopt(mUDPSock.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout)) != 0) {
                beammp_warnf("Failed to set SO_RCVTIMEO on UDP socket: {}", std::strerror(errno));
            }
        }
#endif
        mUDPSock.bind(UdpListenEndpoint, ec);
    }
    if (ec) {
        beammp_error("bind() failed: " + ec.message());
        std::this_thread::sleep_for(std::chrono::seconds(5));
        Application::RequestGracefulShutdown();
        return;
    }
    Application::SetSubsystemStatus("UDPNetwork", Application::Status::Good);
    beammp_info(("Vehicle data network online on port ") + std::to_string(UdpListenEndpoint.port()) + (" with a Max of ")
        + std::to_string(Application::Settings.getAsInt(Settings::Key::General_MaxPlayers)) + (" Clients"));
    while (!Application::IsShuttingDown()) {
        try {
            boost::asio::ip::udp::endpoint remote_client_ep { };
            std::vector<uint8_t> Data = UDPRcvFromClient(remote_client_ep);
            if (Data.empty()) {
                if (Application::IsShuttingDown()) {
                    break;
                }
                continue;
            }
            if (Data.size() == 1 && Data.at(0) == 'P') {
                std::lock_guard<std::mutex> SendLock(mUDPSendMutex);
                if (!Application::IsShuttingDown() && mUDPSock.is_open()) {
                    mUDPSock.send_to(boost::asio::const_buffer("P", 1), remote_client_ep, { }, ec);
                    // ignore errors
                    (void)ec;
                }
                continue;
            }
            if (Data.size() < 2 || Data.at(1) != ':') {
                continue;
            }
            const uint8_t ID = static_cast<uint8_t>(static_cast<uint8_t>(Data.at(0)) - 1u);
            auto Client = FindClientById(static_cast<int>(ID));
            if (!Client) {
                continue;
            }
            const auto clientAddr = Client->GetUDPAddr();
            const auto clientMagic = Client->GetMagic();
            if (clientAddr == boost::asio::ip::udp::endpoint { } && !Client->IsUDPConnected() && !clientMagic.empty()) {
                if (Data.size() != 66) {
                    beammp_debugf("Invalid size for UDP value. IP: {} ID: {}", remote_client_ep.address().to_string(), ID);
                    continue;
                }

                const std::vector Magic(Data.begin() + 2, Data.end());

                if (Magic != clientMagic) {
                    beammp_debugf("Invalid value for UDP IP: {} ID: {}", remote_client_ep.address().to_string(), ID);
                    continue;
                }

                Client->SetMagic({ });
                Client->SetUDPAddr(remote_client_ep);
                Client->SetIsUDPConnected(true);
                continue;
            }

            if (clientAddr == remote_client_ep) {
                Data.erase(Data.begin(), Data.begin() + 2);
                mServer.GlobalParser(Client, std::move(Data), mPPSMonitor, *this, true);
            } else {
                beammp_debugf("Ignored UDP packet for Client {} due to remote address mismatch. Source: {}, Client: {}", ID, remote_client_ep.address().to_string(), clientAddr.address().to_string());
            }
        } catch (const std::exception& e) {
            if (Application::IsShuttingDown()) {
                break;
            }
            beammp_warnf("Failed to receive/parse packet via UDP: {}", e.what());
        }
    }
}

void TNetwork::TCPServerMain() {
    RegisterThread("TCPServer");

    boost::system::error_code ec;
    auto address = boost::asio::ip::make_address(Application::Settings.getAsString(Settings::Key::General_IP), ec);
    if (ec) {
        beammp_errorf("Failed to parse IP: {}", ec.message());
        return;
    }

    boost::asio::ip::tcp::endpoint ListenEp(address,
        uint16_t(Application::Settings.getAsInt(Settings::Key::General_Port)));

    {
        std::lock_guard<std::mutex> AcceptorLock(mTCPAcceptorMutex);
        if (Application::IsShuttingDown()) {
            return;
        }
        mTCPAcceptor.open(ListenEp.protocol(), ec);
    }
    if (ec) {
        beammp_errorf("Failed to open TCP acceptor: {}", ec.message());
        Application::RequestGracefulShutdown();
        return;
    }
    {
        std::lock_guard<std::mutex> AcceptorLock(mTCPAcceptorMutex);
        if (Application::IsShuttingDown() || !mTCPAcceptor.is_open()) {
            return;
        }
        mTCPAcceptor.set_option(socket_base::reuse_address(true), ec);
        if (ec) {
            beammp_warnf("Failed to set reuse_address on TCP acceptor: {}", ec.message());
        }
        if (ListenEp.address().is_v6()) {
            // set IP_V6ONLY to false to allow both v4 and v6
            boost::asio::ip::v6_only option(false);
            mTCPAcceptor.set_option(option, ec);
            if (ec) {
                beammp_warnf("Failed to unset IP_V6ONLY on TCP, only IPv6 will work: {}", ec.message());
            }
#if defined(BEAMMP_FREEBSD)
            beammp_warnf("WARNING: On FreeBSD, for IPv4 to work, you must run `sysctl net.inet6.ip6.v6only=0`!");
            beammp_debugf("This is due to an annoying detail in the *BSDs: In the name of security, unsetting the IPV6_V6ONLY option does not work by default (but does not fail???), as it allows IPv4 mapped IPv6 like ::ffff:127.0.0.1, which they deem a security issue. For more information, see RFC 2553, section 3.7.");
#endif
        }
        socket_base::linger LingerOpt { };
        LingerOpt.enabled(false);
        mTCPAcceptor.set_option(LingerOpt, ec);
        if (ec) {
            beammp_errorf("Failed to set up listening socket to not linger. "
                          "This may cause the socket to refuse to bind(). Error: {}",
                ec.message());
        }
        mTCPAcceptor.bind(ListenEp, ec);
#if defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
        if (!ec) {
            // Ensure blocking accept() wakes promptly on shutdown so mTCPThread.join() cannot hang.
            timeval rcvTimeout {};
            rcvTimeout.tv_sec = 0;
            rcvTimeout.tv_usec = 250000;
            if (::setsockopt(mTCPAcceptor.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout)) != 0) {
                beammp_warnf("Failed to set SO_RCVTIMEO on TCP acceptor: {}", std::strerror(errno));
            }
        }
#endif
        if (!ec) {
            mTCPAcceptor.listen(socket_base::max_listen_connections, ec);
        }
    }
    if (ec) {
        if (Application::IsShuttingDown()) {
            return;
        }
        beammp_errorf("bind()/listen() failed on {}:{}: {}",
            ListenEp.address().to_string(), static_cast<uint16_t>(ListenEp.port()), ec.message());
        Application::RequestGracefulShutdown();
        return;
    }
    Application::SetSubsystemStatus("TCPNetwork", Application::Status::Good);
    beammp_infof("Listening on {0} port {1}", ListenEp.address().to_string(), static_cast<uint16_t>(ListenEp.port()));
    beammp_info("Vehicle event network online");
    do {
        try {
            if (Application::IsShuttingDown()) {
                beammp_debug("shutdown during TCP wait for accept loop");
                break;
            }
            boost::asio::ip::tcp::socket ClientSocket = mTCPAcceptor.accept(ec);
            if (ec) {
                if (Application::IsShuttingDown()) {
                    break;
                }
                if (ec == boost::asio::error::would_block || ec == boost::asio::error::try_again) {
                    continue;
                }
                beammp_errorf("Failed to accept() new client: {}", ec.message());
                continue;
            }
            boost::system::error_code nodelayEc;
            ClientSocket.set_option(boost::asio::ip::tcp::no_delay(true), nodelayEc);
            if (nodelayEc) {
                beammp_debugf("Failed to set TCP_NODELAY on accepted socket: {}", nodelayEc.message());
            }
            boost::asio::ip::tcp::endpoint ClientEp = ClientSocket.remote_endpoint(ec);
            if (ec) {
                beammp_errorf("Accepted socket but failed to query remote endpoint for IP address: {}", ec.message());
                continue;
            }
            std::string ClientIP = ClientEp.address().to_string();
            auto MaybeGuard = mConnectionLimiter.TryAcquire(ClientIP);
            if (!MaybeGuard.has_value()) {
                beammp_debugf("Connection rejected for {} due to the global or concurrent connection limit", ClientIP);
                continue;
            }
            // move-swap to avoid copy ctor (deleted)
            auto Guard = std::move(MaybeGuard.value());
            TConnection Conn { std::move(ClientSocket), ClientEp };
            mActiveIdentifyThreads.fetch_add(1, std::memory_order_acq_rel);
            try {
                std::thread ID(
                    [this](TConnection&& connArg, TConnectionLimiter::TGuard&& guardArg) {
                        struct ScopedDecrement {
                            TNetwork& Net;
                            ~ScopedDecrement() {
                                {
                                    std::lock_guard<std::mutex> lock(Net.mIdentifyDoneMutex);
                                    Net.mActiveIdentifyThreads.fetch_sub(1, std::memory_order_acq_rel);
                                }
                                Net.mIdentifyDoneCv.notify_all();
                            }
                        } decrem { *this };
                        Identify(std::move(connArg), std::move(guardArg));
                    },
                    std::move(Conn),
                    std::move(Guard));
                ID.detach();
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mIdentifyDoneMutex);
                    mActiveIdentifyThreads.fetch_sub(1, std::memory_order_acq_rel);
                }
                mIdentifyDoneCv.notify_all();
                throw;
            }
        } catch (const std::exception& e) {
            if (Application::IsShuttingDown()) {
                break;
            }
            beammp_errorf("Exception in accept routine: {}", e.what());
        }
    } while (!Application::IsShuttingDown());
}

#undef GetObject // Fixes Windows

#include "Json.h"
namespace json = rapidjson;

void TNetwork::Identify(TConnection&& RawConnection, TConnectionLimiter::TGuard&& Guard) {
    (void)Guard;
    RegisterThreadAuto();
    if (Application::IsShuttingDown()) {
        boost::system::error_code closeEc;
        RawConnection.Socket.shutdown(socket_base::shutdown_both, closeEc);
        RawConnection.Socket.close(closeEc);
        return;
    }
    char Code;
    boost::system::error_code ec;
    {
        struct PreAuthSockGuard {
            TNetwork& Net;
            boost::asio::ip::tcp::socket* Sock;
            PreAuthSockGuard(TNetwork& n, boost::asio::ip::tcp::socket* s)
                : Net(n)
                , Sock(s) {
                std::lock_guard<std::mutex> lock(Net.mPreAuthMutex);
                Net.mPreAuthSockets.insert(Sock);
            }
            ~PreAuthSockGuard() {
                std::lock_guard<std::mutex> lock(Net.mPreAuthMutex);
                Net.mPreAuthSockets.erase(Sock);
            }
        } preAuthGuard { *this, &RawConnection.Socket };
        ec = ReadWithTimeout(RawConnection, &Code, 1, std::chrono::seconds(READ_TIMEOUT_S));
    }
    if (ec) {
        // TODO: is this right?!
        beammp_debug("Error occured reading code");
        RawConnection.Socket.shutdown(socket_base::shutdown_both, ec);
        // TODO: is this right too?
        RawConnection.Socket.close(ec);
        return;
    }
    std::shared_ptr<TClient> Client { nullptr };
    try {
        if (Code == 'C') {
            Client = Authentication(std::move(RawConnection));
        } else if (Code == 'P') {
            const char pong = 'P';
            boost::asio::write(RawConnection.Socket, boost::asio::buffer(&pong, 1), ec);
            return;
        } else {
            beammp_errorf("Invalid code got in Identify: '{}'", Code);
        }
    } catch (const std::exception& e) {
        beammp_errorf("Error during handling of code {} - client left in invalid state, closing socket: {}", Code, e.what());
        if (Client) {
            DisconnectClient(*Client, "Exception during Identify");
        } else {
            boost::system::error_code closeEc;
            RawConnection.Socket.shutdown(boost::asio::socket_base::shutdown_both, closeEc);
            if (closeEc) {
                beammp_debugf("Failed to shutdown client socket: {}", closeEc.message());
            }
            RawConnection.Socket.close(closeEc);
            if (closeEc) {
                beammp_debugf("Failed to close client socket: {}", closeEc.message());
            }
        }
    }
}

std::shared_ptr<TClient> TNetwork::Authentication(TConnection&& RawConnection) {
    auto Client = CreateClient(std::move(RawConnection.Socket));
    {
        std::lock_guard<std::mutex> preLock(mPreAuthMutex);
        mPreAuthClients.erase(
            std::remove_if(mPreAuthClients.begin(), mPreAuthClients.end(),
                [](const std::weak_ptr<TClient>& wp) { return wp.expired(); }),
            mPreAuthClients.end());
        mPreAuthClients.push_back(Client);
    }
    std::string ip;
    const auto addr = RawConnection.SockAddr.address();
    const bool isV4MappedV6 = addr.is_v6() && addr.to_v6().is_v4_mapped();
    if (isV4MappedV6) {
        ip = boost::asio::ip::make_address_v4(ip::v4_mapped_t::v4_mapped, addr.to_v6()).to_string();
    } else {
        ip = addr.to_string();
    }
    Client->SetIdentifier("ip", ip);
    beammp_tracef("This thread is ip {} ({})", ip, isV4MappedV6 ? "IPv4 mapped IPv6" : (addr.is_v6() ? "IPv6" : "IPv4"));

    const auto Statuses = Application::GetSubsystemStatuses();
    if (auto it = Statuses.find("Main"); it != Statuses.end() && it->second == Application::Status::Starting) {
        ClientKick(*Client, "The server is still starting, please try joining again later.");
        return nullptr;
    }

    if (auto retryAfter = mAuthRateLimiter.CheckBlocked(ip)) {
        beammp_warnf("Auth rate-limited IP {} for {}s", ip, retryAfter->count());
        ClientKick(*Client, fmt::format("Too many failed authentication attempts. Try again in {}s.", retryAfter->count()));
        return nullptr;
    }

    beammp_info("Identifying new ClientConnection...");

    auto Data = TCPRcv(*Client, true);
    if (Data.empty()) {
        beammp_debug("Authentication failed: did not receive version packet");
        ClientKick(*Client, "Connection closed during version handshake");
        return nullptr;
    }

    constexpr std::string_view VC = "VC";
    if (Data.size() > 3 && std::equal(Data.begin(), Data.begin() + VC.size(), VC.begin(), VC.end())) {
        std::string ClientVersionStr(reinterpret_cast<const char*>(Data.data() + 2), Data.size() - 2);
        Version ClientVersion = Application::VersionStrToInts(ClientVersionStr + ".0");
        Version MinClientVersion = Application::ClientMinimumVersion();
        if (Application::IsOutdated(ClientVersion, MinClientVersion)) {
            beammp_errorf("Client tried to connect with version '{}', but only versions >= {} are allowed",
                ClientVersion.AsString(), MinClientVersion.AsString());
            ClientKick(*Client, fmt::format("Outdated version, launcher version >={} required to join!", MinClientVersion.AsString()));
            return nullptr;
        }
    } else {
        ClientKick(*Client, fmt::format("Invalid version header: '{}' ({})", std::string(reinterpret_cast<const char*>(Data.data()), Data.size()), Data.size()));
        return nullptr;
    }

    std::array<uint8_t, 32> nonceBytes {};
    if (RAND_bytes(nonceBytes.data(), static_cast<int>(nonceBytes.size())) != 1) {
        beammp_errorf("RAND_bytes failed generating auth nonce (err {})", ERR_get_error());
        ClientKick(*Client, "Internal server authentication error");
        return nullptr;
    }
    const std::string serverNonce = BytesToLowerHex(nonceBytes);
    const std::string ExpectedPass = Application::Settings.getAsString(Settings::Key::General_Password);
    const bool passwordRequired = !ExpectedPass.empty();

    nlohmann::json challenge = {
        { "proto", FORK_PROTOCOL_VERSION },
        { "nonce", serverNonce },
        { "pw", passwordRequired }
    };
    if (!TCPSend(*Client, StringToVector("A" + challenge.dump()))) {
        return nullptr;
    }

    Data = TCPRcv(*Client, true);
    if (Data.empty()) {
        beammp_debug("Authentication failed: did not receive auth key packet");
        ClientKick(*Client, "Connection closed during authentication");
        return nullptr;
    }

    if (Data.size() > 256) {
        ClientKick(*Client, "Invalid auth payload (too long)!");
        return nullptr;
    }

    std::string RawAuth(reinterpret_cast<const char*>(Data.data()), Data.size());
    if (RawAuth.empty()) {
        ClientKick(*Client, "Invalid auth payload (empty)!");
        return nullptr;
    }

    nlohmann::json AuthPayload = nlohmann::json::parse(RawAuth, nullptr, false);
    if (AuthPayload.is_discarded() || !AuthPayload.is_object()) {
        ClientKick(*Client, "Invalid auth payload (expected JSON object)!");
        return nullptr;
    }

    if (!AuthPayload.contains("proto") || !AuthPayload["proto"].is_string()
        || AuthPayload["proto"].get<std::string>() != FORK_PROTOCOL_VERSION) {
        ClientKick(*Client, fmt::format("Protocol version mismatch: server requires {} (please update your launcher).", FORK_PROTOCOL_VERSION));
        return nullptr;
    }

    if (!AuthPayload.contains("u") || !AuthPayload["u"].is_string()) {
        ClientKick(*Client, "Invalid auth payload (missing nickname)!");
        return nullptr;
    }

    std::string Nickname = AuthPayload["u"].get<std::string>();
    // Trim leading/trailing ASCII spaces
    auto FirstNonSpace = Nickname.find_first_not_of(" \t\r\n");
    if (FirstNonSpace == std::string::npos) {
        ClientKick(*Client, "Invalid nickname!");
        return nullptr;
    }
    auto LastNonSpace = Nickname.find_last_not_of(" \t\r\n");
    Nickname = Nickname.substr(FirstNonSpace, LastNonSpace - FirstNonSpace + 1);

    bool ValidNick = !Nickname.empty() && Nickname.size() <= 32;
    if (ValidNick) {
        for (unsigned char ch : Nickname) {
            if (ch < 0x20 || ch == 0x7F || ch == ':' || ch == ',' || ch == ';') {
                ValidNick = false;
                break;
            }
        }
    }
    if (!ValidNick) {
        ClientKick(*Client, "Invalid nickname!");
        return nullptr;
    }

    if (passwordRequired) {
        std::string ProvidedHash;
        if (AuthPayload.contains("h") && AuthPayload["h"].is_string()) {
            ProvidedHash = AuthPayload["h"].get<std::string>();
        }
        if (!VerifyChallengeResponse(serverNonce, ExpectedPass, ProvidedHash)) {
            if (auto retryAfter = mAuthRateLimiter.RecordFailure(ip)) {
                beammp_warnf("IP {} locked out for {}s after repeated auth failures", ip, retryAfter->count());
                ClientKick(*Client, fmt::format("Too many failed authentication attempts. Try again in {}s.", retryAfter->count()));
            } else {
                ClientKick(*Client, "Invalid server password!");
            }
            return nullptr;
        }
        mAuthRateLimiter.Reset(ip);
    }

    Client->SetName(Nickname);
    Client->SetRoles("USER");
    Client->SetIsGuest(false);
    Client->SetIdentifier("nick", Nickname);

    beammp_debug("Name -> " + Client->GetName() + ", Guest -> " + std::to_string(Client->IsGuest()) + ", Roles -> " + Client->GetRoles());

    auto Futures = LuaAPI::MP::Engine->TriggerEvent("onPlayerAuth", "", Client->GetName(), Client->GetRoles(), Client->IsGuest(), Client->GetIdentifiers());
    TLuaEngine::WaitForAll(Futures);
    bool NotAllowed = false;
    bool BypassLimit = false;

    for (const auto& Result : Futures) {
        auto Snapshot = Result->GetDetachedSnapshot();
        if (!Snapshot.Error) {
            const int* MaybeInt = std::get_if<int>(&Snapshot.Result.V);
            if (MaybeInt != nullptr) {
                auto Res = *MaybeInt;

                if (Res == 1) {
                    NotAllowed = true;
                    break;
                } else if (Res == 2) {
                    BypassLimit = true;
                }
            }
        }
    }
    std::string Reason;
    bool NotAllowedWithReason = std::any_of(Futures.begin(), Futures.end(),
        [&Reason](const std::shared_ptr<TLuaResult>& Result) -> bool {
            auto Snapshot = Result->GetDetachedSnapshot();
            if (!Snapshot.Error) {
                const std::string* MaybeStr = std::get_if<std::string>(&Snapshot.Result.V);
                if (MaybeStr != nullptr) {
                    Reason = *MaybeStr;
                    return true;
                }
            }
            return false;
        });

    if (!NotAllowedWithReason && !Application::Settings.getAsBool(Settings::Key::General_AllowGuests) && Client->IsGuest()) { //! NotAllowedWithReason because this message has the lowest priority
        NotAllowedWithReason = true;
        Reason = "No guests are allowed on this server!";
    }

    if (!NotAllowed && !NotAllowedWithReason && mServer.ClientCount() >= size_t(Application::Settings.getAsInt(Settings::Key::General_MaxPlayers)) && !BypassLimit) {
        NotAllowedWithReason = true;
        Reason = "Server full!";
    }

    if (NotAllowedWithReason) {
        ClientKick(*Client, Reason);
    } else if (NotAllowed) {
        ClientKick(*Client, "you are not allowed on the server!");
    }

    auto PostFutures = LuaAPI::MP::Engine->TriggerEvent("postPlayerAuth", "", NotAllowed || NotAllowedWithReason, Reason, Client->GetName(), Client->GetRoles(), Client->IsGuest(), Client->GetIdentifiers());
    // the post event is not cancellable so we dont wait for it
    LuaAPI::MP::Engine->ReportErrors(PostFutures);

    if (!NotAllowed && !NotAllowedWithReason) {
        if (Application::IsShuttingDown()) {
            ClientKick(*Client, "Server shutting down");
            return nullptr;
        }
        mServer.ForEachClient([&](const std::weak_ptr<TClient>& ClientPtr) -> bool {
            std::shared_ptr<TClient> Cl;
            {
                ReadLock Lock(mServer.GetClientMutex());
                if (auto Locked = ClientPtr.lock()) {
                    Cl = std::move(Locked);
                } else
                    return true;
            }
            if (Cl->GetName() == Client->GetName() && Cl->IsGuest() == Client->IsGuest()) {
                DisconnectClient(Cl, "Stale Client (not a real player)");
                return false;
            }

            return true;
        });
        Client->SetAuthenticated(true);
        beammp_info("Identification success");
        mServer.InsertClient(Client);
        TCPClient(Client);
    }

    return Client;
}

std::shared_ptr<TClient> TNetwork::CreateClient(boost::asio::ip::tcp::socket&& TCPSock) {
    auto c = std::make_shared<TClient>(mServer, std::move(TCPSock));
    return c;
}

bool TNetwork::TCPSend(TClient& c, const std::vector<uint8_t>& Data, bool IsSync) {
    if (!IsSync) {
        if (c.IsSyncing()) {
            if (!Data.empty()) {
                if (Data.at(0) == 'O' || Data.at(0) == 'A' || Data.at(0) == 'C' || Data.at(0) == 'E') {
                    c.EnqueuePacket(Data);
                }
            }
            return true;
        }
    }

    auto& Sock = c.GetTCPSock();

    /*
     * our TCP protocol sends a header of 4 bytes, followed by the data.
     *
     *  [][][][][][]...[]
     *  ^------^^---...-^
     *    size    data
     */

    const auto Size = int32_t(Data.size());
    std::vector<uint8_t> ToSend;
    ToSend.resize(Data.size() + sizeof(Size));
    std::memcpy(ToSend.data(), &Size, sizeof(Size));
    if (!Data.empty()) {
        std::memcpy(ToSend.data() + sizeof(Size), Data.data(), Data.size());
    }
    boost::system::error_code ec;
    {
        std::lock_guard<std::mutex> SendLock(c.TCPSendMutex());
        if (c.IsDisconnected()) {
            return false;
        }
        boost::asio::write(Sock, boost::asio::buffer(ToSend), ec);
    }
    if (ec) {
        beammp_debugf("write(): {}", ec.message());
        DisconnectClient(c, "write() failed");
        return false;
    }
    c.UpdatePingTime();
    return true;
}

std::vector<uint8_t> TNetwork::TCPRcv(TClient& c, bool WithTimeout) {
    if (c.IsDisconnected()) {
        beammp_error("Client disconnected, cancelling TCPRcv");
        return { };
    }

    int32_t Header { };
    auto& Sock = c.GetTCPSock();

    boost::system::error_code ec;
    std::array<uint8_t, sizeof(Header)> HeaderData;
    if (WithTimeout) {
        ec = ReadWithTimeout(Sock, HeaderData.data(), HeaderData.size(), std::chrono::seconds(READ_TIMEOUT_S));
    } else {
        boost::asio::read(Sock, boost::asio::buffer(HeaderData), ec);
    }
    if (ec) {
        // TODO: handle this case (read failed)
        beammp_debugf("TCPRcv: Reading header failed: {}", ec.message());
        return { };
    }
    std::memcpy(&Header, HeaderData.data(), sizeof(Header));

    if (Header < 0) {
        ClientKick(c, "Invalid packet - header negative");
        beammp_errorf("Client {} send negative TCP header, ignoring packet", c.GetID());
        return { };
    }

    std::vector<uint8_t> Data;
    const bool isUnauthenticated = !c.IsAuthenticated();
    const int32_t maxHeaderSize = isUnauthenticated ? 4096 : static_cast<int32_t>(100 * MB);
    if (Header <= maxHeaderSize) {
        Data.resize(static_cast<size_t>(Header));
    } else {
        ClientKick(c, "Header size limit exceeded");
        beammp_warn("Client " + c.GetName() + " (" + std::to_string(c.GetID()) + ") sent header larger than expected - assuming malicious intent and disconnecting the client.");
        return { };
    }
    std::size_t N = 0;
    if (WithTimeout) {
        if (!Data.empty()) {
            ec = ReadWithTimeout(Sock, Data.data(), Data.size(), std::chrono::seconds(READ_TIMEOUT_S));
            if (!ec) {
                N = Data.size();
            }
        }
    } else {
        N = boost::asio::read(Sock, boost::asio::buffer(Data), ec);
    }
    if (ec) {
        // TODO: handle this case properly
        beammp_debugf("TCPRcv: Reading data failed: {}", ec.message());
        return { };
    }

    if (N != Header) {
        beammp_errorf("Expected to read {} bytes, instead got {}", Header, N);
    }

    constexpr std::string_view ABG = "ABG:";
    if (Data.size() >= ABG.size() && std::equal(Data.begin(), Data.begin() + ABG.size(), ABG.begin(), ABG.end())) {
        if (isUnauthenticated) {
            ClientKick(c, "Compressed packets are not allowed before authentication");
            beammp_warn("Rejected pre-auth compressed packet from unauthenticated client");
            return { };
        }
        Data.erase(Data.begin(), Data.begin() + ABG.size());
        try {
            return DeComp(Data);
        } catch (const InvalidDataError&) {
            beammp_errorf("Failed to decompress packet from a client. The receive failed and the client may be disconnected as a result");
            // return empty -> error
            return std::vector<uint8_t>();
        } catch (const std::runtime_error& e) {
            beammp_errorf("Failed to decompress packet from a client: {}. The server may be out of RAM! The receive failed and the client may be disconnected as a result", e.what());
            // return empty -> error
            return std::vector<uint8_t>();
        }
    } else {
        return Data;
    }
}

void TNetwork::ClientKick(TClient& c, const std::string& R) {
    beammp_info("Client kicked: " + R);
    if (!TCPSend(c, StringToVector("K" + R))) {
        beammp_debugf("tried to kick player '{}' (id {}), but was already disconnected", c.GetName(), c.GetID());
    }
    DisconnectClient(c, "Kicked");
}

void TNetwork::DisconnectClient(const std::weak_ptr<TClient>& c, const std::string& R) {
    if (auto locked = c.lock()) {
        DisconnectClient(*locked, R);
    } else {
        beammp_debugf("Tried to disconnect a non existant client with reason: {}", R);
    }
}

void TNetwork::DisconnectClient(TClient& c, const std::string& R) {
    // Keep this unconditional; TClient::Disconnect() is the single-winner guard.
    (void)c.Disconnect(R);
}

void TNetwork::Looper(const std::weak_ptr<TClient>& c) {
    RegisterThreadAuto();
    while (!Application::IsShuttingDown()) {
        auto Client = c.lock();
        if (!Client) {
            break;
        }
        if (Client->IsDisconnected()) {
            beammp_debug("client is disconnected, breaking client loop");
            break;
        }
        std::vector<uint8_t> QData;
        {
            std::unique_lock lock(Client->MissedPacketQueueMutex());
            Client->MissedPacketQueueCV().wait_for(lock, std::chrono::milliseconds(250), [&] {
                return Application::IsShuttingDown()
                    || Client->IsDisconnected()
                    || (!Client->IsSyncing() && Client->IsSynced() && !Client->MissedPacketQueue().empty());
            });
            if (Application::IsShuttingDown() || Client->IsDisconnected()) {
                break;
            }
            if (Client->IsSyncing() || !Client->IsSynced() || Client->MissedPacketQueue().empty()) {
                continue;
            }
            QData = std::move(Client->MissedPacketQueue().front());
            Client->MissedPacketQueue().pop();
        }
        if (!TCPSend(*Client, QData, true)) {
            DisconnectClient(*Client, "Failed to TCPSend while clearing the missed packet queue");
            std::unique_lock lock(Client->MissedPacketQueueMutex());
            while (!Client->MissedPacketQueue().empty()) {
                Client->MissedPacketQueue().pop();
            }
            break;
        }
    }
}

void TNetwork::TCPClient(const std::weak_ptr<TClient>& c) {
    if (auto Client = c.lock()) {
        if (Client->IsDisconnected()) {
            UnregisterClientId(Client->GetID(), Client.get());
            mServer.RemoveClient(c);
            return;
        }
    } else {
        mServer.RemoveClient(c);
        return;
    }
    OnConnect(c);
    if (auto Client = c.lock()) {
        RegisterThread("(" + std::to_string(Client->GetID()) + ") \"" + Client->GetName() + "\"");
    } else {
        return;
    }

    std::jthread QueueSync(&TNetwork::Looper, this, c);

    while (true) {
        auto Client = c.lock();
        if (!Client) {
            break;
        }
        if (Client->IsDisconnected()) {
            beammp_debug("client status < 0, breaking client loop");
            break;
        }

        auto res = TCPRcv(*Client);
        if (res.empty()) {
            beammp_debug("TCPRcv empty");
            DisconnectClient(Client, "TCPRcv failed");
            break;
        }
        try {
            mServer.GlobalParser(c, std::move(res), mPPSMonitor, *this, false);
        } catch (const std::exception& e) {
            beammp_warnf("Failed to receive/parse packet via TCP from client {}: {}", Client->GetID(), e.what());
            DisconnectClient(Client, "Failed to parse packet");
            break;
        }
    }

    if (auto Client = c.lock()) {
        OnDisconnect(c);
    } else {
        beammp_warn("client expired in TCPClient, should never happen");
    }
}

void TNetwork::UpdatePlayer(TClient& Client) {
    std::string Packet = ("Ss") + std::to_string(mServer.ClientCount()) + "/" + std::to_string(Application::Settings.getAsInt(Settings::Key::General_MaxPlayers)) + ":";
    mServer.ForEachClient([&](const std::weak_ptr<TClient>& ClientPtr) -> bool {
        ReadLock Lock(mServer.GetClientMutex());
        if (auto c = ClientPtr.lock()) {
            Packet += c->GetName() + ",";
        }
        return true;
    });
    Packet = Packet.substr(0, Packet.length() - 1);
    Client.EnqueuePacket(StringToVector(Packet));

    std::vector<uint8_t> PingsPacket = StringToVector("Sp");

    PingsPacket.push_back(0);

    uint8_t amount = 0;

    mServer.ForEachClient([&](const std::weak_ptr<TClient>& ClientPtr) -> bool {
        if (amount == UINT8_MAX) {
            beammp_debugf("Client ping packet overflow");
            return false;
        }
        ReadLock Lock(mServer.GetClientMutex());
        if (const auto c = ClientPtr.lock()) {
            int ID = c->GetID();
            if (ID < 0 || ID > UINT8_MAX) {
                beammp_debugf("Invalid ID found: {}", ID);
                return true;
            }
            PingsPacket.push_back(static_cast<uint8_t>(ID));
            const uint16_t ping = c->GetSelfPing();

            PingsPacket.push_back(static_cast<uint8_t>(ping));
            PingsPacket.push_back(static_cast<uint8_t>(ping >> 8));

            amount++;
        }
        return true;
    });

    PingsPacket[2] = amount;

    Client.EnqueuePacket(PingsPacket);
    //(void)Respond(Client, Packet, true);
}

static boost::system::error_code ReadSocketWithTimeout(
    boost::asio::ip::tcp::socket& socket,
    void* buffer,
    std::size_t length,
    std::chrono::steady_clock::duration timeout);

boost::system::error_code TNetwork::ReadWithTimeout(TConnection& Connection, void* Buf, size_t Len, std::chrono::steady_clock::duration Timeout) {
    return ReadWithTimeout(Connection.Socket, Buf, Len, Timeout);
}

boost::system::error_code TNetwork::ReadWithTimeout(boost::asio::ip::tcp::socket& Socket, void* Buf, size_t Len, std::chrono::steady_clock::duration Timeout) {
    return ReadSocketWithTimeout(Socket, Buf, Len, Timeout);
}

static boost::system::error_code ReadSocketWithTimeout(
    boost::asio::ip::tcp::socket& Socket,
    void* Buffer,
    std::size_t Length,
    std::chrono::steady_clock::duration Timeout) {
    namespace asio = boost::asio;
    using boost::system::error_code;

    struct TTimeoutState {
        explicit TTimeoutState(const boost::asio::any_io_executor& Executor)
            : Timer(Executor) { }

        std::mutex TimerMutex;
        asio::steady_timer Timer;
        std::promise<std::pair<error_code, std::size_t>> Promise;
        std::atomic<int> PendingOps { 1 };
        std::atomic_bool ReadDone { false };
        std::atomic_bool TimedOut { false };
        error_code ReadEc {};
        std::size_t BytesRead { 0 };
    };

    auto State = std::make_shared<TTimeoutState>(Socket.get_executor());
    auto Future = State->Promise.get_future();

    asio::async_read(
        Socket,
        asio::buffer(Buffer, Length),
        [State](error_code ec, std::size_t n) {
            {
                std::lock_guard<std::mutex> TimerLock(State->TimerMutex);
                State->ReadDone.store(true, std::memory_order_release);
                if (ec == asio::error::operation_aborted && State->TimedOut.load(std::memory_order_acquire)) {
                    State->ReadEc = asio::error::timed_out;
                    State->BytesRead = 0;
                } else {
                    State->ReadEc = ec;
                    State->BytesRead = n;
                }
                State->Timer.cancel();
            }
            if (State->PendingOps.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                State->Promise.set_value({ State->ReadEc, State->BytesRead });
            }
        });

    {
        std::lock_guard<std::mutex> TimerLock(State->TimerMutex);
        if (!State->ReadDone.load(std::memory_order_acquire)) {
            State->PendingOps.fetch_add(1, std::memory_order_acq_rel);
            State->Timer.expires_after(Timeout);
            State->Timer.async_wait(
                [State, &Socket](error_code ec) {
                    if (ec != asio::error::operation_aborted) {
                        std::lock_guard<std::mutex> InnerLock(State->TimerMutex);
                        if (!State->ReadDone.load(std::memory_order_acquire)) {
                            State->TimedOut.store(true, std::memory_order_release);
                            error_code IgnoredEc;
                            Socket.cancel(IgnoredEc);
                        }
                    }
                    if (State->PendingOps.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        State->Promise.set_value({ State->ReadEc, State->BytesRead });
                    }
                });
        }
    }

    auto [ec, NRead] = Future.get();
    return ec;
}

TEST_CASE("ReadSocketWithTimeout returns timed_out when peer sends no data") {
    TIoPollThread TimerThread;
    boost::system::error_code Ec;
    ip::tcp::socket ClientSocket(TimerThread.IoCtx());
    ip::tcp::socket ServerSocket(TimerThread.IoCtx());
    OpenLoopbackSocketPair(TimerThread.IoCtx(), ClientSocket, ServerSocket, Ec);
    REQUIRE(!Ec);

    uint8_t ReadByte = 0;
    const auto ReadEc = ReadSocketWithTimeout(ServerSocket, &ReadByte, 1, std::chrono::milliseconds(50));

    CHECK(ReadEc == error::timed_out);
}

TEST_CASE("ReadSocketWithTimeout reads small payload") {
    TIoPollThread TimerThread;
    boost::system::error_code Ec;
    ip::tcp::socket ClientSocket(TimerThread.IoCtx());
    ip::tcp::socket ServerSocket(TimerThread.IoCtx());
    OpenLoopbackSocketPair(TimerThread.IoCtx(), ClientSocket, ServerSocket, Ec);
    REQUIRE(!Ec);

    const std::array<uint8_t, 2> Sent { 'O', 'K' };
    boost::asio::write(ClientSocket, boost::asio::buffer(Sent), Ec);
    REQUIRE(!Ec);
    std::array<uint8_t, 2> Received { };
    const auto ReadEc = ReadSocketWithTimeout(ServerSocket, Received.data(), Received.size(), std::chrono::milliseconds(200));

    CHECK(!ReadEc);
    CHECK(Received == Sent);
}

TEST_CASE("ReadSocketWithTimeout reads large payload") {
    TIoPollThread TimerThread;
    boost::system::error_code Ec;
    ip::tcp::socket ClientSocket(TimerThread.IoCtx());
    ip::tcp::socket ServerSocket(TimerThread.IoCtx());
    OpenLoopbackSocketPair(TimerThread.IoCtx(), ClientSocket, ServerSocket, Ec);
    REQUIRE(!Ec);

    constexpr size_t PacketSize = 2 * 1024 * 1024;
    std::vector<uint8_t> Sent(PacketSize, uint8_t(0x7A));
    std::vector<uint8_t> Received(PacketSize);

    // Write on a separate thread: Windows loopback TCP buffers are smaller than 2 MB,
    // so a synchronous write before ReadSocketWithTimeout deadlocks.
    boost::system::error_code WriteEc;
    std::thread Writer([&]() {
        boost::asio::write(ClientSocket, boost::asio::buffer(Sent), WriteEc);
    });

    const auto ReadEc = ReadSocketWithTimeout(ServerSocket, Received.data(), Received.size(), std::chrono::seconds(5));
    if (ReadEc) {
        // Close only ServerSocket (peer side) to unblock Writer without racing on ClientSocket.
        boost::system::error_code CloseEc;
        ServerSocket.shutdown(socket_base::shutdown_both, CloseEc);
        ServerSocket.close(CloseEc);
    }
    Writer.join();

    CHECK(!ReadEc);
    REQUIRE(!WriteEc);
    CHECK(Received == Sent);
}

TEST_CASE("ReadSocketWithTimeout can timeout then retry successfully") {
    TIoPollThread TimerThread;
    boost::system::error_code Ec;
    ip::tcp::socket ClientSocket(TimerThread.IoCtx());
    ip::tcp::socket ServerSocket(TimerThread.IoCtx());
    OpenLoopbackSocketPair(TimerThread.IoCtx(), ClientSocket, ServerSocket, Ec);
    REQUIRE(!Ec);

    uint8_t Received = 0;
    CHECK(ReadSocketWithTimeout(ServerSocket, &Received, 1, std::chrono::milliseconds(20)) == error::timed_out);

    const uint8_t Sent = 0x42;
    boost::asio::write(ClientSocket, boost::asio::buffer(&Sent, 1), Ec);
    REQUIRE(!Ec);
    const auto ReadEc = ReadSocketWithTimeout(ServerSocket, &Received, 1, std::chrono::milliseconds(200));

    CHECK(!ReadEc);
    CHECK(Received == Sent);
}

void TNetwork::OnDisconnect(const std::weak_ptr<TClient>& ClientPtr) {
    auto LockedClientPtr = ClientPtr.lock();
    if (!LockedClientPtr) {
        beammp_warn("Client expired in OnDisconnect, this is unexpected");
        return;
    }
    TClient& c = *LockedClientPtr;
    beammp_info(c.GetName() + (" Connection Terminated"));
    std::string Packet;
    TClient::TSetOfVehicleData VehicleData;
    { // Vehicle Data Lock Scope
        auto LockedData = c.GetAllCars();
        VehicleData = *LockedData.VehicleData;
    } // End Vehicle Data Lock Scope
    for (auto& v : VehicleData) {
        LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onVehicleDeleted", "", c.GetID(), v.ID()));
        Packet = "Od:" + std::to_string(c.GetID()) + "-" + std::to_string(v.ID());
        SendToAll(&c, StringToVector(Packet), false, true);
    }
    Packet = ("L") + c.GetName() + (" left the server!");
    SendToAll(&c, StringToVector(Packet), false, true);
    Packet.clear();
    auto Futures = LuaAPI::MP::Engine->TriggerEvent("onPlayerDisconnect", "", c.GetID());
    LuaAPI::MP::Engine->WaitForAll(Futures);
    DisconnectClient(c, "Already Disconnected (OnDisconnect)");
    UnregisterClientId(c.GetID(), &c);
    mServer.RemoveClient(ClientPtr);
}

int TNetwork::OpenID(const std::shared_ptr<TClient>& Client) {
    std::unique_lock OpenIDLock(mOpenIDMutex);
    int ID = 0;
    bool found;
    do {
        found = true;
        mServer.ForEachClient([&](const std::weak_ptr<TClient>& ClientPtr) -> bool {
            ReadLock Lock(mServer.GetClientMutex());
            if (auto c = ClientPtr.lock()) {
                if (c->GetID() == ID) {
                    found = false;
                    ID++;
                }
            }
            return true;
        });
    } while (!found && ID < 255);
    if (ID >= 255) {
        beammp_warn("Cannot assign client ID: maximum of 255 concurrent client IDs reached");
        return -1;
    }
    if (Client) {
        Client->SetID(ID);
        RegisterClientId(ID, Client);
    }
    return ID;
}

void TNetwork::OnConnect(const std::weak_ptr<TClient>& c) {
    auto LockedClient = c.lock();
    if (!LockedClient) {
        return;
    }
    beammp_info("Client connected");
    std::vector<unsigned char> buf(64);
    int ret = RAND_bytes(buf.data(), static_cast<int>(buf.size()));
    if (ret != 1) {
        unsigned long error = ERR_get_error();
        beammp_errorf("RAND_bytes failed with error code {}", error);
        DisconnectClient(*LockedClient, "Internal authentication error (RAND_bytes failed)");
        return;
    }
    // Set UDP handshake magic before registering client ID for defense-in-depth.
    LockedClient->SetMagic(buf);

    if (OpenID(LockedClient) < 0) {
        ClientKick(*LockedClient, "Server full (maximum concurrent client IDs reached)");
        return;
    }
    beammp_info("Assigned ID " + std::to_string(LockedClient->GetID()) + " to " + LockedClient->GetName());
    LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onPlayerConnecting", "", LockedClient->GetID()));
    SyncResources(*LockedClient);
    if (LockedClient->IsDisconnected())
        return;
    buf.insert(buf.begin(), 'U');
    (void)Respond(*LockedClient, buf, true);
    (void)Respond(*LockedClient, StringToVector("M" + Application::Settings.getAsString(Settings::Key::General_Map)), true); // Send the Map on connect
    beammp_info(LockedClient->GetName() + " : Connected");
    LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onPlayerJoining", "", LockedClient->GetID()));
}

void TNetwork::SyncResources(TClient& c) {
    if (!TCPSend(c, StringToVector("P" + std::to_string(c.GetID())))) {
        // TODO handle
    }
    std::vector<uint8_t> Data;
    while (!c.IsDisconnected()) {
        Data = TCPRcv(c);
        if (Data.empty()) {
            DisconnectClient(c, "TCPRcv failed during resource sync");
            break;
        }
        constexpr std::string_view Done = "Done";
        if (std::equal(Data.begin(), Data.end(), Done.begin(), Done.end()))
            break;
        Parse(c, Data);
    }
}

void TNetwork::Parse(TClient& c, const std::vector<uint8_t>& Packet) {
    if (Packet.empty())
        return;
    char Code = Packet.at(0), SubCode = 0;
    if (Packet.size() > 1)
        SubCode = Packet.at(1);
    switch (Code) {
    case 'f':
        SendFile(c, std::string(reinterpret_cast<const char*>(Packet.data() + 1), Packet.size() - 1));
        return;
    case 'S':
        if (SubCode == 'R') {
            beammp_debug("Sending Mod Info");
            std::string ToSend = mResourceManager.GetMods().dump();
            beammp_debugf("Mod Info: {}", ToSend);
            if (!TCPSend(c, StringToVector(ToSend))) {
                ClientKick(c, "TCP Send 'SY' failed");
                return;
            }
        }
        return;
    default:
        return;
    }
}

void TNetwork::SendFile(TClient& c, const std::string& UnsafeName) {
    bool validName = !UnsafeName.empty();
    if (validName) {
        for (char ch : UnsafeName) {
            const unsigned char uch = static_cast<unsigned char>(ch);
            if (ch == '/' || ch == '\\' || uch < 0x20 || uch == 0x7F) {
                validName = false;
                break;
            }
        }
    }
    const fs::path unsafePath(UnsafeName);
    if (!validName || !unsafePath.has_filename() || unsafePath.filename().string() != UnsafeName) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warn("File " + UnsafeName + " is not a valid filename!");
        return;
    }

    const std::string FileName = unsafePath.filename().string();
    std::string matchedName;
    bool foundInMods = false;
    bool isProtected = false;
    for (const auto& mod : mResourceManager.GetMods()) {
        if (!mod.is_object() || !mod.contains("file_name") || !mod["file_name"].is_string()) {
            continue;
        }
        const std::string modName = mod["file_name"].get<std::string>();
#if defined(BEAMMP_WINDOWS)
        const bool match = (LowerString(modName) == LowerString(FileName));
#else
        const bool match = (modName == FileName);
#endif
        if (match) {
            foundInMods = true;
            matchedName = modName;
            isProtected = mod.contains("protected") && mod["protected"].is_boolean() && mod["protected"].get<bool>();
            break;
        }
    }

    if (!foundInMods) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warn("Client requested unlisted file " + UnsafeName);
        return;
    }

    if (isProtected) {
        beammp_warn("Client tried to access protected file " + UnsafeName);
        DisconnectClient(c, "Mod is protected thus cannot be downloaded");
        return;
    }

    const fs::path clientDir = fs::path(Application::Settings.getAsString(Settings::Key::General_ResourceFolder)) / "Client";
    const fs::path fullPath = clientDir / matchedName;
    std::error_code ec;
    if (!fs::is_regular_file(fullPath, ec) || ec) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warn("File " + UnsafeName + " could not be accessed!");
        return;
    }

    const fs::path canonicalClientDir = fs::weakly_canonical(clientDir, ec);
    if (ec) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warnf("Failed to resolve client resource directory: {}", ec.message());
        return;
    }
    const fs::path canonicalFullPath = fs::weakly_canonical(fullPath, ec);
    if (ec) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warn("File " + UnsafeName + " could not be canonicalized!");
        return;
    }

    auto dirIt = canonicalClientDir.begin();
    auto fileIt = canonicalFullPath.begin();
    bool isInside = true;
    for (; dirIt != canonicalClientDir.end(); ++dirIt, ++fileIt) {
        if (fileIt == canonicalFullPath.end() || *fileIt != *dirIt) {
            isInside = false;
            break;
        }
    }
    if (!isInside || fileIt == canonicalFullPath.end() || canonicalFullPath == canonicalClientDir) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warn("Blocked file download outside Client directory: " + UnsafeName);
        return;
    }

    const auto fileSizeRaw = fs::file_size(canonicalFullPath, ec);
    if (ec) {
        if (!TCPSend(c, StringToVector("CO"))) {
            // TODO: handle
        }
        beammp_warn("File " + UnsafeName + " size could not be read!");
        return;
    }

    if (!TCPSend(c, StringToVector("AG"))) {
        return;
    }

    SendFileToClient(c, static_cast<size_t>(fileSizeRaw), canonicalFullPath.string());
}

#if defined(BEAMMP_LINUX)
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/sendfile.h>
#include <unistd.h>
#endif
void TNetwork::SendFileToClient(TClient& c, size_t Size, const std::string& Name) {
    TScopedTimer timer(fmt::format("Download of '{}' for client {}", Name, c.GetID()));
#if defined(BEAMMP_LINUX)
    // on linux, we can use sendfile(2)!
    int fd = ::open(Name.c_str(), O_RDONLY);
    if (fd < 0) {
        beammp_errorf("Failed to open mod '{}' for sending, error: {}", Name, std::strerror(errno));
        DisconnectClient(c, "Failed to open mod during download");
        return;
    }

    const auto ToSendTotal = Size;
    size_t TotalSent = 0;
    const char* failReason = nullptr;
    {
        std::lock_guard<std::mutex> SendLock(c.TCPSendMutex());
        if (c.IsDisconnected()) {
            ::close(fd);
            return;
        }
        // native handle, needed in order to make native syscalls with it
        int socket = c.GetTCPSock().native_handle();
        while (TotalSent < ToSendTotal) {
            if (c.IsDisconnected() || Application::IsShuttingDown()) {
                failReason = "Download aborted during disconnect/shutdown";
                break;
            }
            off_t SysOffset = off_t(TotalSent);
            const ssize_t SentNow = sendfile(socket, fd, &SysOffset, ToSendTotal - TotalSent);
            if (SentNow > 0) {
                TotalSent += size_t(SentNow);
                c.UpdatePingTime();
                continue;
            }
            if (SentNow == 0) {
                beammp_errorf("Failed to send mod '{}' to client {}: sendfile returned 0 before all bytes were sent", Name, c.GetID());
                failReason = "sendfile returned 0 during mod download";
                break;
            }

            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN
#if EWOULDBLOCK != EAGAIN
                || errno == EWOULDBLOCK
#endif
            ) {
                if (c.IsDisconnected() || Application::IsShuttingDown()) {
                    failReason = "Download aborted during disconnect/shutdown";
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }

            beammp_errorf("Failed to send mod '{}' to client {}: {}", Name, c.GetID(), std::strerror(errno));
            failReason = "sendfile failed during mod download";
            break;
        }
    }
    ::close(fd);
    if (failReason != nullptr) {
        DisconnectClient(c, failReason);
    }

#else
    std::ifstream f(Name.c_str(), std::ios::binary);
    if (!f.is_open()) {
        beammp_errorf("Failed to open mod '{}' for sending: {}", Name, GetPlatformAgnosticErrorString());
        DisconnectClient(c, "Failed to open mod during download");
        return;
    }
    if (Size == 0) {
        return;
    }
    constexpr size_t Split = 1024 * 1024;
    std::vector<uint8_t> Data(Size > Split ? Split : Size);
    boost::asio::ip::tcp::socket* TCPSock = &c.GetTCPSock();
    size_t Sent = 0;
    while (!c.IsDisconnected() && Sent < Size) {
        const size_t Diff = Size - Sent;
        const size_t ToRead = Diff > Split ? Split : Diff;
        f.read(reinterpret_cast<char*>(Data.data()), static_cast<std::streamsize>(ToRead));
        const std::streamsize BytesRead = f.gcount();
        if (BytesRead <= 0) {
            beammp_errorf("Failed to read mod '{}' while sending to client {} (sent {}/{})", Name, c.GetID(), Sent, Size);
            DisconnectClient(c, "Mod file read failed during download");
            break;
        }
        if (!TCPSendRaw(c, *TCPSock, Data.data(), static_cast<size_t>(BytesRead))) {
            if (!c.IsDisconnected())
                DisconnectClient(c, "TCPSendRaw failed in mod download");
            break;
        }
        Sent += static_cast<size_t>(BytesRead);
    }
#endif
}

bool TNetwork::TCPSendRaw(TClient& C, boost::asio::ip::tcp::socket& socket, const uint8_t* Data, size_t Size) {
    boost::system::error_code ec;
    {
        std::lock_guard<std::mutex> SendLock(C.TCPSendMutex());
        if (C.IsDisconnected()) {
            return false;
        }
        boost::asio::write(socket, boost::asio::buffer(Data, Size), ec);
    }
    if (ec) {
        beammp_errorf("Failed to send raw data to client: {}", ec.message());
        return false;
    }
    C.UpdatePingTime();
    return true;
}

bool TNetwork::SendLarge(TClient& c, std::vector<uint8_t> Data, bool isSync) {
    if (Data.size() > 400) {
        CompressProperly(Data);
    }
    return TCPSend(c, Data, isSync);
}

bool TNetwork::Respond(TClient& c, const std::vector<uint8_t>& MSG, bool Rel, bool isSync) {
    if (MSG.empty()) {
        return false;
    }
    char C = MSG.at(0);
    if (Rel || C == 'W' || C == 'Y' || C == 'V' || C == 'E' || (C != 'u' && compressBound(MSG.size()) > 1024) || (C == 'u' && MSG.size() > 1200)) {
        if (C == 'O' || C == 'T' || MSG.size() > 1000) {
            return SendLarge(c, MSG, isSync);
        } else {
            return TCPSend(c, MSG, isSync);
        }
    } else {
        return UDPSend(c, MSG);
    }
}

bool TNetwork::SyncClient(const std::weak_ptr<TClient>& c) {
    auto LockedClient = c.lock();
    if (!LockedClient) {
        return false;
    }
    if (LockedClient->IsSynced())
        return true;
    // Syncing, later set isSynced
    // after syncing is done, we apply all packets they missed
    if (!Respond(*LockedClient, StringToVector("Sn" + LockedClient->GetName()), true)) {
        return false;
    }
    // ignore error
    (void)SendToAll(LockedClient.get(), StringToVector("JWelcome " + LockedClient->GetName() + "!"), false, true);

    LuaAPI::MP::Engine->ReportErrors(LuaAPI::MP::Engine->TriggerEvent("onPlayerJoin", "", LockedClient->GetID()));
    LockedClient->SetIsSyncing(true);
    bool Return = false;
    bool res = true;
    mServer.ForEachClient([&](const std::weak_ptr<TClient>& ClientPtr) -> bool {
        std::shared_ptr<TClient> client;
        {
            ReadLock Lock(mServer.GetClientMutex());
            if (auto Locked = ClientPtr.lock()) {
                client = std::move(Locked);
            } else
                return true;
        }
        TClient::TSetOfVehicleData VehicleData;
        { // Vehicle Data Lock Scope
            auto LockedData = client->GetAllCars();
            VehicleData = *LockedData.VehicleData;
        } // End Vehicle Data Lock Scope
        if (client != LockedClient) {
            for (auto& v : VehicleData) {
                if (LockedClient->IsDisconnected()) {
                    Return = true;
                    res = false;
                    return false;
                }
                res = Respond(*LockedClient, StringToVector(v.DataAsPacket(client->GetRoles(), client->GetName(), client->GetID())), true, true);
                if (!res) {
                    Return = true;
                    return false;
                }
            }
        }

        return true;
    });
    if (Return) {
        LockedClient->SetIsSyncing(false);
        return res;
    }
    // Set IsSynced BEFORE clearing IsSyncing so Looper never sees an unsynced gap.
    LockedClient->SetIsSynced(true);
    LockedClient->SetIsSyncing(false);
    beammp_info(LockedClient->GetName() + (" is now synced!"));
    return true;
}

void TNetwork::SendToAll(TClient* c, const std::vector<uint8_t>& Data, bool Self, bool Rel) {
    if (Data.empty()) {
        return;
    }
    if (!Self)
        beammp_assert(c);
    char C = Data.at(0);
    const bool isReliable = Rel || C == 'W' || C == 'Y' || C == 'V' || C == 'E'
        || (C != 'u' && compressBound(Data.size()) > 1024)
        || (C == 'u' && Data.size() > 1200);
    const bool shouldCompressTcp = isReliable && (C == 'O' || C == 'T' || Data.size() > 1000) && Data.size() > 400;
    std::vector<uint8_t> CompressedData;
    if (shouldCompressTcp) {
        CompressedData = Data;
        CompressProperly(CompressedData);
    }
    bool ret = true;
    mServer.ForEachClient([&](std::weak_ptr<TClient> ClientPtr) -> bool {
        std::shared_ptr<TClient> Client { nullptr };
        {
            ReadLock Lock(mServer.GetClientMutex());
            if (auto Locked = ClientPtr.lock()) {
                Client = std::move(Locked);
            } else {
                return true;
            }
        }
        if (Self || Client.get() != c) {
            if (Client->IsSynced() || Client->IsSyncing()) {
                if (isReliable) {
                    Client->EnqueuePacket(shouldCompressTcp ? CompressedData : Data);
                } else {
                    ret = UDPSend(*Client, Data);
                }
            }
        }
        return true;
    });
    if (!ret) {
        // TODO: handle
    }
    return;
}

bool TNetwork::UDPSend(TClient& Client, const std::vector<uint8_t>& Data) {
    if (!Client.IsUDPConnected() || Client.IsDisconnected()) {
        // this can happen if we try to send a packet to a client that is either
        // 1. not yet fully connected, or
        // 2. disconnected and not yet fully removed
        // this is fine can can be ignored :^)
        return true;
    }
    const auto Addr = Client.GetUDPAddr();
    std::vector<uint8_t> CompressedStorage;
    const std::vector<uint8_t>* Payload = &Data;
    if (Data.size() > 400) {
        CompressedStorage = Data;
        CompressProperly(CompressedStorage);
        Payload = &CompressedStorage;
    }
    boost::system::error_code ec;
    {
        std::lock_guard<std::mutex> SendLock(mUDPSendMutex);
        if (Application::IsShuttingDown() || !mUDPSock.is_open()) {
            return false;
        }
        mUDPSock.send_to(boost::asio::buffer(*Payload), Addr, 0, ec);
    }
    if (ec) {
        if (IsTransientUdpSendError(ec)) {
            const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
            int64_t lastMs = mLastUdpWarnMs.load(std::memory_order_relaxed);
            if (nowMs - lastMs >= 5000 && mLastUdpWarnMs.compare_exchange_strong(lastMs, nowMs, std::memory_order_relaxed)) {
                const uint64_t suppressed = mSuppressedUdpWarns.exchange(0, std::memory_order_relaxed);
                if (suppressed > 0) {
                    beammp_warnf("Transient UDP sendto() error for client {}: {} ({} similar errors suppressed)", Client.GetID(), ec.message(), suppressed);
                } else {
                    beammp_warnf("Transient UDP sendto() error for client {}: {}", Client.GetID(), ec.message());
                }
            } else {
                mSuppressedUdpWarns.fetch_add(1, std::memory_order_relaxed);
            }
            return false;
        }
        beammp_debugf("UDP sendto() failed: {}", ec.message());
        if (!Client.IsDisconnected())
            DisconnectClient(Client, "UDP send failed");
        return false;
    }
    return true;
}

std::vector<uint8_t> TNetwork::UDPRcvFromClient(boost::asio::ip::udp::endpoint& ClientEndpoint) {
    std::array<char, 2048> Ret { };
    boost::system::error_code ec;
    const auto Rcv = mUDPSock.receive_from(boost::asio::mutable_buffer(Ret.data(), Ret.size()), ClientEndpoint, 0, ec);
    if (ec) {
        if (Application::IsShuttingDown()
            || ec == boost::asio::error::would_block
            || ec == boost::asio::error::try_again) {
            return { };
        }
        const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        int64_t lastMs = mLastUdpRcvWarnMs.load(std::memory_order_relaxed);
        if (nowMs - lastMs >= 5000 && mLastUdpRcvWarnMs.compare_exchange_strong(lastMs, nowMs, std::memory_order_relaxed)) {
            const uint64_t suppressed = mSuppressedUdpRcvWarns.exchange(0, std::memory_order_relaxed);
            if (suppressed > 0) {
                beammp_errorf("UDP recvfrom() failed: {} ({} similar errors suppressed)", ec.message(), suppressed);
            } else {
                beammp_errorf("UDP recvfrom() failed: {}", ec.message());
            }
        } else {
            mSuppressedUdpRcvWarns.fetch_add(1, std::memory_order_relaxed);
        }
        return { };
    }
    beammp_assert(Rcv <= Ret.size());
    return std::vector<uint8_t>(Ret.begin(), Ret.begin() + Rcv);
}

TEST_CASE("SHA-256 challenge-response helper") {
    constexpr std::string_view kNonce = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    constexpr std::string_view kExpected = "d7503a5eb6aecdaa0ff245b2d13ce5693c0e9a3e64d46f5fd6b10bee681d01c1";
    const std::string got = ComputeChallengeResponseHex(kNonce, "secret");
    CHECK_EQ(got, kExpected);
    CHECK(IsLowerHex64(got));
    CHECK(VerifyChallengeResponse(kNonce, "secret", got));
    CHECK_FALSE(VerifyChallengeResponse(kNonce, "wrong", got));
    CHECK_FALSE(VerifyChallengeResponse(kNonce, "secret", "D7503A5EB6AECDAA0FF245B2D13CE5693C0E9A3E64D46F5FD6B10BEE681D01C1"));
    CHECK_FALSE(VerifyChallengeResponse(kNonce, "secret", ""));
    CHECK_FALSE(VerifyChallengeResponse("short", "secret", got));
}

TEST_CASE("AuthRateLimiter enforces threshold, cooldown, reset, and bound") {
    AuthRateLimiter limiter(5, std::chrono::seconds(60), std::chrono::seconds(60), 4);
    const auto t0 = AuthRateLimiter::Clock::now();

    CHECK_FALSE(limiter.CheckBlocked("1.2.3.4", t0).has_value());
    for (int i = 0; i < 4; ++i) {
        CHECK_FALSE(limiter.RecordFailure("1.2.3.4", t0 + std::chrono::seconds(i)).has_value());
    }
    // 5th failure triggers 60s cooldown
    const auto blocked = limiter.RecordFailure("1.2.3.4", t0 + std::chrono::seconds(10));
    REQUIRE(blocked.has_value());
    CHECK_EQ(blocked->count(), 60);

    // Still blocked 30s later; unrelated IP is unaffected
    const auto rem = limiter.CheckBlocked("1.2.3.4", t0 + std::chrono::seconds(40));
    REQUIRE(rem.has_value());
    CHECK_EQ(rem->count(), 30);
    CHECK_FALSE(limiter.CheckBlocked("5.6.7.8", t0 + std::chrono::seconds(40)).has_value());

    // After cooldown expires, IP is unblocked
    CHECK_FALSE(limiter.CheckBlocked("1.2.3.4", t0 + std::chrono::seconds(70)).has_value());

    // Reset clears failures
    (void)limiter.RecordFailure("9.9.9.9", t0);
    limiter.Reset("9.9.9.9");
    CHECK_FALSE(limiter.CheckBlocked("9.9.9.9", t0).has_value());

    // Bounded map never exceeds maxEntries (4)
    for (int i = 0; i < 20; ++i) {
        (void)limiter.RecordFailure("10.0.0." + std::to_string(i), t0 + std::chrono::seconds(i));
    }
    CHECK_LE(limiter.EntryCount(), size_t(4));
}
