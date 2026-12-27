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
bool GConnected = false;
bool CServer = true;
SOCKET CSocket = -1;
SOCKET GSocket = -1;
std::string magic;

int KillSocket(uint64_t Dead) {
    if (Dead == (SOCKET)-1) {
        debug("Kill socket got -1 returning...");
        return 0;
    }
    shutdown(Dead, SD_BOTH);
    int a = closesocket(Dead);
    if (a != 0) {
        warn("Failed to close socket!");
    }
    return a;
}

void GameSend(std::string_view Data) {
    if (!GConnected) {
        debug("Tried to call GameSend but socket was not connected. Data: " + std::string(Data));
        return;
    }
    static std::mutex Lock;
    std::scoped_lock Guard(Lock);
    auto ToSend = Utils::PrependHeader<std::string_view>(Data);
    auto Result = send(CSocket, ToSend.data(), ToSend.size(), 0);
    if (Result < 0) {
        error("(Game) send failed with error: " + std::to_string(WSAGetLastError()));
    }
}

void ServerSend(std::string Data, bool Rel) {
    if (Terminate || Data.empty())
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
            TCPSend(Data, TCPSock);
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
    TCPTerminate = false;
    GConnected = false;
    Terminate = false;
    SetUlStatus("Ulstart");
    MStatus = " ";
    SOCKET deadUdp = static_cast<SOCKET>(UDPSock.exchange(static_cast<uint64_t>(-1)));
    if (deadUdp != static_cast<SOCKET>(-1)) {
        debug("Terminating UDP Socket: " + std::to_string(deadUdp));
        KillSocket(deadUdp);
    }
    if (TCPSock != (SOCKET)(-1)) {
        debug("Terminating TCP Socket: " + std::to_string(TCPSock));
        KillSocket(TCPSock);
    }
    TCPSock = -1;
    if (GSocket != (SOCKET)(-1)) {
        debug("Terminating GTCP Socket: " + std::to_string(GSocket));
        KillSocket(GSocket);
    }
    GSocket = -1;
}

SOCKET SetupListener() {
    if (GSocket != -1)
        return GSocket;
    struct addrinfo* result = nullptr;
    struct addrinfo hints { };
    int iRes;
#ifdef _WIN32
    WSADATA wsaData;
    iRes = WSAStartup(514, &wsaData); // 2.2
    if (iRes != 0) {
        error("(Proxy) WSAStartup failed with error: " + std::to_string(iRes));
        return -1;
    }
#endif

    ZeroMemory(&hints, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;
    iRes = getaddrinfo(nullptr, std::to_string(options.port + 1).c_str(), &hints, &result);
    if (iRes != 0 || result == nullptr) {
        error("(Proxy) info failed with error: " + std::to_string(iRes));
        WSACleanup();
        return -1;
    }
    GSocket = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (GSocket == -1) {
        error("(Proxy) socket failed with error: " + std::to_string(WSAGetLastError()));
        freeaddrinfo(result);
        WSACleanup();
        return -1;
    }
    iRes = bind(GSocket, result->ai_addr, (int)result->ai_addrlen);
    if (iRes == SOCKET_ERROR) {
        error("(Proxy) bind failed with error: " + std::to_string(WSAGetLastError()));
        freeaddrinfo(result);
        KillSocket(GSocket);
        GSocket = -1;
        WSACleanup();
        return -1;
    }
    freeaddrinfo(result);
    iRes = listen(GSocket, SOMAXCONN);
    if (iRes == SOCKET_ERROR) {
        error("(Proxy) listen failed with error: " + std::to_string(WSAGetLastError()));
        KillSocket(GSocket);
        GSocket = -1;
        WSACleanup();
        return -1;
    }
    return GSocket;
}
void AutoPing(uint64_t myGen) {
    while (!Terminate && !gAutoPingStop.load() && gAutoPingGen.load() == myGen) {
        ServerSend("p", false);
        PingStartNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        for (int i = 0; i < 10; ++i) {
            if (Terminate || gAutoPingStop.load() || gAutoPingGen.load() != myGen) {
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
    char Code = Data.at(0), SubCode = 0;
    if (Data.length() > 1)
        SubCode = Data.at(1);
    switch (Code) {
    case 'p': {
        int64_t pingEndNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        int64_t pingStartNs = PingStartNs.load();
        if (pingStartNs <= 0 || pingStartNs > pingEndNs)
            ping = 0;
        else
            ping = int((pingEndNs - pingStartNs) / 1000000LL);
        return;
    }
    case 'M':
        MStatus = Data;
        SetUlStatus("Uldone");
        return;
    case 'U':
        magic = Data.substr(1);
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
    CServer = true;
    Terminate = true;
    if (Ping.joinable()) {
        Ping.join();
    }
    info("Connection Terminated!");
}
void TCPGameServer(const std::string& IP, int Port) {
    GSocket = SetupListener();
    std::unique_ptr<std::thread> ClientThread {};
    std::unique_ptr<std::thread> NetMainThread {};
    while (!TCPTerminate && GSocket != -1) {
        debug("MAIN LOOP OF GAME SERVER");
        GConnected = false;
        if (!CServer) {
            warn("Connection still alive terminating");
            NetReset();
            TCPTerminate = true;
            Terminate = true;
            break;
        }
        if (CServer) {
            ClientThread = std::make_unique<std::thread>(TCPClientMain, IP, Port);
        }
        CSocket = accept(GSocket, nullptr, nullptr);
        if (CSocket == -1) {
            debug("(Proxy) accept failed with error: " + std::to_string(WSAGetLastError()));
            break;
        }
        debug("(Proxy) Game Connected!");
        GConnected = true;
        if (CServer) {
            NetMainThread = std::make_unique<std::thread>(NetMain, IP, Port);
            CServer = false;
        }
        int32_t Size, Rcv;
        int Temp;
        char Header[10] = { 0 };
        std::vector<char> data {};

        // Read byte by byte until '>' is rcved then get the size and read based on it
        do {
            try {
                Utils::ReceiveFromGame(CSocket, data);
                ServerSend(std::string(data.data(), data.size()), false);
            } catch (const std::exception& e) {
                error(std::string("Error while receiving from game on proxy: ") + e.what());
                break;
            }
        } while (!TCPTerminate);
        debug("(Proxy) Connection closing");
    }
    TCPTerminate = true;
    GConnected = false;
    Terminate = true;
    if (ClientThread) {
        debug("Waiting for client thread");
        ClientThread->join();
        debug("Client thread done");
    }
    if (NetMainThread) {
        debug("Waiting for net main thread");
        NetMainThread->join();
        debug("Net main thread done");
    }
    if (CSocket != static_cast<SOCKET>(-1)) {
        KillSocket(CSocket);
        CSocket = static_cast<SOCKET>(-1);
    }
    if (GSocket != static_cast<SOCKET>(-1)) {
        KillSocket(GSocket);
        GSocket = static_cast<SOCKET>(-1);
    }
    debug("END OF GAME SERVER");
}
