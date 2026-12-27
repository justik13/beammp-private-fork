/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "Logger.h"
#include "Network/network.hpp"
#include "Options.h"
#include "Utils.h"
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
namespace fs = std::filesystem;

std::string Branch;
std::string ConfiguredNickname = "Player";
std::string ServerPassword = "";
std::string UpdateRepo = "justik13/beammp-private-fork";
bool AutoUpdate = false;
std::vector<Bookmark> Bookmarks;
std::string LastConnectIP = "";
int LastConnectPort = 30814;
std::filesystem::path CachingDirectory = std::filesystem::path("./Resources");
bool deleteDuplicateMods = false;

void ParseConfig(const nlohmann::json& d) {
    if (d.contains("Port") && d["Port"].is_number()) {
        options.port = d["Port"].get<int>();
    }
    if (d.contains("Nickname") && d["Nickname"].is_string()) {
        std::string nick = d["Nickname"].get<std::string>();
        if (!nick.empty()) {
            ConfiguredNickname = nick;
        }
    }
    if (d.contains("ServerPassword") && d["ServerPassword"].is_string()) {
        ServerPassword = d["ServerPassword"].get<std::string>();
    }
    if (d.contains("UpdateRepo") && d["UpdateRepo"].is_string()) {
        UpdateRepo = d["UpdateRepo"].get<std::string>();
    }
    if (d.contains("AutoUpdate") && d["AutoUpdate"].is_boolean()) {
        AutoUpdate = d["AutoUpdate"].get<bool>();
    }
    // Default -1
    // Release 1
    // EA 2
    // Dev 3
    // Custom 3
    if (d.contains("Build") && d["Build"].is_string()) {
        Branch = d["Build"].get<std::string>();
        for (char& c : Branch)
            c = char(tolower(c));
    }
    if (d.contains("CachingDirectory") && d["CachingDirectory"].is_string()) {
        CachingDirectory = std::filesystem::path(Utils::ToWString(d["CachingDirectory"].get<std::string>()));
        info(beammp_wide("Mod caching directory: ") + beammp_fs_string(CachingDirectory.native()));
    }

    if (d.contains("Dev") && d["Dev"].is_boolean()) {
        bool dev = d["Dev"].get<bool>();
        options.verbose = dev;
        options.no_download = dev;
        options.no_launch = dev;
        options.no_update = dev;
    }

    if (d.contains(("DeleteDuplicateMods")) && d["DeleteDuplicateMods"].is_boolean()) {
        deleteDuplicateMods = d["DeleteDuplicateMods"].get<bool>();
    }
    if (d.contains("LastIP") && d["LastIP"].is_string()) {
        LastConnectIP = d["LastIP"].get<std::string>();
    }
    if (d.contains("LastPort") && d["LastPort"].is_number_integer()) {
        int lp = d["LastPort"].get<int>();
        if (lp >= 1 && lp <= 65535) {
            LastConnectPort = lp;
        }
    }
    Bookmarks.clear();
    if (d.contains("Bookmarks") && d["Bookmarks"].is_array()) {
        for (const auto& entry : d["Bookmarks"]) {
            if (!entry.is_object() || !entry.contains("ip") || !entry["ip"].is_string()) {
                continue;
            }
            Bookmark bm;
            bm.ip = entry["ip"].get<std::string>();
            if (bm.ip.empty()) {
                continue;
            }
            if (entry.contains("port") && entry["port"].is_number_integer()) {
                int bp = entry["port"].get<int>();
                if (bp >= 1 && bp <= 65535) {
                    bm.port = bp;
                }
            }
            if (entry.contains("password") && entry["password"].is_string()) {
                bm.password = entry["password"].get<std::string>();
            }
            Bookmarks.push_back(std::move(bm));
        }
    }
}

bool ConfigSave() {
    auto resU8 = CachingDirectory.u8string();
    std::string resUtf8(resU8.begin(), resU8.end());
    nlohmann::json bmArr = nlohmann::json::array();
    for (const auto& bm : Bookmarks) {
        bmArr.push_back({
            { "ip", bm.ip },
            { "port", bm.port },
            { "password", bm.password }
        });
    }
    nlohmann::json d = {
        { "Port", options.port },
        { "Nickname", ConfiguredNickname },
        { "ServerPassword", ServerPassword },
        { "AutoUpdate", AutoUpdate },
        { "UpdateRepo", UpdateRepo },
        { "Build", Branch.empty() ? "Default" : Branch },
        { "CachingDirectory", resUtf8.empty() ? "./Resources" : resUtf8 },
        { "LastIP", LastConnectIP },
        { "LastPort", LastConnectPort },
        { "Bookmarks", bmArr }
    };
    if (deleteDuplicateMods) {
        d["DeleteDuplicateMods"] = true;
    }
    std::ofstream cfg("Launcher.cfg", std::ios::trunc);
    if (!cfg.is_open()) {
        error("Failed to write Launcher.cfg!");
        return false;
    }
    cfg << d.dump(4) << "\n";
    cfg.flush();
    return cfg.good();
}

void ConfigInit() {
    if (fs::exists("Launcher.cfg")) {
        std::ifstream cfg("Launcher.cfg");
        if (cfg.is_open()) {
            auto Size = fs::file_size("Launcher.cfg");
            std::string Buffer(Size, 0);
            cfg.read(&Buffer[0], Size);
            cfg.close();
            nlohmann::json d = nlohmann::json::parse(Buffer, nullptr, false);
            if (d.is_discarded()) {
                error("Launcher.cfg failed to parse; using defaults.");
                return;
            }
            ParseConfig(d);
        } else {
            error("Failed to open Launcher.cfg; using defaults.");
        }
    } else {
        ConfigSave();
    }
}
