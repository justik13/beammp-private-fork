/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include "Gui.h"
#include "Logger.h"
#include "Network/network.hpp"
#include "Options.h"
#include "Startup.h"
#include "Utils.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#if __has_include("ReleaseTag.h")
#include "ReleaseTag.h"
#endif
#ifndef LAUNCHER_RELEASE_TAG
#define LAUNCHER_RELEASE_TAG "v1.1.6"
#endif

namespace fs = std::filesystem;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

static ID3D11Device* g_pd3dDevice = nullptr;
static ID3D11DeviceContext* g_pd3dDeviceContext = nullptr;
static IDXGISwapChain* g_pSwapChain = nullptr;
static UINT g_ResizeWidth = 0;
static UINT g_ResizeHeight = 0;
static ID3D11RenderTargetView* g_mainRenderTargetView = nullptr;

static void CreateRenderTarget() {
    ID3D11Texture2D* pBackBuffer = nullptr;
    if (SUCCEEDED(g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(&pBackBuffer))) && pBackBuffer) {
        g_pd3dDevice->CreateRenderTargetView(pBackBuffer, nullptr, &g_mainRenderTargetView);
        pBackBuffer->Release();
    }
}

static void CleanupRenderTarget() {
    if (g_mainRenderTargetView) {
        g_mainRenderTargetView->Release();
        g_mainRenderTargetView = nullptr;
    }
}

static bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    UINT createDeviceFlags = 0;
    D3D_FEATURE_LEVEL featureLevel;
    const D3D_FEATURE_LEVEL featureLevelArray[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    HRESULT res = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createDeviceFlags,
        featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain,
        &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    if (res == DXGI_ERROR_UNSUPPORTED) {
        res = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createDeviceFlags,
            featureLevelArray, 2, D3D11_SDK_VERSION, &sd, &g_pSwapChain,
            &g_pd3dDevice, &featureLevel, &g_pd3dDeviceContext);
    }
    if (res != S_OK) {
        return false;
    }
    CreateRenderTarget();
    return true;
}

static void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_pSwapChain) { g_pSwapChain->Release(); g_pSwapChain = nullptr; }
    if (g_pd3dDeviceContext) { g_pd3dDeviceContext->Release(); g_pd3dDeviceContext = nullptr; }
    if (g_pd3dDevice) { g_pd3dDevice->Release(); g_pd3dDevice = nullptr; }
}

static float g_dpiScale = 1.0f;

static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) {
        return true;
    }
    switch (msg) {
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = static_cast<LONG>(460.0f * g_dpiScale);
        mmi->ptMinTrackSize.y = static_cast<LONG>(380.0f * g_dpiScale);
        return 0;
    }
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) {
            return 0;
        }
        g_ResizeWidth = static_cast<UINT>(LOWORD(lParam));
        g_ResizeHeight = static_cast<UINT>(HIWORD(lParam));
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) {
            return 0;
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

static bool CopyUtf8ToClipboard(HWND owner, const std::string& utf8) {
    if (utf8.empty()) return false;
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wideLen <= 0) return false;
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(wideLen) * sizeof(wchar_t));
    if (!hMem) return false;
    auto* pBuf = static_cast<wchar_t*>(GlobalLock(hMem));
    if (!pBuf) {
        GlobalFree(hMem);
        return false;
    }
    int converted = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, pBuf, wideLen);
    GlobalUnlock(hMem);
    if (converted <= 0) {
        GlobalFree(hMem);
        return false;
    }
    if (!OpenClipboard(owner)) {
        GlobalFree(hMem);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        CloseClipboard();
        GlobalFree(hMem);
        return false;
    }
    CloseClipboard();
    return true;
}

static std::string PathToUtf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

static std::string TrimAscii(const std::string& s) {
    auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

static void CopyToBuf(char* dst, size_t dstSize, const std::string& src) {
    if (dstSize == 0) return;
    size_t n = std::min(src.size(), dstSize - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

static void ResolveIpAndPort(char* ipBuf, size_t ipBufSize, int& portVal, std::string& outIp) {
    std::string ipStr = TrimAscii(ipBuf);
    if (ipStr.empty()) {
        ipStr = "127.0.0.1";
        CopyToBuf(ipBuf, ipBufSize, ipStr);
        outIp = ipStr;
        return;
    }
    if (ipStr.front() != '[') {
        size_t firstColon = ipStr.find(':');
        if (firstColon != std::string::npos && firstColon == ipStr.rfind(':') && firstColon > 0) {
            std::string hostPart = TrimAscii(ipStr.substr(0, firstColon));
            std::string portPart = ipStr.substr(firstColon + 1);
            bool allDigits = !portPart.empty();
            for (char ch : portPart) {
                if (ch < '0' || ch > '9') {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits && !hostPart.empty()) {
                int parsedPort = 0;
                auto [ptr, ec] = std::from_chars(portPart.data(), portPart.data() + portPart.size(), parsedPort);
                if (ec == std::errc {} && ptr == portPart.data() + portPart.size() && parsedPort >= 1 && parsedPort <= 65535) {
                    ipStr = hostPart;
                    portVal = parsedPort;
                    CopyToBuf(ipBuf, ipBufSize, ipStr);
                }
            }
        }
    }
    outIp = ipStr;
}

static bool BrowseForFolder(HWND owner, std::string& outUtf8) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool shouldUninit = SUCCEEDED(coHr);

    IFileOpenDialog* pDialog = nullptr;
    bool picked = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pDialog))) && pDialog) {
        DWORD opts = 0;
        pDialog->GetOptions(&opts);
        pDialog->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        pDialog->SetTitle(L"Выберите папку модов (Resources)");
        if (SUCCEEDED(pDialog->Show(owner))) {
            IShellItem* pItem = nullptr;
            if (SUCCEEDED(pDialog->GetResult(&pItem)) && pItem) {
                PWSTR pszPath = nullptr;
                if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                    outUtf8 = WideToUtf8(pszPath);
                    CoTaskMemFree(pszPath);
                    picked = !outUtf8.empty();
                }
                pItem->Release();
            }
        }
        pDialog->Release();
    }

    if (shouldUninit) {
        CoUninitialize();
    }
    return picked;
}

static void ApplyTheme(float dpiScale) {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 0.0f;
    s.ChildRounding = 5.0f;
    s.FrameRounding = 4.0f;
    s.GrabRounding = 4.0f;
    s.TabRounding = 4.0f;
    s.ScrollbarRounding = 4.0f;
    s.WindowBorderSize = 0.0f;
    s.ChildBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.WindowPadding = ImVec2(14.0f, 12.0f);
    s.FramePadding = ImVec2(9.0f, 6.0f);
    s.ItemSpacing = ImVec2(8.0f, 8.0f);
    s.ScaleAllSizes(dpiScale);

    ImVec4* c = s.Colors;
    const ImVec4 bg         = ImVec4(0.094f, 0.102f, 0.122f, 1.00f); // #181A1F
    const ImVec4 card       = ImVec4(0.125f, 0.137f, 0.165f, 1.00f); // #20232A
    const ImVec4 frame      = ImVec4(0.157f, 0.173f, 0.208f, 1.00f); // #282C35
    const ImVec4 frameHover = ImVec4(0.196f, 0.216f, 0.259f, 1.00f);
    const ImVec4 border     = ImVec4(0.240f, 0.263f, 0.310f, 1.00f);
    const ImVec4 accent     = ImVec4(0.961f, 0.510f, 0.125f, 1.00f); // #F58220
    const ImVec4 accentHov  = ImVec4(0.985f, 0.580f, 0.215f, 1.00f);
    const ImVec4 accentAct  = ImVec4(0.860f, 0.430f, 0.085f, 1.00f);
    const ImVec4 text       = ImVec4(0.930f, 0.940f, 0.960f, 1.00f);
    const ImVec4 textMuted  = ImVec4(0.600f, 0.635f, 0.700f, 1.00f);

    c[ImGuiCol_WindowBg]             = bg;
    c[ImGuiCol_ChildBg]              = card;
    c[ImGuiCol_PopupBg]              = card;
    c[ImGuiCol_Border]               = border;
    c[ImGuiCol_FrameBg]              = frame;
    c[ImGuiCol_FrameBgHovered]       = frameHover;
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.22f, 0.24f, 0.29f, 1.00f);
    c[ImGuiCol_Text]                 = text;
    c[ImGuiCol_TextDisabled]         = textMuted;
    c[ImGuiCol_Button]               = frame;
    c[ImGuiCol_ButtonHovered]        = frameHover;
    c[ImGuiCol_ButtonActive]         = ImVec4(0.24f, 0.27f, 0.32f, 1.00f);
    c[ImGuiCol_Tab]                  = card;
    c[ImGuiCol_TabHovered]           = frameHover;
    c[ImGuiCol_TabSelected]          = frame;
    c[ImGuiCol_TabSelectedOverline]  = accent;
    c[ImGuiCol_CheckMark]            = accent;
    c[ImGuiCol_Separator]            = border;
    c[ImGuiCol_ScrollbarBg]          = bg;
    c[ImGuiCol_ScrollbarGrab]        = border;
    c[ImGuiCol_ScrollbarGrabHovered] = textMuted;
    c[ImGuiCol_ScrollbarGrabActive]  = accent;
    c[ImGuiCol_Header]               = ImVec4(accent.x, accent.y, accent.z, 0.22f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(accent.x, accent.y, accent.z, 0.34f);
    c[ImGuiCol_HeaderActive]         = ImVec4(accent.x, accent.y, accent.z, 0.45f);
    (void)accentHov;
    (void)accentAct;
}

static bool AccentButton(const char* label, const ImVec2& size = ImVec2(0, 0)) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.961f, 0.510f, 0.125f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.985f, 0.580f, 0.215f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.860f, 0.430f, 0.085f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.08f, 0.06f, 0.04f, 1.00f));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return clicked;
}

static bool DangerButton(const char* label, const ImVec2& size = ImVec2(0, 0)) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76f, 0.22f, 0.22f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.86f, 0.29f, 0.29f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.64f, 0.17f, 0.17f, 1.00f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.00f, 1.00f, 1.00f, 1.00f));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    return clicked;
}

int RunLauncherGui() {
    ImGui_ImplWin32_EnableDpiAwareness();
    float dpiScale = ImGui_ImplWin32_GetDpiScaleForMonitor(::MonitorFromPoint(POINT { 0, 0 }, MONITOR_DEFAULTTOPRIMARY));
    if (dpiScale < 1.0f) dpiScale = 1.0f;
    g_dpiScale = dpiScale;

    WNDCLASSEXW wc {
        sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L,
        GetModuleHandleW(nullptr), nullptr, LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)),
        nullptr, nullptr, L"BeamMPPrivateLauncher", nullptr
    };
    ::RegisterClassExW(&wc);

    int winW = static_cast<int>(540.0f * dpiScale);
    int winH = static_cast<int>(460.0f * dpiScale);
    int posX = (GetSystemMetrics(SM_CXSCREEN) - winW) / 2;
    int posY = (GetSystemMetrics(SM_CYSCREEN) - winH) / 2;

    std::wstring title = L"BeamMP Launcher " + Utils::ToWString(LAUNCHER_RELEASE_TAG);
    HWND hwnd = ::CreateWindowW(
        wc.lpszClassName, title.c_str(),
        WS_OVERLAPPEDWINDOW,
        posX, posY, winW, winH,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) {
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        MessageBoxW(nullptr, L"Не удалось создать окно лаунчера.", L"BeamMP Launcher", MB_OK | MB_ICONERROR);
        return 1;
    }

    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &darkMode, sizeof(darkMode));

    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        MessageBoxW(nullptr, L"Не удалось инициализировать DirectX 11 для окна лаунчера.", L"BeamMP Launcher", MB_OK | MB_ICONERROR);
        return 1;
    }

    ::ShowWindow(hwnd, SW_SHOWDEFAULT);
    ::UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ApplyTheme(dpiScale);

    std::vector<fs::path> fontCandidates;
    wchar_t winDirBuf[MAX_PATH] {};
    UINT winDirLen = GetWindowsDirectoryW(winDirBuf, MAX_PATH);
    if (winDirLen > 0 && winDirLen < MAX_PATH) {
        fs::path fontsDir = fs::path(winDirBuf) / L"Fonts";
        fontCandidates.push_back(fontsDir / L"segoeui.ttf");
        fontCandidates.push_back(fontsDir / L"arial.ttf");
    } else {
        fontCandidates.push_back(L"C:\\Windows\\Fonts\\segoeui.ttf");
        fontCandidates.push_back(L"C:\\Windows\\Fonts\\arial.ttf");
    }
    static const ImWchar kGlyphRanges[] = {
        0x0020, 0x00FF, // Basic Latin + Latin Supplement (incl. « »)
        0x0400, 0x052F, // Cyrillic + Cyrillic Supplement
        0x2010, 0x2027, // Punctuation (incl. – — … •)
        0,
    };
    bool fontLoaded = false;
    for (const auto& path : fontCandidates) {
        std::error_code fEc;
        if (fs::exists(path, fEc) && !fEc) {
            std::string pathUtf8 = PathToUtf8(path);
            if (io.Fonts->AddFontFromFileTTF(pathUtf8.c_str(), 17.0f * dpiScale, nullptr, kGlyphRanges)) {
                fontLoaded = true;
                break;
            }
        }
    }
    if (!fontLoaded) {
        io.Fonts->AddFontDefault();
    }

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_pd3dDevice, g_pd3dDeviceContext);

    // UI state buffers initialized from Launcher.cfg
    char ipBuf[256] {};
    int portVal = LastConnectPort;
    char passBuf[128] {};
    bool showPass = false;
    std::string connectErr;
    std::string lastCopiedErr;
    double copiedUntilTime = -1.0;

    char nickBuf[64] {};
    char resDirBuf[512] {};
    bool autoUpdateVal = GetAutoUpdate();

    CopyToBuf(ipBuf, sizeof(ipBuf), LastConnectIP);
    CopyToBuf(passBuf, sizeof(passBuf), GetServerPassword());
    CopyToBuf(nickBuf, sizeof(nickBuf), GetConfiguredNickname());
    CopyToBuf(resDirBuf, sizeof(resDirBuf), PathToUtf8(GetCachingDirectory()));

    bool done = false;
    while (!done) {
        MSG msg;
        while (::PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) {
                done = true;
            }
        }
        if (done) break;

        if (IsIconic(hwnd)) {
            ::Sleep(50);
            continue;
        }

        if (g_ResizeWidth != 0 && g_ResizeHeight != 0) {
            CleanupRenderTarget();
            HRESULT resizeHr = g_pSwapChain->ResizeBuffers(0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            if (SUCCEEDED(resizeHr)) {
                CreateRenderTarget();
            } else {
                error("DX11 ResizeBuffers failed: " + std::to_string(static_cast<long>(resizeHr)));
            }
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);
        ImGui::Begin(
            "##MainRoot", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus);

        const float statusBarH = ImGui::GetFrameHeightWithSpacing() + 6.0f * dpiScale;
        const float bodyH = std::max(80.0f, ImGui::GetContentRegionAvail().y - statusBarH);

        bool statusIsErr = false;
        std::string statusText = GetUiStatus(statusIsErr);
        const UpdateSnapshot updateSnap = GetUpdateSnapshot();
        const bool showUpdateBtn = (updateSnap.state == UpdateState::Available) || (updateSnap.state == UpdateState::Downloading);

        ImGui::BeginChild("##TabArea", ImVec2(0, bodyH), false);

        const float tabBarTopY = ImGui::GetCursorPosY();
        const float tabBarH = ImGui::GetFrameHeight();
        if (ImGui::BeginTabBar("##MainTabs")) {
            // ==================== TAB 1: ПОДКЛЮЧЕНИЕ ====================
            if (ImGui::BeginTabItem("Подключение")) {
                ImGui::Spacing();
                const float totalW = ImGui::GetContentRegionAvail().x;
                const float portW = 105.0f * dpiScale;
                const float ipW = std::max(120.0f, totalW - portW - ImGui::GetStyle().ItemSpacing.x);

                ImGui::BeginGroup();
                ImGui::TextDisabled("IP");
                ImGui::SetNextItemWidth(ipW);
                ImGui::InputTextWithHint("##ip", "127.0.0.1", ipBuf, sizeof(ipBuf));
                ImGui::EndGroup();

                ImGui::SameLine();

                ImGui::BeginGroup();
                ImGui::TextDisabled("Порт");
                ImGui::SetNextItemWidth(portW);
                ImGui::InputInt("##port", &portVal, 0, 0);
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    portVal = std::clamp(portVal, 1, 65535);
                }
                ImGui::EndGroup();

                ImGui::Spacing();
                ImGui::TextDisabled("Пароль");
                const float toggleW = 92.0f * dpiScale;
                const float passW = std::max(120.0f, ImGui::GetContentRegionAvail().x - toggleW - ImGui::GetStyle().ItemSpacing.x);
                ImGui::SetNextItemWidth(passW);
                ImGuiInputTextFlags passFlags = showPass ? 0 : ImGuiInputTextFlags_Password;
                ImGui::InputTextWithHint("##pass", "Необязательно", passBuf, sizeof(passBuf), passFlags);
                ImGui::SameLine();
                if (ImGui::Button(showPass ? "Скрыть" : "Показать", ImVec2(toggleW, 0))) {
                    showPass = !showPass;
                }

                ImGui::Spacing();

                const bool isUpdating = (updateSnap.state == UpdateState::Downloading);
                const bool isBusy = IsAutoJoinPending() || (CoreGameConnected.load() && !Terminate.load());
                const std::string curNick = GetConfiguredNickname();
                if (!isBusy) {
                    if (isUpdating) {
                        ImGui::BeginDisabled(true);
                    }
                    if (AccentButton("Подключиться", ImVec2(145.0f * dpiScale, 0))) {
                        std::string nickErr;
                        std::string ipStr;
                        ResolveIpAndPort(ipBuf, sizeof(ipBuf), portVal, ipStr);
                        if (!ValidateNickname(curNick, nickErr)) {
                            connectErr = nickErr + " (проверьте вкладку «Настройки»)";
                        } else if (portVal < 1 || portVal > 65535) {
                            connectErr = "Порт должен быть от 1 до 65535.";
                        } else {
                            connectErr.clear();
                            LastConnectIP = ipStr;
                            LastConnectPort = portVal;
                            SetServerPassword(passBuf);
                            ConfigSave();
                            RequestAutoJoin(ipStr, portVal, passBuf);
                        }
                    }
                    if (isUpdating) {
                        ImGui::EndDisabled();
                    }
                } else {
                    if (DangerButton("Отключиться", ImVec2(145.0f * dpiScale, 0))) {
                        connectErr.clear();
                        CancelAutoJoin();
                    }
                }

                ImGui::SameLine();
                if (ImGui::Button("В избранное", ImVec2(130.0f * dpiScale, 0))) {
                    std::string ipStr;
                    ResolveIpAndPort(ipBuf, sizeof(ipBuf), portVal, ipStr);
                    if (portVal < 1 || portVal > 65535) {
                        connectErr = "Порт должен быть от 1 до 65535.";
                    } else {
                        connectErr.clear();
                        auto it = std::find_if(Bookmarks.begin(), Bookmarks.end(), [&](const Bookmark& b) {
                            return b.ip == ipStr && b.port == portVal;
                        });
                        if (it != Bookmarks.end()) {
                            it->password = passBuf;
                            SetUiStatus("Закладка обновлена: " + ipStr + ":" + std::to_string(portVal));
                        } else {
                            Bookmarks.push_back(Bookmark { ipStr, portVal, passBuf });
                            SetUiStatus("Добавлено в избранное: " + ipStr + ":" + std::to_string(portVal));
                        }
                        ConfigSave();
                    }
                }

                const std::string activeErr = !connectErr.empty()
                    ? connectErr
                    : (statusIsErr ? statusText : std::string());
                if (!activeErr.empty()) {
                    ImGui::Spacing();
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.28f, 0.11f, 0.11f, 0.90f));
                    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.85f, 0.30f, 0.30f, 0.90f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.55f, 0.55f, 1.0f));
                    const ImGuiStyle& st = ImGui::GetStyle();
                    const bool showCopied = (ImGui::GetTime() < copiedUntilTime) && (lastCopiedErr == activeErr);
                    const float copyBtnW = ImGui::CalcTextSize("Скопировано").x + st.FramePadding.x * 2.0f;
                    const float errPadX = st.WindowPadding.x * 2.0f;
                    const float errPadY = st.WindowPadding.y * 2.0f;
                    const float maxErrBoxH = 92.0f * dpiScale;
                    const float baseInnerW = std::max(120.0f * dpiScale, ImGui::GetContentRegionAvail().x - errPadX);
                    const float baseWrapW = std::max(60.0f * dpiScale, baseInnerW - copyBtnW - st.ItemSpacing.x);
                    const float baseTextH = ImGui::CalcTextSize(activeErr.c_str(), nullptr, false, baseWrapW).y;
                    const float baseErrH = std::max(baseTextH, ImGui::GetFrameHeight()) + errPadY;
                    const bool needsScroll = (baseErrH > maxErrBoxH);
                    const float errInnerW = std::max(120.0f * dpiScale, baseInnerW - (needsScroll ? st.ScrollbarSize : 0.0f));
                    const float errWrapW = std::max(60.0f * dpiScale, errInnerW - copyBtnW - st.ItemSpacing.x);
                    const float errH = std::max(ImGui::CalcTextSize(activeErr.c_str(), nullptr, false, errWrapW).y, ImGui::GetFrameHeight()) + errPadY;
                    ImGui::BeginChild("##ConnectErrorBox", ImVec2(0, std::min(errH, maxErrBoxH)), true);
                    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + errWrapW);
                    ImGui::TextUnformatted(activeErr.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::SameLine(st.WindowPadding.x + errInnerW - copyBtnW);
                    ImGui::SetCursorPosY(st.WindowPadding.y);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.45f, 0.17f, 0.17f, 0.95f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.58f, 0.22f, 0.22f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.36f, 0.13f, 0.13f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.92f, 0.92f, 1.0f));
                    const char* btnLabel = showCopied ? "Скопировано##CopyErr" : "Копировать##CopyErr";
                    if (ImGui::Button(btnLabel, ImVec2(copyBtnW, 0))) {
                        if (CopyUtf8ToClipboard(hwnd, activeErr)) {
                            lastCopiedErr = activeErr;
                            copiedUntilTime = ImGui::GetTime() + 2.0;
                        }
                    }
                    ImGui::PopStyleColor(4);
                    ImGui::EndChild();
                    ImGui::PopStyleColor(3);
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                ImGui::TextDisabled("Избранное");

                ImGui::BeginChild("##Bookmarks", ImVec2(0, 0), true);
                if (Bookmarks.empty()) {
                    ImGui::TextWrapped("Пока нет закладок — введите IP и порт выше и нажмите «В избранное».");
                } else {
                    int deleteIdx = -1;
                    for (size_t i = 0; i < Bookmarks.size(); ++i) {
                        const Bookmark& bm = Bookmarks[i];
                        ImGui::PushID(static_cast<int>(i));

                        std::string label = bm.ip + ":" + std::to_string(bm.port);
                        if (!bm.password.empty()) {
                            label += "  (с паролем)";
                        }
                        const float delW = 30.0f * dpiScale;
                        const float goW = 104.0f * dpiScale;
                        const float itemW = std::max(80.0f, ImGui::GetContentRegionAvail().x - goW - delW - ImGui::GetStyle().ItemSpacing.x * 2.0f);

                        if (ImGui::Selectable(label.c_str(), false, 0, ImVec2(itemW, ImGui::GetFrameHeight()))) {
                            CopyToBuf(ipBuf, sizeof(ipBuf), bm.ip);
                            portVal = bm.port;
                            CopyToBuf(passBuf, sizeof(passBuf), bm.password);
                            connectErr.clear();
                            SetUiStatus("Подставлен " + bm.ip + ":" + std::to_string(bm.port));
                        }
                        ImGui::SameLine();
                        if (isUpdating || isBusy) {
                            ImGui::BeginDisabled(true);
                        }
                        if (ImGui::Button("Подключить", ImVec2(goW, 0))) {
                            std::string nickErr;
                            if (!ValidateNickname(curNick, nickErr)) {
                                connectErr = nickErr + " (проверьте вкладку «Настройки»)";
                            } else {
                                connectErr.clear();
                                CopyToBuf(ipBuf, sizeof(ipBuf), bm.ip);
                                portVal = bm.port;
                                CopyToBuf(passBuf, sizeof(passBuf), bm.password);
                                LastConnectIP = bm.ip;
                                LastConnectPort = bm.port;
                                SetServerPassword(bm.password);
                                ConfigSave();
                                RequestAutoJoin(bm.ip, bm.port, bm.password);
                            }
                        }
                        if (isUpdating || isBusy) {
                            ImGui::EndDisabled();
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("X", ImVec2(delW, 0))) {
                            deleteIdx = static_cast<int>(i);
                        }
                        ImGui::PopID();
                    }
                    if (deleteIdx >= 0 && static_cast<size_t>(deleteIdx) < Bookmarks.size()) {
                        Bookmarks.erase(Bookmarks.begin() + deleteIdx);
                        ConfigSave();
                        SetUiStatus("Удалено из избранного");
                    }
                }
                ImGui::EndChild();

                ImGui::EndTabItem();
            }

            // ==================== TAB 2: НАСТРОЙКИ ====================
            if (ImGui::BeginTabItem("Настройки")) {
                ImGui::Spacing();

                std::string nickErr;
                bool nickValid = ValidateNickname(nickBuf, nickErr);
                ImGui::TextDisabled("Никнейм");
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::InputText("##nick", nickBuf, sizeof(nickBuf));
                if (!nickValid) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.36f, 0.36f, 1.0f));
                    ImGui::TextWrapped("%s", nickErr.c_str());
                    ImGui::PopStyleColor();
                } else {
                    ImGui::TextDisabled("1–32 символа, без двоеточия, запятой и точки с запятой");
                }

                ImGui::Spacing();
                ImGui::TextDisabled("Папка модов");
                const float browseW = 88.0f * dpiScale;
                const float openW = 88.0f * dpiScale;
                const float dirW = std::max(100.0f, ImGui::GetContentRegionAvail().x - browseW - openW - ImGui::GetStyle().ItemSpacing.x * 2.0f);
                ImGui::SetNextItemWidth(dirW);
                ImGui::InputText("##resdir", resDirBuf, sizeof(resDirBuf));
                ImGui::SameLine();
                if (ImGui::Button("Обзор...", ImVec2(browseW, 0))) {
                    std::string picked;
                    if (BrowseForFolder(hwnd, picked)) {
                        CopyToBuf(resDirBuf, sizeof(resDirBuf), picked);
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Открыть", ImVec2(openW, 0))) {
                    std::string dirStr = TrimAscii(resDirBuf);
                    if (dirStr.empty()) dirStr = "./Resources";
                    fs::path dirPath = fs::path(Utils::ToWString(dirStr));
                    std::error_code ec;
                    fs::create_directories(dirPath, ec);
                    std::error_code absEc;
                    fs::path absPath = fs::absolute(dirPath, absEc);
                    ShellExecuteW(hwnd, L"explore", (absEc ? dirPath : absPath).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }

                ImGui::Spacing();
                ImGui::Checkbox("Проверять обновления при запуске", &autoUpdateVal);

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                if (!nickValid) {
                    ImGui::BeginDisabled();
                }
                if (AccentButton("Сохранить", ImVec2(130.0f * dpiScale, 0))) {
                    std::string trimmedNick = TrimAscii(nickBuf);
                    std::string trimmedDir = TrimAscii(resDirBuf);
                    if (trimmedDir.empty()) trimmedDir = "./Resources";
                    SetConfiguredNickname(trimmedNick);
                    SetUsername(trimmedNick);
                    SetCachingDirectory(fs::path(Utils::ToWString(trimmedDir)));
                    SetAutoUpdate(autoUpdateVal);
                    if (ConfigSave()) {
                        SetUiStatus("Настройки сохранены в Launcher.cfg");
                    } else {
                        SetUiStatus("Не удалось сохранить Launcher.cfg", true);
                    }
                }
                if (!nickValid) {
                    ImGui::EndDisabled();
                }

                ImGui::SameLine();
                if (ImGui::Button("Открыть Launcher.log", ImVec2(180.0f * dpiScale, 0))) {
                    fs::path logPath = GetBP() / L"Launcher.log";
                    ShellExecuteW(hwnd, L"open", logPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }

                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }

        if (showUpdateBtn) {
            const bool isDownloading = (updateSnap.state == UpdateState::Downloading);
            const char* updText = isDownloading ? "Обновление..." : "Обновить";
            const char* updLabel = isDownloading ? "Обновление...##TopUpdate" : "Обновить##TopUpdate";
            const float padX = 8.0f * dpiScale;
            const float padY = 2.0f * dpiScale;
            const float updW = ImGui::CalcTextSize(updText).x + padX * 2.0f;
            const float updH = ImGui::GetTextLineHeight() + padY * 2.0f;
            const float rightX = ImGui::GetWindowContentRegionMax().x;
            const ImVec2 savedCursor = ImGui::GetCursorPos();
            ImGui::SetCursorPos(ImVec2(std::max(260.0f * dpiScale, rightX - updW), tabBarTopY + std::max(0.0f, (tabBarH - updH) * 0.5f)));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padX, padY));
            if (isDownloading) {
                ImGui::BeginDisabled();
            }
            if (AccentButton(updLabel, ImVec2(updW, updH))) {
                connectErr.clear();
                StartPrivateUpdateDownload();
            }
            if (isDownloading) {
                ImGui::EndDisabled();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                const std::string tip = "Доступно обновление: "
                    + (updateSnap.currentTag.empty() ? std::string(LAUNCHER_RELEASE_TAG) : updateSnap.currentTag)
                    + " -> " + updateSnap.latestTag;
                ImGui::PopStyleVar();
                ImGui::SetTooltip("%s", tip.c_str());
            } else {
                ImGui::PopStyleVar();
            }
            ImGui::SetCursorPos(savedCursor);
            ImGui::Dummy(ImVec2(0, 0));
        }

        ImGui::EndChild();

        // ==================== BOTTOM 1-LINE STATUS BAR ====================
        ImGui::Separator();
        ImVec4 dotCol = statusIsErr
            ? ImVec4(0.95f, 0.36f, 0.36f, 1.0f)
            : (statusText == "В игре"
                ? ImVec4(0.32f, 0.80f, 0.45f, 1.0f)
                : (GameRunning.load() ? ImVec4(0.96f, 0.51f, 0.13f, 1.0f) : ImVec4(0.55f, 0.58f, 0.65f, 1.0f)));

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 cur = ImGui::GetCursorScreenPos();
        float dotR = 4.0f * dpiScale;
        float lineCenterY = cur.y + ImGui::GetTextLineHeight() * 0.5f;
        dl->AddCircleFilled(ImVec2(cur.x + dotR + 2.0f, lineCenterY), dotR, ImGui::ColorConvertFloat4ToU32(dotCol));

        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + dotR * 2.0f + 10.0f);
        const std::string footerNick = GetConfiguredNickname();
        const float nickW = ImGui::CalcTextSize(footerNick.c_str()).x;
        const float maxStatusW = std::max(60.0f * dpiScale, ImGui::GetContentRegionAvail().x - nickW - 14.0f * dpiScale);
        const ImVec2 clipMin = ImGui::GetCursorScreenPos();
        const ImVec2 clipMax(clipMin.x + maxStatusW, clipMin.y + ImGui::GetTextLineHeight() + 2.0f);
        ImGui::PushClipRect(clipMin, clipMax, true);
        if (statusIsErr) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.36f, 0.36f, 1.0f));
        }
        ImGui::TextUnformatted(statusText.c_str());
        if (statusIsErr) {
            ImGui::PopStyleColor();
        }
        ImGui::PopClipRect();
        if (ImGui::IsItemHovered() && !statusText.empty()) {
            ImGui::SetTooltip("%s", statusText.c_str());
        }

        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - nickW);
        ImGui::TextDisabled("%s", footerNick.c_str());

        ImGui::End();

        ImGui::Render();
        if (g_mainRenderTargetView) {
            const float clearColor[4] = { 0.094f, 0.102f, 0.122f, 1.00f };
            g_pd3dDeviceContext->OMSetRenderTargets(1, &g_mainRenderTargetView, nullptr);
            g_pd3dDeviceContext->ClearRenderTargetView(g_mainRenderTargetView, clearColor);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        g_pSwapChain->Present(1, 0);
    }

    CancelAutoJoin();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    WaitForUpdateSwapBeforeExit();
    ExitProcess(0);
}

#endif // _WIN32
