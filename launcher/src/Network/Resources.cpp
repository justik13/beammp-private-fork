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

#include "Logger.h"
#include "Startup.h"
#include <Utils.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "hashpp.h"

namespace fs = std::filesystem;

static bool CheckForDir() {
    const fs::path cacheDir = GetCachingDirectory();
    std::error_code ec;
    if (!fs::exists(cacheDir, ec)) {
        try {
            fs::create_directories(cacheDir);
        } catch (const std::exception& e) {
            std::string msg = std::string("Failed to create caching directory: ") + e.what();
            error(msg);
            UUl(msg);
            Terminate.store(true);
            return false;
        }
    }
    return true;
}
void WaitForConfirm() {
    while (!Terminate.load() && !ModLoaded.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ModLoaded.store(false);
}

void Abord() {
    Terminate.store(true);
    TCPTerminate.store(true);
    info("Terminated!");
}

namespace {

constexpr std::string_view kForkProtocolVersion = "fork-1";
constexpr uint64_t kMaxModFileSize = 2ULL * 1024 * 1024 * 1024;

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

bool IsHex64AndLower(std::string& s) {
    if (s.size() != 64) {
        return false;
    }
    for (char& c : s) {
        if (c >= 'A' && c <= 'F') {
            c = static_cast<char>(c - 'A' + 'a');
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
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
        passwordHash = Utils::GetSha256HashReallyFast(nonce + ":" + GetServerPassword(), beammp_wide("auth"));
        if (!IsLowerHex64(passwordHash)) {
            UUl("Ошибка вычисления хэша пароля.");
            Abord();
            CoreSend("L");
            return "";
        }
    }

    const std::string uname = GetUsername();
    nlohmann::json authPayload = {
        { "h", passwordHash },
        { "proto", kForkProtocolVersion },
        { "u", uname.empty() ? GetConfiguredNickname() : uname }
    };
    TCPSend(authPayload.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), Sock);
    if (Terminate.load()) {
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
    if (Terminate.load()) {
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

std::atomic<float> DownloadSpeed { 0.0f };

void AsyncUpdate(std::atomic<uint64_t>& Rcv, uint64_t Size, const std::string& Name) {
    if (Size == 0) {
        UpdateUl(true, Name + " (100.0%)");
        return;
    }
    do {
        double pr = double(Rcv.load()) / double(Size) * 100.0;
        std::string Per = std::to_string(trunc(pr * 10) / 10);
        std::string SpeedString = "";
        float speed = DownloadSpeed.load();
        if (speed > 0.01f) {
            std::stringstream ss;
            ss << " at " << std::setprecision(1) << std::fixed << speed << " Mbit/s";
            SpeedString = ss.str();
        }
        UpdateUl(true, Name + " (" + Per.substr(0, Per.find('.') + 2) + "%)" + SpeedString);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (!Terminate.load() && Rcv.load() < Size);
}

std::vector<char> TCPRcvRaw(SOCKET Sock, std::atomic<uint64_t>& GRcv, uint64_t Size) {
    if (Sock == INVALID_SOCKET) {
        Terminate.store(true);
        UUl("Invalid Socket");
        return {};
    }
    if (Size == 0) {
        return {};
    }
    std::vector<char> File(Size);
    uint64_t Rcv = 0;

    auto start = std::chrono::high_resolution_clock::now();

    int i = 0;
    do {
        uint64_t Len = std::min<uint64_t>((Size - Rcv), 1 * 1024 * 1024);
        if (Len == 0) {
            error("Download size miscalculation");
            break;
        }

        int Temp = RecvWaitAll(Sock, &File[Rcv], static_cast<int>(Len));
        if (Temp == -1 || Temp == 0) {
            debug("Recv returned: " + std::to_string(Temp));
            if (Temp == -1) {
                error("Socket error during download: " + std::to_string(WSAGetLastError()));
            }
            UUl("Socket Closed Code 1");
            Terminate.store(true);
            return {};
        }
        Rcv += static_cast<uint64_t>(Temp);
        GRcv.fetch_add(static_cast<uint64_t>(Temp));

        auto end = std::chrono::high_resolution_clock::now();
        int64_t elapsedMs = std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count());
        double bits_per_s = double(Rcv * 8) / double(elapsedMs);
        double megabits_per_s = bits_per_s / 1000.0;
        DownloadSpeed.store(static_cast<float>(megabits_per_s));
        if (i % 8 == 0) {
            debug("Download speed: " + std::to_string(uint32_t(megabits_per_s)) + "Mbit/s");
        }
        ++i;
    } while (Rcv < Size && !Terminate.load());
    return File;
}
std::vector<char> SingleNormalDownload(SOCKET MSock, uint64_t Size, const std::string& Name) {
    DownloadSpeed.store(0.0f);

    if (Size == 0) {
        return {};
    }

    std::atomic<uint64_t> GRcv { 0 };

    std::thread Au([&] { AsyncUpdate(GRcv, Size, Name); });

    const std::vector<char> MData = TCPRcvRaw(MSock, GRcv, Size);

    if (MData.empty()) {
        Terminate.store(true);
        Au.join();
        return {};
    }

    GRcv.store(MData.size());
    if (MData.size() != Size) {
        error("Something went wrong during download; didn't get enough data. Expected " + std::to_string(Size) + " bytes, got " + std::to_string(MData.size()) + " bytes instead");
        Terminate.store(true);
        Au.join();
        return {};
    }

    Au.join();
    return MData;
}

struct ModInfo {
    static std::optional<std::vector<ModInfo>> ParseModInfosFromPacket(const std::string& packet) {
        std::vector<ModInfo> modInfos;
        try {
            auto json = nlohmann::json::parse(packet);
            if (!json.is_array()) {
                return std::nullopt;
            }
            for (const auto& entry : json) {
                if (!entry.is_object()
                    || !entry.contains("file_name") || !entry["file_name"].is_string()
                    || !entry.contains("file_size") || !entry["file_size"].is_number_unsigned()
                    || !entry.contains("hash") || !entry["hash"].is_string()
                    || !entry.contains("hash_algorithm") || !entry["hash_algorithm"].is_string()) {
                    return std::nullopt;
                }

                ModInfo modInfo {
                    .FileName = entry["file_name"].get<std::string>(),
                    .FileSize = entry["file_size"].get<uint64_t>(),
                    .Hash = entry["hash"].get<std::string>(),
                    .HashAlgorithm = entry["hash_algorithm"].get<std::string>(),
                };

                if (entry.contains("protected")) {
                    if (!entry["protected"].is_boolean()) {
                        return std::nullopt;
                    }
                    modInfo.Protected = entry["protected"].get<bool>();
                }

                if (modInfo.FileSize == 0 || (!modInfo.Protected && modInfo.FileSize > kMaxModFileSize)) {
                    return std::nullopt;
                }
                if (!IsHex64AndLower(modInfo.Hash)) {
                    return std::nullopt;
                }
                if (modInfo.FileName.empty()) {
                    return std::nullopt;
                }
                for (unsigned char ch : modInfo.FileName) {
                    if (ch < 0x20 || ch == 0x7F || ch == ':' || ch == '/' || ch == '\\') {
                        return std::nullopt;
                    }
                }
                std::string lowerName = modInfo.FileName;
                for (char& ch : lowerName) {
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                }
                if (lowerName.size() <= 4 || lowerName.substr(lowerName.size() - 4) != ".zip" || lowerName == "beammp.zip") {
                    return std::nullopt;
                }

                auto fsFile = std::filesystem::path(Utils::ToWString(modInfo.FileName));
                if (!fsFile.has_filename() || fsFile.filename() != fsFile) {
                    return std::nullopt;
                }

                modInfos.push_back(std::move(modInfo));
            }
            return modInfos;
        } catch (const std::exception& e) {
            debug(std::string("Failed to parse mod list JSON: ") + e.what());
            return std::nullopt;
        }
    }
    std::string FileName;
    uint64_t FileSize = 0;
    std::string Hash;
    std::string HashAlgorithm;
    bool Protected = false;
};

static std::mutex gModUsageMutex;
nlohmann::json modUsage = nlohmann::json::object();

void UpdateModUsage(const std::string& fileName) {
    try {
        std::lock_guard lock(gModUsageMutex);
        const fs::path cacheDir = GetCachingDirectory();
        fs::path usageFile = cacheDir / "mods.json";

        std::error_code ec;
        if (modUsage.empty() && fs::exists(usageFile, ec) && !ec) {
            const uintmax_t size = fs::file_size(usageFile, ec);
            if (!ec && size > 0 && size <= 16ULL * 1024 * 1024) {
                std::ifstream inFile(usageFile, std::ios::binary);
                if (inFile.is_open()) {
                    std::string modsJson(static_cast<size_t>(size), '\0');
                    inFile.read(modsJson.data(), static_cast<std::streamsize>(modsJson.size()));
                    modsJson.resize(static_cast<size_t>(inFile.gcount()));
                    auto parsedModJson = nlohmann::json::parse(modsJson, nullptr, false);
                    if (parsedModJson.is_object()) {
                        modUsage = std::move(parsedModJson);
                    }
                }
            }
        }

        modUsage[fileName] = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        fs::path tmpFile = usageFile;
        tmpFile += ".tmp";
        const std::string dumped = modUsage.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        bool writeOk = false;
        {
            std::ofstream outFile(tmpFile, std::ios::binary | std::ios::trunc);
            if (!outFile.is_open()) {
                error("Failed to open mods.json.tmp for writing");
                return;
            }
            outFile.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
            outFile.flush();
            writeOk = outFile.good();
        }
        if (!writeOk) {
            std::error_code rmEc;
            fs::remove(tmpFile, rmEc);
            error("Failed to write mods.json.tmp");
            return;
        }
        ec.clear();
        fs::rename(tmpFile, usageFile, ec);
        if (ec) {
            std::error_code rmEc;
            fs::remove(tmpFile, rmEc);
            error("Failed to replace mods.json: " + ec.message());
        }
    } catch (const std::exception& e) {
        error("Failed to update mods.json: " + std::string(e.what()));
    }
}

void NewSyncResources(SOCKET Sock, const std::string& Mods, const std::vector<ModInfo> ModInfos) {
    (void)Mods;
    if (ModInfos.empty()) {
        CoreSend("L");
        TCPSend("Done", Sock);
        info("Done!");
        return;
    }

    if (!SecurityWarning())
        return;

    info("Checking Resources...");

    if (!CheckForDir()) {
        return;
    }

    const fs::path cacheDir = GetCachingDirectory();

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
        std::error_code dirEc;
        for (const auto& entry : fs::directory_iterator(cacheDir, dirEc)) {
            if (dirEc) break;
            auto nameU8 = entry.path().filename().u8string();
            const std::string filename(nameU8.begin(), nameU8.end());
            auto extU8 = entry.path().extension().u8string();
            std::string ext(extU8.begin(), extU8.end());
            for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (entry.is_regular_file() && ext == ".zip" && filename.length() > 13
                && filename[filename.length() - 13] == '-') {
                CachedMods.emplace_back(filename.substr(0, filename.length() - 13) + ".zip", entry.path());
            }
        }
    }

    int ModNo = 0;
    int TotalMods = static_cast<int>(ModInfos.size());
    for (auto ModInfoIter = ModInfos.begin(); ModInfoIter != ModInfos.end() && !Terminate.load(); ++ModInfoIter) {
        ++ModNo;
        const fs::path modBasePath(Utils::ToWString(ModInfoIter->FileName));
        auto stemU8 = modBasePath.stem().u8string();
        auto extU8 = modBasePath.extension().u8string();
        const std::string modStem(stemU8.begin(), stemU8.end());
        const std::string modExt(extU8.begin(), extU8.end());
        if (deleteDuplicateMods) {
            const std::string newestName = modStem + "-" + ModInfoIter->Hash.substr(0, 8) + ".zip";
            for (auto& CachedMod : CachedMods) {
                const bool cachedModExists = CachedMod.first == ModInfoIter->FileName;
                auto cachedStemU8 = CachedMod.second.stem().u8string();
                const std::string cachedStem(cachedStemU8.begin(), cachedStemU8.end());
                if (cachedModExists && (cachedStem + ".zip") != newestName) {
                    debug("Found duplicate mod '" + cachedStem + ".zip" + "' in cache, removing it");
                    std::error_code rmEc;
                    std::filesystem::remove(CachedMod.second, rmEc);
                    break;
                }
            }
        }
        if (ModInfoIter->Hash.length() < 8 || ModInfoIter->HashAlgorithm != "sha256") {
            error("Unsupported hash algorithm or invalid hash for '" + ModInfoIter->FileName + "'");
            Terminate.store(true);
            return;
        }
        const std::string FileName = modStem + "-" + ModInfoIter->Hash.substr(0, 8) + modExt;
        const fs::path PathToSaveTo = cacheDir / fs::path(Utils::ToWString(FileName));
        if (fs::exists(PathToSaveTo) && Utils::GetSha256HashReallyFastFile(PathToSaveTo.native()) == ModInfoIter->Hash) {
            debug("Mod '" + FileName + "' found in cache");
            UpdateUl(false, std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + ModInfoIter->FileName);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            try {
                fs::path mpDir = GetGamePath() / beammp_wide("mods/multiplayer");
                if (!fs::exists(mpDir)) {
                    fs::create_directories(mpDir);
                }
                auto modname = ModInfoIter->FileName;
#if defined(__linux__)
                for (char& c : modname) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
#endif
                debug("Mod name: " + modname);
                auto name = mpDir / fs::path(Utils::ToWString(modname));
                if (!fs::exists(name) || Utils::GetSha256HashReallyFastFile(name.native()) != ModInfoIter->Hash) {
                    fs::path tmp_name = name;
                    tmp_name += ".tmp";

                    fs::copy_file(PathToSaveTo, tmp_name, fs::copy_options::overwrite_existing);
                    std::error_code renEc;
                    fs::rename(tmp_name, name, renEc);
                    if (renEc) {
                        std::error_code rmEc;
                        fs::remove(tmp_name, rmEc);
                        throw std::runtime_error(renEc.message());
                    }
                }
                UpdateModUsage(FileName);
            } catch (const std::exception& e) {
                std::string msg = "Failed copy to the mods folder! " + std::string(e.what());
                error(msg);
                UUl(msg);
                Terminate.store(true);
                return;
            }
            WaitForConfirm();
            continue;
        } else if (auto OldCachedPath = cacheDir / modBasePath.filename();
                   fs::exists(OldCachedPath) && Utils::GetSha256HashReallyFastFile(OldCachedPath.native()) == ModInfoIter->Hash) {
            debug("Mod '" + ModInfoIter->FileName + "' found in Resources/, installing directly without duplicating cache");
            UpdateUl(false, std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + ModInfoIter->FileName);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            try {
                fs::path mpDir = GetGamePath() / beammp_wide("mods/multiplayer");
                if (!fs::exists(mpDir)) {
                    fs::create_directories(mpDir);
                }

                auto modname = ModInfoIter->FileName;
#if defined(__linux__)
                for (char& c : modname) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
#endif

                debug("Mod name: " + modname);
                auto name = mpDir / fs::path(Utils::ToWString(modname));
                if (!fs::exists(name) || Utils::GetSha256HashReallyFastFile(name.native()) != ModInfoIter->Hash) {
                    fs::path tmp_name = name;
                    tmp_name += ".tmp";

                    fs::copy_file(OldCachedPath, tmp_name, fs::copy_options::overwrite_existing);
                    std::error_code renEc;
                    fs::rename(tmp_name, name, renEc);
                    if (renEc) {
                        std::error_code rmEc;
                        fs::remove(tmp_name, rmEc);
                        throw std::runtime_error(renEc.message());
                    }
                }
                auto oldU8 = OldCachedPath.filename().u8string();
                UpdateModUsage(std::string(oldU8.begin(), oldU8.end()));
            } catch (const std::exception& e) {
                std::string msg = "Failed copy to the mods folder! " + std::string(e.what());
                error(msg);
                UUl(msg);
                Terminate.store(true);
                return;
            }
            WaitForConfirm();
            continue;
        }

        if (ModInfoIter->Protected) {
            std::string expectedShort = ModInfoIter->Hash.size() >= 8 ? ModInfoIter->Hash.substr(0, 8) : ModInfoIter->Hash;
            std::error_code absEc;
            fs::path absCache = fs::absolute(cacheDir, absEc);
            auto dirU8 = (absEc ? cacheDir : absCache).u8string();
            std::string dirUtf8(dirU8.begin(), dirU8.end());
            std::string message = "Missing or outdated mod '" + ModInfoIter->FileName + "'. Place the exact .zip into: " + dirUtf8 + " (expected sha256: " + expectedShort + "...)";

            error(message);
            UUl(message);
            Terminate.store(true);
            return;
        }

        if (!CheckForDir()) {
            return;
        }
        std::string FName = ModInfoIter->FileName;
        bool downloadVerified = false;
        do {
            debug(beammp_wide("Loading file '") + Utils::ToWString(FName) + beammp_wide("' to '") + beammp_fs_string(PathToSaveTo.native()) + beammp_wide("'"));
            TCPSend("f" + ModInfoIter->FileName, Sock);

            std::string Data = TCPRcv(Sock);
            if (Data == "CO" || Terminate.load()) {
                Terminate.store(true);
                UUl("Server cannot find " + FName);
                break;
            }

            if (Data != "AG") {
                UUl("Received corrupted download confirmation, aborting download.");
                debug("Corrupted download confirmation: " + Data);
                Terminate.store(true);
                break;
            }

            std::string Name = std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + FName;

            std::vector<char> DownloadedFile = SingleNormalDownload(Sock, ModInfoIter->FileSize, Name);

            if (Terminate.load())
                break;
            UpdateUl(false, std::to_string(ModNo) + "/" + std::to_string(TotalMods) + ": " + FName);

            fs::path tmpDownload = PathToSaveTo;
            tmpDownload += ".tmp";
            bool writeOk = false;
            {
                std::ofstream OutFile(tmpDownload, std::ios::binary | std::ios::trunc);
                if (OutFile.is_open()) {
                    OutFile.write(DownloadedFile.data(), static_cast<std::streamsize>(DownloadedFile.size()));
                    OutFile.flush();
                    writeOk = OutFile.good();
                }
            }
            if (!writeOk) {
                std::error_code rmEc;
                fs::remove(tmpDownload, rmEc);
                error(beammp_wide("Failed to write temporary mod file '") + beammp_fs_string(tmpDownload.native()) + beammp_wide("'"));
                UUl("Failed to write temporary mod file '" + FName + "'");
                Terminate.store(true);
                return;
            }
            std::error_code sizeEc;
            const uintmax_t writtenSize = fs::file_size(tmpDownload, sizeEc);
            if (sizeEc || writtenSize != DownloadedFile.size()) {
                std::error_code rmEc;
                fs::remove(tmpDownload, rmEc);
                error(beammp_wide("Failed to write the entire file '") + beammp_fs_string(PathToSaveTo.native()) + beammp_wide("' correctly (file size mismatch)"));
                UUl("Downloaded mod '" + FName + "' size mismatch");
                Terminate.store(true);
                return;
            }

            if (Utils::GetSha256HashReallyFastFile(tmpDownload.native()) != ModInfoIter->Hash) {
                std::error_code rmEc;
                fs::remove(tmpDownload, rmEc);
                error(beammp_wide("Failed to write or download the entire file '") + beammp_fs_string(PathToSaveTo.native()) + beammp_wide("' correctly (hash mismatch)"));
                UUl("Downloaded mod '" + FName + "' hash mismatch");
                Terminate.store(true);
                return;
            }

            std::error_code renEc;
            fs::rename(tmpDownload, PathToSaveTo, renEc);
            if (renEc) {
                std::error_code rmEc;
                fs::remove(tmpDownload, rmEc);
                error(beammp_wide("Failed to finalize downloaded file '") + beammp_fs_string(PathToSaveTo.native()) + beammp_wide("': ") + Utils::ToWString(renEc.message()));
                UUl("Failed to finalize downloaded mod '" + FName + "'");
                Terminate.store(true);
                return;
            }
            downloadVerified = true;
        } while (!downloadVerified && !Terminate.load());
        if (!Terminate.load() && downloadVerified) {
            fs::path mpDir = GetGamePath() / beammp_wide("mods/multiplayer");
            if (!fs::exists(mpDir)) {
                fs::create_directories(mpDir);
            }

#if defined(__linux__)
            for (char& c : FName) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
#endif
            auto name = mpDir / fs::path(Utils::ToWString(FName));
            if (!fs::exists(name) || Utils::GetSha256HashReallyFastFile(name.native()) != ModInfoIter->Hash) {
                auto tmp_name = name;
                tmp_name += ".tmp";

                std::error_code ec;
                fs::copy_file(PathToSaveTo, tmp_name, fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    error(beammp_wide("Error in copy_file during download of ") + beammp_fs_string(PathToSaveTo.native()) + beammp_wide(": ") + Utils::ToWString(ec.message()));
                    UUl("Failed to install downloaded mod '" + FName + "'");
                    Terminate.store(true);
                    return;
                }
                fs::rename(tmp_name, name, ec);
                if (ec) {
                    std::error_code rmEc;
                    fs::remove(tmp_name, rmEc);
                    error(beammp_wide("Error renaming downloaded mod to ") + beammp_fs_string(name.native()) + beammp_wide(": ") + Utils::ToWString(ec.message()));
                    UUl("Failed to install downloaded mod '" + FName + "'");
                    Terminate.store(true);
                    return;
                }
            }
            UpdateModUsage(FileName);
        }
        WaitForConfirm();
    }

    if (!Terminate.load()) {
        TCPSend("Done", Sock);
        info("Done!");
    } else {
        if (GetUlStatus().rfind("UlDisconnected: ", 0) != 0) {
            SetUlStatus("Ulstart");
        }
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
        Terminate.store(true);
        return;
    }

    NewSyncResources(Sock, Ret, ParsedInfo.value());
}
