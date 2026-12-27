/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

struct Bookmark {
    std::string ip;
    int port = 30814;
    std::string password;
};

#ifdef __linux__
#include "linuxfixes.h"
#include <bits/types/siginfo_t.h>
#include <sys/ucontext.h>
#include <arpa/inet.h>
#endif

void NetReset();
extern bool Dev;
extern std::atomic<int> ping;

[[noreturn]] void CoreNetwork();
extern std::atomic<int> ClientID;
extern int LastPort;
extern std::atomic<bool> ModLoaded;
extern std::atomic<bool> Terminate;
extern std::atomic<uint64_t> UDPSock;
extern std::atomic<uint64_t> TCPSock;
extern bool deleteDuplicateMods;
extern std::atomic<bool> TCPTerminate;
extern std::atomic<bool> GConnected;
extern std::atomic<bool> CServer;
extern std::atomic<signed char> confirmed;
extern std::string LastIP;
std::string GetMStatus();
void SetMStatus(const std::string& val);
std::string GetUlStatus();
void SetUlStatus(const std::string& val);
std::string GetUsername();
void SetUsername(const std::string& val);
std::string GetConfiguredNickname();
void SetConfiguredNickname(const std::string& val);
std::string GetServerPassword();
void SetServerPassword(const std::string& val);
std::filesystem::path GetCachingDirectory();
void SetCachingDirectory(const std::filesystem::path& val);
std::string GetUpdateRepo();
bool GetAutoUpdate();
void SetAutoUpdate(bool val);
std::string GetMagic();
void SetMagic(const std::string& val);
void TriggerMagicSend();
void OnGameProcessExited();
extern std::string PublicKey;
extern std::string PrivateKey;
extern std::vector<Bookmark> Bookmarks;
extern std::string LastConnectIP;
extern int LastConnectPort;
extern std::atomic<bool> GameRunning;
extern std::atomic<bool> CoreGameConnected;
bool ConfigSave();
void RequestAutoJoin(const std::string& ip, int port, const std::string& password);
void CancelAutoJoin();
bool IsAutoJoinPending();
void SetUiStatus(const std::string& msg, bool isError = false);
std::string GetUiStatus(bool& isErrorOut);
bool ValidateNickname(const std::string& nick, std::string& errOut);
int KillSocket(uint64_t Dead);
void UUl(const std::string& R);
void UDPSend(std::string Data);
bool CheckBytes(int32_t Bytes, int32_t Expected = -1);
void GameSend(std::string_view Data);
void SendLarge(std::string Data);
std::string TCPRcv(uint64_t Sock);
void SyncResources(uint64_t TCPSock);
std::string GetAddr(const std::string& IP);
void ServerParser(std::string_view Data);
std::string Login(const std::string& fields);
void TCPSend(const std::string& Data, uint64_t Sock);
void TCPClientMain(const std::string& IP, int Port);
void UDPClientMain(const std::string& IP, int Port);
void TCPGameServer(const std::string& IP, int Port);
bool SecurityWarning();
void CoreSend(std::string data);
int RecvWaitAll(uint64_t sockfd, char *buf, int len);
