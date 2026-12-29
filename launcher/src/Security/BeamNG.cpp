/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <vector>
#include "Utils.h"
#if defined(_WIN32)
#include <shlobj_core.h>
#elif defined(__linux__)
#include "vdf_parser.hpp"
#include <pwd.h>
#include <unistd.h>
#endif
#include "Logger.h"
#include <fstream>
#include <string>

#define MAX_KEY_LENGTH 255
#define MAX_VALUE_NAME 16383

int TraceBack = 0;
beammp_fs_string GameDir;

void lowExit(int code) {
    TraceBack = 0;
    std::string msg = "Failed to find the game please launch it. Report this if the issue persists code " + std::to_string(code);
    error(msg);
    throw std::runtime_error(msg);
}

beammp_fs_string GetGameDir() {
    beammp_fs_string dir = GameDir;
#if defined(_WIN32)
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    std::error_code ec;
    if (!dir.empty() && std::filesystem::is_regular_file(dir, ec) && !ec) {
        dir = std::filesystem::path(dir).parent_path().wstring();
    }
    return dir;
#elif defined(__linux__)
    while (dir.size() > 1 && dir.back() == '/') {
        dir.pop_back();
    }
    std::error_code ec;
    if (!dir.empty() && std::filesystem::is_regular_file(dir, ec) && !ec) {
        dir = std::filesystem::path(dir).parent_path().string();
    }
    return dir;
#endif
}
#ifdef _WIN32
LONG OpenKey(HKEY root, const char* path, PHKEY hKey) {
    return RegOpenKeyExA(root, path, 0, KEY_READ, hKey);
}
std::wstring QueryKey(HKEY hKey, int ID) {
    std::array<wchar_t, MAX_KEY_LENGTH> achKey {}; // buffer for subkey name
    DWORD cbName = 0; // size of name string
    TCHAR achClass[MAX_PATH] = TEXT(""); // buffer for class name
    DWORD cchClassName = MAX_PATH; // size of class string
    DWORD cSubKeys = 0; // number of subkeys
    DWORD cbMaxSubKey = 0; // longest subkey size
    DWORD cchMaxClass = 0; // longest class string
    DWORD cValues = 0; // number of values for key
    DWORD cchMaxValue = 0; // longest value name
    DWORD cbMaxValueData = 0; // longest value data
    DWORD cbSecurityDescriptor = 0; // size of security descriptor
    FILETIME ftLastWriteTime {}; // last write time

    std::vector<wchar_t> achValue(MAX_VALUE_NAME, L'\0');
    DWORD cchValue = MAX_VALUE_NAME;

    DWORD retCode = RegQueryInfoKey(
        hKey, // key handle
        achClass, // buffer for class name
        &cchClassName, // size of class string
        nullptr, // reserved
        &cSubKeys, // number of subkeys
        &cbMaxSubKey, // longest subkey size
        &cchMaxClass, // longest class string
        &cValues, // number of values for this key
        &cchMaxValue, // longest value name
        &cbMaxValueData, // longest value data
        &cbSecurityDescriptor, // security descriptor
        &ftLastWriteTime); // last write time
    if (retCode != ERROR_SUCCESS) {
        return L"";
    }

    constexpr DWORD kMaxRegDataBytes = 16 * 1024 * 1024;
    if (cbMaxValueData > kMaxRegDataBytes) {
        return L"";
    }
    std::vector<BYTE> buffer(static_cast<size_t>(cbMaxValueData) + sizeof(wchar_t), 0);

    if (cSubKeys) {
        for (DWORD i = 0; i < cSubKeys; i++) {
            cbName = static_cast<DWORD>(achKey.size());
            achKey[0] = L'\0';
            retCode = RegEnumKeyExW(hKey, i, achKey.data(), &cbName, nullptr, nullptr, nullptr, &ftLastWriteTime);
            if (retCode == ERROR_SUCCESS) {
                if (wcscmp(achKey.data(), L"Steam App 284160") == 0) {
                    return std::wstring(achKey.data());
                }
            }
        }
    }
    if (cValues) {
        for (DWORD i = 0; i < cValues; i++) {
            cchValue = static_cast<DWORD>(achValue.size());
            achValue[0] = L'\0';
            retCode = RegEnumValueW(hKey, i, achValue.data(), &cchValue, nullptr, nullptr, nullptr, nullptr);
            if (retCode == ERROR_SUCCESS) {
                DWORD lpData = cbMaxValueData;
                std::fill(buffer.begin(), buffer.end(), BYTE { 0 });
                LONG dwRes = RegQueryValueExW(hKey, achValue.data(), nullptr, nullptr, buffer.data(), &lpData);
                if (dwRes != ERROR_SUCCESS) {
                    continue;
                }
                const size_t nullOffset = std::min<size_t>(lpData, buffer.size() - sizeof(wchar_t));
                buffer[nullOffset] = 0;
                buffer[nullOffset + 1] = 0;
                std::wstring data(reinterpret_cast<const wchar_t*>(buffer.data()));
                std::wstring key(achValue.data());

                switch (ID) {
                case 1:
                    if (key == L"SteamExe") {
                        auto p = data.find_last_of(L"/\\");
                        if (p != std::wstring::npos) {
                            return data.substr(0, p);
                        }
                    }
                    break;
                case 2:
                    if (key == L"Name" && data == L"BeamNG.drive")
                        return data;
                    break;
                case 3:
                    if (key == L"rootpath")
                        return data;
                    break;
                case 4:
                    if (key == L"userpath_override")
                        return data;
                    break;
                case 5:
                    if (key == L"Local AppData")
                        return data;
                    break;
                default:
                    break;
                }
            }
        }
    }
    return L"";
}
#endif

namespace fs = std::filesystem;

bool NameValid(const std::string& N) {
    if (N == "config" || N == "librarycache") {
        return true;
    }
    if (N.find_first_not_of("0123456789") == std::string::npos) {
        return true;
    }
    return false;
}
void FileList(std::vector<std::string>& a, const std::string& Path) {
    for (const auto& entry : fs::directory_iterator(Path)) {
        const auto& DPath = entry.path();
        if (!entry.is_directory()) {
            a.emplace_back(DPath.string());
        } else if (NameValid(DPath.filename().string())) {
            FileList(a, DPath.string());
        }
    }
}
void LegitimacyCheck() {
#if defined(_WIN32)
    std::array<wchar_t, MAX_PATH> appDataPath {};
    HRESULT result = SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, appDataPath.data());

    if (!SUCCEEDED(result)) {
        throw std::runtime_error("Cannot get Local Appdata directory");
    }

    auto BeamNGAppdataPath = std::filesystem::path(appDataPath.data()) / "BeamNG";

    if (const auto beamngIniPath = BeamNGAppdataPath / "BeamNG.Drive.ini"; fs::exists(beamngIniPath)) {
        std::ifstream beamngIni(beamngIniPath, std::ios::binary);
        if (!beamngIni.is_open()) {
            lowExit(3);
        }
        std::string contents((std::istreambuf_iterator<char>(beamngIni)), std::istreambuf_iterator<char>());
        beamngIni.close();

        if (contents.size() >= 3 && (unsigned char)contents[0] == 0xEF && (unsigned char)contents[1] == 0xBB && (unsigned char)contents[2] == 0xBF) {
            contents = contents.substr(3);
        }

        auto ini = Utils::ParseINI(contents);
        if (ini.empty())
            lowExit(3);
        else
            debug("Successfully parsed BeamNG.Drive.ini");

        if (ini.contains("installPath") && std::holds_alternative<std::string>(ini["installPath"])) {
            std::wstring installPath = Utils::ToWString(std::get<std::string>(ini["installPath"]));
            size_t first = installPath.find_first_not_of(L" \t");
            if (first == std::wstring::npos) {
                installPath.clear();
            } else {
                installPath.erase(0, first);
            }

            if (installPath = std::filesystem::path(Utils::ExpandEnvVars(installPath)).wstring();
                !installPath.empty() && std::filesystem::exists(installPath)) {
                GameDir = installPath;
                debug(L"GameDir from BeamNG.Drive.ini: " + installPath);
            } else {
                lowExit(4);
            }
        } else {
            lowExit(5);
        }
    } else {
        std::string K3 = R"(Software\BeamNG\BeamNG.drive)";
        HKEY hKey = nullptr;

        LONG dwRegOPenKey = OpenKey(HKEY_CURRENT_USER, K3.c_str(), &hKey);
        if (dwRegOPenKey == ERROR_SUCCESS) {
            struct KeyGuard {
                HKEY key;
                ~KeyGuard() {
                    if (key != nullptr) {
                        RegCloseKey(key);
                    }
                }
            } keyGuard { hKey };

            std::wstring Result = QueryKey(hKey, 3);
            if (Result.empty()) {
                debug("Failed to QUERY key HKEY_CURRENT_USER\\Software\\BeamNG\\BeamNG.drive");
                lowExit(6);
            }
            GameDir = Result;
            debug(L"GameDir from registry: " + Result);
        } else {
            debug("Failed to OPEN key HKEY_CURRENT_USER\\Software\\BeamNG\\BeamNG.drive");
            lowExit(7);
        }
    }
#elif defined(__linux__)
    struct passwd* pw = getpwuid(getuid());
    if (pw == nullptr || pw->pw_dir == nullptr) {
        error("Failed to determine user home directory.");
        return;
    }
    std::filesystem::path homeDir = pw->pw_dir;

    // Right now only steam is supported
    std::vector<std::filesystem::path> steamappsCommonPaths = {
        ".steam/root/steamapps", // default
        ".steam/steam/steamapps", // Legacy Steam installations
        ".var/app/com.valvesoftware.Steam/.steam/root/steamapps", // flatpak
        "snap/steam/common/.local/share/Steam/steamapps" // snap
    };

    std::filesystem::path steamappsPath;
    std::filesystem::path libraryFoldersPath;
    bool steamappsFolderFound = false;
    bool libraryFoldersFound = false;

    for (const auto& path : steamappsCommonPaths) {
        steamappsPath = homeDir / path;
        if (std::filesystem::exists(steamappsPath)) {
            steamappsFolderFound = true;
            libraryFoldersPath = steamappsPath / "libraryfolders.vdf";
            if (std::filesystem::exists(libraryFoldersPath)) {
                libraryFoldersFound = true;
                break;
            }
        }
    }

    if (!steamappsFolderFound) {
        error("Unsupported Steam installation.");
        return;
    }
    if (!libraryFoldersFound) {
        error("libraryfolders.vdf is missing.");
        return;
    }

    std::ifstream libraryFolders(libraryFoldersPath);
    if (!libraryFolders.is_open()) {
        error("Failed to open libraryfolders.vdf.");
        return;
    }
    auto root = tyti::vdf::read(libraryFolders);
    for (const auto& folderInfo : root.childs) {
        if (!folderInfo.second) {
            continue;
        }
        auto appsIt = folderInfo.second->childs.find("apps");
        if (appsIt == folderInfo.second->childs.end() || !appsIt->second) {
            continue;
        }
        auto pathIt = folderInfo.second->attribs.find("path");
        if (pathIt == folderInfo.second->attribs.end()) {
            continue;
        }
        if (appsIt->second->attribs.contains("284160")
            && std::filesystem::exists(pathIt->second + "/steamapps/common/BeamNG.drive/integrity.json")) {
            GameDir = pathIt->second + "/steamapps/common/BeamNG.drive/";
            break;
        }
    }
    if (GameDir.empty()) {
        error("The game directory was not found.");
        return;
    }
#endif
}
std::string CheckVer(const std::filesystem::path& dir) {
    std::string temp;
    std::filesystem::path Path = dir / beammp_wide("integrity.json");
    std::error_code ec;
    if (!fs::exists(Path, ec) || ec) {
        return "";
    }
    const uintmax_t rawSize = fs::file_size(Path, ec);
    if (ec || rawSize == 0 || rawSize > 64ULL * 1024 * 1024) {
        return "";
    }
    std::ifstream f(Path, std::ios::binary);
    if (!f.is_open()) {
        return "";
    }
    std::string vec(static_cast<size_t>(rawSize), '\0');
    f.read(vec.data(), static_cast<std::streamsize>(vec.size()));
    vec.resize(static_cast<size_t>(f.gcount()));
    f.close();

    size_t keyPos = vec.rfind("\"version\"");
    if (keyPos == std::string::npos) {
        keyPos = vec.rfind("version");
    }
    if (keyPos == std::string::npos) {
        return "";
    }
    size_t colonPos = vec.find(':', keyPos);
    if (colonPos == std::string::npos) {
        return "";
    }
    size_t quoteStart = vec.find('"', colonPos + 1);
    if (quoteStart == std::string::npos) {
        return "";
    }
    size_t quoteEnd = vec.find('"', quoteStart + 1);
    if (quoteEnd == std::string::npos || quoteEnd <= quoteStart + 1) {
        return "";
    }
    std::string_view verView(vec.data() + quoteStart + 1, quoteEnd - quoteStart - 1);
    for (char a : verView) {
        if (std::isdigit(static_cast<unsigned char>(a)) || a == '.') {
            temp += a;
        }
    }
    return temp;
}