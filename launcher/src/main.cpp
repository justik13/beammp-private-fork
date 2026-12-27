/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "Gui.h"
#include "Http.h"
#include "Logger.h"
#include "Network/network.hpp"
#include "Security/Init.h"
#include "Startup.h"
#include "Utils.h"
#include <curl/curl.h>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>
#include <vector>
#include "Options.h"
#if defined(_WIN32)
#include <shellapi.h>
#endif

Options options;

[[noreturn]] void flush() {
    while (true) {
        std::cout.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

int main(int argc, const char** argv) try {
    std::vector<std::string> utf8Args;
    std::vector<const char*> utf8Argv;
    int effArgc = argc;
    const char** effArgv = argv;

#if defined(_WIN32)
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv != nullptr && wargc > 0) {
        utf8Args.reserve(static_cast<size_t>(wargc));
        utf8Argv.reserve(static_cast<size_t>(wargc) + 1);
        for (int i = 0; i < wargc; ++i) {
            utf8Args.push_back(Utils::FromWString(wargv[i] ? std::wstring(wargv[i]) : std::wstring()));
        }
        LocalFree(wargv);
        for (const auto& s : utf8Args) {
            utf8Argv.push_back(s.c_str());
        }
        utf8Argv.push_back(nullptr);
        effArgc = wargc;
        effArgv = utf8Argv.data();
    }
    GetEP(Utils::ToWString(std::string(effArgv[0])).c_str());
    SetCurrentDirectoryW(GetBP().c_str());
#elif defined(__linux__)
    system("clear");
    GetEP(Utils::ToWString(std::string(effArgv[0])).c_str());
#endif

    curl_global_init(CURL_GLOBAL_ALL);

    InitLog();
    ConfigInit();
    InitOptions(effArgc, effArgv, options);

#if defined(_WIN32)
    if (options.show_console) {
        AllocConsole();
        FILE* fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }
#endif

#ifdef DEBUG
    std::thread th(flush);
    th.detach();
#endif

    InitLauncher();

    info("BeamMP Private Fork Launcher ready.");

    try {
        LegitimacyCheck();
    } catch (std::exception& e) {
        error("Failure in LegitimacyCheck: " + std::string(e.what()));
        SetUiStatus("Не найдена папка игры BeamNG.drive", true);
    }

#if defined(_WIN32)
    std::thread([]() {
        CoreNetwork();
    }).detach();
    return RunLauncherGui();
#else
    PreGame(GetGameDir());
    InitGame(GetGameDir());
    CoreNetwork();
#endif
} catch (const std::exception& e) {
    error(std::string("Exception in main(): ") + e.what());
#if defined(_WIN32)
    if (!GetConsoleWindow()) {
        MessageBoxW(nullptr, Utils::ToWString(e.what()).c_str(), L"BeamMP Launcher", MB_OK | MB_ICONERROR);
    } else
#endif
    {
        info("Closing in 5 seconds");
        info("If this keeps happening, check: https://github.com/justik13/beammp-private-fork");
        std::this_thread::sleep_for(std::chrono::seconds(5));
    }
}
