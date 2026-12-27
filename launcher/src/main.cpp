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
#include <thread>
#include "Options.h"

Options options;

[[noreturn]] void flush() {
    while (true) {
        std::cout.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

int main(int argc, const char** argv) try {
#if defined(_WIN32)
    GetEP(Utils::ToWString(std::string(argv[0])).c_str());
    SetCurrentDirectoryW(GetBP().c_str());
#elif defined(__linux__)
    system("clear");
    GetEP(Utils::ToWString(std::string(argv[0])).c_str());
#endif

    curl_global_init(CURL_GLOBAL_ALL);

    InitLog();
    ConfigInit();
    InitOptions(argc, argv, options);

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

    try {
        HTTP::StartProxy();
    } catch (const std::exception& e) {
        error(std::string("Failed to start HTTP proxy: Some in-game functions may not work. Error: ") + e.what());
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
