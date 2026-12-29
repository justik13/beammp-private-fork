/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "Network/network.hpp"
#include "Utils.h"
#include <memory>
#include <zlib.h>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#elif defined(__linux__)
#include "linuxfixes.h"
#include <arpa/inet.h>
#include <cstring>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "Logger.h"
#include "Options.h"
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

std::atomic<int64_t> PingStartNs { 0 };
static std::atomic<uint64_t> gAutoPingGen { 0 };
static std::atomic<bool> gAutoPingStop { false };
std::atomic<bool> GConnected { false };
std::atomic<bool> CServer { true };
static std::mutex gGameSockMutex;
static SOCKET CSocket = INVALID_SOCKET;
static SOCKET GSocket = INVALID_SOCKET;
static std::mutex gMagicMutex;
static std::string gMagic;
extern std::mutex UDPSendMutex;

std::string GetMagic() {
    std::lock_guard lock(gMagicMutex);
    return gMagic;
}

void SetMagic(const std::string& val) {
    std::lock_guard lock(gMagicMutex);
    gMagic = val;
}

int KillSocket(uint64_t Dead) {
    if (Dead == static_cast<uint64_t>(INVALID_SOCKET)) {
        debug("Kill socket got INVALID_SOCKET returning...");
        return 0;
    }
    shutdown(static_cast<SOCKET>(Dead), SD_BOTH);
    int a = closesocket(static_cast<SOCKET>(Dead));
    if (a != 0) {
        warn("Failed to close socket!");
    }
    return a;
}

void GameSend(std::string_view Data) {
    if (!GConnected.load()) {
        debug("Tried to call GameSend but socket was not connected. Data: " + std::string(Data));
        return;
    }
    static std::mutex Lock;
    std::scoped_lock Guard(Lock);
    SOCKET sock = INVALID_SOCKET;
    {
        std::lock_guard sockLock(gGameSockMutex);
        sock = CSocket;
    }
    if (sock == INVALID_SOCKET) {
        return;
    }
    auto ToSend = Utils::PrependHeader<std::string_view>(Data);
    if (!Utils::SendExact(sock, ToSend.data(), ToSend.size())) {
        error("(Game) send failed with error: " + std::to_string(WSAGetLastError()));
    }
}

void ServerSend(std::string Data, bool Rel) {
    if (Terminate.load() || Data.empty())
        return;
    char C = Data.at(0);
    bool Ack = false;
    int DLen = int(Data.length());
    if (C == 'Z' && DLen > 1400) {
        warn("Large Z packet (" + std::to_string(DLen) + " bytes), exceeds safe UDP MTU");
    }
    if (DLen > 3 || C == 'O' || C == 'T') {
        if (C == 'O' || C == 'T')
            Ack = true;
        if (C == 'N' || C == 'W' || C == 'Y' || C == 'V' || C == 'E' || C == 'C' || C == 't')
            Rel = true;
    }
    if (C == 'u' && DLen > 1200) {
        Rel = true;
    }
    if (C != 'u' && C != 'Z' && compressBound(Data.size()) > 1024) {
        Rel = true;
    }
    if (Ack || Rel) {
        if (Ack || DLen > 1000)
            SendLarge(Data);
        else
            TCPSend(Data, TCPSock.load());
    } else
        UDPSend(Data);

    if (DLen > 1000) {
        debug("(Launcher->Server) Bytes sent: " + std::to_string(Data.length()) + " : "
            + Data.substr(0, 10)
            + Data.substr(Data.length() - 10));
    }
}

void NetReset() {
    gAutoPingStop.store(true);
    ++gAutoPingGen;
    TCPTerminate.store(false);
    GConnected.store(false);
    Terminate.store(false);
    SetUlStatus("Ulstart");
    SetMStatus(" ");
    {
        std::scoped_lock udpLock(UDPSendMutex);
        SOCKET deadUdp = static_cast<SOCKET>(UDPSock.exchange(static_cast<uint64_t>(INVALID_SOCKET)));
        if (deadUdp != INVALID_SOCKET) {
            debug("Terminating UDP Socket: " + std::to_string(deadUdp));
            KillSocket(deadUdp);
        }
    }
    SOCKET deadTcp = static_cast<SOCKET>(TCPSock.exchange(static_cast<uint64_t>(INVALID_SOCKET)));
    if (deadTcp != INVALID_SOCKET) {
        debug("Terminating TCP Socket: " + std::to_string(deadTcp));
        KillSocket(deadTcp);
    }
    SOCKET deadGSock = INVALID_SOCKET;
    SOCKET deadCSock = INVALID_SOCKET;
    {
        std::lock_guard sockLock(gGameSockMutex);
        deadGSock = GSocket;
        GSocket = INVALID_SOCKET;
        deadCSock = CSocket;
        CSocket = INVALID_SOCKET;
    }
    if (deadCSock != INVALID_SOCKET) {
        debug("Terminating Game CSocket: " + std::to_string(deadCSock));
        KillSocket(deadCSock);
    }
    if (deadGSock != INVALID_SOCKET) {
        debug("Terminating GTCP Socket: " + std::to_string(deadGSock));
        KillSocket(deadGSock);
    }
}

SOCKET SetupListener() {
    {
        std::lock_guard sockLock(gGameSockMutex);
        if (GSocket != INVALID_SOCKET)
            return GSocket;
    }
    if (options.port >= 65535) {
        error("(Proxy) invalid port for listener (port + 1 overflow): " + std::to_string(options.port));
        return INVALID_SOCKET;
    }
    struct addrinfo* result = nullptr;
    struct addrinfo hints { };
    int iRes;
#ifdef _WIN32
    WSADATA wsaData;
    iRes = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (iRes != 0) {
        error("(Proxy) WSAStartup failed with error: " + std::to_string(iRes));
        return INVALID_SOCKET;
    }
#endif

    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    iRes = getaddrinfo("127.0.0.1", std::to_string(options.port + 1).c_str(), &hints, &result);
    if (iRes != 0 || result == nullptr) {
        error("(Proxy) info failed with error: " + std::to_string(iRes));
        WSACleanup();
        return INVALID_SOCKET;
    }
    SOCKET lsock = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (lsock == INVALID_SOCKET) {
        error("(Proxy) socket failed with error: " + std::to_string(WSAGetLastError()));
        freeaddrinfo(result);
        WSACleanup();
        return INVALID_SOCKET;
    }
    iRes = bind(lsock, result->ai_addr, (int)result->ai_addrlen);
    freeaddrinfo(result);
    if (iRes == SOCKET_ERROR) {
        error("(Proxy) bind failed with error: " + std::to_string(WSAGetLastError()));
        KillSocket(lsock);
        WSACleanup();
        return INVALID_SOCKET;
    }
    iRes = listen(lsock, SOMAXCONN);
    if (iRes == SOCKET_ERROR) {
        error("(Proxy) listen failed with error: " + std::to_string(WSAGetLastError()));
        KillSocket(lsock);
        WSACleanup();
        return INVALID_SOCKET;
    }
    std::lock_guard sockLock(gGameSockMutex);
    GSocket = lsock;
    return GSocket;
}
void AutoPing(uint64_t myGen) {
    while (!Terminate.load() && !gAutoPingStop.load() && gAutoPingGen.load() == myGen) {
        PingStartNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        ServerSend("p", false);
        for (int i = 0; i < 10; ++i) {
            if (Terminate.load() || gAutoPingStop.load() || gAutoPingGen.load() != myGen) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}
std::atomic<int> ClientID { -1 };
void ParserAsync(std::string_view Data) {
    if (Data.empty())
        return;
    char Code = Data.at(0);
    switch (Code) {
    case 'p': {
        int64_t pingEndNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t pingStartNs = PingStartNs.load();
        if (pingStartNs <= 0 || pingStartNs > pingEndNs)
            ping.store(0);
        else
            ping.store(int((pingEndNs - pingStartNs) / 1000000LL));
        return;
    }
    case 'M':
        SetMStatus(std::string(Data));
        SetUlStatus("Uldone");
        return;
    case 'U':
        SetMagic(std::string(Data.substr(1)));
        TriggerMagicSend();
        return;
    default:
        break;
    }
    GameSend(Data);
}
void ServerParser(std::string_view Data) {
    ParserAsync(Data);
}
void NetMain(const std::string& IP, int Port) {
    gAutoPingStop.store(false);
    const uint64_t pingGen = ++gAutoPingGen;
    std::thread Ping(AutoPing, pingGen);
    UDPClientMain(IP, Port);
    gAutoPingStop.store(true);
    if (gAutoPingGen.load() == pingGen) {
        ++gAutoPingGen;
    }
    CServer.store(true);
    Terminate.store(true);
    if (Ping.joinable()) {
        Ping.join();
    }
    info("Connection Terminated!");
}
void TCPGameServer(const std::string& IP, int Port) {
    SOCKET listenSock = SetupListener();
    std::unique_ptr<std::thread> ClientThread {};
    std::unique_ptr<std::thread> NetMainThread {};
    while (!TCPTerminate.load() && listenSock != INVALID_SOCKET) {
        debug("MAIN LOOP OF GAME SERVER");
        GConnected.store(false);
        if (!CServer.load()) {
            warn("Connection still alive terminating");
            NetReset();
            TCPTerminate.store(true);
            Terminate.store(true);
            break;
        }
        if (CServer.load()) {
            if (ClientThread && ClientThread->joinable()) {
                ClientThread->join();
            }
            ClientThread = std::make_unique<std::thread>(TCPClientMain, IP, Port);
        }
        SOCKET clientSock = accept(listenSock, nullptr, nullptr);
        if (clientSock == INVALID_SOCKET) {
            debug("(Proxy) accept failed with error: " + std::to_string(WSAGetLastError()));
            break;
        }
        {
            std::lock_guard sockLock(gGameSockMutex);
            CSocket = clientSock;
        }
        debug("(Proxy) Game Connected!");
        GConnected.store(true);
        if (CServer.load()) {
            if (NetMainThread && NetMainThread->joinable()) {
                NetMainThread->join();
            }
            NetMainThread = std::make_unique<std::thread>(NetMain, IP, Port);
            CServer.store(false);
        }
        std::vector<char> data {};

        do {
            try {
                Utils::ReceiveFromGame(clientSock, data);
                ServerSend(std::string(data.data(), data.size()), false);
            } catch (const std::exception& e) {
                error(std::string("Error while receiving from game on proxy: ") + e.what());
                break;
            }
        } while (!TCPTerminate.load());
        debug("(Proxy) Connection closing");
    }
    TCPTerminate.store(true);
    GConnected.store(false);
    Terminate.store(true);
    if (ClientThread && ClientThread->joinable()) {
        debug("Waiting for client thread");
        ClientThread->join();
        debug("Client thread done");
    }
    if (NetMainThread && NetMainThread->joinable()) {
        debug("Waiting for net main thread");
        NetMainThread->join();
        debug("Net main thread done");
    }
    SOCKET deadCSock = INVALID_SOCKET;
    SOCKET deadGSock = INVALID_SOCKET;
    {
        std::lock_guard sockLock(gGameSockMutex);
        deadCSock = CSocket;
        CSocket = INVALID_SOCKET;
        deadGSock = GSocket;
        GSocket = INVALID_SOCKET;
    }
    if (deadCSock != INVALID_SOCKET) {
        KillSocket(deadCSock);
    }
    if (deadGSock != INVALID_SOCKET) {
        KillSocket(deadGSock);
    }
    debug("END OF GAME SERVER");
}
