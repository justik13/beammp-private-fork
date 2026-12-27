// BeamMP, the BeamNG.drive multiplayer mod.
// Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
//
// BeamMP Ltd. can be contacted by electronic mail via contact@beammp.com.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published
// by the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "TResourceManager.h"
#include "Common.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fmt/core.h>
#include <fstream>
#include <ios>
#include <limits>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>

namespace fs = std::filesystem;

static bool HasZipExtension(const fs::path& p) {
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return ext == ".zip";
}

static size_t SaturatingAdd(size_t a, size_t b) {
    if (b > std::numeric_limits<size_t>::max() - a) {
        return std::numeric_limits<size_t>::max();
    }
    return a + b;
}

static bool IsSafeModFileName(const std::string& fileName) {
    if (fileName.empty()) {
        return false;
    }
    for (char ch : fileName) {
        const unsigned char uch = static_cast<unsigned char>(ch);
        if (ch == '/' || ch == '\\' || uch < 0x20 || uch == 0x7F) {
            return false;
        }
    }
    return true;
}

static bool WriteJsonFileAtomic(const fs::path& targetPath, const nlohmann::json& data) {
    fs::path tmpPath = targetPath;
    tmpPath += ".tmp";
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            beammp_errorf("Failed to open temp file '{}' for atomic write", tmpPath.string());
            return false;
        }
        out << data.dump(4);
        out.flush();
        if (!out.good()) {
            beammp_errorf("Failed to write temp file '{}'", tmpPath.string());
            out.close();
            std::error_code rmEc;
            fs::remove(tmpPath, rmEc);
            return false;
        }
        out.close();
        if (out.fail()) {
            beammp_errorf("Failed to close temp file '{}'", tmpPath.string());
            std::error_code rmEc;
            fs::remove(tmpPath, rmEc);
            return false;
        }
    }
    std::error_code renameEc;
    fs::rename(tmpPath, targetPath, renameEc);
    if (renameEc) {
        beammp_errorf("Failed to atomically replace '{}' with '{}': {}", targetPath.string(), tmpPath.string(), renameEc.message());
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        return false;
    }
    return true;
}

static bool IsValidSha256Hex(const std::string& s) {
    if (s.size() != 64) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
    });
}

static bool TryGetNonNegativeFileSize(const nlohmann::json& entry, uint64_t& outSize) {
    if (!entry.contains("filesize")) {
        return false;
    }
    const auto& val = entry["filesize"];
    if (val.is_number_unsigned()) {
        outSize = val.get<uint64_t>();
        return true;
    }
    if (val.is_number_integer()) {
        const int64_t signedVal = val.get<int64_t>();
        if (signedVal >= 0) {
            outSize = static_cast<uint64_t>(signedVal);
            return true;
        }
    }
    return false;
}

static bool IsValidExternalManifestEntry(const std::string& fileName, const nlohmann::json& entry) {
    if (!entry.is_object()) {
        return false;
    }
    if (entry.contains("external") && !entry["external"].is_boolean()) {
        return false;
    }
    if (entry.contains("protected") && !entry["protected"].is_boolean()) {
        return false;
    }
    const bool isExternal = entry.contains("external") && entry["external"].get<bool>();
    const bool isProtected = entry.contains("protected") && entry["protected"].get<bool>();
    if (!isExternal && !isProtected) {
        return false;
    }
    if (entry.contains("lastwrite") && !entry["lastwrite"].is_number()) {
        return false;
    }
    if (!IsSafeModFileName(fileName)) {
        return false;
    }
    const fs::path p(fileName);
    if (!p.has_filename() || p.filename().string() != fileName || !HasZipExtension(p)) {
        return false;
    }
    if (!entry.contains("hash") || !entry["hash"].is_string() || !IsValidSha256Hex(entry["hash"].get<std::string>())) {
        return false;
    }
    uint64_t fileSize = 0;
    if (!TryGetNonNegativeFileSize(entry, fileSize) || fileSize == 0) {
        return false;
    }
    return true;
}

static bool IsValidCachedDbEntry(const nlohmann::json& dbEntry, int64_t rawLastWrite, uint64_t entryFileSize, std::string& outHash, bool& outProtected) {
    if (!dbEntry.is_object()) {
        return false;
    }
    if (!dbEntry.contains("lastwrite") || !dbEntry.contains("hash") || !dbEntry.contains("protected")) {
        return false;
    }
    if (dbEntry.contains("external") && !dbEntry["external"].is_boolean()) {
        return false;
    }
    if (!dbEntry["hash"].is_string() || !dbEntry["protected"].is_boolean()) {
        return false;
    }
    const std::string hash = dbEntry["hash"].get<std::string>();
    if (!IsValidSha256Hex(hash)) {
        return false;
    }

    uint64_t cachedFileSize = 0;
    if (!TryGetNonNegativeFileSize(dbEntry, cachedFileSize) || cachedFileSize != entryFileSize) {
        return false;
    }

    const auto& lw = dbEntry["lastwrite"];
    bool lastWriteMatches = false;
    if (lw.is_number_unsigned()) {
        lastWriteMatches = (rawLastWrite >= 0 && lw.get<uint64_t>() == static_cast<uint64_t>(rawLastWrite));
    } else if (lw.is_number_integer()) {
        lastWriteMatches = (lw.get<int64_t>() == rawLastWrite);
    } else {
        return false;
    }
    if (!lastWriteMatches) {
        return false;
    }

    outHash = hash;
    outProtected = dbEntry["protected"].get<bool>();
    return true;
}

TEST_CASE("TResourceManager external manifest validation") {
    const std::string validHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    nlohmann::json validEntry = {
        { "external", true },
        { "protected", true },
        { "filesize", 123456789ULL },
        { "hash", validHash },
        { "lastwrite", 0 }
    };
    CHECK(IsValidExternalManifestEntry("map.zip", validEntry));
    CHECK(IsValidExternalManifestEntry("MAP.ZIP", validEntry));
    CHECK_FALSE(IsValidExternalManifestEntry("../map.zip", validEntry));
    CHECK_FALSE(IsValidExternalManifestEntry("a\\map.zip", validEntry));
    CHECK_FALSE(IsValidExternalManifestEntry("bad\nname.zip", validEntry));
    CHECK_FALSE(IsValidExternalManifestEntry("map.txt", validEntry));
    auto badHash = validEntry;
    badHash["hash"] = "abc";
    CHECK_FALSE(IsValidExternalManifestEntry("map.zip", badHash));
    auto zeroSize = validEntry;
    zeroSize["filesize"] = 0;
    CHECK_FALSE(IsValidExternalManifestEntry("map.zip", zeroSize));
    auto notExternal = validEntry;
    notExternal["external"] = false;
    notExternal["protected"] = false;
    CHECK_FALSE(IsValidExternalManifestEntry("map.zip", notExternal));
    auto badType = validEntry;
    badType["protected"] = "yes";
    CHECK_FALSE(IsValidExternalManifestEntry("map.zip", badType));
}

TResourceManager::TResourceManager() {
    Application::SetSubsystemStatus("ResourceManager", Application::Status::Starting);
    std::string Path = Application::Settings.getAsString(Settings::Key::General_ResourceFolder) + "/Client";
    if (!fs::exists(Path))
        fs::create_directories(Path);
    for (const auto& entry : fs::directory_iterator(Path)) {
        std::error_code ec;
        if (!entry.is_regular_file(ec) || ec || !HasZipExtension(entry.path())) {
            continue;
        }
        std::string File = entry.path().string();
        std::string Stem = entry.path().stem().string();
        const auto rawSize = fs::file_size(entry.path(), ec);
        if (ec) {
            continue;
        }
        const size_t fileSize = static_cast<size_t>(rawSize);
        std::replace(File.begin(), File.end(), '\\', '/');
        mFileList += File + ';';
        mTrimmedList += "/" + Stem + ';';
        mFileSizes += std::to_string(fileSize) + ';';
        mMaxModSize = SaturatingAdd(mMaxModSize, fileSize);
        mModsLoaded++;
    }

    if (mModsLoaded) {
        beammp_info("Loaded " + std::to_string(mModsLoaded) + " Mods");
    }

    Application::SetSubsystemStatus("ResourceManager", Application::Status::Good);
}

void TResourceManager::RefreshFiles() {
    std::string Path = Application::Settings.getAsString(Settings::Key::General_ResourceFolder) + "/Client";
    if (!fs::exists(Path)) {
        fs::create_directories(Path);
    }

    nlohmann::json newMods = nlohmann::json::array();
    nlohmann::json modsDB = nlohmann::json::object();

    const fs::path modsDBPath = fs::path(Path) / "mods.json";
    if (fs::exists(modsDBPath)) {
        try {
            std::ifstream stream(modsDBPath);
            if (stream.is_open()) {
                nlohmann::json parsed = nlohmann::json::parse(stream, nullptr, false);
                if (parsed.is_object()) {
                    modsDB = std::move(parsed);
                } else {
                    beammp_error("Failed to load mods.json: root value is not a JSON object");
                }
            }
        } catch (const std::exception& e) {
            beammp_errorf("Failed to load mods.json: {}", e.what());
        }
    }

    for (const auto& entry : fs::directory_iterator(Path)) {
        const std::string File = entry.path().string();
        const std::string FileName = entry.path().filename().string();

        if (FileName == "mods.json" || FileName == "mods.json.tmp") {
            continue;
        }

        std::error_code ec;
        const bool isDir = entry.is_directory(ec);
        if (ec || isDir || !HasZipExtension(entry.path())) {
            beammp_warnf("'{}' is not a ZIP file and will be ignored", File);
            continue;
        }

        const auto entryFileSize = fs::file_size(entry.path(), ec);
        if (ec) {
            beammp_errorf("Failed to get size of '{}': {}", File, ec.message());
            continue;
        }
        const auto lastWriteTime = entry.last_write_time(ec);
        if (ec) {
            beammp_errorf("Failed to get modification time of '{}': {}", File, ec.message());
            continue;
        }
        const int64_t rawLastWrite = static_cast<int64_t>(lastWriteTime.time_since_epoch().count());

        if (modsDB.contains(FileName)) {
            auto& dbEntry = modsDB[FileName];
            std::string cachedHash;
            bool cachedProtected = false;
            if (IsValidCachedDbEntry(dbEntry, rawLastWrite, static_cast<uint64_t>(entryFileSize), cachedHash, cachedProtected)) {
                dbEntry["exists"] = true;

                newMods.push_back(nlohmann::json {
                    { "file_name", FileName },
                    { "file_size", static_cast<uint64_t>(entryFileSize) },
                    { "hash_algorithm", "sha256" },
                    { "hash", cachedHash },
                    { "protected", cachedProtected } });

                beammp_debugf("Mod '{}' loaded from cache", File);
                continue;
            }
            beammp_infof("File '{}' has been modified or has invalid cache entry, rehashing", File);
        }

        try {
            const EVP_MD* md = EVP_sha256();
            if (md == nullptr) {
                throw std::runtime_error("EVP_sha256() failed");
            }

            EVP_MD_CTX* mdctx = EVP_MD_CTX_new();
            if (mdctx == nullptr) {
                throw std::runtime_error("EVP_MD_CTX_new() failed");
            }
            if (!EVP_DigestInit_ex2(mdctx, md, NULL)) {
                EVP_MD_CTX_free(mdctx);
                throw std::runtime_error("EVP_DigestInit_ex2() failed");
            }

            std::ifstream stream(File, std::ios::binary);
            if (!stream.is_open()) {
                EVP_MD_CTX_free(mdctx);
                throw std::runtime_error("failed to open file for hashing");
            }

            const size_t FileSize = static_cast<size_t>(entryFileSize);
            size_t Read = 0;
            constexpr size_t HASH_READ_CHUNK_SIZE = 1024 * 1024;
            std::vector<char> Data(std::min<size_t>(FileSize, HASH_READ_CHUNK_SIZE));
            while (Read < FileSize) {
                const size_t toRead = std::min<size_t>(FileSize - Read, Data.size());
                stream.read(Data.data(), static_cast<std::streamsize>(toRead));
                if (stream.bad()) {
                    EVP_MD_CTX_free(mdctx);
                    throw std::runtime_error("stream read error while hashing");
                }
                const std::streamsize got = stream.gcount();
                if (got <= 0) {
                    break;
                }
                const size_t RealDataSize = static_cast<size_t>(got);
                if (!EVP_DigestUpdate(mdctx, Data.data(), RealDataSize)) {
                    EVP_MD_CTX_free(mdctx);
                    throw std::runtime_error("EVP_DigestUpdate() failed");
                }
                Read += RealDataSize;
            }
            if (stream.bad() || Read != FileSize) {
                EVP_MD_CTX_free(mdctx);
                throw std::runtime_error("incomplete read while hashing");
            }

            uint8_t sha256_value[EVP_MAX_MD_SIZE];
            unsigned int sha256_len = 0;
            if (!EVP_DigestFinal_ex(mdctx, sha256_value, &sha256_len)) {
                EVP_MD_CTX_free(mdctx);
                throw std::runtime_error("EVP_DigestFinal_ex() failed");
            }
            EVP_MD_CTX_free(mdctx);

            stream.close();

            std::string result;
            for (size_t i = 0; i < sha256_len; i++) {
                result += fmt::format("{:02x}", sha256_value[i]);
            }
            beammp_debugf("sha256('{}'): {}", File, result);
            newMods.push_back(nlohmann::json {
                { "file_name", FileName },
                { "file_size", static_cast<uint64_t>(entryFileSize) },
                { "hash_algorithm", "sha256" },
                { "hash", result },
                { "protected", false } });

            modsDB[FileName] = {
                { "lastwrite", rawLastWrite },
                { "hash", result },
                { "filesize", static_cast<uint64_t>(entryFileSize) },
                { "protected", false },
                { "exists", true }
            };

        } catch (const std::exception& e) {
            beammp_errorf("Sha256 hashing of '{}' failed: {}", File, e.what());
        }
    }

    size_t externalCount = 0;
    for (auto it = modsDB.begin(); it != modsDB.end();) {
        if (!it.value().is_object()) {
            it = modsDB.erase(it);
            continue;
        }
        if (!it.value().contains("exists")) {
            const std::string fileName = it.key();
            if (IsValidExternalManifestEntry(fileName, it.value())) {
                std::string hash = it.value()["hash"].get<std::string>();
                std::transform(hash.begin(), hash.end(), hash.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                uint64_t fileSize = 0;
                (void)TryGetNonNegativeFileSize(it.value(), fileSize);
                it.value()["protected"] = true;
                it.value()["external"] = true;
                it.value()["hash"] = hash;
                newMods.push_back(nlohmann::json {
                    { "file_name", fileName },
                    { "file_size", fileSize },
                    { "hash_algorithm", "sha256" },
                    { "hash", hash },
                    { "protected", true } });
                ++externalCount;
                ++it;
            } else {
                it = modsDB.erase(it);
            }
        } else {
            it.value().erase("exists");
            ++it;
        }
    }

    std::sort(newMods.begin(), newMods.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
        std::string nameA = a["file_name"].get<std::string>();
        std::string nameB = b["file_name"].get<std::string>();
        std::transform(nameA.begin(), nameA.end(), nameA.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        std::transform(nameB.begin(), nameB.end(), nameB.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (nameA != nameB) {
            return nameA < nameB;
        }
        return a["file_name"].get<std::string>() < b["file_name"].get<std::string>();
    });

    int newModsLoaded = 0;
    size_t newMaxModSize = 0;
    std::string newTrimmedList;
    for (const auto& mod : newMods) {
        const std::string fileName = mod["file_name"].get<std::string>();
        const size_t fileSize = mod["file_size"].get<size_t>();
        const std::string stem = fs::path(fileName).stem().string();
        newTrimmedList += "/" + stem + ";";
        newMaxModSize = SaturatingAdd(newMaxModSize, fileSize);
        ++newModsLoaded;
    }

    {
        std::lock_guard<std::mutex> Lock(mModsMutex);
        mMods.swap(newMods);
        mModsLoaded = newModsLoaded;
        mMaxModSize = newMaxModSize;
        mTrimmedList = std::move(newTrimmedList);
    }

    beammp_infof("Loaded {} mods ({} external manifest)", newModsLoaded, externalCount);

    try {
        (void)WriteJsonFileAtomic(modsDBPath, modsDB);
    } catch (const std::exception& e) {
        beammp_error("Failed to update mod DB: " + std::string(e.what()));
    }
}

void TResourceManager::SetProtected(const std::string& ModName, bool Protected) {
    std::unique_lock Lock(mModsMutex);

    for (auto& mod : mMods) {
        if (mod.is_object() && mod.contains("file_name") && mod["file_name"].is_string()
            && mod["file_name"].get<std::string>() == ModName) {
            mod["protected"] = Protected;
            break;
        }
    }

    const fs::path modsDBPath = fs::path(Application::Settings.getAsString(Settings::Key::General_ResourceFolder)) / "Client" / "mods.json";

    if (fs::exists(modsDBPath)) {
        try {
            std::ifstream in(modsDBPath);
            if (!in.is_open()) {
                beammp_errorf("Failed to open mods.json for reading: {}", modsDBPath.string());
                return;
            }
            nlohmann::json modsDB = nlohmann::json::parse(in, nullptr, false);
            in.close();
            if (!modsDB.is_object()) {
                beammp_error("Failed to update mods.json: root value is not a JSON object");
                return;
            }

            if (modsDB.contains(ModName) && modsDB[ModName].is_object()) {
                modsDB[ModName]["protected"] = Protected;
            }

            (void)WriteJsonFileAtomic(modsDBPath, modsDB);
        } catch (const std::exception& e) {
            beammp_errorf("Failed to update mods.json: {}", e.what());
        }
    }
}

TEST_CASE("TResourceManager::SetProtected atomic JSON round-trip") {
    const std::string oldFolder = Application::Settings.getAsString(Settings::Key::General_ResourceFolder);
    const fs::path tempRoot = fs::temp_directory_path() / "beammp_resmgr_test";
    const fs::path clientDir = tempRoot / "Client";
    std::error_code ec;
    fs::remove_all(tempRoot, ec);
    fs::create_directories(clientDir, ec);
    REQUIRE(!ec);

    const std::string validHash = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const fs::path modsJsonPath = clientDir / "mods.json";
    const nlohmann::json initialDb = {
        { "example.zip", {
            { "lastwrite", 12345 },
            { "filesize", 4096ULL },
            { "hash", validHash },
            { "protected", true },
            { "external", true }
        } }
    };
    REQUIRE(WriteJsonFileAtomic(modsJsonPath, initialDb));

    Application::Settings.set(Settings::Key::General_ResourceFolder, tempRoot.string());
    TResourceManager rm;
    rm.RefreshFiles();
    REQUIRE(rm.GetMods().size() == 1);
    CHECK(rm.GetMods()[0]["protected"].get<bool>() == true);

    rm.SetProtected("example.zip", false);
    CHECK(rm.GetMods()[0]["protected"].get<bool>() == false);

    {
        std::ifstream in(modsJsonPath);
        REQUIRE(in.is_open());
        const nlohmann::json roundTripped = nlohmann::json::parse(in, nullptr, false);
        REQUIRE(roundTripped.is_object());
        REQUIRE(roundTripped.contains("example.zip"));
        CHECK(roundTripped["example.zip"]["protected"].get<bool>() == false);
        CHECK(roundTripped["example.zip"]["hash"].get<std::string>() == validHash);
    }
    fs::path tmpPath = modsJsonPath;
    tmpPath += ".tmp";
    CHECK_FALSE(fs::exists(tmpPath));

    Application::Settings.set(Settings::Key::General_ResourceFolder, oldFolder);
    fs::remove_all(tempRoot, ec);
}
