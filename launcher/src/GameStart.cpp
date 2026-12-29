/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include <array>
#include <cstring>
#include "Utils.h"
#if defined(_WIN32)
#include <shlobj.h>
#elif defined(__linux__)
#include "vdf_parser.hpp"
#include <pwd.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "Logger.h"
#include "Network/network.hpp"
#include "Options.h"
#include "Startup.h"
#include <Security/Init.h>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#include <fstream>

unsigned long GamePID = 0;
std::atomic<bool> GameRunning { false };
#if defined(_WIN32)
std::wstring QueryKey(HKEY hKey, int ID);
std::filesystem::path GetGamePath() {
    static std::mutex gGamePathMutex;
    std::lock_guard lock(gGamePathMutex);
    static std::filesystem::path Path;
    if (!Path.empty())
        return Path.wstring();

    auto stripUtf8Bom = [](std::string& s) {
        if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF
            && static_cast<unsigned char>(s[1]) == 0xBB
            && static_cast<unsigned char>(s[2]) == 0xBF) {
            s.erase(0, 3);
        }
    };

    if (options.user_path) {
        std::filesystem::path userOptPath(Utils::ToWString(options.user_path));
        if (std::filesystem::exists(userOptPath)) {
            Path = userOptPath;
            debug(L"Using custom user folder path: " + Path.wstring());
        } else
            warn(L"Invalid or non-existent path (" + Utils::ToWString(options.user_path) + L") specified using --user-path, skipping");
    }

    if (Path.empty()) {
        if (const auto startupIniPath = std::filesystem::path(GetGameDir()) / "startup.ini"; exists(startupIniPath)) {
            if (std::ifstream startupIni(startupIniPath, std::ios::binary); startupIni.is_open()) {
                std::string contents((std::istreambuf_iterator<char>(startupIni)), std::istreambuf_iterator<char>());
                startupIni.close();
                stripUtf8Bom(contents);

                auto ini = Utils::ParseINI(contents);
                if (ini.empty())
                    warn("Failed to parse startup.ini");
                else
                    debug("Successfully parsed startup.ini");

                std::wstring userPath;
                if (ini.contains("filesystem") && std::holds_alternative<std::map<std::string, std::string>>(ini["filesystem"])) {
                    auto& fsMap = std::get<std::map<std::string, std::string>>(ini["filesystem"]);
                    if (fsMap.contains("UserPath")) {
                        userPath = Utils::ToWString(fsMap["UserPath"]);
                    }
                }

                if (userPath = Utils::ExpandEnvVars(userPath); !userPath.empty() && std::filesystem::exists(userPath)) {
                    Path = userPath;
                    debug(L"Using custom user folder path from startup.ini: " + Path.wstring());
                } else
                    warn(L"Found custom user folder path (" + userPath + L") in startup.ini but it doesn't exist, skipping");
            }
        }
    }

    if (Path.empty()) {
        std::array<wchar_t, MAX_PATH> appDataPath {};
        HRESULT result = SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, appDataPath.data());

        if (!SUCCEEDED(result)) {
            fatal("Cannot get Local Appdata directory");
        }

        auto BeamNGAppdataPath = std::filesystem::path(appDataPath.data()) / "BeamNG";

        if (const auto beamngIniPath = BeamNGAppdataPath / "BeamNG.Drive.ini"; exists(beamngIniPath)) {
            if (std::ifstream beamngIni(beamngIniPath, std::ios::binary); beamngIni.is_open()) {
                std::string contents((std::istreambuf_iterator<char>(beamngIni)), std::istreambuf_iterator<char>());
                beamngIni.close();
                stripUtf8Bom(contents);

                auto ini = Utils::ParseINI(contents);
                if (ini.empty())
                    warn("Failed to parse BeamNG.Drive.ini");
                else
                    debug("Successfully parsed BeamNG.Drive.ini");

                std::wstring userPath;

                if (ini.contains("userFolder") && std::holds_alternative<std::string>(ini["userFolder"])) {
                    userPath = Utils::ToWString(std::get<std::string>(ini["userFolder"]));
                    size_t first = userPath.find_first_not_of(L" \t");
                    if (first == std::wstring::npos) {
                        userPath.clear();
                    } else {
                        userPath.erase(0, first);
                    }
                }

                if (userPath = std::filesystem::path(Utils::ExpandEnvVars(userPath)).wstring();
                    !userPath.empty() && std::filesystem::exists(userPath)) {
                    Path = userPath;
                    debug(L"Using custom user folder path from BeamNG.Drive.ini: " + Path.wstring());
                } else
                    warn(L"Found custom user folder path (" + userPath + L") in BeamNG.Drive.ini but it doesn't exist, skipping");
            }
        }

        if (Path.empty()) {
            Path = BeamNGAppdataPath / "BeamNG.drive";
        }
    }

    Path /= L"current";
    return Path;
}
#elif defined(__linux__)
std::filesystem::path GetGamePath() {
    static std::filesystem::path Path;
    if (!Path.empty())
        return Path;

    if (options.user_path) {
        if (std::filesystem::exists(options.user_path)) {
            Path = options.user_path;
            debug("Using custom user folder path: " + Path.string());
        } else
            warn("Invalid or non-existent path (" + std::string(options.user_path) + ") specified using --user-path, skipping");
    }

    if (Path.empty()) {
        // Right now only steam is supported
        struct passwd* pw = getpwuid(getuid());
        if (pw != nullptr && pw->pw_dir != nullptr) {
            std::string homeDir = pw->pw_dir;
            Path = homeDir + "/.local/share/BeamNG/BeamNG.drive/";
        }
    }

    Path /= "current/";
    return Path;
}
#endif

#if defined(_WIN32)
void StartGame(std::wstring Dir) {
    PROCESS_INFORMATION pi {};
    STARTUPINFOW si {};
    si.cb = sizeof(si);
    std::wstring BaseDir = Dir;
    std::wstring exePath = Dir + L"\\BeamNG.drive.exe";
    std::wstring cmdLine = Utils::QuoteWinArg(exePath);

    for (int i = 0; i < options.game_arguments_length; i++) {
        if (options.game_arguments[i] == nullptr) {
            continue;
        }
        cmdLine += L" ";
        cmdLine += Utils::QuoteWinArg(Utils::ToWString(options.game_arguments[i]));
    }

    debug(L"BeamNG command line: " + cmdLine);

    BOOL bSuccess = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE, 0, nullptr, BaseDir.c_str(), &si, &pi);
    if (bSuccess) {
        info("Game Launched!");
        GamePID = pi.dwProcessId;
        GameRunning.store(true);
        SetUiStatus("Запущено меню BeamNG.drive...");
        WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        GameRunning.store(false);
        GamePID = 0;
        OnGameProcessExited();
        info("Game Closed!");
    } else {
        GameRunning.store(false);
        std::string err;

        DWORD dw = GetLastError();
        wchar_t* lpErrorMsgBuffer = nullptr;

        if (FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, dw,
                MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<LPWSTR>(&lpErrorMsgBuffer), 0, nullptr)
            == 0 || lpErrorMsgBuffer == nullptr) {
            err = "Unknown error code: " + std::to_string(dw);
        } else {
            err = "Error " + std::to_string(dw) + ": " + Utils::FromWString(lpErrorMsgBuffer);
            LocalFree(lpErrorMsgBuffer);
        }

        error("Failed to Launch the game! " + err);
        SetUiStatus("Не удалось запустить BeamNG.drive: " + err, true);
    }
}
#elif defined(__linux__)
void StartGame(std::string Dir) {
    std::string filename = (Dir + "/BinLinux/BeamNG.drive.x64");
    std::vector<const char*> argv;
    argv.push_back(filename.data());
    for (int i = 0; i < options.game_arguments_length; i++) {
        argv.push_back(options.game_arguments[i]);
    }

    argv.push_back(nullptr);
    pid_t pid;

    posix_spawn_file_actions_t file_actions;
    auto initStatus = posix_spawn_file_actions_init(&file_actions);
    if (initStatus != 0) {
        error(std::string("posix_spawn_file_actions_init failed: ") + std::strerror(initStatus));
    } else {
        auto status = posix_spawn_file_actions_addclose(&file_actions, STDOUT_FILENO);
        if (status != 0) {
            error(std::string("posix_spawn_file_actions_addclose for STDOUT failed: ") + std::strerror(status));
        }
        status = posix_spawn_file_actions_addclose(&file_actions, STDERR_FILENO);
        if (status != 0) {
            error(std::string("posix_spawn_file_actions_addclose for STDERR failed: ") + std::strerror(status));
        }
    }

    // launch the game
    int result = posix_spawn(&pid, filename.c_str(), initStatus == 0 ? &file_actions : nullptr, NULL, const_cast<char**>(argv.data()), environ);
    if (initStatus == 0) {
        posix_spawn_file_actions_destroy(&file_actions);
    }

    if (result != 0) {
        GameRunning.store(false);
        error("Failed to Launch the game! launcher closing soon");
        return;
    } else {
        int status = 0;
        waitpid(pid, &status, 0);
        GameRunning.store(false);
        error("Game Closed! launcher closing soon");
    }

    std::this_thread::sleep_for(std::chrono::seconds(5));
    exit(2);
}
#endif

void InitGame(const beammp_fs_string& Dir) {
    if (!options.no_launch && !GameRunning.exchange(true)) {
        std::thread Game(StartGame, Dir);
        Game.detach();
    }
}
