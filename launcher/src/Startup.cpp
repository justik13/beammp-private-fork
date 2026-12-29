/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#include "zip_file.h"
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

#if __has_include("ReleaseTag.h")
#include "ReleaseTag.h"
#endif
#ifndef LAUNCHER_RELEASE_TAG
#define LAUNCHER_RELEASE_TAG "v1.1.6"
#endif
#if defined(_WIN32)
#include "Utils.h"
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <shellapi.h>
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
#include <stdexcept>
#include <thread>

extern int TraceBack;

namespace fs = std::filesystem;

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

#if defined(_WIN32)
static std::wstring GetModuleExePathW() {
    std::wstring buf(MAX_PATH, L'\0');
    for (size_t attempt = 0; attempt < 16; ++attempt) {
        SetLastError(ERROR_SUCCESS);
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1 && GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            buf.resize(len);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
    return {};
}
#endif

beammp_fs_string GetEP(const beammp_fs_char* P) {
    static beammp_fs_string Ret = [&]() {
        beammp_fs_string path(P ? P : beammp_wide(""));
        auto pos = path.find_last_of(beammp_wide("\\/"));
        return pos == beammp_fs_string::npos ? beammp_fs_string() : path.substr(0, pos + 1);
    }();
    return Ret;
}

fs::path GetBP(const beammp_fs_char* P) {
    fs::path fspath = {};
    std::error_code ec;
#if defined(_WIN32)
    std::wstring exePath = GetModuleExePathW();
    if (!exePath.empty()) {
        fspath = exePath;
    } else if (P != nullptr && P[0] != L'\0') {
        fspath = P;
    } else {
        fspath = fs::current_path(ec) / GetEN();
    }
#elif defined(__linux__)
    fspath = fs::canonical("/proc/self/exe", ec);
    if (ec || fspath.empty()) {
        fspath = P ? fs::path(P) : fs::current_path(ec) / GetEN();
    }
#elif defined(__APPLE__)
    pid_t pid = getpid();
    char path[PROC_PIDPATHINFO_MAXSIZE] {};
    // While this is fine for a raw executable,
    // an application bundle is read-only and these files
    // should instead be placed in Application Support.
    proc_pidpath(pid, path, sizeof(path));
    fspath = std::string(path);
#else
    fspath = P ? fs::path(beammp_fs_string(P)) : fs::current_path(ec) / GetEN();
#endif
    fs::path parent = fspath.parent_path();
    ec.clear();
    fs::path canonical = fs::weakly_canonical(parent, ec);
    return ec ? parent : canonical;
}

static fs::path GetCurExePath() {
#if defined(_WIN32)
    std::wstring exeW = GetModuleExePathW();
    if (!exeW.empty()) {
        return fs::path(exeW);
    }
    return GetBP() / GetEN();
#else
    if (options.executable_name.empty()) {
        return GetBP() / GetEN();
    }
    std::error_code ec;
    fs::path abs = fs::absolute(options.executable_name, ec);
    return ec ? fs::path(options.executable_name) : abs;
#endif
}

static fs::path GetLauncherDir(const fs::path& curExe) {
    fs::path parent = curExe.parent_path();
    return parent.empty() ? GetBP() : parent;
}

#if defined(_WIN32)
static std::wstring BuildQuotedArgsW() {
    std::wstring argLine;
    for (int c = 1; c < options.argc; ++c) {
        if (options.argv[c] == nullptr) {
            continue;
        }
        if (!argLine.empty()) {
            argLine += L" ";
        }
        argLine += Utils::QuoteWinArg(Utils::ToWString(options.argv[c]));
    }
    return argLine;
}

void ReLaunch() {
    std::wstring arg = BuildQuotedArgsW();
    info("Relaunch!");
    fs::path exePath = GetCurExePath();
    HINSTANCE res = ShellExecuteW(nullptr, L"runas", exePath.c_str(), arg.empty() ? nullptr : arg.c_str(), nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        error("ReLaunch ShellExecuteW failed with code " + std::to_string(reinterpret_cast<INT_PTR>(res)));
        return;
    }
    if (HWND con = GetConsoleWindow()) {
        ShowWindow(con, SW_HIDE);
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exit(1);
}
void URelaunch() {
    std::wstring arg = BuildQuotedArgsW();
    fs::path exePath = GetCurExePath();
    HINSTANCE res = ShellExecuteW(nullptr, L"open", exePath.c_str(), arg.empty() ? nullptr : arg.c_str(), nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(res) <= 32) {
        error("URelaunch ShellExecuteW failed with code " + std::to_string(reinterpret_cast<INT_PTR>(res)));
        return;
    }
    if (HWND con = GetConsoleWindow()) {
        ShowWindow(con, SW_HIDE);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::fflush(nullptr);
    ExitProcess(0);
}
#elif defined(__linux__)
void ReLaunch() {
    info("Relaunch!");
    system("clear");
    fs::path ExePath = GetCurExePath();
    int ret = execv(ExePath.c_str(), const_cast<char**>(options.argv));
    if (ret < 0) {
        error(std::string("execv() failed with: ") + strerror(errno) + ". Failed to relaunch");
        exit(1);
    }
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exit(1);
}
void URelaunch() {
    fs::path ExePath = GetCurExePath();
    int ret = execv(ExePath.c_str(), const_cast<char**>(options.argv));
    if (ret < 0) {
        error(std::string("execv() failed with: ") + strerror(errno) + ". Failed to relaunch");
        exit(1);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::fflush(nullptr);
    ExitProcess(0);
}
#endif

static void CleanupStaleBackup() {
#if defined(_WIN32)
    fs::path curExe = GetCurExePath();
    fs::path baseDir = GetLauncherDir(curExe);
    std::error_code ec;
    fs::remove(baseDir / "BeamMP-Launcher.back", ec);
    fs::remove(baseDir / "BeamMP.zip.bak", ec);
    fs::remove(baseDir / "BeamMP.zip.boot.tmp", ec);
#endif
}

static bool IsValidGithubRepoSlug(const std::string& repo) {
    if (repo.empty() || repo.find("..") != std::string::npos) {
        return false;
    }
    const size_t slashPos = repo.find('/');
    if (slashPos == std::string::npos || slashPos == 0 || slashPos == repo.size() - 1) {
        return false;
    }
    if (repo.find('/', slashPos + 1) != std::string::npos) {
        return false;
    }
    for (unsigned char ch : repo) {
        const bool ok = (ch >= 'a' && ch <= 'z')
            || (ch >= 'A' && ch <= 'Z')
            || (ch >= '0' && ch <= '9')
            || ch == '.' || ch == '_' || ch == '-' || ch == '/';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool TryParseReleaseTag(const std::string& tag, std::array<uint32_t, 3>& out, bool& isPrerelease) {
    isPrerelease = false;
    if (tag.empty()) {
        return false;
    }
    size_t pos = (tag[0] == 'v' || tag[0] == 'V') ? 1 : 0;
    size_t dashPos = tag.find('-', pos);
    std::string_view core;
    if (dashPos == std::string::npos) {
        core = std::string_view(tag).substr(pos);
    } else {
        core = std::string_view(tag).substr(pos, dashPos - pos);
        isPrerelease = true;
    }
    if (core.empty()) {
        return false;
    }
    size_t cur = 0;
    out = { 0, 0, 0 };
    size_t parts = 0;
    while (cur <= core.size()) {
        if (parts >= 3) {
            return false;
        }
        size_t dot = core.find('.', cur);
        std::string_view part = (dot == std::string_view::npos)
            ? core.substr(cur)
            : core.substr(cur, dot - cur);
        if (part.empty()) {
            return false;
        }
        uint32_t val = 0;
        auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), val);
        if (ec != std::errc {} || ptr != part.data() + part.size()) {
            return false;
        }
        out[parts++] = val;
        if (dot == std::string_view::npos) {
            break;
        }
        cur = dot + 1;
    }
    return parts >= 2;
}

static bool IsSameOrNewerTag(const std::string& localTag, const std::string& latestTag) {
    if (localTag.empty() || latestTag.empty()) {
        return false;
    }
    if (localTag == latestTag) {
        return true;
    }
    std::array<uint32_t, 3> localVer {}, latestVer {};
    bool localPre = false, latestPre = false;
    if (TryParseReleaseTag(localTag, localVer, localPre) && TryParseReleaseTag(latestTag, latestVer, latestPre)) {
        if (localVer != latestVer) {
            return localVer > latestVer;
        }
        // Final release is newer than pre-release of the same version.
        return !localPre && latestPre;
    }
    return false;
}

static std::string LookupSha256Sum(const std::string& sumsBody, const std::string& fileName) {
    size_t pos = 0;
    while (pos < sumsBody.size()) {
        size_t end = sumsBody.find('\n', pos);
        if (end == std::string::npos) {
            end = sumsBody.size();
        }
        std::string_view line(sumsBody.data() + pos, end - pos);
        pos = (end < sumsBody.size()) ? end + 1 : sumsBody.size();
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1);
        }
        if (line.size() <= 65) {
            continue;
        }
        std::string_view hashPart = line.substr(0, 64);
        bool hexOk = true;
        std::string lowerHash;
        lowerHash.reserve(64);
        for (char c : hashPart) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (!std::isxdigit(uc)) {
                hexOk = false;
                break;
            }
            lowerHash.push_back(static_cast<char>(std::tolower(uc)));
        }
        if (!hexOk) {
            continue;
        }
        size_t nameStart = 64;
        while (nameStart < line.size() && (line[nameStart] == ' ' || line[nameStart] == '\t' || line[nameStart] == '*')) {
            ++nameStart;
        }
        if (nameStart < line.size() && line.substr(nameStart) == fileName) {
            return lowerHash;
        }
    }
    return "";
}

static bool VerifyOptionalSha256(const std::string& bytes, const std::string& fileName, const std::string& sumsBody) {
    if (sumsBody.empty()) {
        return true;
    }
    const std::string expected = LookupSha256Sum(sumsBody, fileName);
    if (expected.empty()) {
        return true;
    }
    const std::string actual = Utils::GetSha256HashReallyFast(bytes, Utils::ToWString(fileName));
    if (actual != expected) {
        error("SHA-256 mismatch for " + fileName + " (expected " + expected.substr(0, 12) + "..., got "
            + (actual.size() >= 12 ? actual.substr(0, 12) : actual) + "...)");
        return false;
    }
    info("Verified SHA-256 for " + fileName + " (" + actual.substr(0, 12) + "...)");
    return true;
}

static bool IsAllowedReleaseAssetUrl(const std::string& url) {
    return url.rfind("https://github.com/", 0) == 0
        || url.rfind("https://objects.githubusercontent.com/", 0) == 0
        || url.rfind("https://release-assets.githubusercontent.com/", 0) == 0;
}

static bool IsUpdateDeferred() {
    return GameRunning.load() || IsAutoJoinPending() || (CoreGameConnected.load() && !Terminate.load());
}

static std::mutex gUpdateSwapMutex;
static std::mutex gClientZipMutex;
void WaitForUpdateSwapBeforeExit() {
    std::lock_guard lock(gUpdateSwapMutex);
}

static bool IsUsableClientZip(const fs::path& zipPath) {
    std::error_code ec;
    if (!fs::exists(zipPath, ec) || ec || !fs::is_regular_file(zipPath, ec) || ec) {
        return false;
    }
    const uintmax_t size = fs::file_size(zipPath, ec);
    return !ec && size > 100;
}

static bool EnsureClientModZip(bool notifyUiOnError) {
    // Lock order: gClientZipMutex -> gUpdateSwapMutex. RunPrivateUpdateDownload never locks gClientZipMutex.
    std::lock_guard zipLock(gClientZipMutex);

    fs::path baseDir = GetBP();
    if (baseDir.empty()) {
        baseDir = GetLauncherDir(GetCurExePath());
    }
    fs::path dstZip = baseDir / "BeamMP.zip";
#if defined(__linux__)
    fs::path dstZipLower = baseDir / "beammp.zip";
    if (IsUsableClientZip(dstZip) || IsUsableClientZip(dstZipLower)) {
        return true;
    }
#else
    if (IsUsableClientZip(dstZip)) {
        return true;
    }
#endif
    if (options.no_download) {
        return false;
    }

    const std::string repo = GetUpdateRepo();
    if (!IsValidGithubRepoSlug(repo)) {
        warn("ClientMod: invalid or empty UpdateRepo '" + repo + "', cannot auto-download BeamMP.zip.");
        if (notifyUiOnError) {
            SetUiStatus("Не удалось скачать BeamMP.zip: некорректный UpdateRepo в настройках.", true);
        }
        return false;
    }

    const std::string bootStatus = "Скачивание клиентского мода BeamMP.zip...";
    bool prevStatusIsErr = false;
    const std::string prevStatus = GetUiStatus(prevStatusIsErr);
    SetUiStatus(bootStatus);
    auto restoreStatus = [&]() {
        bool curIsErr = false;
        if (GetUiStatus(curIsErr) == bootStatus) {
            if (!prevStatus.empty() && prevStatus != bootStatus && prevStatus.rfind("Скачивание клиентского мода", 0) != 0) {
                SetUiStatus(prevStatus, prevStatusIsErr);
            } else {
                SetUiStatus("Готов");
            }
        }
    };

    const std::string primaryUrl = "https://github.com/" + repo + "/releases/download/" + LAUNCHER_RELEASE_TAG + "/BeamMP.zip";
    const std::string primarySumsUrl = "https://github.com/" + repo + "/releases/download/" + LAUNCHER_RELEASE_TAG + "/SHA256SUMS.txt";
    std::string zipBytes = HTTP::Get(primaryUrl, 120);
    bool validZip = (zipBytes.size() > 100 && zipBytes[0] == 'P' && zipBytes[1] == 'K');
    if (validZip) {
        std::string sumsBody = HTTP::Get(primarySumsUrl, 30);
        if (!VerifyOptionalSha256(zipBytes, "BeamMP.zip", sumsBody)) {
            validZip = false;
        }
    }
    if (!validZip) {
        const std::string fallbackUrl = "https://github.com/" + repo + "/releases/latest/download/BeamMP.zip";
        const std::string fallbackSumsUrl = "https://github.com/" + repo + "/releases/latest/download/SHA256SUMS.txt";
        warn("ClientMod: primary download failed (" + primaryUrl + "), retrying latest release...");
        zipBytes = HTTP::Get(fallbackUrl, 120);
        validZip = (zipBytes.size() > 100 && zipBytes[0] == 'P' && zipBytes[1] == 'K');
        if (validZip) {
            std::string sumsBody = HTTP::Get(fallbackSumsUrl, 30);
            if (!VerifyOptionalSha256(zipBytes, "BeamMP.zip", sumsBody)) {
                validZip = false;
            }
        }
    }

    if (!validZip) {
        warn("ClientMod: failed to download valid BeamMP.zip from GitHub (" + repo + ").");
        if (notifyUiOnError) {
            SetUiStatus("Не удалось скачать BeamMP.zip с GitHub. Проверьте интернет или положите BeamMP.zip рядом с лаунчером.", true);
        } else {
            restoreStatus();
        }
        return false;
    }

    std::lock_guard swapLock(gUpdateSwapMutex);
#if defined(__linux__)
    if (IsUsableClientZip(dstZip) || IsUsableClientZip(dstZipLower)) {
        restoreStatus();
        return true;
    }
#else
    if (IsUsableClientZip(dstZip)) {
        restoreStatus();
        return true;
    }
#endif

    const fs::path tmpZip = baseDir / "BeamMP.zip.boot.tmp";
    bool writeOk = false;
    {
        std::ofstream out(tmpZip, std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out.write(zipBytes.data(), static_cast<std::streamsize>(zipBytes.size()));
            out.flush();
            writeOk = out.good();
        }
    }
    if (!writeOk) {
        std::error_code rmEc;
        fs::remove(tmpZip, rmEc);
        warn("ClientMod: failed writing BeamMP.zip.boot.tmp");
        if (notifyUiOnError) {
            SetUiStatus("Не удалось сохранить BeamMP.zip рядом с лаунчером.", true);
        } else {
            restoreStatus();
        }
        return false;
    }

    std::error_code ec;
    fs::rename(tmpZip, dstZip, ec);
    if (ec) {
        std::error_code rmEc;
        fs::remove(tmpZip, rmEc);
        warn("ClientMod: failed finalizing BeamMP.zip: " + ec.message());
        if (notifyUiOnError) {
            SetUiStatus("Не удалось сохранить BeamMP.zip: " + ec.message(), true);
        } else {
            restoreStatus();
        }
        return false;
    }

    info("ClientMod: downloaded BeamMP.zip (" + std::to_string(zipBytes.size()) + " bytes)");
    restoreStatus();
    return true;
}

static std::mutex gUpdateMutex;
static UpdateSnapshot gUpdateSnapshot { UpdateState::Idle, LAUNCHER_RELEASE_TAG, "", "" };
static std::string gCachedZipUrl;
static std::string gCachedExeUrl;
static std::string gCachedSumsUrl;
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
    const std::string repo = GetUpdateRepo();
    if (!GetAutoUpdate() || repo.empty() || options.no_update) {
        SetUpdateSnapshot(UpdateState::Idle);
        return;
    }
    SetUpdateSnapshot(UpdateState::Checking);
    std::string ApiUrl = "https://api.github.com/repos/" + repo + "/releases/latest";
    std::string Body = HTTP::Get(ApiUrl);
    if (Body.empty()) {
        warn("AutoUpdate: failed to reach GitHub releases (" + repo + "), continuing offline.");
        SetUpdateSnapshot(UpdateState::Error, "", "Не удалось проверить обновления на GitHub.");
        return;
    }
    nlohmann::json Release = nlohmann::json::parse(Body, nullptr, false);
    if (Release.is_discarded() || !Release.is_object() || !Release.contains("tag_name") || !Release["tag_name"].is_string()) {
        warn("AutoUpdate: invalid release JSON from " + repo + ", skipping.");
        SetUpdateSnapshot(UpdateState::Error, "", "Некорректный ответ GitHub при проверке обновлений.");
        return;
    }
    std::string LatestTag = Release["tag_name"].get<std::string>();
    const std::string EmbeddedTag = LAUNCHER_RELEASE_TAG;

    if (IsSameOrNewerTag(EmbeddedTag, LatestTag)) {
        info("AutoUpdate: up to date (embedded: " + EmbeddedTag + ", latest: " + LatestTag + ")");
        {
            std::lock_guard lock(gUpdateMutex);
            gCachedZipUrl.clear();
            gCachedExeUrl.clear();
            gCachedSumsUrl.clear();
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
    std::string sumsUrl;
    for (const auto& asset : Release["assets"]) {
        if (!asset.is_object() || !asset.contains("name") || !asset.contains("browser_download_url")
            || !asset["name"].is_string() || !asset["browser_download_url"].is_string()) {
            continue;
        }
        const std::string name = asset["name"].get<std::string>();
        const std::string url = asset["browser_download_url"].get<std::string>();
        if (!IsAllowedReleaseAssetUrl(url)) {
            warn("AutoUpdate: rejected untrusted asset URL for " + name + ": " + url);
            continue;
        }
        if (name == "BeamMP.zip") {
            zipUrl = url;
        } else if (name == "SHA256SUMS.txt") {
            sumsUrl = url;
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
        gCachedSumsUrl = std::move(sumsUrl);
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
    std::string sumsUrl;
    std::string LatestTag;
    {
        std::lock_guard lock(gUpdateMutex);
        zipUrl = gCachedZipUrl;
        exeUrl = gCachedExeUrl;
        sumsUrl = gCachedSumsUrl;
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

    std::string zipBytes;
    std::string exeBytes;
    bool anyAssetMatched = false;
    bool allOk = true;
    std::string firstErr;

    std::string sumsBody;
    if (!sumsUrl.empty()) {
        sumsBody = HTTP::Get(sumsUrl, 30);
        if (sumsBody.empty()) {
            warn("AutoUpdate: failed to download SHA256SUMS.txt, aborting update.");
            failUpdate("Не удалось скачать контрольные суммы SHA256SUMS.txt.");
            return;
        }
    }

    if (!zipUrl.empty()) {
        anyAssetMatched = true;
        zipBytes = HTTP::Get(zipUrl, 120);
        if (zipBytes.size() <= 100 || zipBytes[0] != 'P' || zipBytes[1] != 'K') {
            warn("AutoUpdate: downloaded BeamMP.zip is empty or invalid, skipping.");
            if (firstErr.empty()) firstErr = "Не удалось скачать BeamMP.zip (пустой или повреждённый файл).";
            allOk = false;
        } else if (!VerifyOptionalSha256(zipBytes, "BeamMP.zip", sumsBody)) {
            if (firstErr.empty()) firstErr = "Ошибка проверки контрольной суммы SHA-256 для BeamMP.zip.";
            allOk = false;
        }
    }
#if defined(_WIN32)
    if (allOk && !exeUrl.empty()) {
        anyAssetMatched = true;
        exeBytes = HTTP::Get(exeUrl, 120);
        if (exeBytes.size() <= 100000 || exeBytes[0] != 'M' || exeBytes[1] != 'Z') {
            warn("AutoUpdate: downloaded BeamMP-Launcher.exe is empty or invalid PE, skipping.");
            if (firstErr.empty()) firstErr = "Не удалось скачать BeamMP-Launcher.exe (некорректный файл).";
            allOk = false;
        } else if (!VerifyOptionalSha256(exeBytes, "BeamMP-Launcher.exe", sumsBody)) {
            if (firstErr.empty()) firstErr = "Ошибка проверки контрольной суммы SHA-256 для BeamMP-Launcher.exe.";
            allOk = false;
        }
    }
#endif

    if (!allOk) {
        warn("AutoUpdate: incomplete update");
        failUpdate(firstErr.empty() ? ("Не удалось обновить до " + LatestTag + ".") : firstErr);
        return;
    }
    if (!anyAssetMatched) {
        warn("AutoUpdate: no matching release assets found for " + LatestTag);
        failUpdate("В релизе " + LatestTag + " не найдены файлы обновления.");
        return;
    }

    bool updatedExe = false;
    {
        std::lock_guard swapLock(gUpdateSwapMutex);
        if (IsUpdateDeferred()) {
            info("AutoUpdate: update " + LatestTag + " deferred before applying update files.");
            SetUpdateSnapshot(UpdateState::Available, LatestTag);
            SetUiStatus("Закройте игру или отключитесь от сервера перед обновлением.", true);
            return;
        }

        const fs::path TmpZip = BaseDir / "BeamMP.zip.new";
        const fs::path DstZip = BaseDir / "BeamMP.zip";
        const fs::path BakZip = BaseDir / "BeamMP.zip.bak";
        bool backedUpZip = false;
        bool replacedZip = false;

        if (!zipBytes.empty()) {
            bool writeOk = false;
            {
                std::ofstream out(TmpZip, std::ios::binary | std::ios::trunc);
                out.write(zipBytes.data(), static_cast<std::streamsize>(zipBytes.size()));
                out.flush();
                writeOk = out.good();
            }
            if (!writeOk) {
                warn("AutoUpdate: failed writing BeamMP.zip.new");
                std::error_code rmEc;
                fs::remove(TmpZip, rmEc);
                firstErr = "Не удалось записать BeamMP.zip.new на диск.";
                allOk = false;
            } else {
                std::error_code ec;
                if (fs::exists(DstZip, ec) && !ec) {
                    fs::remove(BakZip, ec);
                    ec.clear();
                    fs::copy_file(DstZip, BakZip, fs::copy_options::overwrite_existing, ec);
                    if (!ec) {
                        backedUpZip = true;
                    } else {
                        warn("AutoUpdate: failed backing up BeamMP.zip: " + ec.message());
                    }
                }
                ec.clear();
                fs::rename(TmpZip, DstZip, ec);
                if (ec) {
                    warn("AutoUpdate: failed to replace BeamMP.zip: " + ec.message());
                    std::error_code rmEc;
                    fs::remove(TmpZip, rmEc);
                    if (backedUpZip) {
                        fs::remove(BakZip, rmEc);
                        backedUpZip = false;
                    }
                    firstErr = "Не удалось заменить BeamMP.zip: " + ec.message();
                    allOk = false;
                } else {
                    replacedZip = true;
                    info("AutoUpdate: updated BeamMP.zip (" + std::to_string(zipBytes.size()) + " bytes)");
                }
            }
        }

#if defined(_WIN32)
        if (allOk && !exeBytes.empty()) {
            fs::path NewExe = BaseDir / "new_launcher.exe";
            fs::path BackExe = BaseDir / "BeamMP-Launcher.back";
            bool writeOk = false;
            {
                std::ofstream out(NewExe, std::ios::binary | std::ios::trunc);
                out.write(exeBytes.data(), static_cast<std::streamsize>(exeBytes.size()));
                out.flush();
                writeOk = out.good();
            }
            if (!writeOk) {
                warn("AutoUpdate: failed writing new_launcher.exe");
                std::error_code rmEc;
                fs::remove(NewExe, rmEc);
                firstErr = "Не удалось записать new_launcher.exe на диск.";
                allOk = false;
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
                        std::error_code rmEc;
                        fs::remove(NewExe, rmEc);
                        firstErr = "Не удалось установить BeamMP-Launcher.exe: " + ec.message();
                        allOk = false;
                    }
                } else {
                    warn("AutoUpdate: could not rename current launcher: " + ec.message());
                    std::error_code rmEc;
                    fs::remove(NewExe, rmEc);
                    firstErr = "Не удалось переименовать текущий BeamMP-Launcher.exe: " + ec.message();
                    allOk = false;
                }
            }
        }
#endif

        if (!allOk && replacedZip && backedUpZip) {
            std::error_code restoreEc;
            fs::rename(BakZip, DstZip, restoreEc);
            if (restoreEc) {
                error("AutoUpdate: failed restoring BeamMP.zip.bak: " + restoreEc.message());
            } else {
                info("AutoUpdate: restored BeamMP.zip from BeamMP.zip.bak after update failure.");
            }
        } else if (!allOk && replacedZip && !backedUpZip) {
            std::error_code rmEc;
            fs::remove(DstZip, rmEc);
        } else if (backedUpZip) {
            std::error_code rmEc;
            fs::remove(BakZip, rmEc);
        }
    }

    if (!allOk) {
        warn("AutoUpdate: incomplete update");
        failUpdate(firstErr.empty() ? ("Не удалось обновить до " + LatestTag + ".") : firstErr);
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

#if defined(_WIN32)

void InitLauncher() {
    CleanupStaleBackup();
    if (GetConsoleWindow() != nullptr) {
        SetConsoleTitleA(("BeamMP Private Fork Launcher v" + std::string(GetVer()) + GetPatch()).c_str());
        SetConsoleOutputCP(CP_UTF8);
        _setmode(_fileno(stdout), _O_U8TEXT);
    }
    debug("Launcher Version : " + GetVer() + GetPatch());
    CheckLocalKey();
    std::thread([]() {
        if (!options.no_download) {
            EnsureClientModZip(false);
        }
        CheckPrivateUpdates();
    }).detach();
}
#elif defined(__linux__)

void InitLauncher() {
    info("BeamMP Private Fork Launcher v" + GetVer() + GetPatch());
    CheckLocalKey();
    if (!options.no_download) {
        EnsureClientModZip(false);
    }
    CheckPrivateUpdates();
}
#endif

void CheckMP(const beammp_fs_string& Path) {
    std::error_code ec;
    if (!fs::exists(Path, ec) || ec)
        return;
    try {
        for (auto& p : fs::directory_iterator(Path)) {
            if (p.exists() && !p.is_directory()) {
                auto nameU8 = p.path().filename().u8string();
                std::string Name(nameU8.begin(), nameU8.end());
                for (char& Ch : Name) {
                    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
                }
                if (Name != "beammp.zip") {
                    std::error_code rmEc;
                    fs::remove(p.path(), rmEc);
                }
            }
        }
    } catch (...) {
        std::string msg = "Не удалось очистить папку mods/multiplayer! Закройте игру, если она запущена.";
        error(msg);
        SetUiStatus(msg, true);
    }
}

void EnableMP() {
    fs::path file(GetGamePath() / beammp_wide("mods/db.json"));
    std::error_code ec;
    if (!fs::exists(file, ec) || ec)
        return;
    const uintmax_t size = fs::file_size(file, ec);
    if (ec || size < 2 || size > 64ULL * 1024 * 1024)
        return;

    std::ifstream db(file, std::ios::binary);
    if (!db.is_open()) {
        return;
    }
    std::string data(static_cast<size_t>(size), '\0');
    db.read(data.data(), static_cast<std::streamsize>(data.size()));
    data.resize(static_cast<size_t>(db.gcount()));
    db.close();

    if (data.empty() || data[0] != '{') {
        return;
    }
    nlohmann::json d = nlohmann::json::parse(data, nullptr, false);
    if (d.is_discarded() || !d.is_object()) {
        return;
    }
    if (d.contains("mods") && d["mods"].is_object()
        && d["mods"].contains("multiplayerbeammp") && d["mods"]["multiplayerbeammp"].is_object()) {
        d["mods"]["multiplayerbeammp"]["active"] = true;
        fs::path tmpFile = file;
        tmpFile += ".tmp";
        const std::string dumped = d.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        bool writeOk = false;
        {
            std::ofstream ofs(tmpFile, std::ios::binary | std::ios::trunc);
            if (ofs.is_open()) {
                ofs.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
                ofs.flush();
                writeOk = ofs.good();
            }
        }
        if (!writeOk) {
            std::error_code rmEc;
            fs::remove(tmpFile, rmEc);
            error(beammp_wide("Failed to write ") + tmpFile.native());
            return;
        }
        ec.clear();
        fs::rename(tmpFile, file, ec);
        if (ec) {
            std::error_code rmEc;
            fs::remove(tmpFile, rmEc);
            error(beammp_wide("Failed to replace ") + file.native() + beammp_wide(": ") + Utils::ToWString(ec.message()));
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
        if (!IsUsableClientZip(LocalZip)) {
            EnsureClientModZip(true);
        }
#elif defined(__linux__)
        fs::path LocalZip = GetBP() / R"(BeamMP.zip)";
        if (!fs::exists(LocalZip)) {
            LocalZip = GetBP() / R"(beammp.zip)";
        }
        fs::path ZipPath = GetGamePath() / R"(mods/multiplayer/beammp.zip)";
        if (!IsUsableClientZip(LocalZip)) {
            EnsureClientModZip(true);
            if (!fs::exists(LocalZip)) {
                LocalZip = GetBP() / R"(BeamMP.zip)";
            }
        }
#endif

        if (fs::exists(LocalZip)) {
            std::string SrcHash = Utils::GetSha256HashReallyFastFile(LocalZip.native());
            std::string DstHash = fs::exists(ZipPath) ? Utils::GetSha256HashReallyFastFile(ZipPath.native()) : "";
            if (!SrcHash.empty() && SrcHash != DstHash) {
                info("Installing local BeamMP.zip into mods/multiplayer/ (" + SrcHash.substr(0, 8) + ")");
                fs::path tmpZip = ZipPath;
                tmpZip += ".tmp";
                std::error_code ec;
                fs::copy_file(LocalZip, tmpZip, fs::copy_options::overwrite_existing, ec);
                if (!ec) {
                    fs::rename(tmpZip, ZipPath, ec);
                }
                if (ec) {
                    std::error_code rmEc;
                    fs::remove(tmpZip, rmEc);
                    error("Failed to install local BeamMP.zip: " + ec.message());
                    if (!fs::exists(ZipPath)) {
                        throw std::runtime_error("Не удалось установить BeamMP.zip в папку игры: " + ec.message());
                    }
                }
            }
        } else if (!fs::exists(ZipPath)) {
            throw std::runtime_error("Отсутствует BeamMP.zip — не удалось скачать с GitHub и не найден локально.");
        } else {
            warn("Local BeamMP.zip not found next to launcher; keeping existing mods/multiplayer/BeamMP.zip");
        }

        beammp_fs_string Target(GetGamePath() / beammp_wide("mods/unpacked/beammp"));

        if (fs::is_directory(Target) && !fs::is_directory(Target + beammp_wide("/.git"))) {
            std::error_code rmEc;
            fs::remove_all(Target, rmEc);
        }
    }
}
