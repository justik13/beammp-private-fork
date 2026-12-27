/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#include "Network/network.hpp"
#include <chrono>
#include <iomanip>
#include <ios>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/err.h>
#include <openssl/evp.h>

#if defined(_WIN32)
#include <ws2tcpip.h>
#elif defined(__linux__)
#include <arpa/inet.h>
#include <cstring>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include "Logger.h"
#include "Startup.h"
#include <Utils.h>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <string_view>
#include <thread>

#include "hashpp.h"

extern std::string Username;

namespace fs = std::filesystem;

void CheckForDir() {
    if (!fs::exists(CachingDirectory)) {
        try {
            fs::create_directories(CachingDirectory);
        } catch (const std::exception& e) {
            error(std::string("Failed to create caching directory: ") + e.what() + ". This is a fatal error. Please make sure to configure a directory which you have permission to create, read and write from/to.");
            std::this_thread::sleep_for(std::chrono::seconds(3));
            std::exit(1);
        }
    }
}
void WaitForConfirm() {
    while (!Terminate && !ModLoaded) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ModLoaded = false;
}

void Abord() {
    Terminate = true;
    TCPTerminate = true;
    info("Terminated!");
}

namespace {

constexpr std::string_view kForkProtocolVersion = "fork-1";

bool IsLowerHex64(const std::string& s) {
    if (s.size() != 64) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::string TranslateAuthError(const std::string& msg) {
    if (msg.find("Protocol version mismatch") != std::string::npos) {
        return "Несовместимая версия протокола: сервер требует fork-1. Обновите лаунчер или сервер.";
    }
    if (msg.find("Too many failed authentication attempts") != std::string::npos) {
        std::string secs;
        const std::string marker = "Try again in ";
        size_t pos = msg.find(marker);
        if (pos != std::string::npos) {
            size_t start = pos + marker.size();
            while (start < msg.size() && msg[start] >= '0' && msg[start] <= '9') {
                secs.push_back(msg[start]);
                ++start;
            }
        }
        if (!secs.empty()) {
            return "Слишком много неудачных попыток входа. Повторите через " + secs + " сек.";
        }
        return "Слишком много неудачных попыток входа. Повторите позже.";
    }
    if (msg.find("Invalid server password") != std::string::npos) {
        return "Неверный пароль сервера.";
    }
    if (msg.find("Invalid nickname") != std::string::npos) {
        return "Некорректный никнейм.";
    }
    if (msg.find("Outdated version") != std::string::npos) {
        return "Устаревшая версия лаунчера. Обновите лаунчер.";
    }
    return msg;
}

} // namespace

std::string Auth(SOCKET Sock) {
    TCPSend("VC" + GetVer(), Sock);

    auto Res = TCPRcv(Sock);

    if (Res.empty()) {
        Abord();
        CoreSend("L");
        return "";
    }
    if (Res[0] == 'E' || Res[0] == 'K') {
        UUl(TranslateAuthError(Res.substr(1)));
        Abord();
        CoreSend("L");
        return "";
    }

    if (Res.size() < 2 || Res[0] != 'A') {
        UUl("Несовместимая версия протокола: сервер не поддерживает fork-1. Обновите сервер.");
        Abord();
        CoreSend("L");
        return "";
    }

    nlohmann::json challenge = nlohmann::json::parse(Res.substr(1), nullptr, false);
    if (challenge.is_discarded() || !challenge.is_object()
        || !challenge.contains("proto") || !challenge["proto"].is_string()
        || !challenge.contains("nonce") || !challenge["nonce"].is_string()
        || !challenge.contains("pw") || !challenge["pw"].is_boolean()) {
        UUl("Несовместимая версия протокола: сервер не поддерживает fork-1. Обновите сервер.");
        Abord();
        CoreSend("L");
        return "";
    }

    const std::string serverProto = challenge["proto"].get<std::string>();
    const std::string nonce = challenge["nonce"].get<std::string>();
    const bool needsPassword = challenge["pw"].get<bool>();

    if (serverProto != kForkProtocolVersion || !IsLowerHex64(nonce)) {
        UUl("Несовместимая версия протокола: сервер требует fork-1. Обновите лаунчер или сервер.");
        Abord();
        CoreSend("L");
        return "";
    }

    std::string passwordHash;
    if (needsPassword) {
        passwordHash = Utils::GetSha256HashReallyFast(nonce + ":" + ServerPassword, beammp_wide("auth"));
        if (!IsLowerHex64(passwordHash)) {
            UUl("Ошибка вычисления хэша пароля.");
            Abord();
            CoreSend("L");
            return "";
        }
    }

    nlohmann::json authPayload = {
        { "h", passwordHash },
        { "proto", kForkProtocolVersion },
        { "u", Username.empty() ? ConfiguredNickname : Username }
    };
    TCPSend(authPayload.dump(), Sock);
    if (Terminate) {
        CoreSend("L");
        return "";
    }

    Res = TCPRcv(Sock);
    if (Res.empty()) {
        Abord();
        CoreSend("L");
        return "";
    }
    if (Res[0] == 'E' || Res[0] == 'K') {
        UUl(TranslateAuthError(Res.substr(1)));
        Abord();
        CoreSend("L");
        return "";
    }
    if (Res[0] != 'P') {
        UUl("Ошибка авторизации: неожиданный ответ сервера.");
        Abord();
        CoreSend("L");
        return "";
    }

    Res = Res.substr(1);
    int parsedClientId = -1;
    auto [idPtr, idEc] = std::from_chars(Res.data(), Res.data() + Res.size(), parsedClientId);
    if (!Res.empty() && idEc == std::errc {} && idPtr == Res.data() + Res.size() && parsedClientId >= 0) {
        ClientID.store(parsedClientId);
    } else {
        Abord();
        CoreSend("L");
        UUl("Ошибка авторизации!");
        return "";
    }
    TCPSend("SR", Sock);
    if (Terminate) {
        CoreSend("L");
        return "";
    }

    Res = TCPRcv(Sock);

    if (Res.empty() || Res == "-") {
        info("Didn't Receive any mods...");
        CoreSend("L");
        TCPSend("Done", Sock);
        info("Done!");
        return "";
    }

    if (Res[0] == 'E' || Res[0] == 'K') {
        UUl(TranslateAuthError(Res.substr(1)));
        Abord();
        CoreSend("L");
        return "";
    }
    return Res;
}

void UpdateUl(bool D, const std::string& msg) {
    if (D)
        SetUlStatus("UlDownloading Resource " + msg);
    else
        SetUlStatus("UlLoading Resource " + msg);
}

float DownloadSpeed = 0;

void AsyncUpdate(uint64_t& Rcv, uint64_t Size, const std::string& Name) {
    do {
        double pr = double(Rcv) / double(Size) * 100;
        std::string Per = std::to_string(trunc(pr * 10) / 10);
        std::string SpeedString = "";
        if (DownloadSpeed > 0.01) {
            std::stringstream ss;
            ss << " at " << std::setprecision(1) << std::fixed << DownloadSpeed << " Mbit/s";
            SpeedString = ss.str();
        }
        UpdateUl(true, Name + " (" + Per.substr(0, Per.find('.') + 2) + "%)" + SpeedString);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (!Terminate && Rcv < Size);
}

// MICROSOFT, I DONT CARE, WRITE BETTER CODE
#undef min

std::vector<char> TCPRcvRaw(SOCKET Sock, uint64_t& GRcv, uint64_t Size) {
    if (Sock == -1) {
        Terminate = true;
        UUl("Invalid Socket");
        return {};
    }
    std::vector<char> File(Size);
    uint64_t Rcv = 0;

    auto start = std::chrono::high_resolution_clock::now();

    int i = 0;
    do {
        // receive at most some MB at a time
        uint64_t Len = std::min<uint64_t>((Size - Rcv), 1 * 1024 * 1024);
        if (Len == 0) {
            error("Download size miscalculation");
            break;
        }

        int Temp = RecvWaitAll(Sock, &File[Rcv], Len);
        if (Temp == -1 || Temp == 0) {
            debug("Recv returned: " + std::to_string(Temp));
            if (Temp == -1) {
                error("Socket error during download: " + std::to_string(WSAGetLastError()));
            }
            UUl("Socket Closed Code 1");
            KillSocket(Sock);
            Terminate = true;
            return {};
        }
        Rcv += Temp;
        GRcv += Temp;

        auto end = std::chrono::high_resolution_clock::now();
        auto difference = end - start;
        double bits_per_s = double(Rcv * 8) / double(std::chrono::duration_cast<std::chrono::milliseconds>(difference).count());
        double megabits_per_s = bits_per_s / 1000;
        DownloadSpeed = megabits_per_s;
        // every 8th iteration print the speed
        if (i % 8 == 0) {
            debug("Download speed: " + std::to_string(uint32_t(megabits_per_s)) + "Mbit/s");
        }
        ++i;
    } while (Rcv < Size && !Terminate);
    return File;
}
std::vector<char> SingleNormalDownload(SOCKET MSock, uint64_t Size, const std::string& Name) {
    DownloadSpeed = 0;

    uint64_t GRcv = 0;

    std::thread Au([&] { AsyncUpdate(GRcv, Size, Name); });

    const std::vector<char> MData = TCPRcvRaw(MSock, GRcv, Size);

    if (MData.empty()) {
        KillSocket(MSock);
        Terminate = true;
        Au.join();
        return {};
    }

    // ensure that GRcv is good before joining the async update thread
    GRcv = MData.size();
    if (GRcv != Size) {
        error("Something went wrong during download; didn't get enough data. Expected " + std::to_string(Size) + " bytes, got " + std::to_string(GRcv) + " bytes instead");
        Terminate = true;
        Au.join();
        return {};
    }

    Au.join();
    return MData;
}

struct ModInfo {
    static std::optional<std::pair<bool, std::vector<ModInfo>>> ParseModInfosFromPacket(const std::string& packet) {
        bool success = false;
        std::vector<ModInfo> modInfos;
        try {
            auto json = nlohmann::json::parse(packet);
            if (json.empty()) {
                return std::make_pair(true, modInfos);
            }

            for (const auto& entry : json) {
                ModInfo modInfo {
                    .FileName = entry["file_name"],
                    .FileSize = entry["file_size"],
                    .Hash = entry["hash"],
                    .HashAlgorithm = entry["hash_algorithm"],
                };

                if (entry.contains("protected")) {
                    modInfo.Protected = entry["protected"];
                }

                if (auto fsFile = std::filesystem::path(modInfo.FileName);
                    !fsFile.has_filename() || fsFile.filename().string() != modInfo.FileName ||
                    !fsFile.filename().has_extension() || fsFile.filename().extension() != ".zip"){
                    return std::nullopt;
                }

                modInfos.push_back(modInfo);
                success = true;
            }
        } catch (const std::exception& e) {
            debug(std::string("Failed to receive mod list: ") + e.what());
            debug("Failed to receive new mod list format! This server may be outdated, but everything should still work as expected.");
        }
        return std::make_pair(success, modInfos);
    }
    std::string FileName;
    size_t FileSize;
    std::string Hash;
    std::string HashAlgorithm;
    bool Protected = false;
};

nlohmann::json modUsage = {};

void UpdateModUsage(const std::string& fileName) {
    try {
        fs::path usageFile = CachingDirectory / "mods.json";

        if (!fs::exists(usageFile)) {
            if (std::ofstream file(usageFile); !file.is_open()) {
                error("Failed to create mods.json");
                return;
            } else {
                file.close();
            }
        }

        std::fstream file(usageFile, std::ios::in | std::ios::out);
        if (!file.is_open()) {
            error("Failed to open or create mods.json");
            return;
        }

        if (modUsage.empty()) {
            auto Size = fs::file_size(CachingDirectory / "mods.json");
            std::string modsJson(Size, 0);
            file.read(&modsJson[0], Size);

            if (!modsJson.empty()) {
                auto parsedModJson = nlohmann::json::parse(modsJson, nullptr, false);

                if (parsedModJson.is_object())
                    modUsage = parsedModJson;
            }
        }

        modUsage[fileName] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

        file.clear();
        file.seekp(0, std::ios::beg);
        file << modUsage.dump();
        file.close();
    } catch (std::exception& e) {
        error("Failed to update mods.json: " + std::string(e.what()));
    }
}


void NewSyncResources(SOCKET Sock, const std::string& Mods, const std::vector<ModInfo> ModInfos) {
    if (ModInfos.empty()) {
        CoreSend("L");
        TCPSend("Done", Sock);
        info("Done!");
        return;
    }

    if (!SecurityWarning())
        return;

    info("Checking Resources...");

    CheckForDir();

    std::string t;
    for (const auto& mod : ModInfos) {
        t += mod.FileName + ";";
    }

    if (t.empty())
        CoreSend("L");
    else
        CoreSend("L" + t);
    t.clear();

    info("Syncing...");

    std::vector<std::pair<std::string, std::filesystem::path>> CachedMods = {};
    if (deleteDuplicateMods) {
        for (const auto& entry : fs::directory_iterator(CachingDirectory)) {
            const std::string filename = entry.path().filename().string();
            if (entry.is_regular_file() && entry.path().extension() == ".zip" && filename.length() > 10) {
                CachedMods.push_back(std::make_pair(filename.substr(0, filename.length() - 13) + ".zip", entry.path()));
            }
        }
    }

    int ModNo = 0;
    int TotalMods = ModInfos.size();
    for (auto ModInfoIter = ModInfos.begin(), AlsoModInfoIter = ModInfos.begin(); ModInfoIter != ModInfos.end() && !Terminate; ++ModInfoIter, ++AlsoModInfoIter) {
        ++ModNo;
        if (deleteDuplicateMods) {
            for (auto& CachedMod : CachedMods) {
                const bool cachedModExists = CachedMod.first == ModInfoIter->FileName;
                const bool cachedModIsNotNewestVersion = CachedMod.second.stem().string() + ".zip" != std::filesystem::path(ModInfoIter->FileName).stem().string() + "-" + ModInfoIter->Hash.substr(0, 8) + ".zip";
                if (cachedModExists && cachedModIsNotNewestVersion) {
                    debug("Found duplicate mod '" + CachedMod.second.stem().string() + ".zip" + "' in cache, removing it");
                    std::filesystem::remove(CachedMod.second);
                    break;
                }
            }
        }
        if (ModInfoIter->Hash.length() < 8 || ModInfoIter->HashAlgorithm != "sha256") {
            error("Unsupported hash algorithm or invalid hash for '" + ModInfoIter->FileName + "'");
            Terminate = true;
            return;
        }
        auto FileName = std::filesystem::path(ModInfoIter->FileName).stem().string() + "-" + ModInfoIter->Hash.substr(0, 8) + std::filesystem::path(ModInfoIter->FileName).extension().string();
        auto PathToSaveTo = (CachingDirectory / FileName);
        if (fs::exists(PathToSaveTo) && Utils::GetSha256HashReallyFastFile(PathToSaveTo.native()) == ModInfoIter->Hash) {
            debug("Mod '" + FileName + "' found in cache");
            UpdateUl(false, std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + ModInfoIter->FileName);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            try {
                if (!fs::exists(GetGamePath() / beammp_wide("mods/multiplayer"))) {
                    fs::create_directories(GetGamePath() / beammp_wide("mods/multiplayer"));
                }
                auto modname = ModInfoIter->FileName;
#if defined(__linux__)
                // Linux version of the game doesnt support uppercase letters in mod names
                for (char& c : modname) {
                    c = ::tolower(c);
                }
#endif
                debug("Mod name: " + modname);
                auto name = std::filesystem::path(GetGamePath()) / "mods/multiplayer" / modname;
                fs::path tmp_name = name;
                tmp_name += ".tmp";

                fs::copy_file(PathToSaveTo, tmp_name, fs::copy_options::overwrite_existing);
                fs::rename(tmp_name, name);
                UpdateModUsage(FileName);
            } catch (std::exception& e) {
                error("Failed copy to the mods folder! " + std::string(e.what()));
                Terminate = true;
                continue;
            }
            WaitForConfirm();
            continue;
        } else if (auto OldCachedPath = CachingDirectory / std::filesystem::path(ModInfoIter->FileName).filename();
                   fs::exists(OldCachedPath) && Utils::GetSha256HashReallyFastFile(OldCachedPath.native()) == ModInfoIter->Hash) {
            debug("Mod '" + ModInfoIter->FileName + "' found in Resources/, installing directly without duplicating cache");
            UpdateUl(false, std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + ModInfoIter->FileName);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            try {
                if (!fs::exists(GetGamePath() / beammp_wide("mods/multiplayer"))) {
                    fs::create_directories(GetGamePath() / beammp_wide("mods/multiplayer"));
                }

                auto modname = ModInfoIter->FileName;

#if defined(__linux__)
                // Linux version of the game doesnt support uppercase letters in mod names
                for (char& c : modname) {
                    c = ::tolower(c);
                }
#endif

                debug("Mod name: " + modname);
                auto name = std::filesystem::path(GetGamePath()) / "mods/multiplayer" / modname;
                fs::path tmp_name = name;
                tmp_name += ".tmp";

                fs::copy_file(OldCachedPath, tmp_name, fs::copy_options::overwrite_existing);
                fs::rename(tmp_name, name);
                UpdateModUsage(OldCachedPath.filename().string());
            } catch (std::exception& e) {
                error("Failed copy to the mods folder! " + std::string(e.what()));
                Terminate = true;
                continue;
            }
            WaitForConfirm();
            continue;
        }

        if (ModInfoIter->Protected) {
            std::string expectedShort = ModInfoIter->Hash.size() >= 8 ? ModInfoIter->Hash.substr(0, 8) : ModInfoIter->Hash;
            auto dirU8 = fs::absolute(CachingDirectory).u8string();
            std::string dirUtf8(dirU8.begin(), dirU8.end());
            std::string message = "Missing or outdated mod '" + ModInfoIter->FileName + "'. Place the exact .zip into: " + dirUtf8 + " (expected sha256: " + expectedShort + "...)";

            error(message);
            UUl(message);
            Terminate = true;
            return;
        }

        CheckForDir();
        std::string FName = ModInfoIter->FileName;
        do {
            debug(beammp_wide("Loading file '") + Utils::ToWString(FName) + beammp_wide("' to '") + beammp_fs_string(PathToSaveTo) + beammp_wide("'"));
            TCPSend("f" + ModInfoIter->FileName, Sock);

            std::string Data = TCPRcv(Sock);
            if (Data == "CO" || Terminate) {
                Terminate = true;
                UUl("Server cannot find " + FName);
                break;
            }

            if (Data != "AG") {
                UUl("Received corrupted download confirmation, aborting download.");
                debug("Corrupted download confirmation: " + Data);
                Terminate = true;
                break;
            }

            std::string Name = std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + FName;

            std::vector<char> DownloadedFile = SingleNormalDownload(Sock, ModInfoIter->FileSize, Name);

            if (Terminate)
                break;
            UpdateUl(false, std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + FName);

            // 1. write downloaded file to disk
            {
                std::ofstream OutFile(PathToSaveTo, std::ios::binary | std::ios::trunc);
                OutFile.write(DownloadedFile.data(), DownloadedFile.size());
                OutFile.flush();
            }
            // 2. verify size and hash
            if (std::filesystem::file_size(PathToSaveTo) != DownloadedFile.size()) {
                error(beammp_wide("Failed to write the entire file '") + beammp_fs_string(PathToSaveTo) + beammp_wide("' correctly (file size mismatch)"));
                Terminate = true;
            }

            if (Utils::GetSha256HashReallyFastFile(PathToSaveTo.native()) != ModInfoIter->Hash) {
                error(beammp_wide("Failed to write or download the entire file '") + beammp_fs_string(PathToSaveTo) + beammp_wide("' correctly (hash mismatch)"));
                Terminate = true;
            }
        } while (fs::file_size(PathToSaveTo) != ModInfoIter->FileSize && !Terminate);
        if (!Terminate) {
            if (!fs::exists(GetGamePath() / beammp_wide("mods/multiplayer"))) {
                fs::create_directories(GetGamePath() / beammp_wide("mods/multiplayer"));
            }

// Linux version of the game doesnt support uppercase letters in mod names
#if defined(__linux__)
            for (char& c : FName) {
                c = ::tolower(c);
            }
#endif
            auto name = std::filesystem::path(GetGamePath()) / "mods/multiplayer" / FName;
            auto tmp_name = name;
            tmp_name += ".tmp";

            std::error_code ec;
            fs::copy_file(PathToSaveTo, tmp_name, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                error(beammp_wide("Error in copy_file during download of ") + beammp_fs_string(PathToSaveTo) + beammp_wide(": ") + Utils::ToWString(ec.message()));
                break;
            }
            fs::rename(tmp_name, name);
            UpdateModUsage(FName);
        }
        WaitForConfirm();
    }

    if (!Terminate) {
        TCPSend("Done", Sock);
        info("Done!");
    } else {
        SetUlStatus("Ulstart");
        info("Connection Terminated!");
    }
}

void SyncResources(SOCKET Sock) {
    std::string Ret = Auth(Sock);
    if (Ret.empty()) {
        return;
    }

    debug("Mod info: " + Ret);

    auto ParsedInfo = ModInfo::ParseModInfosFromPacket(Ret);
    if (!ParsedInfo.has_value()) {
        error("Invalid mod info");
        UUl("Некорректный список модов от сервера.");
        Terminate = true;
        return;
    }
    auto [success, modInfo] = ParsedInfo.value();
    if (!success) {
        error("Unsupported legacy mod list format");
        UUl("Несовместимый формат списка модов: требуется сервер fork-1.");
        Terminate = true;
        return;
    }

    NewSyncResources(Sock, Ret, modInfo);
}
