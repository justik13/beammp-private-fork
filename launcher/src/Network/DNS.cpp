/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#include <string>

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
#include "linuxfixes.h"
#include <arpa/inet.h>
#include <cstring>
#include <netdb.h>
#include <sys/socket.h>
#endif

#include "Logger.h"

std::string GetAddr(const std::string& IP) {
    if (IP.empty()) {
        return "DNS";
    }
    in_addr parsed {};
    if (inet_pton(AF_INET, IP.c_str(), &parsed) == 1) {
        return IP;
    }

#ifdef _WIN32
    WSADATA wsaData {};
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        error("WSA Startup Failed!");
        return "";
    }
    struct WsaGuard {
        ~WsaGuard() { WSACleanup(); }
    } wsaGuard;
#endif

    addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(IP.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) {
        error("DNS lookup failed! on " + IP);
        return "DNS";
    }

    char buf[INET_ADDRSTRLEN] {};
    auto* sin = reinterpret_cast<sockaddr_in*>(result->ai_addr);
    const char* ok = inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
    freeaddrinfo(result);
    if (!ok) {
        error("inet_ntop failed! on " + IP);
        return "DNS";
    }
    return std::string(buf);
}