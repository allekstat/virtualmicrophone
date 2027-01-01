#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#endif

namespace {

constexpr uint16_t kDefaultPort = 50005;
constexpr char kMagic[4] = {'V', 'M', 'I', 'C'};
constexpr size_t kHeaderSize = 12;
constexpr size_t kRingBufferCount = 8; // 8 x 20 ms = 160 ms max buffer

constexpr UINT WM_APP_STATE_CHANGED = WM_APP + 1;
constexpr UINT_PTR kLevelTimerId = 1;

enum ControlId : int {
    ID_DEVICE_COMBO = 101,
    ID_REFRESH_BTN = 102,
    ID_IP_EDIT = 103,
    ID_COPY_IP_BTN = 104,
    ID_PORT_EDIT = 105,
    ID_TOGGLE_BTN = 106,
    ID_LEVEL_BAR = 107,
};

enum class ServerState {
    Stopped,
    Waiting,
    Connected,
    Error,
};

struct AudioDevice {
    UINT id;
    std::wstring name;
};

struct AudioBufferSlot {
    std::vector<uint8_t> data;
    WAVEHDR header{};
    bool inUse = false;
};

// Shared state between worker thread and UI thread
std::atomic<bool> g_running{false};
std::atomic<int> g_state{static_cast<int>(ServerState::Stopped)};
std::atomic<float> g_audioLevel{0.0f};
std::atomic<SOCKET> g_listenSocket{INVALID_SOCKET};
std::atomic<SOCKET> g_clientSocket{INVALID_SOCKET};

std::mutex g_statusMutex;
std::wstring g_statusText = L"Stopped";

std::thread g_workerThread;
std::vector<AudioDevice> g_devices;
bool g_hasVbCable = false;

// Window handles & GDI objects
HWND g_mainWnd = nullptr;
HWND g_deviceCombo = nullptr;
HWND g_refreshBtn = nullptr;
HWND g_ipEdit = nullptr;
HWND g_copyIpBtn = nullptr;
HWND g_portEdit = nullptr;
HWND g_toggleBtn = nullptr;
HWND g_hintLabel = nullptr;

HFONT g_fontTitle = nullptr;
HFONT g_fontNormal = nullptr;
HFONT g_fontBold = nullptr;
HFONT g_fontSmall = nullptr;
HBRUSH g_bgBrush = nullptr;

COLORREF kBgColor = RGB(246, 247, 249);
COLORREF kSurfaceColor = RGB(255, 255, 255);
COLORREF kBorderColor = RGB(214, 219, 226);
COLORREF kTextColor = RGB(28, 32, 38);
COLORREF kMutedTextColor = RGB(96, 106, 118);

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], size);
    return out;
}

void SetUiState(ServerState state, const std::wstring& text) {
    {
        std::lock_guard<std::mutex> lock(g_statusMutex);
        g_statusText = text;
    }
    g_state.store(static_cast<int>(state));
    if (g_mainWnd) {
        PostMessageW(g_mainWnd, WM_APP_STATE_CHANGED, 0, 0);
    }
}

std::wstring GetUiStatusText() {
    std::lock_guard<std::mutex> lock(g_statusMutex);
    return g_statusText;
}

std::vector<AudioDevice> EnumerateOutputDevices() {
    std::vector<AudioDevice> list;
    UINT count = waveOutGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        WAVEOUTCAPSW caps{};
        if (waveOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            list.push_back({i, caps.szPname});
        }
    }
    return list;
}

int FindVbCableIndex(const std::vector<AudioDevice>& devices) {
    for (size_t i = 0; i < devices.size(); ++i) {
        if (ToLower(devices[i].name).find(L"cable input") != std::wstring::npos) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::wstring GetLocalIPv4Summary() {
    char hostname[256]{};
    if (gethostname(hostname, sizeof(hostname)) != 0) {
        return L"127.0.0.1";
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* result = nullptr;
    if (getaddrinfo(hostname, nullptr, &hints, &result) != 0) {
        return L"127.0.0.1";
    }

    std::wstring preferred;
    std::wstring fallback;
    for (addrinfo* ptr = result; ptr != nullptr; ptr = ptr->ai_next) {
        auto* sin = reinterpret_cast<sockaddr_in*>(ptr->ai_addr);
        char ipBuf[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) {
            std::string ip(ipBuf);
            if (ip == "127.0.0.1") continue;
            // Prefer common private LAN ranges over virtual adapters.
            if (ip.rfind("192.168.", 0) == 0 || ip.rfind("10.", 0) == 0) {
                if (preferred.empty()) preferred = Utf8ToWide(ip);
            } else if (fallback.empty()) {
                fallback = Utf8ToWide(ip);
            }
        }
    }
    freeaddrinfo(result);

    if (!preferred.empty()) return preferred;
    if (!fallback.empty()) return fallback;
    return L"127.0.0.1";
}

bool RecvExact(SOCKET sock, uint8_t* buffer, size_t len) {
    size_t received = 0;
    while (received < len && g_running.load()) {
        int n = recv(sock, reinterpret_cast<char*>(buffer + received), static_cast<int>(len - received), 0);
        if (n <= 0) {
            return false;
        }
        received += static_cast<size_t>(n);
    }
    return received == len;
}

uint16_t ReadU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

float ComputeNormalizedLevel(const uint8_t* data, size_t length) {
    const size_t samples = length / 2;
    if (samples == 0) return 0.0f;
    double sumSq = 0.0;
    for (size_t i = 0; i + 1 < length; i += 2) {
        int16_t sample = static_cast<int16_t>(ReadU16LE(data + i));
        sumSq += static_cast<double>(sample) * static_cast<double>(sample);
    }
    double rms = std::sqrt(sumSq / static_cast<double>(samples)) / 32768.0;
    float scaled = static_cast<float>(rms * 4.5);
    return std::max(0.0f, std::min(1.0f, scaled));
}

void CloseSocketAtomic(std::atomic<SOCKET>& target) {
    SOCKET s = target.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) {
        shutdown(s, SD_BOTH);
        closesocket(s);
    }
}

void HandleClient(SOCKET client, UINT deviceId, const std::wstring& clientIp) {
    BOOL noDelay = TRUE;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    uint8_t headerBuf[kHeaderSize]{};
    if (!RecvExact(client, headerBuf, kHeaderSize)) {
        return;
    }

    if (std::memcmp(headerBuf, kMagic, 4) != 0) {
        SetUiState(ServerState::Waiting, L"Invalid client header — waiting…");
        return;
    }

    uint32_t sampleRate = ReadU32LE(headerBuf + 4);
    uint16_t channels = ReadU16LE(headerBuf + 8);
    uint16_t bitsPerSample = ReadU16LE(headerBuf + 10);

    if (sampleRate < 8000 || sampleRate > 192000 || (channels != 1 && channels != 2) || bitsPerSample != 16) {
        SetUiState(ServerState::Error, L"Unsupported audio format");
        return;
    }

    HANDLE doneEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!doneEvent) {
        SetUiState(ServerState::Error, L"Failed to create audio event");
        return;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = channels;
    wfx.nSamplesPerSec = sampleRate;
    wfx.wBitsPerSample = bitsPerSample;
    wfx.nBlockAlign = static_cast<WORD>(channels * (bitsPerSample / 8));
    wfx.nAvgBytesPerSec = sampleRate * wfx.nBlockAlign;

    HWAVEOUT hWaveOut = nullptr;
    MMRESULT mmRes = waveOutOpen(
        &hWaveOut,
        deviceId,
        &wfx,
        reinterpret_cast<DWORD_PTR>(doneEvent),
        0,
        CALLBACK_EVENT
    );

    if (mmRes != MMSYSERR_NOERROR) {
        SetUiState(ServerState::Error, L"Cannot open audio device (code " + std::to_wstring(mmRes) + L")");
        CloseHandle(doneEvent);
        return;
    }

    waveOutSetVolume(hWaveOut, 0xFFFFFFFF);

    const size_t chunkBytes = static_cast<size_t>(sampleRate / 50) * wfx.nBlockAlign; // 20 ms
    std::vector<AudioBufferSlot> slots(kRingBufferCount);
    for (auto& slot : slots) {
        slot.data.resize(chunkBytes);
        slot.header.lpData = reinterpret_cast<LPSTR>(slot.data.data());
        slot.header.dwBufferLength = static_cast<DWORD>(chunkBytes);
        slot.inUse = false;
        waveOutPrepareHeader(hWaveOut, &slot.header, sizeof(WAVEHDR));
    }

    std::wstring connectedMsg = L"Streaming • " + std::to_wstring(sampleRate / 1000) + L" kHz (" + clientIp + L")";
    SetUiState(ServerState::Connected, connectedMsg);

    size_t currentSlot = 0;
    while (g_running.load()) {
        auto& slot = slots[currentSlot];

        // Important: only wait for WHDR_DONE on slots already submitted to waveOutWrite.
        // waveOutPrepareHeader clears WHDR_DONE on freshly prepared buffers.
        while (slot.inUse && !(slot.header.dwFlags & WHDR_DONE) && g_running.load()) {
            WaitForSingleObject(doneEvent, 50);
        }
        if (!g_running.load()) break;

        if (!RecvExact(client, slot.data.data(), chunkBytes)) {
            break;
        }

        g_audioLevel.store(ComputeNormalizedLevel(slot.data.data(), chunkBytes));

        slot.header.dwBufferLength = static_cast<DWORD>(chunkBytes);
        MMRESULT writeRes = waveOutWrite(hWaveOut, &slot.header, sizeof(WAVEHDR));
        if (writeRes != MMSYSERR_NOERROR) {
            SetUiState(ServerState::Error, L"Audio playback error (code " + std::to_wstring(writeRes) + L")");
            break;
        }
        slot.inUse = true;
        currentSlot = (currentSlot + 1) % kRingBufferCount;
    }

    g_audioLevel.store(0.0f);
    waveOutReset(hWaveOut);
    for (auto& slot : slots) {
        waveOutUnprepareHeader(hWaveOut, &slot.header, sizeof(WAVEHDR));
    }
    waveOutClose(hWaveOut);
    CloseHandle(doneEvent);
}

void ServerThreadProc(UINT deviceId, uint16_t port) {
    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        g_running.store(false);
        SetUiState(ServerState::Error, L"Failed to create socket");
        return;
    }

    BOOL reuse = TRUE;
    setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        closesocket(listenSock);
        g_running.store(false);
        SetUiState(ServerState::Error, L"Port " + std::to_wstring(port) + L" unavailable (error " + std::to_wstring(err) + L")");
        return;
    }

    if (listen(listenSock, 1) == SOCKET_ERROR) {
        closesocket(listenSock);
        g_running.store(false);
        SetUiState(ServerState::Error, L"Failed to listen on port " + std::to_wstring(port));
        return;
    }

    g_listenSocket.store(listenSock);
    SetUiState(ServerState::Waiting, L"Waiting for Android…");

    while (g_running.load()) {
        sockaddr_in clientAddr{};
        int clientLen = sizeof(clientAddr);
        SOCKET client = accept(listenSock, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (client == INVALID_SOCKET) {
            if (!g_running.load()) break;
            continue;
        }

        g_clientSocket.store(client);
        char ipBuf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
        HandleClient(client, deviceId, Utf8ToWide(ipBuf));
        CloseSocketAtomic(g_clientSocket);

        if (g_running.load()) {
            SetUiState(ServerState::Waiting, L"Waiting for Android…");
        }
    }

    CloseSocketAtomic(g_listenSocket);
    g_audioLevel.store(0.0f);
    if (!g_running.load()) {
        auto current = static_cast<ServerState>(g_state.load());
        if (current != ServerState::Error) {
            SetUiState(ServerState::Stopped, L"Stopped");
        }
    }
}

void StopServer() {
    g_running.store(false);
    CloseSocketAtomic(g_clientSocket);
    CloseSocketAtomic(g_listenSocket);
    if (g_workerThread.joinable()) {
        g_workerThread.join();
    }
    g_audioLevel.store(0.0f);
    SetUiState(ServerState::Stopped, L"Stopped");
}

void StartServer() {
    if (g_running.load()) return;

    int sel = static_cast<int>(SendMessageW(g_deviceCombo, CB_GETCURSEL, 0, 0));
    if (sel < 0 || static_cast<size_t>(sel) >= g_devices.size()) {
        SetUiState(ServerState::Error, L"Select an output audio device");
        return;
    }

    wchar_t portBuf[16]{};
    GetWindowTextW(g_portEdit, portBuf, 16);
    int parsedPort = 0;
    try {
        parsedPort = std::stoi(portBuf);
    } catch (...) {
        parsedPort = 0;
    }
    if (parsedPort < 1 || parsedPort > 65535) {
        SetUiState(ServerState::Error, L"Invalid port (1–65535)");
        return;
    }

    if (g_workerThread.joinable()) {
        g_workerThread.join();
    }

    UINT deviceId = g_devices[static_cast<size_t>(sel)].id;
    g_running.store(true);
    g_workerThread = std::thread(ServerThreadProc, deviceId, static_cast<uint16_t>(parsedPort));
    PostMessageW(g_mainWnd, WM_APP_STATE_CHANGED, 0, 0);
}

void PopulateDevices() {
    g_devices = EnumerateOutputDevices();
    SendMessageW(g_deviceCombo, CB_RESETCONTENT, 0, 0);

    for (const auto& dev : g_devices) {
        SendMessageW(g_deviceCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(dev.name.c_str()));
    }

    int vbIndex = FindVbCableIndex(g_devices);
    g_hasVbCable = (vbIndex >= 0);

    if (vbIndex >= 0) {
        SendMessageW(g_deviceCombo, CB_SETCURSEL, static_cast<WPARAM>(vbIndex), 0);
    } else if (!g_devices.empty()) {
        SendMessageW(g_deviceCombo, CB_SETCURSEL, 0, 0);
    }

    if (g_hintLabel) {
        std::wstring hint = g_hasVbCable
            ? L"In Discord / OBS / Windows, select \"CABLE Output\" as your microphone."
            : L"VB-Cable not found. Install it from vb-audio.com/Cable/ and click Refresh.";
        SetWindowTextW(g_hintLabel, hint.c_str());
    }
}

void UpdateControlsForState() {
    bool running = g_running.load();
    EnableWindow(g_deviceCombo, !running);
    EnableWindow(g_refreshBtn, !running);
    EnableWindow(g_portEdit, !running);
    SetWindowTextW(g_toggleBtn, running ? L"Stop" : L"Start");
    InvalidateRect(g_mainWnd, nullptr, FALSE);
}

void CopyIpToClipboard() {
    wchar_t ipBuf[64]{};
    GetWindowTextW(g_ipEdit, ipBuf, 64);
    size_t len = (wcslen(ipBuf) + 1) * sizeof(wchar_t);
    if (!OpenClipboard(g_mainWnd)) return;
    EmptyClipboard();
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, len);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, ipBuf, len);
            GlobalUnlock(hMem);
            SetClipboardData(CF_UNICODETEXT, hMem);
        } else {
            GlobalFree(hMem);
        }
    }
    CloseClipboard();
}

void DrawStatusAndMeter(HDC hdc, const RECT& client) {
    auto state = static_cast<ServerState>(g_state.load());
    COLORREF dotColor = RGB(130, 140, 152);
    switch (state) {
        case ServerState::Waiting:
            dotColor = RGB(45, 114, 210);
            break;
        case ServerState::Connected:
            dotColor = RGB(46, 125, 50);
            break;
        case ServerState::Error:
            dotColor = RGB(198, 40, 40);
            break;
        case ServerState::Stopped:
            break;
    }

    // Status pill area
    RECT pill = {24, 58, client.right - 24, 92};
    HBRUSH pillBrush = CreateSolidBrush(kSurfaceColor);
    HPEN pillPen = CreatePen(PS_SOLID, 1, kBorderColor);
    HGDIOBJ oldBrush = SelectObject(hdc, pillBrush);
    HGDIOBJ oldPen = SelectObject(hdc, pillPen);
    RoundRect(hdc, pill.left, pill.top, pill.right, pill.bottom, 12, 12);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pillBrush);
    DeleteObject(pillPen);

    // Status dot
    HBRUSH dotBrush = CreateSolidBrush(dotColor);
    HPEN dotPen = CreatePen(PS_SOLID, 1, dotColor);
    oldBrush = SelectObject(hdc, dotBrush);
    oldPen = SelectObject(hdc, dotPen);
    Ellipse(hdc, pill.left + 12, pill.top + 12, pill.left + 22, pill.top + 22);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(dotBrush);
    DeleteObject(dotPen);

    // Status text
    std::wstring text = GetUiStatusText();
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, kTextColor);
    HGDIOBJ oldFont = SelectObject(hdc, g_fontBold);
    RECT textRect = {pill.left + 30, pill.top, pill.right - 12, pill.bottom};
    DrawTextW(hdc, text.c_str(), -1, &textRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(hdc, oldFont);

    // Live audio level bar
    RECT barBg = {24, 104, client.right - 24, 114};
    HBRUSH trackBrush = CreateSolidBrush(RGB(224, 229, 236));
    HPEN trackPen = CreatePen(PS_SOLID, 1, RGB(214, 219, 226));
    oldBrush = SelectObject(hdc, trackBrush);
    oldPen = SelectObject(hdc, trackPen);
    RoundRect(hdc, barBg.left, barBg.top, barBg.right, barBg.bottom, 6, 6);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(trackBrush);
    DeleteObject(trackPen);

    float level = g_audioLevel.load();
    if (level > 0.01f) {
        int fullW = (barBg.right - barBg.left) - 2;
        int fillW = std::max(6, static_cast<int>(fullW * level));
        RECT fillRect = {barBg.left + 1, barBg.top + 1, barBg.left + 1 + fillW, barBg.bottom - 1};
        COLORREF fillColor = (level > 0.85f) ? RGB(230, 81, 0) : RGB(46, 125, 50);
        HBRUSH fillBrush = CreateSolidBrush(fillColor);
        HPEN fillPen = CreatePen(PS_SOLID, 1, fillColor);
        oldBrush = SelectObject(hdc, fillBrush);
        oldPen = SelectObject(hdc, fillPen);
        RoundRect(hdc, fillRect.left, fillRect.top, fillRect.right, fillRect.bottom, 5, 5);
        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(fillBrush);
        DeleteObject(fillPen);
    }
}

void CreateFonts() {
    g_fontTitle = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_fontNormal = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_fontBold = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_fontSmall = CreateFontW(13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

void CreateControls(HWND hwnd) {
    HWND title = CreateWindowW(L"STATIC", L"Virtual Microphone",
                               WS_CHILD | WS_VISIBLE,
                               24, 18, 372, 30, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontTitle), TRUE);

    HWND devLabel = CreateWindowW(L"STATIC", L"Output device (VB-Cable)",
                                  WS_CHILD | WS_VISIBLE,
                                  24, 130, 300, 20, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(devLabel, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);

    g_deviceCombo = CreateWindowW(L"COMBOBOX", nullptr,
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL,
                                  24, 152, 286, 200, hwnd,
                                  reinterpret_cast<HMENU>(ID_DEVICE_COMBO), nullptr, nullptr);
    SendMessageW(g_deviceCombo, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);

    g_refreshBtn = CreateWindowW(L"BUTTON", L"Refresh",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                 318, 151, 78, 26, hwnd,
                                 reinterpret_cast<HMENU>(ID_REFRESH_BTN), nullptr, nullptr);
    SendMessageW(g_refreshBtn, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);

    HWND ipLabel = CreateWindowW(L"STATIC", L"Local IP (Wi-Fi)",
                                 WS_CHILD | WS_VISIBLE,
                                 24, 194, 180, 20, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(ipLabel, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);

    HWND portLabel = CreateWindowW(L"STATIC", L"Port",
                                   WS_CHILD | WS_VISIBLE,
                                   308, 194, 88, 20, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(portLabel, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);

    std::wstring localIp = GetLocalIPv4Summary();
    g_ipEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", localIp.c_str(),
                               WS_CHILD | WS_VISIBLE | ES_READONLY | ES_AUTOHSCROLL,
                               24, 216, 206, 26, hwnd,
                               reinterpret_cast<HMENU>(ID_IP_EDIT), nullptr, nullptr);
    SendMessageW(g_ipEdit, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);

    g_copyIpBtn = CreateWindowW(L"BUTTON", L"Copy",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                236, 215, 62, 28, hwnd,
                                reinterpret_cast<HMENU>(ID_COPY_IP_BTN), nullptr, nullptr);
    SendMessageW(g_copyIpBtn, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);

    g_portEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", std::to_wstring(kDefaultPort).c_str(),
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER,
                                 308, 216, 88, 26, hwnd,
                                 reinterpret_cast<HMENU>(ID_PORT_EDIT), nullptr, nullptr);
    SendMessageW(g_portEdit, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontNormal), TRUE);

    g_toggleBtn = CreateWindowW(L"BUTTON", L"Start",
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                24, 258, 372, 38, hwnd,
                                reinterpret_cast<HMENU>(ID_TOGGLE_BTN), nullptr, nullptr);
    SendMessageW(g_toggleBtn, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);

    g_hintLabel = CreateWindowW(L"STATIC", L"",
                                WS_CHILD | WS_VISIBLE,
                                24, 308, 372, 34, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(g_hintLabel, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontSmall), TRUE);

    HWND usbLabel = CreateWindowW(
        L"STATIC",
        L"USB (ADB): adb reverse tcp:50005 tcp:50005  •  Use IP 127.0.0.1",
        WS_CHILD | WS_VISIBLE,
        24, 344, 372, 20, hwnd, nullptr, nullptr, nullptr);
    SendMessageW(usbLabel, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontSmall), TRUE);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g_mainWnd = hwnd;
            CreateFonts();
            g_bgBrush = CreateSolidBrush(kBgColor);
            CreateControls(hwnd);
            PopulateDevices();
            SetTimer(hwnd, kLevelTimerId, 50, nullptr);
            if (g_hasVbCable) {
                StartServer();
            } else {
                SetUiState(ServerState::Stopped, L"Install VB-Cable or pick a device");
            }
            return 0;

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == ID_TOGGLE_BTN) {
                if (g_running.load()) {
                    StopServer();
                } else {
                    StartServer();
                }
            } else if (id == ID_REFRESH_BTN) {
                PopulateDevices();
            } else if (id == ID_COPY_IP_BTN) {
                CopyIpToClipboard();
            }
            return 0;
        }

        case WM_APP_STATE_CHANGED:
            UpdateControlsForState();
            return 0;

        case WM_TIMER:
            if (wParam == kLevelTimerId && g_state.load() == static_cast<int>(ServerState::Connected)) {
                RECT bar = {22, 102, 400, 118};
                InvalidateRect(hwnd, &bar, FALSE);
            }
            return 0;

        case WM_CTLCOLORSTATIC: {
            HDC hdcStatic = reinterpret_cast<HDC>(wParam);
            HWND hCtrl = reinterpret_cast<HWND>(lParam);
            if (hCtrl == g_ipEdit) {
                SetBkColor(hdcStatic, kSurfaceColor);
                SetTextColor(hdcStatic, kTextColor);
                return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
            }
            SetBkMode(hdcStatic, TRANSPARENT);
            SetTextColor(hdcStatic, (hCtrl == g_hintLabel) ? kMutedTextColor : kTextColor);
            return reinterpret_cast<LRESULT>(g_bgBrush);
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT client{};
            GetClientRect(hwnd, &client);
            FillRect(hdc, &client, g_bgBrush);
            DrawStatusAndMeter(hdc, client);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DESTROY:
            KillTimer(hwnd, kLevelTimerId);
            StopServer();
            if (g_fontTitle) DeleteObject(g_fontTitle);
            if (g_fontNormal) DeleteObject(g_fontNormal);
            if (g_fontBold) DeleteObject(g_fontBold);
            if (g_fontSmall) DeleteObject(g_fontSmall);
            if (g_bgBrush) DeleteObject(g_bgBrush);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    WSADATA wsaData{};
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        MessageBoxW(nullptr, L"Failed to initialize Winsock.", L"Virtual Microphone", MB_ICONERROR);
        return 1;
    }

    const wchar_t kClassName[] = L"VirtualMicrophoneWindowClass";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClassName;

    if (!RegisterClassExW(&wc)) {
        WSACleanup();
        return 1;
    }

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT winRect = {0, 0, 420, 380};
    AdjustWindowRect(&winRect, style, FALSE);

    int width = winRect.right - winRect.left;
    int height = winRect.bottom - winRect.top;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);

    HWND hwnd = CreateWindowExW(
        0,
        kClassName,
        L"Virtual Microphone",
        style,
        (screenW - width) / 2,
        (screenH - height) / 2,
        width,
        height,
        nullptr,
        nullptr,
        hInstance,
        nullptr
    );

    if (!hwnd) {
        WSACleanup();
        return 1;
    }

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    WSACleanup();
    return static_cast<int>(msg.wParam);
}
