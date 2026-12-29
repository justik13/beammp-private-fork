/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#include "Logger.h"
#include <Zlib/Compressor.h>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <mutex>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#elif defined(__linux__)
#include <arpa/inet.h>
#include <cstring>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include "Network/network.hpp"
#include <limits>

int LastPort;
std::string LastIP;
std::atomic<uint64_t> TCPSock { static_cast<uint64_t>(INVALID_SOCKET) };

static void CloseSocketSafe(uint64_t sock) {
    if (sock == static_cast<uint64_t>(INVALID_SOCKET)) {
        return;
    }
    uint64_t expected = sock;
    if (TCPSock.compare_exchange_strong(expected, static_cast<uint64_t>(INVALID_SOCKET))) {
        KillSocket(sock);
    }
}

static bool CheckBytesForSock(int32_t Bytes, int32_t Expected, uint64_t Sock) {
    if (Bytes == 0) {
        debug("(TCP) Connection closing...");
        Terminate.store(true);
        return false;
    } else if (Bytes < 0) {
        debug("(TCP CB) recv/send failed with error: " + std::to_string(WSAGetLastError()));
        if (Sock != static_cast<uint64_t>(INVALID_SOCKET)) {
            CloseSocketSafe(Sock);
        }
        Terminate.store(true);
        return false;
    }
    if (Expected != -1 && Bytes != Expected) {
        debug(std::format("(TCP) Short recv detected, expected {} bytes, got {} bytes", Expected, Bytes));
        Terminate.store(true);
        return false;
    }
    return true;
}

bool CheckBytes(int32_t Bytes, int32_t Expected) {
    return CheckBytesForSock(Bytes, Expected, TCPSock.load());
}
void UUl(const std::string& R) {
    SetUlStatus("UlDisconnected: " + R);
    if (!R.empty()) {
        SetUiStatus(R, true);
    }
}

std::mutex TCPSendMutex;

void TCPSend(const std::string& Data, uint64_t Sock) {
    std::scoped_lock lock(TCPSendMutex);

    if (Sock == static_cast<uint64_t>(INVALID_SOCKET)) {
        Terminate.store(true);
        UUl("Invalid Socket");
        return;
    }
    if (Data.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max() - 4)) {
        error("(TCP) Packet exceeds maximum frame size");
        Terminate.store(true);
        UUl("Packet too large");
        return;
    }

    int32_t Size = static_cast<int32_t>(Data.size());
    std::string Send(4, 0);
    std::memcpy(&Send[0], &Size, sizeof(Size));
    Send += Data;
    int32_t Sent = 0;
    Size += 4;
    do {
        if (size_t(Sent) >= Send.size()) {
            error("string OOB in " + std::string(__func__));
            UUl("TCP Send OOB");
            return;
        }
        int Temp = send(static_cast<SOCKET>(Sock), &Send[Sent], Size - Sent, 0);
        if (Temp <= 0) {
            debug("(TCP) send failed with error: " + std::to_string(WSAGetLastError()));
            CloseSocketSafe(Sock);
            Terminate.store(true);
            UUl("Socket Closed Code 2");
            return;
        }
        Sent += Temp;
    } while (Sent < Size);
}

int RecvWaitAll(SOCKET sockfd, char *buf, int len) {
    // handle MSG_WAITALL not actually filling the whole buffer
    // happens frequently in wine, and can also happen natively when the OS pauses the execution for various reasons
    int offset = 0;
    while (offset < len) {
        int recv_status = recv(sockfd, &buf[offset], len - offset, MSG_WAITALL);
        if (recv_status == 0) {
            // do not discard received data when the other side closes the socket cleanly
            return offset;
        }
        if (recv_status == -1) {
            return -1;
        }
        offset += recv_status;
    }
    return offset;
}

std::string TCPRcv(SOCKET Sock) {
    if (Sock == INVALID_SOCKET) {
        Terminate.store(true);
        UUl("Invalid Socket");
        return "";
    }
    int32_t Header = 0;
    std::vector<char> Data(sizeof(Header));
    int Temp = RecvWaitAll(Sock, Data.data(), sizeof(Header));
    if (!CheckBytesForSock(Temp, sizeof(Header), static_cast<uint64_t>(Sock))) {
        UUl("Socket Closed Code 3");
        return "";
    }
    std::memcpy(&Header, Data.data(), sizeof(Header));

    constexpr int32_t kMaxTcpPacketSize = 100 * 1024 * 1024; // 100 MB
    if (Header < 0 || Header > kMaxTcpPacketSize) {
        error("(TCP) Invalid packet header size: " + std::to_string(Header));
        CloseSocketSafe(static_cast<uint64_t>(Sock));
        Terminate.store(true);
        UUl("Invalid packet size");
        return "";
    }
    if (Header == 0) {
        return "";
    }

    Data.resize(static_cast<size_t>(Header), 0);
    Temp = RecvWaitAll(Sock, Data.data(), Header);
    if (!CheckBytesForSock(Temp, Header, static_cast<uint64_t>(Sock))) {
        UUl("Socket Closed Code 5");
        return "";
    }

    std::string Ret(Data.data(), static_cast<size_t>(Header));

    if (Ret.substr(0, 4) == "ABG:") {
        auto substr = Ret.substr(4);
        try {
            auto res = DeComp(std::span<const char>(substr.data(), substr.size()));
            Ret = std::string(res.data(), res.size());
        } catch (const std::runtime_error&) {
            error("Decompression failed");
            UUl("Decompression failed");
            Terminate.store(true);
            return "";
        }
    }

    if (!Ret.empty() && Ret[0] == 'K')
        UUl(Ret.substr(1));
    return Ret;
}

void TCPClientMain(const std::string& IP, int Port) {
    LastIP = IP;
    LastPort = Port;
    SOCKADDR_IN ServerAddr {};
    int RetCode;
#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        error("Client: WSAStartup failed!");
        Terminate.store(true);
        return;
    }
#endif
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    if (s == INVALID_SOCKET) {
        error("Client: socket failed! Error code: " + std::to_string(WSAGetLastError()));
        WSACleanup();
        Terminate.store(true);
        return;
    }

    ServerAddr.sin_family = AF_INET;
    ServerAddr.sin_port = htons(static_cast<uint16_t>(Port));
    if (inet_pton(AF_INET, IP.c_str(), &ServerAddr.sin_addr) != 1) {
        SetUlStatus("UlConnection Failed!");
        error("Client: invalid IPv4 address: " + IP);
        KillSocket(s);
        WSACleanup();
        Terminate.store(true);
        CoreSend("L");
        return;
    }
    TCPSock.store(static_cast<uint64_t>(s));
    RetCode = connect(s, (SOCKADDR*)&ServerAddr, sizeof(ServerAddr));
    if (RetCode != 0) {
        SetUlStatus("UlConnection Failed!");
        error("Client: connect failed! Error code: " + std::to_string(WSAGetLastError()));
        uint64_t dead = TCPSock.exchange(static_cast<uint64_t>(INVALID_SOCKET));
        if (dead != static_cast<uint64_t>(INVALID_SOCKET)) {
            KillSocket(dead);
        }
        WSACleanup();
        Terminate.store(true);
        CoreSend("L");
        return;
    }
    info("Connected!");

    char Code = 'C';
    if (send(s, &Code, 1, 0) != 1) {
        SetUlStatus("UlConnection Failed!");
        error("Client: initial send failed! Error code: " + std::to_string(WSAGetLastError()));
        uint64_t dead = TCPSock.exchange(static_cast<uint64_t>(INVALID_SOCKET));
        if (dead != static_cast<uint64_t>(INVALID_SOCKET)) {
            KillSocket(dead);
        }
        WSACleanup();
        Terminate.store(true);
        CoreSend("L");
        return;
    }
    SyncResources(static_cast<uint64_t>(s));
    while (!Terminate.load()) {
        ServerParser(TCPRcv(s));
    }
    GameSend("T");
    uint64_t dead = TCPSock.exchange(static_cast<uint64_t>(INVALID_SOCKET));
    if (dead != static_cast<uint64_t>(INVALID_SOCKET)) {
        if (KillSocket(dead) != 0) {
            debug("(TCP) Cannot close socket. Error code: " + std::to_string(WSAGetLastError()));
        }
    }

#ifdef _WIN32
    if (WSACleanup() != 0)
        debug("(TCP) Client: WSACleanup() failed!...");
#endif
}
