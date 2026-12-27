/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "Http.h"
#include "Network/network.hpp"
#include "Security/Init.h"
#include "Utils.h"
#include <cstdlib>
#include <regex>
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <shellapi.h>
#elif defined(__linux__)
#include <cstring>
#include <errno.h>
#include <netdb.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "Logger.h"
#include "Startup.h"
#include <charconv>
#include <nlohmann/json.hpp>
#include <set>
#include <thread>
#include <mutex>
#include "Options.h"

#include <future>

extern int TraceBack;
std::set<std::string>* ConfList = nullptr;
bool TCPTerminate = true;
bool Terminate = true;
bool LoginAuth = false;
std::string Username = "";
std::string UserRole = "";
int UserID = -1;
std::string MStatus;
bool ModLoaded;
int ping = -1;
SOCKET CoreSocket = -1;
signed char confirmed = -1;
std::atomic<bool> CoreGameConnected { false };

static std::mutex gUlStatusMutex;
static std::string gUlStatus = "Ulstart";

void SetUlStatus(const std::string& val) {
    std::lock_guard lock(gUlStatusMutex);
    gUlStatus = val;
}

std::string GetUlStatus() {
    std::lock_guard lock(gUlStatusMutex);
    return gUlStatus;
}

static std::mutex gUiStatusMutex;
static std::string gUiStatus = "Готов";
static bool gUiStatusErr = false;

static std::mutex gAutoJoinMutex;
static std::atomic<bool> gProbingServer { false };
static std::atomic<uint64_t> gJoinGen { 0 };
struct PendingAutoJoinState {
    bool pending = false;
    std::string ip;
    int port = 30814;
    std::string password;
};
static PendingAutoJoinState gAutoJoin;

static bool ProbeServerReachable(const std::string& host, int port, std::string& errOut, int timeoutMs = 2500) {
#if defined(_WIN32)
    WSADATA wsa {};
    bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    struct WsaGuard {
        bool active;
        ~WsaGuard() { if (active) WSACleanup(); }
    } wsaGuard { wsaOk };

    std::string resolvedIp = GetAddr(host);
    if (resolvedIp == "DNS" || resolvedIp.find('.') == std::string::npos) {
        errOut = "Не удалось найти адрес " + host + ".";
        return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        errOut = "Не удалось создать сокет для проверки сервера.";
        return false;
    }
    struct SockGuard {
        SOCKET fd;
        ~SockGuard() { closesocket(fd); }
    } sockGuard { s };

    u_long nonBlocking = 1;
    ioctlsocket(s, FIONBIO, &nonBlocking);

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, resolvedIp.c_str(), &addr.sin_addr) != 1) {
        errOut = "Некорректный IP-адрес: " + host;
        return false;
    }

    int rc = connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            errOut = "Сервер " + host + ":" + std::to_string(port) + " недоступен (выключен или порт закрыт).";
            return false;
        }
        fd_set wfds;
        fd_set efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        timeval tv {};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        int sel = select(0, nullptr, &wfds, &efds, &tv);
        if (sel <= 0 || FD_ISSET(s, &efds)) {
            errOut = "Сервер " + host + ":" + std::to_string(port) + " недоступен (выключен или порт закрыт).";
            return false;
        }
        int soErr = 0;
        int soLen = sizeof(soErr);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen) != 0 || soErr != 0) {
            errOut = "Сервер " + host + ":" + std::to_string(port) + " недоступен (выключен или порт закрыт).";
            return false;
        }
    }

    nonBlocking = 0;
    ioctlsocket(s, FIONBIO, &nonBlocking);
    DWORD rwTimeout = 2000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rwTimeout), sizeof(rwTimeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&rwTimeout), sizeof(rwTimeout));

    char pingByte = 'P';
    if (send(s, &pingByte, 1, 0) != 1) {
        errOut = "Сервер " + host + ":" + std::to_string(port) + " недоступен (выключен или порт закрыт).";
        return false;
    }
    char reply = 0;
    if (recv(s, &reply, 1, 0) != 1 || reply != 'P') {
        errOut = "Сервер " + host + ":" + std::to_string(port) + " не ответил как BeamMP-Server.";
        return false;
    }
    return true;
#else
    (void)host;
    (void)port;
    (void)errOut;
    (void)timeoutMs;
    return true;
#endif
}

void SetUiStatus(const std::string& msg, bool isError) {
    std::lock_guard lock(gUiStatusMutex);
    gUiStatus = msg;
    gUiStatusErr = isError;
}

void OnGameProcessExited() {
    if (!CoreGameConnected.load()) {
        {
            std::lock_guard lock(gAutoJoinMutex);
            gAutoJoin.pending = false;
        }
        SetUlStatus("Ulstart");
        SetUiStatus("Игра закрыта");
    }
}

std::string GetUiStatus(bool& isErrorOut) {
    const std::string ul = GetUlStatus();
    if (ul.rfind("UlDisconnected: ", 0) == 0) {
        isErrorOut = true;
        return ul.substr(16);
    }
    if (ul.rfind("UlConnection Failed", 0) == 0) {
        isErrorOut = true;
        return "Не удалось подключиться: " + ul.substr(2);
    }
    if (ul.rfind("UlDownloading Resource ", 0) == 0) {
        isErrorOut = false;
        return "Загрузка: " + ul.substr(23);
    }
    if (ul.rfind("UlLoading Resource ", 0) == 0) {
        isErrorOut = false;
        return "Проверка мода: " + ul.substr(19);
    }
    if (ul == "UlLoading...") {
        isErrorOut = false;
        return "Подключение к серверу...";
    }
    if (ul == "Uldone") {
        isErrorOut = false;
        return "В игре";
    }
    std::lock_guard lock(gUiStatusMutex);
    isErrorOut = gUiStatusErr;
    return gUiStatus;
}

bool ValidateNickname(const std::string& nick, std::string& errOut) {
    auto first = nick.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        errOut = "Длина никнейма: от 1 до 32 символов";
        return false;
    }
    auto last = nick.find_last_not_of(" \t\r\n");
    std::string trimmed = nick.substr(first, last - first + 1);
    if (trimmed.empty() || trimmed.size() > 32) {
        errOut = "Длина никнейма: от 1 до 32 символов";
        return false;
    }
    for (unsigned char ch : trimmed) {
        if (ch < 0x20 || ch == 0x7F || ch == ':' || ch == ',' || ch == ';') {
            errOut = "Запрещены символы :, ; и запятая";
            return false;
        }
    }
    errOut.clear();
    return true;
}

bool IsAutoJoinPending() {
    if (gProbingServer.load()) {
        return true;
    }
    std::lock_guard lock(gAutoJoinMutex);
    return gAutoJoin.pending;
}

void RequestAutoJoin(const std::string& ip, int port, const std::string& password) {
    {
        std::lock_guard lock(gAutoJoinMutex);
        gAutoJoin.pending = false;
    }
    const uint64_t myGen = ++gJoinGen;
    gProbingServer = true;
    SetUlStatus("Ulstart");
    SetUiStatus("Проверка сервера " + ip + ":" + std::to_string(port) + "...");

    std::thread([ip, port, password, myGen]() {
        std::string probeErr;
        const bool ok = ProbeServerReachable(ip, port, probeErr, 2500);
        if (gJoinGen.load() != myGen) {
            return;
        }
        if (!ok) {
            gProbingServer = false;
            warn("Pre-check failed for " + ip + ":" + std::to_string(port) + ": " + probeErr);
            SetUiStatus(probeErr, true);
            return;
        }

        ServerPassword = password;
        if (CoreGameConnected.load() && CoreSocket != -1) {
            gProbingServer = false;
            nlohmann::json j = { { "ip", ip }, { "port", port } };
            SetUiStatus("Подключение к " + ip + ":" + std::to_string(port) + "...");
            CoreSend("J" + j.dump());
            return;
        }

        {
            std::lock_guard lock(gAutoJoinMutex);
            gAutoJoin.ip = ip;
            gAutoJoin.port = port;
            gAutoJoin.password = password;
            gAutoJoin.pending = true;
        }
        gProbingServer = false;
        SetUiStatus("Сервер онлайн — запуск BeamNG.drive...");

        if (!GameRunning.load() && !options.no_launch) {
            auto gameDir = GetGameDir();
            if (gameDir.empty()) {
                CancelAutoJoin();
                SetUiStatus("Не найдена папка игры BeamNG.drive", true);
                return;
            }
            PreGame(gameDir);
            InitGame(gameDir);
        }
    }).detach();
}

void CancelAutoJoin() {
    ++gJoinGen;
    gProbingServer = false;
    {
        std::lock_guard lock(gAutoJoinMutex);
        gAutoJoin.pending = false;
    }
    NetReset();
    Terminate = true;
    TCPTerminate = true;
    ping = -1;
    SetUiStatus("Отключено");
}

bool SecurityWarning() {
    confirmed = -1;
    CoreSend("WMODS_FOUND");

    while (confirmed == -1)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    if (confirmed == 1)
        return true;

    NetReset();
    Terminate = true;
    TCPTerminate = true;
    ping = -1;

    return false;
}

void StartSync(const std::string& Data) {
    std::string IP = GetAddr(Data.substr(1, Data.find(':') - 1));
    if (IP.find('.') == -1) {
        if (IP == "DNS")
            SetUlStatus("UlConnection Failed! (DNS Lookup Failed)");
        else
            SetUlStatus("UlConnection Failed! (WSA failed to start)");
        Terminate = true;
        CoreSend("L");
        return;
    }
    CheckLocalKey();
    SetUlStatus("UlLoading...");
    TCPTerminate = false;
    Terminate = false;
    ConfList->clear();
    ping = -1;
    std::thread GS(TCPGameServer, IP, std::stoi(Data.substr(Data.find(':') + 1)));
    GS.detach();
    info("Connecting to server");
}

void GetServerInfo(std::string Data) {
    debug("Fetching server info of " + Data.substr(1));

    std::string IP = GetAddr(Data.substr(1, Data.find(':') - 1));
    if (IP.find('.') == -1) {
        if (IP == "DNS")
            warn("Connection Failed! (DNS Lookup Failed) for " + Data);
        else
            warn("Connection Failed! (WSA failed to start) for " + Data);
        CoreSend("I" + Data + ";");
        return;
    }

    SOCKET ISock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SOCKADDR_IN ServerAddr;
    if (ISock < 1) {
        debug("Socket creation failed with error: " + std::to_string(WSAGetLastError()));
        KillSocket(ISock);
        CoreSend("I" + Data + ";");
        return;
    }
    ServerAddr.sin_family = AF_INET;

    int port = std::stoi(Data.substr(Data.find(':') + 1));

    if (port < 1 || port > 65535) {
        debug("Invalid port number: " + std::to_string(port));
        KillSocket(ISock);
        CoreSend("I" + Data + ";");
        return;
    }

    ServerAddr.sin_port = htons(port);
    inet_pton(AF_INET, IP.c_str(), &ServerAddr.sin_addr);
    if (connect(ISock, (SOCKADDR*)&ServerAddr, sizeof(ServerAddr)) != 0) {
        debug("Connection to server failed with error: " + std::to_string(WSAGetLastError()));
        KillSocket(ISock);
        CoreSend("I" + Data + ";");
        return;
    }

    char Code[1] = { 'I' };
    if (send(ISock, Code, 1, 0) != 1) {
        debug("Sending data to server failed with error: " + std::to_string(WSAGetLastError()));
        KillSocket(ISock);
        CoreSend("I" + Data + ";");
        return;
    }

    const std::string buffer = ([&]() -> std::string {
        int32_t Header;
        std::vector<char> data(sizeof(Header));
        int Temp = RecvWaitAll(ISock, data.data(), sizeof(Header));

        auto checkBytes = ([&](const int32_t bytes, const int32_t expected = -1) -> bool {
            if (bytes == 0) {
                return false;
            } else if (bytes < 0) {
                return false;
            }
            if (expected != -1 && bytes != expected) {
                return false;
            }
            return true;
        });

        if (!checkBytes(Temp, sizeof(Header))) {
            return "";
        }
        memcpy(&Header, data.data(), sizeof(Header));

        data.resize(Header, 0);
        Temp = RecvWaitAll(ISock, data.data(), Header);
        if (!checkBytes(Temp, Header)) {
            return "";
        }
        return std::string(data.data(), Header);
    })();

    if (!buffer.empty()) {
        debug("Server Info: " + buffer);

        CoreSend("I" + Data + ";" + buffer);
    } else {
        debug("Receiving data from server failed with error: " + std::to_string(WSAGetLastError()));
        debug("Failed to receive server info from " + Data);
        CoreSend("I" + Data + ";");
    }

    KillSocket(ISock);
}
std::mutex sendMutex;

void CoreSend(std::string data) {
    std::lock_guard lock(sendMutex);
    
    if (CoreSocket != -1) {
        auto ToSend = Utils::PrependHeader(data);
        int res = send(CoreSocket, ToSend.data(), ToSend.size(), 0);
        if (res < 0) {
            debug("(Core) send failed with error: " + std::to_string(WSAGetLastError()));
        }
    }
}

bool IsAllowedLink(const std::string& Link) {
    std::regex link_pattern(R"(https:\/\/(?:\w+)?(?:\.)?(?:beammp\.com|beammp\.gg|github\.com\/BeamMP\/|discord\.gg|patreon\.com\/BeamMP))");
    std::smatch link_match;
    return std::regex_search(Link, link_match, link_pattern) && link_match.position() == 0;
}

std::vector<std::future<void>> futures;

void Parse(std::string Data, SOCKET CSocket) {
    std::erase_if(futures, [](const std::future<void>& f) {
        if (f.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            return true;
        }
        return false;
    });


    char Code = Data.at(0), SubCode = 0;
    if (Data.length() > 1)
        SubCode = Data.at(1);
    switch (Code) {
    case 'A':
        Data = Data.substr(0, 1);
        break;
    case 'B': {
            NetReset();
            Terminate = true;
            TCPTerminate = true;
            Data.clear();
            // Private fork: do not fetch public server list from backend.beammp.com.
            CoreSend("B[]");
        }
        break;
    case 'C':
        StartSync(Data);
        Data.clear();
        break;
    case 'O': // open default browser with URL
        if (IsAllowedLink(Data.substr(1))) {
#if defined(__linux)
            if (char* browser = getenv("BROWSER"); browser != nullptr && !std::string_view(browser).empty()) {
                pid_t pid;
                auto arg = Data.substr(1);
                char* argv[] = { browser, arg.data() };
                auto status = posix_spawn(&pid, browser, nullptr, nullptr, argv, environ);
                if (status == 0) {
                    debug("Browser PID: " + std::to_string(pid));
                    // we don't wait for it to exit, because we just don't care.
                    // typically, you'd waitpid() here.
                } else {
                    error("Failed to open the following link in the browser (error follows below): " + arg);
                    error(std::string("posix_spawn: ") + strerror(status));
                }
            } else {
                error("Failed to open the following link in the browser because the $BROWSER environment variable is not set: " + Data.substr(1));
            }
#elif defined(WIN32)
            ShellExecuteA(nullptr, "open", Data.substr(1).c_str(), nullptr, nullptr, SW_SHOW); /// TODO: Look at when working on linux port
#endif

            info("Opening Link \"" + Data.substr(1) + "\"");
        }
        Data.clear();
        break;
    case 'P':
        Data = Code + std::to_string(ProxyPort);
        break;
    case 'U':
        if (SubCode == 'l')
            Data = GetUlStatus();
        if (SubCode == 'p') {
            if (ping > 800) {
                Data = "Up-2";
            } else
                Data = "Up" + std::to_string(ping);
        }
        if (!SubCode) {
            std::string Ping;
            if (ping > 800)
                Ping = "-2";
            else
                Ping = std::to_string(ping);
            Data = "Up" + Ping;
        }
        break;
    case 'M':
        Data = MStatus;
        break;
    case 'Q':
        if (SubCode == 'S') {
            NetReset();
            Terminate = true;
            TCPTerminate = true;
            ping = -1;
        }
        if (SubCode == 'G') {
            debug("Closing via 'G' packet");
            NetReset();
            Terminate = true;
            TCPTerminate = true;
            ping = -1;
            SetUiStatus("Игра закрыта");
        }
        Data.clear();
        break;
    case 'R': // will send mod name
        if (ConfList->find(Data) == ConfList->end()) {
            ConfList->insert(Data);
            ModLoaded = true;
        }
        Data.clear();
        break;
    case 'Z':
        Data = "Z" + GetVer();
        break;
    case 'N':
        if (SubCode == 'c') {
            nlohmann::json Auth = {
                { "Auth", LoginAuth ? 1 : 0 },
            };
            if (!Username.empty()) {
                Auth["username"] = Username;
            }
            if (!UserRole.empty()) {
                Auth["role"] = UserRole;
            }
            if (UserID != -1) {
                Auth["id"] = UserID;
            }
            CoreSend("N" + Auth.dump());
            Data.clear();

            std::string joinIp;
            int joinPort = 0;
            bool doJoin = false;
            {
                std::lock_guard lock(gAutoJoinMutex);
                if (gAutoJoin.pending) {
                    joinIp = gAutoJoin.ip;
                    joinPort = gAutoJoin.port;
                    ServerPassword = gAutoJoin.password;
                    gAutoJoin.pending = false;
                    doJoin = true;
                }
            }
            if (doJoin) {
                nlohmann::json j = { { "ip", joinIp }, { "port", joinPort } };
                SetUiStatus("Автоподключение к " + joinIp + ":" + std::to_string(joinPort) + "...");
                CoreSend("J" + j.dump());
            }
        } else {
            futures.push_back(std::async(std::launch::async, [data = std::move(Data)]() {
                CoreSend("N" + Login(data.substr(data.find(':') + 1)));
            }));
            Data.clear();
        }
        break;
    case 'W':
        if (SubCode == 'Y') {
            confirmed = 1;
        } else if (SubCode == 'N') {
            confirmed = 0;
        }

        Data.clear();
        break;
    case 'I': {
        auto future = std::async(std::launch::async, [data = std::move(Data)]() {
            GetServerInfo(data);
        });
        break;
    }
    default:
        Data.clear();
        break;
    }
    if (!Data.empty() && CSocket != -1) {
        auto ToSend = Utils::PrependHeader(Data);
        int res = send(CSocket, ToSend.data(), ToSend.size(), 0);
        if (res < 0) {
            debug("(Core) send failed with error: " + std::to_string(WSAGetLastError()));
        }
    }
}
void GameHandler(SOCKET Client) {
    CoreSocket = Client;
    CoreGameConnected = true;
    std::vector<char> data{};
    int Temp;
    char Header[10] = { 0 };
    do {
        try {
            Utils::ReceiveFromGame(Client, data);
            Parse(std::string(data.data(), data.size()), Client);
        } catch (const std::exception& e) {
            error(std::string("Error while receiving from game on core: ") + e.what());
            break;
        }
    } while (true);
    debug("(Core) Connection closing");
    CoreGameConnected = false;
    CoreSocket = -1;
    NetReset();
    KillSocket(Client);
    SetUiStatus("Игра отключилась");
}
void localRes() {
    MStatus = " ";
    SetUlStatus("Ulstart");
    if (ConfList != nullptr) {
        ConfList->clear();
        delete ConfList;
        ConfList = nullptr;
    }
    ConfList = new std::set<std::string>;
}
void CoreMain() {
    debug("Core Network on start! port: " + std::to_string(options.port));
    SOCKET LSocket, CSocket;
    struct addrinfo* res = nullptr;
    struct addrinfo hints { };
    int iRes;
#ifdef _WIN32
    WSADATA wsaData;
    iRes = WSAStartup(514, &wsaData); // 2.2
    if (iRes)
        debug("WSAStartup failed with error: " + std::to_string(iRes));
#endif

    ZeroMemory(&hints, sizeof(hints));

    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;
    iRes = getaddrinfo("127.0.0.1", std::to_string(options.port).c_str(), &hints, &res);
    if (iRes) {
        debug("(Core) addr info failed with error: " + std::to_string(iRes));
        WSACleanup();
        return;
    }
    LSocket = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (LSocket == -1) {
        debug("(Core) socket failed with error: " + std::to_string(WSAGetLastError()));
        freeaddrinfo(res);
        WSACleanup();
        return;
    }
    iRes = bind(LSocket, res->ai_addr, int(res->ai_addrlen));
    if (iRes == SOCKET_ERROR) {
        error("(Core) bind failed with error: " + std::to_string(WSAGetLastError()));
        freeaddrinfo(res);
        KillSocket(LSocket);
        WSACleanup();
        return;
    }
    iRes = listen(LSocket, SOMAXCONN);
    if (iRes == SOCKET_ERROR) {
        debug("(Core) listen failed with error: " + std::to_string(WSAGetLastError()));
        freeaddrinfo(res);
        KillSocket(LSocket);
        WSACleanup();
        return;
    }
    do {
        CSocket = accept(LSocket, nullptr, nullptr);
        if (CSocket == -1) {
            error("(Core) accept failed with error: " + std::to_string(WSAGetLastError()));
            continue;
        }
        localRes();
        info("Game Connected!");
        GameHandler(CSocket);
        warn("Game Reconnecting...");
    } while (CSocket);
    KillSocket(LSocket);
    WSACleanup();
}

#if defined(_WIN32)
int Handle(EXCEPTION_POINTERS* ep) {
    char* hex = new char[100];
    sprintf_s(hex, 100, "%lX", ep->ExceptionRecord->ExceptionCode);
    except("(Core) Code : " + std::string(hex));
    delete[] hex;
    return 1;
}
#endif

[[noreturn]] void CoreNetwork() {
    while (true) {
#if not defined(__MINGW32__)
        __try {
#endif

            CoreMain();

#if not defined(__MINGW32__) and not defined(__linux__)
        } __except (Handle(GetExceptionInformation())) { }
#elif not defined(__MINGW32__) and defined(__linux__)
    }
    catch (...) {
        except("(Core) Code : " + std::string(strerror(errno)));
    }
#endif

        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
