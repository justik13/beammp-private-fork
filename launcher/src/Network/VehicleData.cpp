/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "Network/network.hpp"
#include "Zlib/Compressor.h"
#include <stdexcept>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#elif defined(__linux__)
#include "linuxfixes.h"
#include <arpa/inet.h>
#include <cstring>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include "Logger.h"
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <string>

std::atomic<uint64_t> UDPSock { static_cast<uint64_t>(INVALID_SOCKET) };
sockaddr_in* ToServer = nullptr;

std::mutex UDPSendMutex;
static std::mutex gMagicThreadMutex;
static std::thread gMagicThread;
static std::atomic<bool> gUdpLoopActive { false };
static std::atomic<bool> gMagicSending { false };

void TriggerMagicSend() {
    if (!gUdpLoopActive.load() || Terminate.load()) {
        return;
    }
    if (gMagicSending.exchange(true)) {
        return;
    }
    std::lock_guard lock(gMagicThreadMutex);
    if (!gUdpLoopActive.load() || Terminate.load()) {
        gMagicSending.store(false);
        return;
    }
    if (gMagicThread.joinable()) {
        gMagicThread.join();
    }
    gMagicThread = std::thread([]() {
        for (int i = 0; i < 10 && !Terminate.load(); ++i) {
            std::string m = GetMagic();
            if (m.empty()) {
                break;
            }
            UDPSend(m);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        gMagicSending.store(false);
    });
}

void UDPSend(std::string Data) {
    std::scoped_lock lock(UDPSendMutex);
    int cid = ClientID.load();
    SOCKET sock = static_cast<SOCKET>(UDPSock.load());
    if (cid == -1 || sock == INVALID_SOCKET || ToServer == nullptr)
        return;
    if (Data.length() > 400) {
        try {
            auto res = Comp(std::span<const char>(Data.data(), Data.size()));
            Data = "ABG:" + std::string(res.data(), res.size());
        } catch (const std::exception& e) {
            error(std::string("UDPSend compression failed: ") + e.what());
            return;
        }
    }
    std::string Packet = char(cid + 1) + std::string(":") + Data;
    int sendOk = sendto(sock, Packet.c_str(), int(Packet.size()), 0, (sockaddr*)ToServer, sizeof(*ToServer));
    if (sendOk == SOCKET_ERROR)
        error("Error Code : " + std::to_string(WSAGetLastError()));
}

void SendLarge(std::string Data) {
    if (Data.length() > 400) {
        try {
            auto res = Comp(std::span<const char>(Data.data(), Data.size()));
            Data = "ABG:" + std::string(res.data(), res.size());
        } catch (const std::exception& e) {
            error(std::string("SendLarge compression failed: ") + e.what());
            return;
        }
    }
    TCPSend(Data, TCPSock.load());
}

static bool IsAllowedUdpPacketCode(std::string_view Packet) {
    if (Packet.empty()) {
        return false;
    }
    const char c = Packet[0];
    return c == 'p' || c == 'Z' || (c >= 'V' && c <= 'Y') || c == 'u' || c == 'N';
}

void UDPParser(std::string_view Packet) {
    if (Packet.substr(0, 4) == "ABG:") {
        auto substr = Packet.substr(4);
        try {
            auto res = DeComp(std::span<const char>(substr.data(), substr.size()));
            std::string DeCompPacket = std::string(res.data(), res.size());
            if (!IsAllowedUdpPacketCode(DeCompPacket)) {
                debug("Ignored unexpected UDP packet code after decompression");
                return;
            }
            ServerParser(DeCompPacket);
        } catch (const std::runtime_error&) {
            error("Error in decompression of UDP, ignoring");
        }
    } else {
        if (!IsAllowedUdpPacketCode(Packet)) {
            debug("Ignored unexpected UDP packet code");
            return;
        }
        ServerParser(Packet);
    }
}
void UDPRcv() {
    sockaddr_in FromServer {};
#if defined(_WIN32)
    int clientLength = sizeof(FromServer);
#elif defined(__linux__)
    socklen_t clientLength = sizeof(FromServer);
#endif
    ZeroMemory(&FromServer, clientLength);
    static thread_local std::array<char, 10240> Ret {};
    SOCKET sock = static_cast<SOCKET>(UDPSock.load());
    if (sock == INVALID_SOCKET) {
        debug("UDPSock == INVALID_SOCKET");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return;
    }
    int32_t Rcv = recvfrom(sock, Ret.data(), int(Ret.size()) - 1, 0, (sockaddr*)&FromServer, &clientLength);
    if (Rcv <= 0)
        return;
    {
        std::scoped_lock lock(UDPSendMutex);
        if (ToServer == nullptr
            || FromServer.sin_family != AF_INET
            || FromServer.sin_addr.s_addr != ToServer->sin_addr.s_addr
            || FromServer.sin_port != ToServer->sin_port) {
            return;
        }
    }
    Ret[Rcv] = 0;
    UDPParser(std::string_view(Ret.data(), Rcv));
}

void UDPClientMain(const std::string& IP, int Port) {
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data)) {
        error("Can't start Winsock!");
        return;
    }
#endif

    std::string resolvedIp = GetAddr(IP);
    if (resolvedIp.empty() || resolvedIp == "DNS") {
        const std::string msg = "Не удалось разрешить адрес сервера: " + IP;
        error("UDPClientMain: failed to resolve server address '" + IP + "'");
        SetUiStatus(msg, true);
        WSACleanup();
        return;
    }

    {
        std::scoped_lock lock(UDPSendMutex);
        delete ToServer;
        ToServer = new sockaddr_in {};
        ToServer->sin_family = AF_INET;
        ToServer->sin_port = htons(static_cast<uint16_t>(Port));
        if (inet_pton(AF_INET, resolvedIp.c_str(), &ToServer->sin_addr) != 1) {
            const std::string msg = "Некорректный IPv4-адрес сервера: " + resolvedIp;
            error("UDPClientMain: invalid IPv4 address '" + resolvedIp + "'");
            SetUiStatus(msg, true);
            delete ToServer;
            ToServer = nullptr;
            WSACleanup();
            return;
        }
        SOCKET newSock = socket(AF_INET, SOCK_DGRAM, 0);
        if (newSock == INVALID_SOCKET) {
            error("UDPClientMain: socket() failed with error: " + std::to_string(WSAGetLastError()));
            delete ToServer;
            ToServer = nullptr;
            WSACleanup();
            return;
        }
#if defined(_WIN32)
        DWORD bytesReturned = 0;
        BOOL newBehavior = FALSE;
        WSAIoctl(newSock, SIO_UDP_CONNRESET, &newBehavior, sizeof(newBehavior), nullptr, 0, &bytesReturned, nullptr, nullptr);
#endif
        UDPSock.store(static_cast<uint64_t>(newSock));
    }

    gUdpLoopActive.store(true);
    if (!GetMagic().empty()) {
        TriggerMagicSend();
    }

    GameSend("P" + std::to_string(ClientID.load()));
    TCPSend("H", TCPSock.load());
    UDPSend("p");
    debug("Starting UDP receive loop");
    while (!Terminate.load()) {
        UDPRcv();
    }
    debug("UDP receive loop done");

    {
        std::lock_guard lock(gMagicThreadMutex);
        gUdpLoopActive.store(false);
        if (gMagicThread.joinable()) {
            gMagicThread.join();
        }
    }
    gMagicSending.store(false);

    {
        std::scoped_lock lock(UDPSendMutex);
        SOCKET sock = static_cast<SOCKET>(UDPSock.exchange(static_cast<uint64_t>(INVALID_SOCKET)));
        if (sock != INVALID_SOCKET) {
            KillSocket(sock);
        }
        delete ToServer;
        ToServer = nullptr;
    }
    WSACleanup();
}
