/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "Logger.h"
#include "Network/network.hpp"
#include "Options.h"
#include "Startup.h"
#include "Utils.h"
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string_view>
#include <nlohmann/json.hpp>
namespace fs = std::filesystem;

static std::mutex gConfigMutex;
static std::string gConfiguredNickname = "Player";
static std::string gServerPassword = "";
static std::string gUpdateRepo = "justik13/beammp-private-fork";
static bool gAutoUpdate = false;
std::vector<Bookmark> Bookmarks;
std::string LastConnectIP = "";
int LastConnectPort = 30814;
static std::filesystem::path gCachingDirectory = std::filesystem::path("./Resources");
bool deleteDuplicateMods = false;

std::string GetConfiguredNickname() {
    std::lock_guard lock(gConfigMutex);
    return gConfiguredNickname;
}
void SetConfiguredNickname(const std::string& val) {
    std::lock_guard lock(gConfigMutex);
    gConfiguredNickname = val;
}
std::string GetServerPassword() {
    std::lock_guard lock(gConfigMutex);
    return gServerPassword;
}
void SetServerPassword(const std::string& val) {
    std::lock_guard lock(gConfigMutex);
    gServerPassword = val;
}
std::filesystem::path GetCachingDirectory() {
    std::lock_guard lock(gConfigMutex);
    return gCachingDirectory;
}
void SetCachingDirectory(const std::filesystem::path& val) {
    std::lock_guard lock(gConfigMutex);
    gCachingDirectory = val;
}
std::string GetUpdateRepo() {
    std::lock_guard lock(gConfigMutex);
    return gUpdateRepo;
}
bool GetAutoUpdate() {
    std::lock_guard lock(gConfigMutex);
    return gAutoUpdate;
}
void SetAutoUpdate(bool val) {
    std::lock_guard lock(gConfigMutex);
    gAutoUpdate = val;
}

static bool IsValidUpdateRepo(const std::string& repo) {
    size_t slash = repo.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= repo.size()) {
        return false;
    }
    if (repo.find('/', slash + 1) != std::string::npos) {
        return false;
    }
    auto isValidPart = [](std::string_view part) {
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        for (unsigned char ch : part) {
            bool ok = (ch >= 'a' && ch <= 'z')
                || (ch >= 'A' && ch <= 'Z')
                || (ch >= '0' && ch <= '9')
                || ch == '.' || ch == '_' || ch == '-';
            if (!ok) {
                return false;
            }
        }
        return true;
    };
    return isValidPart(std::string_view(repo).substr(0, slash))
        && isValidPart(std::string_view(repo).substr(slash + 1));
}

void ParseConfig(const nlohmann::json& d) {
    if (!d.is_object()) {
        error("Launcher.cfg root is not a JSON object; using defaults.");
        return;
    }
    if (d.contains("Port") && d["Port"].is_number_integer()) {
        int port = d["Port"].get<int>();
        if (port >= 1 && port <= 65535) {
            options.port = static_cast<unsigned int>(port);
        } else {
            warn("Launcher.cfg Port out of range (1..65535); ignoring.");
        }
    }
    if (d.contains("Nickname") && d["Nickname"].is_string()) {
        std::string nick = d["Nickname"].get<std::string>();
        if (!nick.empty()) {
            SetConfiguredNickname(nick);
        }
    }
    if (d.contains("ServerPassword") && d["ServerPassword"].is_string()) {
        SetServerPassword(d["ServerPassword"].get<std::string>());
    }
    if (d.contains("UpdateRepo") && d["UpdateRepo"].is_string()) {
        std::string repo = d["UpdateRepo"].get<std::string>();
        if (IsValidUpdateRepo(repo)) {
            std::lock_guard lock(gConfigMutex);
            gUpdateRepo = std::move(repo);
        } else {
            warn("Launcher.cfg UpdateRepo has invalid format; keeping default.");
        }
    }
    if (d.contains("AutoUpdate") && d["AutoUpdate"].is_boolean()) {
        SetAutoUpdate(d["AutoUpdate"].get<bool>());
    }
    if (d.contains("CachingDirectory") && d["CachingDirectory"].is_string()) {
        auto dir = std::filesystem::path(Utils::ToWString(d["CachingDirectory"].get<std::string>()));
        SetCachingDirectory(dir);
        info(beammp_wide("Mod caching directory: ") + beammp_fs_string(dir.native()));
    }

    if (d.contains("Dev") && d["Dev"].is_boolean()) {
        bool dev = d["Dev"].get<bool>();
        options.verbose = dev;
        options.no_download = dev;
        options.no_launch = dev;
        options.no_update = dev;
    }

    if (d.contains("DeleteDuplicateMods") && d["DeleteDuplicateMods"].is_boolean()) {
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
    std::string nickname;
    std::string password;
    std::string updateRepo;
    bool autoUpdate = false;
    fs::path cachingDir;
    {
        std::lock_guard lock(gConfigMutex);
        nickname = gConfiguredNickname;
        password = gServerPassword;
        updateRepo = gUpdateRepo;
        autoUpdate = gAutoUpdate;
        cachingDir = gCachingDirectory;
    }

    auto resU8 = cachingDir.u8string();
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
        { "Nickname", nickname },
        { "ServerPassword", password },
        { "AutoUpdate", autoUpdate },
        { "UpdateRepo", updateRepo },
        { "CachingDirectory", resUtf8.empty() ? "./Resources" : resUtf8 },
        { "LastIP", LastConnectIP },
        { "LastPort", LastConnectPort },
        { "Bookmarks", bmArr }
    };
    if (deleteDuplicateMods) {
        d["DeleteDuplicateMods"] = true;
    }

    const fs::path dstPath = GetBP() / beammp_wide("Launcher.cfg");
    const fs::path tmpPath = GetBP() / beammp_wide("Launcher.cfg.tmp");
    const std::string dumped = d.dump(4, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";

    bool writeOk = false;
    {
        std::ofstream cfg(tmpPath, std::ios::binary | std::ios::trunc);
        if (!cfg.is_open()) {
            error("Failed to open Launcher.cfg.tmp for writing!");
            return false;
        }
        cfg.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        cfg.flush();
        writeOk = cfg.good();
    }
    if (!writeOk) {
        error("Failed to write Launcher.cfg.tmp!");
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        return false;
    }
    std::error_code ec;
    fs::rename(tmpPath, dstPath, ec);
    if (ec) {
        error("Failed to atomically replace Launcher.cfg: " + ec.message());
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        return false;
    }
    return true;
}

void ConfigInit() {
    const fs::path cfgPath = GetBP() / beammp_wide("Launcher.cfg");
    std::error_code ec;
    if (fs::exists(cfgPath, ec) && !ec) {
        std::ifstream cfg(cfgPath, std::ios::binary);
        if (cfg.is_open()) {
            const uintmax_t size = fs::file_size(cfgPath, ec);
            if (ec || size > 16ULL * 1024 * 1024) {
                error("Launcher.cfg invalid size; using defaults.");
                return;
            }
            std::string buffer(static_cast<size_t>(size), '\0');
            if (!buffer.empty()) {
                cfg.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                buffer.resize(static_cast<size_t>(cfg.gcount()));
            }
            cfg.close();
            nlohmann::json d = nlohmann::json::parse(buffer, nullptr, false);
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
