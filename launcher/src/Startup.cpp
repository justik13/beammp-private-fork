/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "zip_file.h"
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <httplib.h>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

#if __has_include("ReleaseTag.h")
#include "ReleaseTag.h"
#endif
#ifndef LAUNCHER_RELEASE_TAG
#define LAUNCHER_RELEASE_TAG "v1.0.1"
#endif
#if defined(_WIN32)
#elif defined(__linux__)
#include <unistd.h>
#elif defined(__APPLE__)
#include <libproc.h>
#include <unistd.h>
#endif // __APPLE__
#include "Http.h"
#include "Logger.h"
#include "Network/network.hpp"
#include "Options.h"
#include "Security/Init.h"
#include "Startup.h"
#include "Utils.h"
#include "hashpp.h"
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

extern int TraceBack;
int ProxyPort = 0;

namespace fs = std::filesystem;

struct Version {
    uint8_t major;
    uint8_t minor;
    uint8_t patch;
    Version(uint8_t major, uint8_t minor, uint8_t patch);
    Version(const std::array<uint8_t, 3>& v);
};

std::array<uint8_t, 3> VersionStrToInts(const std::string& str) {
    std::array<uint8_t, 3> Version;
    std::stringstream ss(str);
    for (uint8_t& i : Version) {
        std::string Part;
        std::getline(ss, Part, '.');
        std::from_chars(&*Part.begin(), &*Part.begin() + Part.size(), i);
    }
    return Version;
}

bool IsOutdated(const Version& Current, const Version& Newest) {
    if (Newest.major > Current.major) {
        return true;
    } else if (Newest.major == Current.major && Newest.minor > Current.minor) {
        return true;
    } else if (Newest.major == Current.major && Newest.minor == Current.minor && Newest.patch > Current.patch) {
        return true;
    } else {
        return false;
    }
}

Version::Version(uint8_t major, uint8_t minor, uint8_t patch)
    : major(major)
    , minor(minor)
    , patch(patch) { }

Version::Version(const std::array<uint8_t, 3>& v)
    : Version(v[0], v[1], v[2]) {
}

beammp_fs_string GetEN() {
#if defined(_WIN32)
    return L"BeamMP-Launcher.exe";
#elif defined(__linux__)
    return "BeamMP-Launcher";
#endif
}

std::string GetVer() {
    return "2.8";
}
std::string GetPatch() {
    return ".1";
}

beammp_fs_string GetEP(const beammp_fs_char* P) {
    static beammp_fs_string Ret = [&]() {
        beammp_fs_string path(P);
        return path.substr(0, path.find_last_of(beammp_wide("\\/")) + 1);
    }();
    return Ret;
}

fs::path GetBP(const beammp_fs_char* P) {
    fs::path fspath = {};
#if defined(_WIN32)
    beammp_fs_char path[256];
    GetModuleFileNameW(nullptr, path, sizeof(path));
    fspath = path;
#elif defined(__linux__)
    fspath = fs::canonical("/proc/self/exe");
#elif defined(__APPLE__)
    pid_t pid = getpid();
    char path[PROC_PIDPATHINFO_MAXSIZE];
    // While this is fine for a raw executable,
    // an application bundle is read-only and these files
    // should instead be placed in Application Support.
    proc_pidpath(pid, path, sizeof(path));
    fspath = std::string(path);
#else
    fspath = beammp_fs_string(P);
#endif
    fspath = fs::weakly_canonical(fspath.string() + "/..");
#if defined(_WIN32)
    return fspath.wstring();
#else
    return fspath.string();
#endif
}

#if defined(_WIN32)
void ReLaunch() {
    std::wstring Arg;
    for (int c = 2; c <= options.argc; c++) {
        Arg += Utils::ToWString(options.argv[c - 1]);
        Arg += L" ";
    }
    info("Relaunch!");
    if (HWND con = GetConsoleWindow()) {
        system("cls");
        ShowWindow(con, 0);
    }
    ShellExecuteW(nullptr, L"runas", (GetBP() / GetEN()).c_str(), Arg.c_str(), nullptr, SW_SHOWNORMAL);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exit(1);
}
void URelaunch() {
    std::wstring Arg;
    for (int c = 2; c <= options.argc; c++) {
        Arg += Utils::ToWString(options.argv[c - 1]);
        Arg += L" ";
    }
    fs::path ExePath = options.executable_name.empty() ? (GetBP() / GetEN()) : fs::absolute(Utils::ToWString(options.executable_name));
    ShellExecuteW(nullptr, L"open", ExePath.c_str(), Arg.c_str(), nullptr, SW_SHOWNORMAL);
    if (HWND con = GetConsoleWindow()) {
        ShowWindow(con, 0);
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exit(0);
}
#elif defined(__linux__)
void ReLaunch() {
    std::string Arg;
    for (int c = 2; c <= options.argc; c++) {
        Arg += options.argv[c - 1];
        Arg += " ";
    }
    info("Relaunch!");
    system("clear");
    fs::path ExePath = options.executable_name.empty() ? (GetBP() / GetEN()) : fs::absolute(options.executable_name);
    int ret = execv(ExePath.c_str(), const_cast<char**>(options.argv));
    if (ret < 0) {
        error(std::string("execv() failed with: ") + strerror(errno) + ". Failed to relaunch");
        exit(1);
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exit(1);
}
void URelaunch() {
    fs::path ExePath = options.executable_name.empty() ? (GetBP() / GetEN()) : fs::absolute(options.executable_name);
    int ret = execv(ExePath.c_str(), const_cast<char**>(options.argv));
    if (ret < 0) {
        error(std::string("execv() failed with: ") + strerror(errno) + ". Failed to relaunch");
        exit(1);
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exit(0);
}
#endif

static fs::path GetCurExePath() {
    if (options.executable_name.empty()) {
        return GetBP() / GetEN();
    }
    return fs::absolute(Utils::ToWString(options.executable_name));
}

static fs::path GetLauncherDir(const fs::path& curExe) {
    fs::path parent = curExe.parent_path();
    return parent.empty() ? GetBP() : parent;
}

static void CleanupStaleBackup() {
#if defined(_WIN32)
    fs::path curExe = GetCurExePath();
    fs::path backExe = GetLauncherDir(curExe) / "BeamMP-Launcher.back";
    std::error_code ec;
    fs::remove(backExe, ec);
#endif
}

static bool TryParseReleaseTag(const std::string& tag, std::array<uint32_t, 3>& out) {
    if (tag.empty()) {
        return false;
    }
    size_t pos = (tag[0] == 'v' || tag[0] == 'V') ? 1 : 0;
    out = { 0, 0, 0 };
    for (size_t i = 0; i < 3; ++i) {
        size_t dot = tag.find('.', pos);
        if (i < 2 && dot == std::string::npos) {
            return false;
        }
        if (i == 2 && dot != std::string::npos) {
            return false;
        }
        std::string_view part = (dot == std::string::npos)
            ? std::string_view(tag).substr(pos)
            : std::string_view(tag).substr(pos, dot - pos);
        if (part.empty()) {
            return false;
        }
        uint32_t val = 0;
        auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), val);
        if (ec != std::errc {} || ptr != part.data() + part.size()) {
            return false;
        }
        out[i] = val;
        if (dot != std::string::npos) {
            pos = dot + 1;
        }
    }
    return true;
}

static bool IsSameOrNewerTag(const std::string& localTag, const std::string& latestTag) {
    if (localTag.empty() || latestTag.empty()) {
        return false;
    }
    if (localTag == latestTag) {
        return true;
    }
    std::array<uint32_t, 3> localVer {}, latestVer {};
    if (TryParseReleaseTag(localTag, localVer) && TryParseReleaseTag(latestTag, latestVer)) {
        return localVer >= latestVer;
    }
    return false;
}

static bool IsUpdateDeferred() {
    return GameRunning.load() || IsAutoJoinPending() || (CoreGameConnected.load() && !Terminate);
}

static std::mutex gUpdateMutex;
static UpdateSnapshot gUpdateSnapshot { UpdateState::Idle, LAUNCHER_RELEASE_TAG, "", "" };
static std::string gCachedZipUrl;
static std::string gCachedExeUrl;
static std::string gCachedLatestTag;
static bool gUpdateDownloadActive = false;

static void SetUpdateSnapshot(UpdateState state, const std::string& latestTag = "", const std::string& errorMsg = "") {
    std::lock_guard lock(gUpdateMutex);
    gUpdateSnapshot.state = state;
    gUpdateSnapshot.currentTag = LAUNCHER_RELEASE_TAG;
    gUpdateSnapshot.latestTag = latestTag;
    gUpdateSnapshot.errorMsg = errorMsg;
}

UpdateSnapshot GetUpdateSnapshot() {
    std::lock_guard lock(gUpdateMutex);
    return gUpdateSnapshot;
}

static void CheckPrivateUpdates() {
    if (!AutoUpdate || UpdateRepo.empty() || options.no_update) {
        SetUpdateSnapshot(UpdateState::Idle);
        return;
    }
    SetUpdateSnapshot(UpdateState::Checking);
    std::string ApiUrl = "https://api.github.com/repos/" + UpdateRepo + "/releases/latest";
    std::string Body = HTTP::Get(ApiUrl);
    if (Body.empty()) {
        warn("AutoUpdate: failed to reach GitHub releases (" + UpdateRepo + "), continuing offline.");
        SetUpdateSnapshot(UpdateState::Error, "", "Не удалось проверить обновления на GitHub.");
        return;
    }
    nlohmann::json Release = nlohmann::json::parse(Body, nullptr, false);
    if (Release.is_discarded() || !Release.is_object() || !Release.contains("tag_name") || !Release["tag_name"].is_string()) {
        warn("AutoUpdate: invalid release JSON from " + UpdateRepo + ", skipping.");
        SetUpdateSnapshot(UpdateState::Error, "", "Некорректный ответ GitHub при проверке обновлений.");
        return;
    }
    std::string LatestTag = Release["tag_name"].get<std::string>();
    const fs::path CurExe = GetCurExePath();
    const fs::path BaseDir = GetLauncherDir(CurExe);
    const fs::path VerFile = BaseDir / "version.txt";
    const std::string EmbeddedTag = LAUNCHER_RELEASE_TAG;

    std::string LocalTag;
    if (fs::exists(VerFile)) {
        std::ifstream vf(VerFile);
        std::getline(vf, LocalTag);
        while (!LocalTag.empty() && (LocalTag.back() == '\r' || LocalTag.back() == '\n' || LocalTag.back() == ' ')) {
            LocalTag.pop_back();
        }
    }
    if (IsSameOrNewerTag(EmbeddedTag, LatestTag)) {
        info("AutoUpdate: up to date (embedded: " + EmbeddedTag + ", latest: " + LatestTag + ")");
        if (LocalTag != EmbeddedTag) {
            std::ofstream vf(VerFile, std::ios::trunc);
            if (vf.is_open()) {
                vf << EmbeddedTag;
            }
        }
        {
            std::lock_guard lock(gUpdateMutex);
            gCachedZipUrl.clear();
            gCachedExeUrl.clear();
            gCachedLatestTag.clear();
        }
        SetUpdateSnapshot(UpdateState::UpToDate, LatestTag);
        return;
    }
    if (IsSameOrNewerTag(LocalTag, LatestTag)) {
        info("AutoUpdate: up to date (" + LatestTag + ")");
        {
            std::lock_guard lock(gUpdateMutex);
            gCachedZipUrl.clear();
            gCachedExeUrl.clear();
            gCachedLatestTag.clear();
        }
        SetUpdateSnapshot(UpdateState::UpToDate, LatestTag);
        return;
    }

    if (!Release.contains("assets") || !Release["assets"].is_array()) {
        warn("AutoUpdate: release " + LatestTag + " has no assets.");
        SetUpdateSnapshot(UpdateState::Error, LatestTag, "В релизе " + LatestTag + " нет файлов обновления.");
        return;
    }

    std::string zipUrl;
    std::string exeUrl;
    for (const auto& asset : Release["assets"]) {
        if (!asset.is_object() || !asset.contains("name") || !asset.contains("browser_download_url")
            || !asset["name"].is_string() || !asset["browser_download_url"].is_string()) {
            continue;
        }
        const std::string name = asset["name"].get<std::string>();
        const std::string url = asset["browser_download_url"].get<std::string>();
        if (name == "BeamMP.zip") {
            zipUrl = url;
        }
#if defined(_WIN32)
        else if (name == "BeamMP-Launcher.exe") {
            exeUrl = url;
        }
#endif
    }
    if (zipUrl.empty() && exeUrl.empty()) {
        warn("AutoUpdate: release " + LatestTag + " has no matching launcher/client assets.");
        SetUpdateSnapshot(UpdateState::Error, LatestTag, "В релизе " + LatestTag + " не найдены файлы обновления.");
        return;
    }

    {
        std::lock_guard lock(gUpdateMutex);
        gCachedZipUrl = std::move(zipUrl);
        gCachedExeUrl = std::move(exeUrl);
        gCachedLatestTag = LatestTag;
        gUpdateSnapshot.state = UpdateState::Available;
        gUpdateSnapshot.currentTag = EmbeddedTag;
        gUpdateSnapshot.latestTag = LatestTag;
        gUpdateSnapshot.errorMsg.clear();
    }
    info("AutoUpdate: update available: " + EmbeddedTag + " -> " + LatestTag + " (waiting for user click)");
}

static void RunPrivateUpdateDownload() {
    struct DownloadGuard {
        ~DownloadGuard() {
            std::lock_guard lock(gUpdateMutex);
            gUpdateDownloadActive = false;
        }
    } guard;

    std::string zipUrl;
    std::string exeUrl;
    std::string LatestTag;
    {
        std::lock_guard lock(gUpdateMutex);
        zipUrl = gCachedZipUrl;
        exeUrl = gCachedExeUrl;
        LatestTag = gCachedLatestTag;
    }
    if (LatestTag.empty() || (zipUrl.empty() && exeUrl.empty())) {
        const std::string err = "Нет данных об обновлении. Перезапустите лаунчер для повторной проверки.";
        warn("AutoUpdate: " + err);
        SetUpdateSnapshot(UpdateState::Error, LatestTag, err);
        SetUiStatus(err, true);
        return;
    }

    if (IsUpdateDeferred()) {
        const std::string msg = "Закройте игру или отключитесь от сервера перед обновлением.";
        info("AutoUpdate: update " + LatestTag + " deferred until game/connection is closed.");
        SetUpdateSnapshot(UpdateState::Available, LatestTag);
        SetUiStatus(msg, true);
        return;
    }

    const fs::path CurExe = GetCurExePath();
    const fs::path BaseDir = GetLauncherDir(CurExe);
    const fs::path VerFile = BaseDir / "version.txt";

    const std::string DownloadingStatus = "Скачивание обновления " + LatestTag + "...";
    bool prevStatusIsErr = false;
    std::string prevStatus = GetUiStatus(prevStatusIsErr);
    SetUpdateSnapshot(UpdateState::Downloading, LatestTag);
    SetUiStatus(DownloadingStatus);
    auto clearDownloadingStatus = [&]() {
        bool curIsErr = false;
        if (GetUiStatus(curIsErr) == DownloadingStatus) {
            if (!prevStatus.empty() && prevStatus != DownloadingStatus && prevStatus.rfind("Скачивание обновления", 0) != 0) {
                SetUiStatus(prevStatus, prevStatusIsErr);
            } else {
                SetUiStatus("Готов");
            }
        }
    };
    auto failUpdate = [&](const std::string& errMsg) {
        error("AutoUpdate: " + errMsg);
        SetUpdateSnapshot(UpdateState::Available, LatestTag, errMsg);
        SetUiStatus(errMsg, true);
    };

    bool updatedExe = false;
    bool anyAssetMatched = false;
    bool allOk = true;
    std::string firstErr;
    if (!zipUrl.empty()) {
        anyAssetMatched = true;
        std::string ZipBytes = HTTP::Get(zipUrl, 120);
        if (ZipBytes.size() <= 100 || ZipBytes[0] != 'P' || ZipBytes[1] != 'K') {
            warn("AutoUpdate: downloaded BeamMP.zip is empty or invalid, skipping.");
            if (firstErr.empty()) firstErr = "Не удалось скачать BeamMP.zip (пустой или повреждённый файл).";
            allOk = false;
        } else if (IsUpdateDeferred()) {
            info("AutoUpdate: update " + LatestTag + " deferred before replacing BeamMP.zip.");
            SetUpdateSnapshot(UpdateState::Available, LatestTag);
            SetUiStatus("Закройте игру или отключитесь от сервера перед обновлением.", true);
            return;
        } else {
            fs::path TmpZip = BaseDir / "BeamMP.zip.new";
            fs::path DstZip = BaseDir / "BeamMP.zip";
            bool writeOk = false;
            {
                std::ofstream out(TmpZip, std::ios::binary | std::ios::trunc);
                out.write(ZipBytes.data(), static_cast<std::streamsize>(ZipBytes.size()));
                out.flush();
                writeOk = out.good();
            }
            if (!writeOk) {
                warn("AutoUpdate: failed writing BeamMP.zip.new");
                std::error_code rmEc;
                fs::remove(TmpZip, rmEc);
                if (firstErr.empty()) firstErr = "Не удалось записать BeamMP.zip.new на диск.";
                allOk = false;
            } else {
                std::error_code ec;
                fs::rename(TmpZip, DstZip, ec);
                if (ec) {
                    warn("AutoUpdate: failed to replace BeamMP.zip: " + ec.message());
                    std::error_code rmEc;
                    fs::remove(TmpZip, rmEc);
                    if (firstErr.empty()) firstErr = "Не удалось заменить BeamMP.zip: " + ec.message();
                    allOk = false;
                } else {
                    info("AutoUpdate: updated BeamMP.zip (" + std::to_string(ZipBytes.size()) + " bytes)");
                }
            }
        }
    }
#if defined(_WIN32)
    if (!exeUrl.empty()) {
        anyAssetMatched = true;
        std::string ExeBytes = HTTP::Get(exeUrl, 120);
        if (ExeBytes.size() <= 100000 || ExeBytes[0] != 'M' || ExeBytes[1] != 'Z') {
            warn("AutoUpdate: downloaded BeamMP-Launcher.exe is empty or invalid PE, skipping.");
            if (firstErr.empty()) firstErr = "Не удалось скачать BeamMP-Launcher.exe (некорректный файл).";
            allOk = false;
        } else if (IsUpdateDeferred()) {
            info("AutoUpdate: update " + LatestTag + " deferred before replacing BeamMP-Launcher.exe.");
            SetUpdateSnapshot(UpdateState::Available, LatestTag);
            SetUiStatus("Закройте игру или отключитесь от сервера перед обновлением.", true);
            return;
        } else {
            fs::path NewExe = BaseDir / "new_launcher.exe";
            fs::path BackExe = BaseDir / "BeamMP-Launcher.back";
            bool writeOk = false;
            {
                std::ofstream out(NewExe, std::ios::binary | std::ios::trunc);
                out.write(ExeBytes.data(), static_cast<std::streamsize>(ExeBytes.size()));
                out.flush();
                writeOk = out.good();
            }
            if (!writeOk) {
                warn("AutoUpdate: failed writing new_launcher.exe");
                std::error_code rmEc;
                fs::remove(NewExe, rmEc);
                if (firstErr.empty()) firstErr = "Не удалось записать new_launcher.exe на диск.";
                allOk = false;
            } else if (IsUpdateDeferred()) {
                std::error_code rmEc;
                fs::remove(NewExe, rmEc);
                info("AutoUpdate: update " + LatestTag + " deferred before swapping launcher.");
                SetUpdateSnapshot(UpdateState::Available, LatestTag);
                SetUiStatus("Закройте игру или отключитесь от сервера перед обновлением.", true);
                return;
            } else {
                std::error_code ec;
                fs::remove(BackExe, ec);
                ec.clear();
                fs::rename(CurExe, BackExe, ec);
                if (!ec) {
                    fs::rename(NewExe, CurExe, ec);
                    if (!ec) {
                        info("AutoUpdate: updated launcher to " + LatestTag);
                        updatedExe = true;
                    } else {
                        error("AutoUpdate: failed moving new launcher in place: " + ec.message());
                        std::error_code rollbackEc;
                        fs::rename(BackExe, CurExe, rollbackEc);
                        if (rollbackEc) {
                            error("AutoUpdate: rollback failed: " + rollbackEc.message());
                        }
                        if (firstErr.empty()) firstErr = "Не удалось установить BeamMP-Launcher.exe: " + ec.message();
                        allOk = false;
                    }
                } else {
                    warn("AutoUpdate: could not rename current launcher: " + ec.message());
                    std::error_code rmEc;
                    fs::remove(NewExe, rmEc);
                    if (firstErr.empty()) firstErr = "Не удалось переименовать текущий BeamMP-Launcher.exe: " + ec.message();
                    allOk = false;
                }
            }
        }
    }
#endif

    if (anyAssetMatched && allOk) {
        std::ofstream vf(VerFile, std::ios::trunc);
        if (vf.is_open()) {
            vf << LatestTag;
        }
    } else if (!allOk) {
        warn("AutoUpdate: incomplete update, keeping previous version.txt");
        failUpdate(firstErr.empty() ? ("Не удалось обновить до " + LatestTag + ".") : firstErr);
        return;
    } else {
        warn("AutoUpdate: no matching release assets found for " + LatestTag);
        failUpdate("В релизе " + LatestTag + " не найдены файлы обновления.");
        return;
    }

    if (updatedExe) {
        if (IsUpdateDeferred()) {
            info("AutoUpdate: update " + LatestTag + " installed; relaunch deferred until next launch.");
            SetUpdateSnapshot(UpdateState::UpToDate, LatestTag);
            clearDownloadingStatus();
            return;
        }
        URelaunch();
    } else {
        SetUpdateSnapshot(UpdateState::UpToDate, LatestTag);
        clearDownloadingStatus();
    }
}

void StartPrivateUpdateDownload() {
    if (IsUpdateDeferred()) {
        SetUiStatus("Закройте игру или отключитесь от сервера перед обновлением.", true);
        return;
    }
    {
        std::lock_guard lock(gUpdateMutex);
        if (gUpdateDownloadActive || gUpdateSnapshot.state != UpdateState::Available || gCachedLatestTag.empty()) {
            return;
        }
        gUpdateDownloadActive = true;
        gUpdateSnapshot.state = UpdateState::Downloading;
        gUpdateSnapshot.errorMsg.clear();
    }
    std::thread([]() {
        RunPrivateUpdateDownload();
    }).detach();
}

#ifdef _WIN32
void LinuxPatch() {
    HKEY hKey = nullptr;
    LONG result = RegOpenKeyEx(HKEY_CURRENT_USER, R"(Software\Wine)", 0, KEY_READ, &hKey);
    if (result != ERROR_SUCCESS || getenv("USER") == nullptr)
        return;
    RegCloseKey(hKey);
    info("Wine/Proton Detected! If you are on windows delete HKEY_CURRENT_USER\\Software\\Wine in regedit");
    info("Applying patches...");

    result = RegCreateKey(HKEY_CURRENT_USER, R"(Software\Valve\Steam\Apps\284160)", &hKey);

    if (result != ERROR_SUCCESS) {
        fatal(R"(failed to create HKEY_CURRENT_USER\Software\Valve\Steam\Apps\284160)");
        return;
    }

    result = RegSetValueEx(hKey, "Name", 0, REG_SZ, (BYTE*)"BeamNG.drive", 12);

    if (result != ERROR_SUCCESS) {
        fatal(R"(failed to create the value "Name" under HKEY_CURRENT_USER\Software\Valve\Steam\Apps\284160)");
        return;
    }
    RegCloseKey(hKey);

    info("Patched!");
}
#endif

#if defined(_WIN32)

void InitLauncher() {
    CleanupStaleBackup();
    if (GetConsoleWindow() != nullptr) {
        SetConsoleTitleA(("BeamMP Private Fork Launcher v" + std::string(GetVer()) + GetPatch()).c_str());
        SetConsoleOutputCP(CP_UTF8);
        _setmode(_fileno(stdout), _O_U8TEXT);
    }
    debug("Launcher Version : " + GetVer() + GetPatch());
    LinuxPatch();
    CheckLocalKey();
    std::thread([]() {
        CheckPrivateUpdates();
    }).detach();
}
#elif defined(__linux__)

void InitLauncher() {
    info("BeamMP Private Fork Launcher v" + GetVer() + GetPatch());
    CheckLocalKey();
    CheckPrivateUpdates();
}
#endif

size_t DirCount(const fs::path& path) {
    return (size_t)std::distance(fs::directory_iterator { path }, fs::directory_iterator {});
}

void CheckMP(const beammp_fs_string& Path) {
    if (!fs::exists(Path))
        return;
    size_t c = DirCount(fs::path(Path));
    try {
        for (auto& p : fs::directory_iterator(Path)) {
            if (p.exists() && !p.is_directory()) {
                std::string Name = p.path().filename().string();
                for (char& Ch : Name)
                    Ch = char(tolower(Ch));
                if (Name != "beammp.zip")
                    fs::remove(p.path());
            }
        }
    } catch (...) {
        std::string msg = "Не удалось очистить папку mods/multiplayer! Закройте игру, если она запущена.";
        error(msg);
        SetUiStatus(msg, true);
    }
}

void EnableMP() {
    beammp_fs_string File(GetGamePath() / beammp_wide("mods/db.json"));
    if (!fs::exists(File))
        return;
    auto Size = fs::file_size(File);
    if (Size < 2)
        return;
    std::ifstream db(File);
    if (db.is_open()) {
        std::string Data(Size, 0);
        db.read(&Data[0], Size);
        db.close();
        nlohmann::json d = nlohmann::json::parse(Data, nullptr, false);
        if (Data.at(0) != '{' || d.is_discarded()) {
            // error("Failed to parse " + File); //TODO illegal formatting
            return;
        }
        if (d.contains("mods") && d["mods"].contains("multiplayerbeammp")) {
            d["mods"]["multiplayerbeammp"]["active"] = true;
            std::ofstream ofs(File);
            if (ofs.is_open()) {
                ofs << d.dump();
                ofs.close();
            } else {
                error(beammp_wide("Failed to write ") + File);
            }
        }
    }
}

void PreGame(const beammp_fs_string& GamePath) {
    std::string GameVer = CheckVer(GamePath);
    info("Game Version : " + GameVer);

    CheckMP(GetGamePath() / beammp_wide("mods/multiplayer"));
    info(beammp_wide("Game user path: ") + beammp_fs_string(GetGamePath()));

    if (!options.no_download) {
        try {
            if (!fs::exists(GetGamePath() / beammp_wide("mods/multiplayer"))) {
                fs::create_directories(GetGamePath() / beammp_wide("mods/multiplayer"));
            }
            EnableMP();
        } catch (std::exception& e) {
            error(e.what());
            SetUiStatus(e.what(), true);
        }
#if defined(_WIN32)
        fs::path LocalZip = GetBP() / LR"(BeamMP.zip)";
        fs::path ZipPath = GetGamePath() / LR"(mods\multiplayer\BeamMP.zip)";
#elif defined(__linux__)
        fs::path LocalZip = GetBP() / R"(BeamMP.zip)";
        if (!fs::exists(LocalZip)) {
            LocalZip = GetBP() / R"(beammp.zip)";
        }
        fs::path ZipPath = GetGamePath() / R"(mods/multiplayer/beammp.zip)";
#endif

        if (fs::exists(LocalZip)) {
            std::string SrcHash = Utils::GetSha256HashReallyFastFile(LocalZip.native());
            std::string DstHash = fs::exists(ZipPath) ? Utils::GetSha256HashReallyFastFile(ZipPath.native()) : "";
            if (SrcHash != DstHash) {
                info("Installing local BeamMP.zip into mods/multiplayer/ (" + SrcHash.substr(0, 8) + ")");
                std::error_code ec;
                fs::copy_file(LocalZip, ZipPath, fs::copy_options::overwrite_existing, ec);
                if (ec) {
                    error("Failed to copy local BeamMP.zip: " + ec.message());
                }
            }
        } else {
            warn("Local BeamMP.zip not found next to launcher; keeping existing mods/multiplayer/BeamMP.zip");
        }

        beammp_fs_string Target(GetGamePath() / beammp_wide("mods/unpacked/beammp"));

        if (fs::is_directory(Target) && !fs::is_directory(Target + beammp_wide("/.git"))) {
            fs::remove_all(Target);
        }
    }
}
